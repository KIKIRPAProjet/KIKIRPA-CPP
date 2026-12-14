// tests/steps/test_import_step.cpp
// Step import : identifiant, fichier et case (ligne, colonne) de chaque tuile, avec la liste `tiles` ou avec `format`.
#include "steps/import_step.h"

#include "core/data/tile.h"
#include "core/io/pyramid_cache.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"
#include "core/step/step.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>
#include "core/memory/import_memory.h"

#include <fstream>
#include <ios>
#include <optional>
#include <stdexcept>
#include <array>
#include <tiff.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace {

    namespace fs = std::filesystem;
    using Json = nlohmann::json;

    constexpr int TILE_SIZE = 16;
    constexpr int GREY_LEVEL = 100;
    constexpr std::chrono::hours ONE_DAY{24};   // recul de la date d'une source « plus ancienne »

    struct TestDirectory {
        fs::path path;
        TestDirectory() {
            const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
            path = fs::temp_directory_path() / ("import-step-test-" + std::to_string(stamp));
            fs::create_directories(path);
        }
        ~TestDirectory() {
            std::error_code error;
            fs::remove_all(path, error);
        }
    };

    void writeImage(const fs::path& path) {
        cv::imwrite(path.string(), cv::Mat(TILE_SIZE, TILE_SIZE, CV_8UC1, cv::Scalar(GREY_LEVEL)));
    }

    // Entrée de la liste `tiles` : le fichier et sa case. L'identifiant n'y est pas, import le calcule.
    Json listedTile(const std::string& file, int row, int column) {
        return {{"file", file}, {"row", row}, {"column", column}};
    }

    // Cache propre à un test : <dossier du test>/cache. Le dossier par défaut du dossier de travail est partagé par
    // tous les tests qui tournent en parallèle, et le ménage de fin d'import de l'un y toucherait aux autres.
    fs::path testCacheDirectory(const fs::path& directory) { return directory / "cache"; }

    // Step import configuré avec un dossier, une liste de tuiles (vide : cases lues dans les noms), un nombre de
    // colonnes (0 : non donné) et un dossier de cache (vide : celui du test, testCacheDirectory).
    StepsNs::ImportStepClass makeImportStep(const fs::path& directory, const Json& tiles, int columns = 0,
                                             const fs::path& cacheDirectory = {}) {
        const fs::path effectiveCache = cacheDirectory.empty() ? testCacheDirectory(directory) : cacheDirectory;
        StepsNs::ImportStepClass step;
        step.importConfig({{"parameters", {{{"valueType", "string"}, {"name", "path"}, {"value", directory.string()}},
                                           {{"valueType", "int"}, {"name", "columns"}, {"value", columns}},
                                           {{"valueType", "json"}, {"name", "tiles"}, {"value", tiles}},
                                           {{"valueType", "string"}, {"name", "cacheDirectory"},
                                            {"value", IONs::pathToUtf8(effectiveCache)}}}}});
        return step;
    }

    // Quatre images aux noms libres, comme les vraies données ; la liste les place dans une grille 2 x 2.
    Json writeFreeNamedGrid(const fs::path& directory) {
        for (const char* name : {"1_no filter.tif", "2_no filter.tif", "3_no filter.tif", "4_no filter.tif"})
            writeImage(directory / name);
        return Json::array({listedTile("2_no filter.tif", 0, 0), listedTile("3_no filter.tif", 0, 1),
                            listedTile("1_no filter.tif", 1, 0), listedTile("4_no filter.tif", 1, 1)});
    }

}

TEST(ImportStepTest, ListGivesIdFileAndGridCellOfEachTile) {
    const TestDirectory directory;
    StepsNs::ImportStepClass step = makeImportStep(directory.path, writeFreeNamedGrid(directory.path));

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_EQ(step.getResult()["placement"], "list");
    const DataNs::TileList& tiles = step.getOutput().tiles;
    ASSERT_EQ(tiles.size(), 4U);
    EXPECT_EQ(tiles[2]->getId(), 2);
    EXPECT_EQ(tiles[2]->getSource().filename(), "1_no filter.tif");
    EXPECT_EQ(tiles[2]->getGridRow(), 1);
    EXPECT_EQ(tiles[2]->getGridColumn(), 0);
    EXPECT_EQ(tiles[0]->getRight(), tiles[1].get());
    EXPECT_EQ(tiles[0]->getBottom(), tiles[2].get());
    EXPECT_EQ(tiles[3]->getLeft(), tiles[2].get());
}

// L'ordre des entrées de la liste ne compte pas : les tuiles sont rangées ligne par ligne, puis colonne par colonne.
TEST(ImportStepTest, ListOrderDoesNotMatter) {
    const TestDirectory directory;
    Json tiles = writeFreeNamedGrid(directory.path);
    std::swap(tiles[0], tiles[3]);
    StepsNs::ImportStepClass step = makeImportStep(directory.path, tiles);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_EQ(step.getOutput().tiles[0]->getSource().filename(), "2_no filter.tif");
    EXPECT_EQ(step.getOutput().tiles[3]->getSource().filename(), "4_no filter.tif");
}

TEST(ImportStepTest, FormatGivesGridCellFromFileName) {
    const TestDirectory directory;
    writeImage(directory.path / "img_C0_R0.tif");
    writeImage(directory.path / "img_C1_R0.tif");
    StepsNs::ImportStepClass step = makeImportStep(directory.path, Json::array());

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const DataNs::TileList& tiles = step.getOutput().tiles;
    ASSERT_EQ(tiles.size(), 2U);
    EXPECT_EQ(tiles[1]->getGridRow(), 0);
    EXPECT_EQ(tiles[1]->getGridColumn(), 1);
    EXPECT_EQ(tiles[0]->getRight(), tiles[1].get());
    EXPECT_EQ(step.getResult()["placement"], "fileName");
}

