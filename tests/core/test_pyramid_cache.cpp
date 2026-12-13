// tests/core/test_pyramid_cache.cpp
// Cache des TIFF pyramidaux partagé par l'import et l'interface : nom propre à chaque source, validité par empreinte
// exacte de la source et par version du format, réutilisation sans relire l'image, canaux dans l'ordre que le TIFF
// déclare (RGB, et non l'ordre BGR de cv::imread), et ménage : orphelines, périmées, ou tout le cache.
#include "core/io/pyramid_cache.h"
#include "core/io/pyramidal_tiff_writer.h"

#include "core/io/file_fingerprint.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace {

    namespace fs = std::filesystem;

    constexpr int IMAGE_SIZE = 16;
    constexpr int GREY_LEVEL = 100;
    // Trois valeurs distinctes : un canal échangé se voit, contrairement à un gris.
    constexpr int BLUE_LEVEL = 10;
    constexpr int GREEN_LEVEL = 20;
    constexpr int RED_LEVEL = 30;
    // Les tests ne répètent pas le numéro de format : ils vérifient qu'il y en a un, et qu'une version inconnue
    // invalide le cache. Répéter la valeur obligerait à toucher aux tests à chaque changement de format, pour
    // rien.
    constexpr int UNKNOWN_FORMAT_VERSION = 9999;
    constexpr std::chrono::hours ONE_DAY{24};   // recul de la date d'une source « plus ancienne »
    constexpr std::int64_t SECONDS_PER_DAY = std::int64_t{24} * 60 * 60;
    constexpr int STALE_DAYS_AGO = 20;
    constexpr std::size_t CONCURRENT_WORKER_COUNT = 4;
    constexpr int CONCURRENT_IMAGE_SIZE = 128;

    struct TestDirectory {
        fs::path path;
        TestDirectory() {
            const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
            path = fs::temp_directory_path() / ("pyramid-cache-test-" + std::to_string(stamp));
            fs::create_directories(path);
        }
        TestDirectory(const TestDirectory&) = delete;
        TestDirectory& operator=(const TestDirectory&) = delete;
        TestDirectory(TestDirectory&&) = delete;
        TestDirectory& operator=(TestDirectory&&) = delete;
        ~TestDirectory() {
            std::error_code error;
            fs::remove_all(path, error);
        }
    };

    void writeGreyImage(const fs::path& path, int width) {
        ASSERT_TRUE(IONs::writeImage(path, cv::Mat(IMAGE_SIZE, width, CV_8UC1, cv::Scalar(GREY_LEVEL))));
    }

    // cv::imwrite attend du BGR : Scalar(bleu, vert, rouge) écrit donc dans le fichier un pixel dont le rouge vaut
    // RED_LEVEL. C'est cet ordre-là, celui de l'image de l'œuvre, que la pyramide doit rendre.
    void writeColourImage(const fs::path& path) {
        const cv::Mat image(IMAGE_SIZE, IMAGE_SIZE, CV_8UC3, cv::Scalar(BLUE_LEVEL, GREEN_LEVEL, RED_LEVEL));
        ASSERT_TRUE(IONs::writeImage(path, image));
    }

    fs::path provenanceOf(const fs::path& pyramidPath) {
        fs::path provenance = pyramidPath;
        provenance += ".source.json";
        return provenance;
    }

    nlohmann::json readProvenance(const fs::path& pyramidPath) {
        std::ifstream stream(provenanceOf(pyramidPath), std::ios::binary);
        return nlohmann::json::parse(stream, nullptr, false);
    }

    std::int64_t nowInSeconds() {
        return std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count();
    }

    // Fait passer la pyramide pour employée il y a `days` jours : même horloge que pyramid_cache.cpp.
    void setLastReadDaysAgo(const fs::path& pyramidPath, int days) {
        nlohmann::json provenance = readProvenance(pyramidPath);
        ASSERT_TRUE(provenance.is_object());
        provenance["lastRead"] = nowInSeconds() - static_cast<std::int64_t>(days) * SECONDS_PER_DAY;
        std::ofstream stream(provenanceOf(pyramidPath), std::ios::binary);
        stream << provenance.dump();
    }

    IONs::PyramidCacheEntry prepare(const fs::path& source, const fs::path& cacheDirectory) {
        IONs::PyramidCacheEntry entry;
        std::string errorMessage;
        EXPECT_TRUE(IONs::preparePyramidCache(source, cacheDirectory, entry, errorMessage)) << errorMessage;
        return entry;
    }

    struct StartBarrier {
        std::mutex mutex;
        std::condition_variable readyCondition;
        std::size_t waitingCount = 0;
        std::size_t targetCount = 0;

        explicit StartBarrier(std::size_t workerCount) : targetCount(workerCount) {}

        void arriveAndWait() {
            std::unique_lock<std::mutex> lock(mutex);
            ++waitingCount;
            if (waitingCount == targetCount) {
                readyCondition.notify_all();
                return;
            }
            readyCondition.wait(lock, [this] { return waitingCount == targetCount; });
        }
    };

    struct ConcurrentPrepareResult {
        bool succeeded = false;
        IONs::PyramidCacheEntry entry;
        std::string errorMessage;
    };

    std::vector<ConcurrentPrepareResult> runConcurrentPrepare(const std::vector<fs::path>& sources,
                                                              const fs::path& cacheDirectory) {
        std::vector<ConcurrentPrepareResult> results(sources.size());
        StartBarrier barrier(sources.size());
        std::vector<std::thread> workers;
        workers.reserve(sources.size());
        for (std::size_t index = 0; index < sources.size(); ++index) {
            workers.emplace_back([&, index] {
                barrier.arriveAndWait();
                results[index].succeeded = IONs::preparePyramidCache(
                    sources[index], cacheDirectory, results[index].entry, results[index].errorMessage);
            });
        }
        for (std::thread& worker : workers) worker.join();
        return results;
    }

}