// Sans liste, des noms qui ne donnent pas la case ne sont pas une erreur : les images, triées par nom, remplissent la
// grille ligne par ligne sur `columns` colonnes.
TEST(ImportStepTest, WithoutListOrMatchingNamesPlacesImagesInNameOrder) {
    const TestDirectory directory;
    for (const char* name : {"3_no filter.tif", "1_no filter.tif", "4_no filter.tiff", "2_no filter.TIF"})
        writeImage(directory.path / name);
    StepsNs::ImportStepClass step = makeImportStep(directory.path, Json::array(), 2);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_EQ(step.getResult()["placement"], "nameOrder");
    const DataNs::TileList& tiles = step.getOutput().tiles;
    ASSERT_EQ(tiles.size(), 4U);
    EXPECT_EQ(tiles[0]->getSource().filename(), "1_no filter.tif");
    EXPECT_EQ(tiles[1]->getSource().filename(), "2_no filter.TIF");
    EXPECT_EQ(tiles[2]->getSource().filename(), "3_no filter.tif");
    EXPECT_EQ(tiles[2]->getGridRow(), 1);
    EXPECT_EQ(tiles[2]->getGridColumn(), 0);
    EXPECT_EQ(tiles[0]->getBottom(), tiles[2].get());
}

// Des noms qui donnent la case gardent la priorité sur l'ordre des noms, même si `columns` est donné.
TEST(ImportStepTest, MatchingNamesWinOverNameOrder) {
    const TestDirectory directory;
    writeImage(directory.path / "img_C0_R1.tif");
    writeImage(directory.path / "img_C0_R0.tif");
    StepsNs::ImportStepClass step = makeImportStep(directory.path, Json::array(), 2);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_EQ(step.getResult()["placement"], "fileName");
    EXPECT_EQ(step.getOutput().tiles[1]->getGridRow(), 1);
    EXPECT_EQ(step.getOutput().tiles[1]->getGridColumn(), 0);
}

// Sans liste ni nom qui donne la case, il faut le nombre de colonnes : le message dit quoi donner.
TEST(ImportStepTest, AsksForColumnsWhenNamesGiveNoCell) {
    const TestDirectory directory;
    writeImage(directory.path / "a.tif");
    StepsNs::ImportStepClass step = makeImportStep(directory.path, Json::array());

    EXPECT_FALSE(step.execute());
    EXPECT_NE(step.getResult()["error"].get<std::string>().find("'columns'"), std::string::npos);
}

// Deux images de même nom (a.tif et a.tiff) ont chacune leur TIFF pyramidal : son nom porte l'empreinte du chemin
// complet de l'image (core/io/pyramid_cache.h).
TEST(ImportStepTest, GivesEachTileItsOwnPyramidEvenWithTheSameFileName) {
    const TestDirectory directory;
    writeImage(directory.path / "a.tif");
    writeImage(directory.path / "a.tiff");
    StepsNs::ImportStepClass step =
        makeImportStep(directory.path, Json::array({listedTile("a.tif", 0, 0), listedTile("a.tiff", 0, 1)}));

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const DataNs::TileList& tiles = step.getOutput().tiles;
    ASSERT_EQ(tiles.size(), 2U);
    const fs::path cacheDirectory = IONs::pyramidCacheDirectory(testCacheDirectory(directory.path));
    EXPECT_EQ(tiles[0]->getTiff(), IONs::pyramidCachePath(cacheDirectory, directory.path / "a.tif"));
    EXPECT_EQ(tiles[1]->getTiff(), IONs::pyramidCachePath(cacheDirectory, directory.path / "a.tiff"));
    EXPECT_NE(tiles[0]->getTiff(), tiles[1]->getTiff());
    EXPECT_TRUE(fs::is_regular_file(tiles[0]->getTiff()));
    EXPECT_TRUE(fs::is_regular_file(tiles[1]->getTiff()));
}

// Issue #204 : les pyramides vont dans <cacheDirectory>/pyramids, et rien n'est écrit dans le dossier des photos.
TEST(ImportStepTest, PlacesPyramidsInTheConfiguredCacheDirectory) {
    const TestDirectory photos;
    const TestDirectory cache;
    writeImage(photos.path / "photo.tif");
    StepsNs::ImportStepClass step =
        makeImportStep(photos.path, Json::array({listedTile("photo.tif", 0, 0)}), 0, cache.path);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    ASSERT_EQ(step.getOutput().tiles.size(), 1U);
    EXPECT_EQ(step.getOutput().tiles[0]->getTiff(),
              IONs::pyramidCachePath(cache.path / "pyramids", photos.path / "photo.tif"));
    EXPECT_TRUE(fs::is_regular_file(step.getOutput().tiles[0]->getTiff()));
    std::size_t photoDirectoryEntries = 0;
    for ([[maybe_unused]] const auto& entry : fs::directory_iterator(photos.path)) ++photoDirectoryEntries;
    EXPECT_EQ(photoDirectoryEntries, 1U);   // la photo, et rien d'autre
}

// Sans cacheDirectory, le step n'écrit pas non plus à côté des photos : il prend le cache par défaut du dossier de
// travail (POLYPTIK_WORK_DIRECTORY sous CTest, voir cmake/tests_runner.cmake).
TEST(ImportStepTest, WithoutCacheDirectoryUsesTheWorkDirectory) {
    const TestDirectory photos;
    writeImage(photos.path / "photo.tif");
    StepsNs::ImportStepClass step;
    step.importConfig({{"parameters", {{{"valueType", "string"}, {"name", "path"}, {"value", photos.path.string()}},
                                       {{"valueType", "json"}, {"name", "tiles"},
                                        {"value", Json::array({listedTile("photo.tif", 0, 0)})}}}}});

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const fs::path pyramid = step.getOutput().tiles.at(0)->getTiff();
    EXPECT_EQ(pyramid.parent_path(), IONs::pyramidCacheDirectory(IONs::defaultCacheDirectory()));
    EXPECT_FALSE(fs::exists(photos.path / ".cache"));
    std::error_code errorCode;
    fs::remove(pyramid, errorCode);   // le cache par défaut est partagé : ne rien y laisser
    fs::path provenance = pyramid;
    provenance += ".source.json";
    fs::remove(provenance, errorCode);
}

// Une pyramide supprimée du cache doit faire rejouer l'import, qui la reconstruit : l'empreinte regarde donc le
// dossier où execute() écrit, et pas le dossier des photos (c'était le piège de la fusion de #230 avec #246).
TEST(ImportStepTest, FingerprintNoticesAPyramidRemovedFromTheCacheDirectory) {
    const TestDirectory photos;
    const TestDirectory cache;
    writeImage(photos.path / "photo.tif");
    StepsNs::ImportStepClass step =
        makeImportStep(photos.path, Json::array({listedTile("photo.tif", 0, 0)}), 0, cache.path);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const Json withPyramid = step.externalInputsFingerprint();

    ASSERT_TRUE(fs::remove(step.getOutput().tiles.at(0)->getTiff()));

    EXPECT_NE(step.externalInputsFingerprint(), withPyramid);
}

TEST(ImportStepTest, RejectsTwoTilesInTheSameCell) {
    const TestDirectory directory;
    Json tiles = writeFreeNamedGrid(directory.path);
    tiles[1]["column"] = 0;
    StepsNs::ImportStepClass step = makeImportStep(directory.path, tiles);

    EXPECT_FALSE(step.execute());
    EXPECT_NE(step.getResult()["error"].get<std::string>().find("share the grid cell"), std::string::npos);
}

TEST(ImportStepTest, RejectsAMissingFileOrAMalformedEntry) {
    const TestDirectory directory;
    Json tiles = writeFreeNamedGrid(directory.path);
    tiles[2]["file"] = "absent.tif";
    StepsNs::ImportStepClass missingFileStep = makeImportStep(directory.path, tiles);
    EXPECT_FALSE(missingFileStep.execute());
    EXPECT_NE(missingFileStep.getResult()["error"].get<std::string>().find("missing file"), std::string::npos);

    tiles = writeFreeNamedGrid(directory.path);
    tiles[0].erase("row");
    StepsNs::ImportStepClass malformedStep = makeImportStep(directory.path, tiles);
    EXPECT_FALSE(malformedStep.execute());
    EXPECT_NE(malformedStep.getResult()["error"].get<std::string>().find("tiles[0]"), std::string::npos);
}

// L'empreinte de reprise suit les fichiers de la liste : en remplacer un périme le checkpoint.
TEST(ImportStepTest, FingerprintFollowsListedFiles) {
    const TestDirectory directory;
    Json tiles = writeFreeNamedGrid(directory.path);
    const Json before = makeImportStep(directory.path, tiles).externalInputsFingerprint();
    ASSERT_TRUE(before.is_object());
    ASSERT_TRUE(before.contains("importMetadataVersion"));
    EXPECT_EQ(before.at("importMetadataVersion"), 1);
    ASSERT_TRUE(before.contains("files"));
    ASSERT_TRUE(before.at("files").is_array());
    EXPECT_EQ(before.at("files").size(), 4U);

    cv::imwrite((directory.path / "5_no filter.tif").string(), cv::Mat(TILE_SIZE * 2, TILE_SIZE, CV_8UC1, cv::Scalar(0)));
    tiles[3]["file"] = "5_no filter.tif";
    EXPECT_NE(makeImportStep(directory.path, tiles).externalInputsFingerprint(), before);
}

// Une pyramide déjà existante et à jour est réutilisée sans être régénérée.
TEST(ImportStepTest, ReusesExistingValidPyramidWithoutRegeneration) {
    const TestDirectory directory;
    writeImage(directory.path / "a.tif");
    StepsNs::ImportStepClass step1 =
        makeImportStep(directory.path, Json::array({listedTile("a.tif", 0, 0)}));
    ASSERT_TRUE(step1.execute());
    const auto pyramidPath = step1.getOutput().tiles[0]->getTiff();
    ASSERT_TRUE(fs::is_regular_file(pyramidPath));
    const auto initialTime = fs::last_write_time(pyramidPath);

    // Second import : le cache valide doit être réutilisé
    StepsNs::ImportStepClass step2 =
        makeImportStep(directory.path, Json::array({listedTile("a.tif", 0, 0)}));
    ASSERT_TRUE(step2.execute());
    EXPECT_EQ(fs::last_write_time(pyramidPath), initialTime);
}

// Si l'image source a été modifiée après la pyramide, celle-ci doit être régénérée.
TEST(ImportStepTest, RegeneratesPyramidWhenSourceImageIsModified) {
    const TestDirectory directory;
    const fs::path sourcePath = directory.path / "a.tif";
    writeImage(sourcePath);
    StepsNs::ImportStepClass step1 =
        makeImportStep(directory.path, Json::array({listedTile("a.tif", 0, 0)}));
    ASSERT_TRUE(step1.execute());
    const auto pyramidPath = step1.getOutput().tiles[0]->getTiff();
    ASSERT_TRUE(fs::is_regular_file(pyramidPath));

    // On simule une pyramide ancienne (10 secondes dans le passé)
    const auto oldPyramidTime = fs::last_write_time(pyramidPath) - std::chrono::seconds(10);
    fs::last_write_time(pyramidPath, oldPyramidTime);

    // Et une image source plus récente que cette ancienne pyramide
    const auto newerSourceTime = oldPyramidTime + std::chrono::seconds(5);
    writeImage(sourcePath);
    fs::last_write_time(sourcePath, newerSourceTime);

    StepsNs::ImportStepClass step2 =
        makeImportStep(directory.path, Json::array({listedTile("a.tif", 0, 0)}));
    ASSERT_TRUE(step2.execute());
    EXPECT_GT(fs::last_write_time(pyramidPath), oldPyramidTime);
    EXPECT_GE(fs::last_write_time(pyramidPath), newerSourceTime);
}