TEST(PyramidCacheTest, NameDependsOnTheFullSourcePath) {
    const fs::path cache = "cache";
    const fs::path tif = IONs::pyramidCachePath(cache, "images/photo.tif");
    const fs::path tiff = IONs::pyramidCachePath(cache, "images/photo.tiff");
    const fs::path otherDirectory = IONs::pyramidCachePath(cache, "autres/photo.tif");

    EXPECT_NE(tif, tiff);
    EXPECT_NE(tif, otherDirectory);
    EXPECT_EQ(tif, IONs::pyramidCachePath(cache, "images/photo.tif"));   // stable
    EXPECT_EQ(tif.parent_path(), cache);
    EXPECT_EQ(IONs::pathToUtf8(tif.filename()).rfind("photo_", 0), 0U);   // le nom de l'image reste lisible
}

TEST(PyramidCacheTest, CreatesThenReusesAValidPyramid) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, 2 * IMAGE_SIZE);
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);

    const IONs::PyramidCacheEntry created = prepare(source, cache);
    EXPECT_FALSE(created.reused);
    EXPECT_TRUE(IONs::isPyramidCacheValid(source, created.pyramidPath));

    const IONs::PyramidCacheEntry reused = prepare(source, cache);
    EXPECT_TRUE(reused.reused);
    EXPECT_EQ(reused.pyramidPath, created.pyramidPath);
    EXPECT_EQ(reused.width, 2 * IMAGE_SIZE);
    EXPECT_EQ(reused.height, IMAGE_SIZE);
    EXPECT_EQ(reused.type, CV_8UC1);
}

TEST(PyramidCacheTest, PyramidWithoutProvenanceIsInvalid) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, IMAGE_SIZE);
    const IONs::PyramidCacheEntry entry = prepare(source, IONs::pyramidCacheDirectory(directory.path));

    ASSERT_TRUE(fs::remove(provenanceOf(entry.pyramidPath)));
    EXPECT_FALSE(IONs::isPyramidCacheValid(source, entry.pyramidPath));
}