namespace {

// Pixel de la pyramide d'une tuile, au coin haut gauche de la pleine résolution.
std::uint8_t firstPyramidPixel(const DataNs::TileClass& tile) {
    const IONs::PyramidalTiffReaderClass reader(tile.getTiff());
    cv::Mat fullResolution;
    std::string errorMessage;
    EXPECT_TRUE(reader.readLevel(0, fullResolution, errorMessage)) << errorMessage;
    return fullResolution.empty() ? std::uint8_t{0} : fullResolution.at<std::uint8_t>(0, 0);
}

constexpr std::uint8_t FIRST_GREY = 42;
constexpr std::uint8_t SECOND_GREY = 142;

void writeGreyImage(const fs::path& path, std::uint8_t grey) {
    ASSERT_TRUE(IONs::writeImage(path, cv::Mat(TILE_SIZE, TILE_SIZE, CV_8UC1, cv::Scalar(grey))));
}

}

// Deux fichiers de même nom sans extension mais d'images différentes (photo.tif et photo.tiff) :
// ils obtiennent chacun leur propre pyramide sans mélanger leur contenu.
TEST(ImportStepTest, DistinctContentForSameStemFilesDoesNotMixPyramids) {
    const TestDirectory directory;
    writeGreyImage(directory.path / "photo.tif", FIRST_GREY);
    writeGreyImage(directory.path / "photo.tiff", SECOND_GREY);

    StepsNs::ImportStepClass step =
        makeImportStep(directory.path, Json::array({listedTile("photo.tif", 0, 0), listedTile("photo.tiff", 0, 1)}));
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const DataNs::TileList& tiles = step.getOutput().tiles;
    ASSERT_EQ(tiles.size(), 2U);
    EXPECT_NE(tiles[0]->getTiff(), tiles[1]->getTiff());
    EXPECT_EQ(firstPyramidPixel(*tiles[0]), FIRST_GREY);
    EXPECT_EQ(firstPyramidPixel(*tiles[1]), SECOND_GREY);
}

// Scénario d'Eva (#159) : photo.tif et photo.tiff importées, puis permutées dans la grille. Chaque case doit
// recharger les pixels de sa nouvelle source, et non le cache de l'image qui l'occupait avant.
TEST(ImportStepTest, SwappedSameStemFilesReloadTheirOwnPixels) {
    const TestDirectory directory;
    writeGreyImage(directory.path / "photo.tif", FIRST_GREY);
    writeGreyImage(directory.path / "photo.tiff", SECOND_GREY);
    StepsNs::ImportStepClass first =
        makeImportStep(directory.path, Json::array({listedTile("photo.tif", 0, 0), listedTile("photo.tiff", 0, 1)}));
    ASSERT_TRUE(first.execute()) << first.getResult().dump();

    StepsNs::ImportStepClass swapped =
        makeImportStep(directory.path, Json::array({listedTile("photo.tiff", 0, 0), listedTile("photo.tif", 0, 1)}));
    ASSERT_TRUE(swapped.execute()) << swapped.getResult().dump();
    const DataNs::TileList& tiles = swapped.getOutput().tiles;
    ASSERT_EQ(tiles.size(), 2U);
    EXPECT_EQ(firstPyramidPixel(*tiles[0]), SECOND_GREY);   // case (0, 0) : photo.tiff
    EXPECT_EQ(firstPyramidPixel(*tiles[1]), FIRST_GREY);    // case (0, 1) : photo.tif
}

// Une source remplacée par un fichier plus ancien que sa pyramide (copie qui garde sa date, restauration d'une
// sauvegarde) invalide quand même le cache : la date doit être identique, pas seulement antérieure.
TEST(ImportStepTest, RegeneratesPyramidWhenSourceIsReplacedByAnOlderFile) {
    const TestDirectory directory;
    const fs::path sourcePath = directory.path / "a.tif";
    writeGreyImage(sourcePath, FIRST_GREY);
    StepsNs::ImportStepClass first = makeImportStep(directory.path, Json::array({listedTile("a.tif", 0, 0)}));
    ASSERT_TRUE(first.execute()) << first.getResult().dump();
    const fs::path pyramidPath = first.getOutput().tiles[0]->getTiff();

    writeGreyImage(sourcePath, SECOND_GREY);
    fs::last_write_time(sourcePath, fs::last_write_time(pyramidPath) - ONE_DAY);

    StepsNs::ImportStepClass second = makeImportStep(directory.path, Json::array({listedTile("a.tif", 0, 0)}));
    ASSERT_TRUE(second.execute()) << second.getResult().dump();
    EXPECT_EQ(second.getOutput().tiles[0]->getTiff(), pyramidPath);
    EXPECT_EQ(firstPyramidPixel(*second.getOutput().tiles[0]), SECOND_GREY);
}

// Pyramide réutilisée : la fiche garde les dimensions et le type de l'image, lus dans la pyramide.
TEST(ImportStepTest, ReusedPyramidKeepsTheImageShape) {
    const TestDirectory directory;
    ASSERT_TRUE(IONs::writeImage(directory.path / "a.tif", cv::Mat(TILE_SIZE, 2 * TILE_SIZE, CV_16UC3, cv::Scalar::all(GREY_LEVEL))));
    StepsNs::ImportStepClass first = makeImportStep(directory.path, Json::array({listedTile("a.tif", 0, 0)}));
    ASSERT_TRUE(first.execute()) << first.getResult().dump();
    StepsNs::ImportStepClass second = makeImportStep(directory.path, Json::array({listedTile("a.tif", 0, 0)}));
    ASSERT_TRUE(second.execute()) << second.getResult().dump();

    const DataNs::TileClass& tile = *second.getOutput().tiles[0];
    EXPECT_EQ(tile.getLevel(0).width, 2 * TILE_SIZE);
    EXPECT_EQ(tile.getLevel(0).height, TILE_SIZE);
    EXPECT_EQ(tile.getType(), CV_16UC3);
}