// La date de la source doit être identique : un fichier plus ancien que la pyramide invalide aussi le cache.
TEST(PyramidCacheTest, SourceReplacedByAnOlderFileInvalidatesTheCache) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, IMAGE_SIZE);
    const IONs::PyramidCacheEntry entry = prepare(source, IONs::pyramidCacheDirectory(directory.path));

    fs::last_write_time(source, fs::last_write_time(entry.pyramidPath) - ONE_DAY);
    EXPECT_FALSE(IONs::isPyramidCacheValid(source, entry.pyramidPath));
    EXPECT_FALSE(prepare(source, IONs::pyramidCacheDirectory(directory.path)).reused);
}

TEST(PyramidCacheTest, MissingSourceOrPyramidIsInvalid) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    EXPECT_FALSE(IONs::isPyramidCacheValid(source, IONs::pyramidCachePath(directory.path, source)));

    IONs::PyramidCacheEntry entry;
    std::string errorMessage;
    EXPECT_FALSE(IONs::preparePyramidCache(source, directory.path, entry, errorMessage));
    EXPECT_FALSE(errorMessage.empty());
}

// Le TIFF du cache doit contenir ce qu'il déclare (PHOTOMETRIC_RGB), et non l'ordre BGR rendu par cv::imread : sans
// cela, le fichier mentait sur ses canaux et chaque lecteur défaisait l'erreur de son côté (dette T6/T7).
TEST(PyramidCacheTest, PyramidHoldsRgbInTheOrderItDeclares) {
    const TestDirectory directory;
    const fs::path source = directory.path / "couleur.tif";
    writeColourImage(source);

    const IONs::PyramidCacheEntry entry = prepare(source, IONs::pyramidCacheDirectory(directory.path));
    ASSERT_EQ(entry.type, CV_8UC3);

    const IONs::PyramidalTiffReaderClass reader(entry.pyramidPath);
    cv::Mat pixel;
    std::string errorMessage;
    ASSERT_TRUE(reader.readRegion(0, cv::Rect(0, 0, 1, 1), pixel, errorMessage)) << errorMessage;
    ASSERT_EQ(pixel.type(), CV_8UC3);

    const cv::Vec3b& channels = pixel.at<cv::Vec3b>(0, 0);
    EXPECT_EQ(channels[0], RED_LEVEL);
    EXPECT_EQ(channels[1], GREEN_LEVEL);
    EXPECT_EQ(channels[2], BLUE_LEVEL);
}

// La provenance décrit la source dans "source" et le fichier produit dans "formatVersion".
TEST(PyramidCacheTest, ProvenanceCarriesTheSourceAndTheFormatVersion) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, IMAGE_SIZE);
    const IONs::PyramidCacheEntry entry = prepare(source, IONs::pyramidCacheDirectory(directory.path));

    const nlohmann::json provenance = readProvenance(entry.pyramidPath);
    ASSERT_TRUE(provenance.is_object());
    EXPECT_GE(provenance.value("formatVersion", 0), 1);
    ASSERT_TRUE(provenance.contains("source"));
    EXPECT_TRUE(provenance["source"].is_object());
    EXPECT_TRUE(provenance["source"].contains("path"));
}