// L'empreinte suit la PRÉSENCE de la pyramide, pas sa date : la tâche de fond de l'interface les réécrit à l'identique
// avec une date neuve, et le checkpoint de l'import ne doit pas en être périmé. En revanche, un cache supprimé doit
// périmer le checkpoint, pour que l'import le reconstruise.
TEST(ImportStepTest, FingerprintFollowsThePyramidPresenceButNotItsDate) {
    const TestDirectory directory;
    const Json tiles = writeFreeNamedGrid(directory.path);
    StepsNs::ImportStepClass step = makeImportStep(directory.path, tiles);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const Json initial = step.externalInputsFingerprint();
    ASSERT_FALSE(initial.is_null());

    const fs::path pyramid = step.getOutput().tiles.front()->getTiff();
    ASSERT_TRUE(fs::exists(pyramid));
    fs::last_write_time(pyramid, fs::last_write_time(pyramid) + ONE_DAY);
    EXPECT_EQ(step.externalInputsFingerprint(), initial);

    ASSERT_TRUE(fs::remove(pyramid));
    EXPECT_NE(step.externalInputsFingerprint(), initial);
}

// Le ménage de fin d'import retire les pyramides dont la source a disparu, et le compte dans son résultat.
TEST(ImportStepTest, RemovesOrphanPyramidsAtTheEndOfTheRun) {
    const TestDirectory directory;
    const Json tiles = writeFreeNamedGrid(directory.path);
    StepsNs::ImportStepClass firstRun = makeImportStep(directory.path, tiles);
    ASSERT_TRUE(firstRun.execute()) << firstRun.getResult().dump();
    EXPECT_EQ(firstRun.getResult().value("removedCachedFiles", -1), 0);
    const fs::path orphanPyramid = firstRun.getOutput().tiles.back()->getTiff();

    // La dernière image quitte le projet : sa pyramide n'a plus de source.
    Json remaining = Json::array();
    for (std::size_t index = 0; index + 1 < tiles.size(); ++index) remaining.push_back(tiles.at(index));
    ASSERT_TRUE(fs::remove(directory.path / tiles.back().at("file").get<std::string>()));

    StepsNs::ImportStepClass secondRun = makeImportStep(directory.path, remaining);
    ASSERT_TRUE(secondRun.execute()) << secondRun.getResult().dump();
    EXPECT_EQ(secondRun.getResult().value("removedCachedFiles", -1), 2);   // la pyramide et sa provenance
    EXPECT_FALSE(fs::exists(orphanPyramid));
}

// Chaque tuile préparée (ou réutilisée) remonte son avancement sur la phase "pyramids", de 0/N à N/N.
TEST(ImportStepTest, ReportsPyramidProgressForEachTile) {
    const TestDirectory directory;
    StepsNs::ImportStepClass step = makeImportStep(directory.path, writeFreeNamedGrid(directory.path));

    std::vector<std::tuple<int, int, std::string>> events;
    step.setProgressCallback([&](const StepNs::Progress& progress) {
        events.emplace_back(progress.completedCount, progress.totalCount, progress.phase);
    });

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    ASSERT_EQ(events.size(), 5U);
    for (int index = 0; index <= 4; ++index) {
        EXPECT_EQ(events[static_cast<std::size_t>(index)], std::make_tuple(index, 4, std::string("pyramids")));
    }
}

// NOLINTBEGIN(readability-magic-numbers, readability-function-size)

TEST(ImportStepTest, ReportsTheFileWhenCoordinatesOverflow) {
    const TestDirectory directory;
    const std::string name =
        "img_C999999999999999999999999999_R0.tif";
    writeImage(directory.path / name);

    auto step = makeImportStep(directory.path, Json::array());

    EXPECT_FALSE(step.execute());
    const std::string error =
        step.getResult().at("error").get<std::string>();
    EXPECT_NE(error.find(name), std::string::npos);
    EXPECT_NE(error.find("column"), std::string::npos);
}

TEST(ImportStepTest, RejectsInvalidTiffBeforeCreatingPyramids) {
    const TestDirectory directory;
    const fs::path invalidPath = directory.path / "img_C0_R0.tif";
    {
        std::ofstream stream(invalidPath);
        stream << "not a TIFF";
    }

    auto step = makeImportStep(directory.path, Json::array());

    EXPECT_FALSE(step.execute());
    EXPECT_NE(
        step.getResult().at("error").get<std::string>().find(
            "img_C0_R0.tif"),
        std::string::npos);
    EXPECT_TRUE(step.getOutput().tiles.empty());
    EXPECT_FALSE(fs::exists(
        IONs::pyramidCacheDirectory(testCacheDirectory(directory.path))));
}

TEST(ImportStepTest, WarnsAboutDifferentDimensionsAndTypes) {
    const TestDirectory directory;
    ASSERT_TRUE(IONs::writeImage(
        directory.path / "img_C0_R0.tif",
        cv::Mat(16, 16, CV_8UC1, cv::Scalar(100))));
    ASSERT_TRUE(IONs::writeImage(
        directory.path / "img_C1_R0.tif",
        cv::Mat(24, 16, CV_16UC3, cv::Scalar::all(1000))));

    auto step = makeImportStep(directory.path, Json::array());

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_EQ(step.getOutput().tiles.size(), 2U);
    EXPECT_EQ(step.getResult().at("warnings").size(), 2U);
}