// Une provenance d'un autre format est invalide, même si la source n'a pas changé : ses pixels ne peuvent pas être
// relus tels quels. C'est le cas des caches écrits avant la version 2, qui gardaient l'empreinte à la racine du JSON.
TEST(PyramidCacheTest, ProvenanceOfAnotherFormatVersionIsInvalid) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, IMAGE_SIZE);
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);
    const IONs::PyramidCacheEntry entry = prepare(source, cache);

    {   // provenance à plat, comme avant la version 2 : l'empreinte de la source sans l'envelopper
        std::ofstream stream(provenanceOf(entry.pyramidPath), std::ios::binary);
        stream << IONs::computeFileFingerprint(source).dump();
    }
    EXPECT_FALSE(IONs::isPyramidCacheValid(source, entry.pyramidPath));
    EXPECT_FALSE(prepare(source, cache).reused);   // réécrite, pas réutilisée

    {   // version inconnue, provenance bien formée par ailleurs
        nlohmann::json provenance = readProvenance(entry.pyramidPath);
        provenance["formatVersion"] = UNKNOWN_FORMAT_VERSION;
        std::ofstream stream(provenanceOf(entry.pyramidPath), std::ios::binary);
        stream << provenance.dump();
    }
    EXPECT_FALSE(IONs::isPyramidCacheValid(source, entry.pyramidPath));
}

// Une pyramide dont la source a disparu est supprimée avec sa provenance ; celle dont la source est là ne bouge pas.
TEST(PyramidCacheTest, OrphanPyramidIsRemovedAndTheOthersAreKept) {
    const TestDirectory directory;
    const fs::path kept = directory.path / "garde.tif";
    const fs::path gone = directory.path / "parti.tif";
    writeGreyImage(kept, IMAGE_SIZE);
    writeGreyImage(gone, IMAGE_SIZE);
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);
    const IONs::PyramidCacheEntry keptEntry = prepare(kept, cache);
    const IONs::PyramidCacheEntry goneEntry = prepare(gone, cache);

    ASSERT_TRUE(fs::remove(gone));
    EXPECT_EQ(IONs::removeOrphanPyramids(cache), 2U);   // la pyramide et sa provenance
    EXPECT_FALSE(fs::exists(goneEntry.pyramidPath));
    EXPECT_TRUE(fs::exists(keptEntry.pyramidPath));
    EXPECT_TRUE(IONs::isPyramidCacheValid(kept, keptEntry.pyramidPath));
}

// Le drapeau d’énumération ne doit pas crier au loup : ni un balayage normal, ni un dossier de cache absent (il
// n’y a alors rien à parcourir) ne sont des parcours interrompus. Une vraie interruption n’est pas simulable de
// façon portable ; ce qui est vérifiable, c’est qu’elle ne soit pas annoncée à tort — sinon l’interface dirait
// « réessayez » après chaque ménage réussi.
TEST(PyramidCacheTest, SweepingEverythingReportsNoEnumerationFailure) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, IMAGE_SIZE);
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);
    const IONs::PyramidCacheEntry entry = prepare(source, cache);

    bool enumerationFailed = true;
    EXPECT_EQ(IONs::removeAllPyramids(cache, &enumerationFailed), 2U);
    EXPECT_FALSE(enumerationFailed);
    EXPECT_FALSE(fs::exists(entry.pyramidPath));

    enumerationFailed = true;
    EXPECT_EQ(IONs::removeAllPyramids(directory.path / "absent", &enumerationFailed), 0U);
    EXPECT_FALSE(enumerationFailed);
}

// Un fichier de cache corrompu mais **non vide**, avec une provenance intacte : le cache se déclare valide et
// ne se lit plus. Il doit être refait, pas réutilisé. Le piège n'apparaît que lorsque le niveau 0 vit dans
// l'œuvre : les dimensions de la pleine résolution se lisent alors encore (dans la source), et seul le nombre
// de niveaux dit que le fichier est perdu.
TEST(PyramidCacheTest, CorruptedPyramidIsRebuiltInsteadOfReused) {
    const TestDirectory directory;
    const fs::path source = directory.path / "tuilee.tif";
    std::string errorMessage;
    // Source tuilée : elle sait servir une région, donc le cache n'aura pas son niveau 0.
    ASSERT_TRUE(IONs::createPyramidalTiledTiff(cv::Mat(IMAGE_SIZE, IMAGE_SIZE, CV_8UC1, cv::Scalar(GREY_LEVEL)),
                                               source, errorMessage))
        << errorMessage;
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);
    const IONs::PyramidCacheEntry first = prepare(source, cache);
    ASSERT_TRUE(first.levelZeroInSource);   // sans ça, le test ne couvrirait pas le cas visé

    // On écrase les pixels sans toucher à la provenance.
    {
        std::ofstream stream(first.pyramidPath, std::ios::binary | std::ios::trunc);
        stream << "ceci n'est pas un TIFF";
    }
    ASSERT_TRUE(IONs::isPyramidCacheValid(source, first.pyramidPath));   // la provenance, elle, est intacte

    const IONs::PyramidCacheEntry second = prepare(source, cache);
    EXPECT_FALSE(second.reused);
    EXPECT_EQ(second.width, IMAGE_SIZE);
    EXPECT_EQ(second.height, IMAGE_SIZE);
    EXPECT_TRUE(IONs::isPyramidCacheValid(source, second.pyramidPath));
}

// Un TIFF de cache sans provenance : l'âge et le chemin de la source ne se lisent que là, et pathHash est à sens
// unique, donc les balayages automatiques ne peuvent rien en dire et le gardent. Mais une demande explicite de
// l'utilisateur doit l'emporter, sinon plus rien ne récupère sa place. L'état existe dès qu'une suppression de TIFF
// échoue, par exemple sur un verrou Windows : c'est pourquoi la provenance ne part jamais sans son TIFF.
TEST(PyramidCacheTest, PyramidWithoutProvenanceIsSweptOnlyOnDemand) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, IMAGE_SIZE);
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);
    const IONs::PyramidCacheEntry entry = prepare(source, cache);
    ASSERT_TRUE(fs::remove(provenanceOf(entry.pyramidPath)));

    EXPECT_EQ(IONs::removeOrphanPyramids(cache), 0U);
    EXPECT_EQ(IONs::removeStalePyramids(cache, 1), 0U);
    EXPECT_TRUE(fs::exists(entry.pyramidPath));

    EXPECT_EQ(IONs::removeAllPyramids(cache), 1U);   // le TIFF seul : il n'a plus de provenance
    EXPECT_FALSE(fs::exists(entry.pyramidPath));
}

// Un temporaire de publication (…_pyramid.tif.<horloge>.<n>.tmp) appartient à une écriture en cours, peut-être dans un
// autre processus : le ménage ne doit jamais y toucher, même quand il vide tout.
TEST(PyramidCacheTest, TemporaryFileOfAPublicationIsNeverRemoved) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, IMAGE_SIZE);
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);
    const IONs::PyramidCacheEntry entry = prepare(source, cache);

    fs::path temporary = entry.pyramidPath;
    temporary += ".1234.0.tmp";
    {
        std::ofstream stream(temporary, std::ios::binary);
        stream << "ecriture en cours";
    }

    EXPECT_EQ(IONs::removeAllPyramids(cache), 2U);
    EXPECT_FALSE(fs::exists(entry.pyramidPath));
    EXPECT_TRUE(fs::exists(temporary));
}

// Le ménage sur l'âge regarde le dernier emploi, pas la date du fichier.
TEST(PyramidCacheTest, StalePyramidIsRemovedAndZeroDisablesTheSweep) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, IMAGE_SIZE);
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);
    const IONs::PyramidCacheEntry entry = prepare(source, cache);
    setLastReadDaysAgo(entry.pyramidPath, STALE_DAYS_AGO);

    EXPECT_EQ(IONs::removeStalePyramids(cache, 0), 0U);    // désactivé
    EXPECT_EQ(IONs::removeStalePyramids(cache, -1), 0U);   // désactivé aussi
    EXPECT_EQ(IONs::removeStalePyramids(cache, 30), 0U);   // pas encore périmée
    EXPECT_TRUE(fs::exists(entry.pyramidPath));

    EXPECT_EQ(IONs::removeStalePyramids(cache, 15), 2U);
    EXPECT_FALSE(fs::exists(entry.pyramidPath));
}