TEST(ImportStepTest, WarnsAboutTheOddTileEvenWhenItIsTheFirst) {
    const TestDirectory directory;
    ASSERT_TRUE(IONs::writeImage(
        directory.path / "img_C0_R0.tif",
        cv::Mat(24, 16, CV_8UC1, cv::Scalar(100))));
    writeImage(directory.path / "img_C1_R0.tif");
    writeImage(directory.path / "img_C2_R0.tif");
    auto reference = makeImportStep(directory.path, Json::array({ listedTile("img_C1_R0.tif", 0, 0) }));
    ASSERT_TRUE(reference.execute()) << reference.getResult().dump();
    const auto& level = reference.getOutput().tiles.front()->getLevel(0);

    auto step = makeImportStep(directory.path, Json::array());

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const Json warnings = step.getResult().at("warnings");
    int dimensionWarningCount = 0;
    for (const Json& warning : warnings) {
        EXPECT_NE(warning.at("file").get<std::string>().find("img_C0_R0.tif"), std::string::npos);
        if (warning.at("reason") != "dimensions differ from most tiles") continue;
        ++dimensionWarningCount;
        EXPECT_EQ(warning.at("found"), "16x24");
        EXPECT_EQ(warning.at("expected"), std::to_string(level.width) + "x" + std::to_string(level.height));
    }
    EXPECT_EQ(dimensionWarningCount, 1);
}

TEST(ImportStepTest, RecordsMaximumWithoutClaimingSensorDepth) {
    const TestDirectory directory;
    ASSERT_TRUE(IONs::writeImage(
        directory.path / "img_C0_R0.tif",
        cv::Mat(16, 16, CV_16UC1, cv::Scalar(4095))));

    auto step = makeImportStep(directory.path, Json::array());

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    ASSERT_EQ(step.getOutput().tiles.size(), 1U);
    const auto& tile = *step.getOutput().tiles.front();

    EXPECT_DOUBLE_EQ(tile.getObservedMaximum(), 4095.0);
    EXPECT_EQ(tile.getEstimatedBitDepth(), 12);
    EXPECT_EQ(tile.getEffectiveBitDepth(), 0);
    EXPECT_DOUBLE_EQ(DataNs::effectiveMaximumOf(tile), 65535.0);
}

TEST(ImportStepTest, AppliesAnExplicitDepthFromTheTileList) {
    const TestDirectory directory;
    ASSERT_TRUE(IONs::writeImage(
        directory.path / "tile.tif",
        cv::Mat(16, 16, CV_16UC1, cv::Scalar(4095))));

    Json entry = listedTile("tile.tif", 0, 0);
    entry["effectiveBitDepth"] = 12;
    auto step = makeImportStep(directory.path, Json::array({ entry }));

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const auto& tile = *step.getOutput().tiles.front();
    EXPECT_EQ(tile.getEffectiveBitDepth(), 12);
    EXPECT_DOUBLE_EQ(DataNs::effectiveMaximumOf(tile), 4095.0);
}

TEST(ImportStepTest, RejectsDepthContradictedByPixels) {
    const TestDirectory directory;
    ASSERT_TRUE(IONs::writeImage(
        directory.path / "tile.tif",
        cv::Mat(16, 16, CV_16UC1, cv::Scalar(5000))));

    Json entry = listedTile("tile.tif", 0, 0);
    entry["effectiveBitDepth"] = 12;
    auto step = makeImportStep(directory.path, Json::array({ entry }));

    EXPECT_FALSE(step.execute());
    EXPECT_TRUE(step.getOutput().tiles.empty());
    EXPECT_NE(
        step.getResult().at("error").get<std::string>().find("tile.tif"),
        std::string::npos);
}

TEST(ImportStepTest, ReusedPyramidKeepsTheObservedMaximum) {
    const TestDirectory directory;
    const fs::path source = directory.path / "tile.tif";
    const fs::path cache = testCacheDirectory(directory.path);
    ASSERT_TRUE(IONs::writeImage(
        source, cv::Mat(16, 16, CV_16UC1, cv::Scalar(4095))));

    IONs::PyramidCacheEntry first;
    IONs::PyramidCacheEntry second;
    std::string errorMessage;

    ASSERT_TRUE(IONs::preparePyramidCache(
        source, cache, first, errorMessage)) << errorMessage;
    ASSERT_TRUE(IONs::preparePyramidCache(
        source, cache, second, errorMessage)) << errorMessage;

    EXPECT_FALSE(first.reused);
    EXPECT_TRUE(second.reused);
    EXPECT_DOUBLE_EQ(first.observedMaximum, 4095.0);
    EXPECT_DOUBLE_EQ(second.observedMaximum, first.observedMaximum);
}

TEST(ImportStepTest, AlphaDoesNotDetermineTheObservedMaximum) {
    const TestDirectory directory;
    const fs::path source = directory.path / "tile.tif";
    ASSERT_TRUE(IONs::writeImage(
        source,
        cv::Mat(16, 16, CV_16UC4, cv::Scalar(1000, 2000, 4095, 65535))));

    IONs::PyramidCacheEntry entry;
    std::string errorMessage;
    ASSERT_TRUE(IONs::preparePyramidCache(
        source, testCacheDirectory(directory.path),
        entry, errorMessage)) << errorMessage;

    EXPECT_DOUBLE_EQ(entry.observedMaximum, 4095.0);
}

TEST(ImportStepTest, WorkerCountRespectsExplicitLimit) {
    MemoryNs::ImportMemoryLimits limits;
    limits.maximumWorkers = 1;
    limits.memoryBudgetMiB = 256;

    EXPECT_EQ(
        MemoryNs::chooseImportWorkerCount(1, 4, limits, 1ULL << 40U).workerCount, 1U);
}

TEST(ImportStepTest, MemoryEstimateCoversTheRgbaDecodeBufferOf8BitImages) {
    constexpr std::uint64_t MEBIBYTE = 1024ULL * 1024ULL;
    // Pics mesurés à l'import d'un TIFF 8192 x 8192 d'une seule bande.
    EXPECT_GE(MemoryNs::estimatePyramidMemory(8192, 8192, CV_8UC1), 391 * MEBIBYTE);
    EXPECT_GE(MemoryNs::estimatePyramidMemory(8192, 8192, CV_8UC3), 647 * MEBIBYTE);
    EXPECT_GE(MemoryNs::estimatePyramidMemory(8192, 8192, CV_8UC4), 776 * MEBIBYTE);
    EXPECT_GE(MemoryNs::estimatePyramidMemory(8192, 8192, CV_16UC1), 262 * MEBIBYTE);
    EXPECT_GE(MemoryNs::estimatePyramidMemory(8192, 8192, CV_16UC3), 776 * MEBIBYTE);
}