// Réemployer une pyramide rafraîchit sa date : c'est ce qui empêche le ménage de supprimer un cache qui sert tous les
// jours. Et écrire cette date ne doit surtout pas invalider le cache qu'on vient de valider.
TEST(PyramidCacheTest, ReusingAPyramidRefreshesLastReadWithoutInvalidatingIt) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, IMAGE_SIZE);
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);
    const IONs::PyramidCacheEntry created = prepare(source, cache);
    setLastReadDaysAgo(created.pyramidPath, STALE_DAYS_AGO);

    EXPECT_TRUE(prepare(source, cache).reused);
    EXPECT_TRUE(IONs::isPyramidCacheValid(source, created.pyramidPath));
    EXPECT_EQ(IONs::removeStalePyramids(cache, 15), 0U);   // plus périmée : elle vient de servir
    EXPECT_TRUE(fs::exists(created.pyramidPath));
}

// Un cache qu'on n'arrive pas à inspecter ne doit pas faire échouer l'import : aucune des trois ne lève.
TEST(PyramidCacheTest, SweepingAMissingDirectoryIsNotAnError) {
    const TestDirectory directory;
    const fs::path cache = directory.path / "aucun-cache";
    EXPECT_EQ(IONs::removeOrphanPyramids(cache), 0U);
    EXPECT_EQ(IONs::removeStalePyramids(cache, 15), 0U);
    EXPECT_EQ(IONs::removeAllPyramids(cache), 0U);
}

// Un même fichier atteint de plusieurs façons (détour par « .. », séparateurs, casse du lecteur sous Windows) doit
// donner UNE seule clé de cache : sinon on écrit deux pyramides complètes pour les mêmes pixels.
TEST(PyramidCacheTest, TheSameFileReachedTwoWaysHasOneCacheKey) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, IMAGE_SIZE);
    ASSERT_TRUE(fs::create_directories(directory.path / "detour"));
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);

    const fs::path throughParent = directory.path / "detour" / ".." / "a.tif";
    EXPECT_EQ(IONs::pyramidCachePath(cache, throughParent), IONs::pyramidCachePath(cache, source));

    // Le cache écrit par un chemin est réutilisé par l'autre, sans relire l'image.
    const IONs::PyramidCacheEntry created = prepare(source, cache);
    const IONs::PyramidCacheEntry reused = prepare(throughParent, cache);
    EXPECT_TRUE(reused.reused);
    EXPECT_EQ(reused.pyramidPath, created.pyramidPath);
    EXPECT_TRUE(IONs::isPyramidCacheValid(throughParent, created.pyramidPath));
}

// Une pyramide dont le nom ne correspond plus à la clé de sa propre source est inatteignable : personne ne la
// retrouvera, même si l'image est toujours là. C'est le cas d'un cache écrit avant un changement de règle de nommage,
// ou d'un dossier d'œuvre déplacé.
TEST(PyramidCacheTest, PyramidWithAnOutdatedKeyIsRemoved) {
    const TestDirectory directory;
    const fs::path source = directory.path / "a.tif";
    writeGreyImage(source, IMAGE_SIZE);
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);
    const IONs::PyramidCacheEntry entry = prepare(source, cache);

    // Même fichier, même provenance valide, mais rangé sous un autre nom que celui de sa clé.
    fs::path misnamed = cache / "a_00000000_pyramid.tif";
    ASSERT_TRUE(fs::copy_file(entry.pyramidPath, misnamed));
    fs::path misnamedProvenance = misnamed;
    misnamedProvenance += ".source.json";
    ASSERT_TRUE(fs::copy_file(provenanceOf(entry.pyramidPath), misnamedProvenance));

    EXPECT_EQ(IONs::removeOrphanPyramids(cache), 2U);
    EXPECT_FALSE(fs::exists(misnamed));
    EXPECT_TRUE(fs::exists(entry.pyramidPath));   // celle qui porte la bonne clé reste
}