TEST(ImportStepTest, LowAvailableMemoryFallsBackToOneWorkerWithoutRefusing) {
    const std::uint64_t required = MemoryNs::estimatePyramidMemory(11600, 8700, CV_16UC3);

    const auto low = MemoryNs::chooseImportWorkerCount(required, 6, {}, required);
    EXPECT_EQ(low.workerCount, 1U);
    EXPECT_TRUE(low.memoryIsLow);

    MemoryNs::ImportMemoryLimits limits;
    limits.maximumWorkers = 1;
    const auto enough = MemoryNs::chooseImportWorkerCount(required, 6, limits, required * 2);
    EXPECT_EQ(enough.workerCount, 1U);
    EXPECT_FALSE(enough.memoryIsLow);
}

TEST(ImportStepTest, RejectsATaskLargerThanTheMemoryBudget) {
    MemoryNs::ImportMemoryLimits limits;
    limits.memoryBudgetMiB = 1;

    const std::uint64_t required =
        MemoryNs::estimatePyramidMemory(16, 16, CV_16UC3);

    EXPECT_THROW(
        MemoryNs::chooseImportWorkerCount(required, 1, limits, std::nullopt),
        std::runtime_error);
}
namespace {

    void setImportInteger(
        StepsNs::ImportStepClass& step,
        const std::string& name,
        int value) {
        step.importConfig({
            {"parameters", Json::array({
                {
                    {"valueType", "int"},
                    {"name", name},
                    {"value", value}
                }
            })}
            });
    }

    // Petit TIFF classique little-endian : gris 8 bits, une bande,
    // sans tag SamplesPerPixel. Les pixels sont constants.
    void writeTiffWithoutSamplesPerPixel(
        const fs::path& path,
        std::uint16_t orientation) {
        constexpr std::uint32_t WIDTH = 16;
        constexpr std::uint32_t HEIGHT = 24;
        constexpr std::uint16_t FIELD_COUNT = 9;
        constexpr std::uint32_t PIXEL_OFFSET =
            8 + 2 + FIELD_COUNT * 12 + 4;

        std::ofstream output(path, std::ios::binary);
        ASSERT_TRUE(output);

        const auto write16 = [&output](std::uint16_t value) {
            output.put(static_cast<char>(value & 0xffU));
            output.put(static_cast<char>((value >> 8U) & 0xffU));
            };
        const auto write32 = [&write16](std::uint32_t value) {
            write16(static_cast<std::uint16_t>(value & 0xffffU));
            write16(static_cast<std::uint16_t>(value >> 16U));
            };

        output.put('I');
        output.put('I');
        write16(42);
        write32(8);
        write16(FIELD_COUNT);

        const std::array<std::array<std::uint32_t, 3>, FIELD_COUNT> fields{ {
            {{TIFFTAG_IMAGEWIDTH, TIFF_LONG, WIDTH}},
            {{TIFFTAG_IMAGELENGTH, TIFF_LONG, HEIGHT}},
            {{TIFFTAG_BITSPERSAMPLE, TIFF_SHORT, 8}},
            {{TIFFTAG_COMPRESSION, TIFF_SHORT, COMPRESSION_NONE}},
            {{TIFFTAG_PHOTOMETRIC, TIFF_SHORT, PHOTOMETRIC_MINISBLACK}},
            {{TIFFTAG_STRIPOFFSETS, TIFF_LONG, PIXEL_OFFSET}},
            {{TIFFTAG_ORIENTATION, TIFF_SHORT, orientation}},
            {{TIFFTAG_ROWSPERSTRIP, TIFF_LONG, HEIGHT}},
            {{TIFFTAG_STRIPBYTECOUNTS, TIFF_LONG, WIDTH * HEIGHT}}
        } };

        for (const auto& field : fields) {
            write16(static_cast<std::uint16_t>(field[0]));
            write16(static_cast<std::uint16_t>(field[1]));
            write32(1);
            write32(field[2]);
        }
        write32(0);

        const std::string pixels(static_cast<std::size_t>(WIDTH) * HEIGHT, static_cast<char>(100));
        output.write(pixels.data(), static_cast<std::streamsize>(pixels.size()));
        output.close();
        ASSERT_TRUE(output);
    }

} // namespace

TEST(ImportStepTest, AcceptsDefaultGrayscaleSamplesPerPixel) {
    const TestDirectory directory;
    const fs::path source = directory.path / "tile.tif";
    ASSERT_NO_FATAL_FAILURE(
        writeTiffWithoutSamplesPerPixel(source, ORIENTATION_TOPLEFT));

    IONs::TileHeader header;
    std::string error;
    ASSERT_TRUE(
        IONs::PyramidalTiffReaderClass(source).readHeader(header, error))
        << error;
    EXPECT_EQ(header.type, CV_8UC1);
    EXPECT_EQ(header.width, 16);
    EXPECT_EQ(header.height, 24);

    auto step = makeImportStep(
        directory.path, Json::array({ listedTile("tile.tif", 0, 0) }));
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
}

TEST(ImportStepTest, ImportsAndReusesTransposedTiffOrientations) {
    const std::array<std::uint16_t, 4> orientations{
        ORIENTATION_LEFTTOP,
        ORIENTATION_RIGHTTOP,
        ORIENTATION_RIGHTBOT,
        ORIENTATION_LEFTBOT
    };

    for (const auto orientation : orientations) {
        SCOPED_TRACE(orientation);
        const TestDirectory directory;
        ASSERT_NO_FATAL_FAILURE(writeTiffWithoutSamplesPerPixel(
            directory.path / "tile.tif", orientation));

        const Json tiles = Json::array({ listedTile("tile.tif", 0, 0) });
        auto first = makeImportStep(directory.path, tiles);
        ASSERT_TRUE(first.execute()) << first.getResult().dump();
        ASSERT_EQ(first.getOutput().tiles.size(), 1U);
        EXPECT_EQ(first.getOutput().tiles.front()->getLevel(0).width, 24);
        EXPECT_EQ(first.getOutput().tiles.front()->getLevel(0).height, 16);

        auto second = makeImportStep(directory.path, tiles);
        ASSERT_TRUE(second.execute()) << second.getResult().dump();
        EXPECT_EQ(second.getResult().at("workerCount"), 0);
        EXPECT_EQ(second.getOutput().tiles.front()->getLevel(0).width, 24);
        EXPECT_EQ(second.getOutput().tiles.front()->getLevel(0).height, 16);
    }
}

TEST(ImportStepTest, ExplicitZeroDepthOverridesGlobalDepth) {
    const TestDirectory directory;
    ASSERT_TRUE(IONs::writeImage(
        directory.path / "tile.tif",
        cv::Mat(16, 16, CV_16UC1, cv::Scalar(5000))));

    Json entry = listedTile("tile.tif", 0, 0);
    entry["effectiveBitDepth"] = 0;
    auto step = makeImportStep(directory.path, Json::array({ entry }));
    setImportInteger(step, "effectiveBitDepth", 12);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const auto& tile = *step.getOutput().tiles.front();
    EXPECT_EQ(tile.getEffectiveBitDepth(), 0);
    EXPECT_DOUBLE_EQ(tile.getObservedMaximum(), 5000.0);
    EXPECT_DOUBLE_EQ(DataNs::effectiveMaximumOf(tile), 65535.0);
}

TEST(ImportStepTest, MissingTileDepthInheritsGlobalDepth) {
    const TestDirectory directory;
    ASSERT_TRUE(IONs::writeImage(
        directory.path / "tile.tif",
        cv::Mat(16, 16, CV_16UC1, cv::Scalar(4095))));

    auto step = makeImportStep(
        directory.path, Json::array({ listedTile("tile.tif", 0, 0) }));
    setImportInteger(step, "effectiveBitDepth", 12);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_EQ(step.getOutput().tiles.front()->getEffectiveBitDepth(), 12);
}

TEST(ImportStepTest, ReusesValidCacheBelowGenerationMemoryBudget) {
    const TestDirectory directory;
    writeImage(directory.path / "tile.tif");
    const Json tiles = Json::array({ listedTile("tile.tif", 0, 0) });

    auto first = makeImportStep(directory.path, tiles);
    ASSERT_TRUE(first.execute()) << first.getResult().dump();

    const fs::path pyramid = first.getOutput().tiles.front()->getTiff();
    const auto initialWriteTime = fs::last_write_time(pyramid);

    auto second = makeImportStep(directory.path, tiles);
    setImportInteger(second, "memoryBudgetMiB", 1);

    ASSERT_TRUE(second.execute()) << second.getResult().dump();
    EXPECT_EQ(second.getResult().at("workerCount"), 0);
    EXPECT_EQ(fs::last_write_time(pyramid), initialWriteTime);
}

TEST(ImportStepTest, MissingCacheStillRequiresGenerationBudget) {
    const TestDirectory directory;
    writeImage(directory.path / "tile.tif");
    const Json tiles = Json::array({ listedTile("tile.tif", 0, 0) });

    auto first = makeImportStep(directory.path, tiles);
    ASSERT_TRUE(first.execute()) << first.getResult().dump();
    ASSERT_TRUE(fs::remove(first.getOutput().tiles.front()->getTiff()));

    auto second = makeImportStep(directory.path, tiles);
    setImportInteger(second, "memoryBudgetMiB", 1);

    EXPECT_FALSE(second.execute());
    EXPECT_TRUE(second.getOutput().tiles.empty());
    EXPECT_NE(
        second.getResult().at("error").get<std::string>().find(
            "tile.tif: estimated pyramid memory"),
        std::string::npos);
}

TEST(ImportStepTest, InvalidCacheStillRequiresGenerationBudget) {
    const TestDirectory directory;
    writeImage(directory.path / "tile.tif");
    const Json tiles = Json::array({ listedTile("tile.tif", 0, 0) });

    auto first = makeImportStep(directory.path, tiles);
    ASSERT_TRUE(first.execute()) << first.getResult().dump();
    const fs::path pyramid = first.getOutput().tiles.front()->getTiff();
    {
        std::ofstream invalid(pyramid, std::ios::binary | std::ios::trunc);
        invalid << "invalid TIFF";
    }

    auto second = makeImportStep(directory.path, tiles);
    setImportInteger(second, "memoryBudgetMiB", 1);

    EXPECT_FALSE(second.execute());
    EXPECT_TRUE(second.getOutput().tiles.empty());
}

TEST(ImportStepTest, CachedTileDoesNotHideAnUncachedTileMemoryRequirement) {
    const TestDirectory directory;
    writeImage(directory.path / "first.tif");

    auto first = makeImportStep(
        directory.path, Json::array({ listedTile("first.tif", 0, 0) }));
    ASSERT_TRUE(first.execute()) << first.getResult().dump();

    writeImage(directory.path / "second.tif");
    auto second = makeImportStep(directory.path, Json::array({
        listedTile("first.tif", 0, 0),
        listedTile("second.tif", 0, 1)
        }));
    setImportInteger(second, "memoryBudgetMiB", 1);

    EXPECT_FALSE(second.execute());
    EXPECT_TRUE(second.getOutput().tiles.empty());
}

// NOLINTEND(readability-magic-numbers, readability-function-size)