// Deux appels simultanés sur la même source (ex. tâche de fond de l'interface + import du pipeline) sont
// sérialisés : un seul décode l'image et publie la pyramide, les autres attendent et réutilisent ce cache.
TEST(PyramidCacheTest, ConcurrentPrepareSerializesSameSourceAndReusesPublishedCache) {
    const TestDirectory directory;
    const fs::path source = directory.path / "grande.tif";
    ASSERT_TRUE(IONs::writeImage(source, cv::Mat(CONCURRENT_IMAGE_SIZE, CONCURRENT_IMAGE_SIZE, CV_8UC3,
                                                 cv::Scalar(BLUE_LEVEL, GREEN_LEVEL, RED_LEVEL))));
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);

    const std::vector<fs::path> sources(CONCURRENT_WORKER_COUNT, source);
    const std::vector<ConcurrentPrepareResult> results = runConcurrentPrepare(sources, cache);

    std::size_t createdCount = 0;
    std::size_t reusedCount = 0;
    const fs::path expectedPath = IONs::pyramidCachePath(cache, source);
    for (const ConcurrentPrepareResult& result : results) {
        EXPECT_TRUE(result.succeeded) << result.errorMessage;
        EXPECT_EQ(result.entry.pyramidPath, expectedPath);
        EXPECT_EQ(result.entry.width, CONCURRENT_IMAGE_SIZE);
        EXPECT_EQ(result.entry.height, CONCURRENT_IMAGE_SIZE);
        EXPECT_EQ(result.entry.type, CV_8UC3);
        if (result.entry.reused) ++reusedCount;
        else ++createdCount;
    }
    EXPECT_EQ(createdCount, 1U);
    EXPECT_EQ(reusedCount, CONCURRENT_WORKER_COUNT - 1U);
    EXPECT_TRUE(IONs::isPyramidCacheValid(source, expectedPath));
}

// Des appels simultanés sur des images distinctes produisent tous un cache valide sans course entre eux.
TEST(PyramidCacheTest, ConcurrentPrepareOnDifferentSourcesProducesAllValidPyramids) {
    const TestDirectory directory;
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);
    std::vector<fs::path> sources;
    sources.reserve(CONCURRENT_WORKER_COUNT);
    for (std::size_t index = 0; index < CONCURRENT_WORKER_COUNT; ++index) {
        const fs::path source = directory.path / ("tuile_" + std::to_string(index) + ".tif");
        writeGreyImage(source, IMAGE_SIZE);
        sources.push_back(source);
    }

    const std::vector<ConcurrentPrepareResult> results = runConcurrentPrepare(sources, cache);
    for (std::size_t index = 0; index < sources.size(); ++index) {
        EXPECT_TRUE(results[index].succeeded) << results[index].errorMessage;
        EXPECT_FALSE(results[index].entry.reused);
        EXPECT_TRUE(IONs::isPyramidCacheValid(sources[index], results[index].entry.pyramidPath));
    }
}

// Une demande déjà annulée au moment d'obtenir le verrou ne lit ni n'écrit aucune pyramide.
TEST(PyramidCacheTest, CanceledRequestSkipsDecodingAndWritesNoPyramid) {
    const TestDirectory directory;
    const fs::path source = directory.path / "annulee.tif";
    writeGreyImage(source, IMAGE_SIZE);
    const fs::path cache = IONs::pyramidCacheDirectory(directory.path);

    IONs::PyramidCacheEntry entry;
    std::string errorMessage;
    const IONs::PyramidPreparationRequest request{source, cache, [] { return true; }};
    EXPECT_FALSE(IONs::preparePyramidCache(request, entry, errorMessage));
    EXPECT_FALSE(errorMessage.empty());
    EXPECT_FALSE(fs::exists(IONs::pyramidCachePath(cache, source)));
}
