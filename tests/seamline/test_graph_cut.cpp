// tests/seamline/test_graph_cut.cpp
// Tests unitaires de la coupe de graphe (GraphCutSeamFinderClass) et de son step (GraphCutStepClass).
// Les tuiles sont des images synthétiques écrites dans un dossier temporaire : aucun fichier externe n'est nécessaire.
#include "algorithms/seamline/graph_cut/graph_cut_seam_finder.h"
#include "algorithms/seamline/graph_cut/image_pretreatment.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/pyramid_cache.h"
#include "core/memory/memory_scope.h"
#include "core/step/data_store.h"
#include "steps/graph_cut_step.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/saturate.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// Fichier de tests : valeurs numériques de scénarios synthétiques, corps TEST_F longs et symboles OpenCV/JSON
// regroupés par l'en-tête parapluie. Ces règles de style ne s'y appliquent pas.
// NOLINTBEGIN(readability-magic-numbers,readability-function-size,misc-include-cleaner)

namespace {

    // Tuile type : 120 x 90 pixels. Deux tuiles décalées de 90 pixels se chevauchent sur 30 pixels.
    const cv::Size TILE_SIZE(120, 90);
    constexpr int OVERLAP_STEP_X = 90;
    constexpr int OVERLAP_STEP_Y = 65;

    // Facteurs de réduction utilisés par les tests, dans ]0, 1] sauf SCALE_TOO_LARGE, volontairement invalide.
    constexpr double SCALE_HALF = 0.5;
    constexpr double SCALE_THIRD = 0.3;
    constexpr double SCALE_TOO_LARGE = 1.5;
    constexpr double DEFAULT_SCALE = SCALE_HALF;   // facteur courant des tests

    // Exposition simulée de chaque tuile (gain appliqué aux valeurs de la scène).
    constexpr double GAIN_LOW = 0.95;
    constexpr double GAIN_NEUTRAL = 1.00;
    constexpr double GAIN_MEDIUM = 1.05;
    constexpr double GAIN_HIGH = 1.10;

    // Petits décalages de la tuile en bas à droite de la grille 2 x 2, pour éviter un alignement parfait.
    constexpr int GRID_SHIFT_X = 5;
    constexpr int GRID_SHIFT_Y = 8;

    // Valeurs des canaux de la scène synthétique : motif dense, déterministe, qui varie dans les deux directions
    // (le coût couleur de la coupe a besoin de contraste pour choisir une frontière).
    constexpr int PATTERN_MODULO = 251;
    constexpr int PATTERN_GAIN = 200;
    constexpr int PATTERN_SLOPE_X = 5;

    // Description d'une tuile synthétique.
    struct TileSpec {
        std::string id;        // "rLL_cCC", sert d'ID interne
        cv::Point position;    // coin supérieur gauche dans la mosaïque
        double exposureGain;   // simule une exposition différente d'une tuile à l'autre
        cv::Size size = TILE_SIZE;   // dimensions de la tuile (par défaut la tuile type)
    };

    // Valeur d'un canal de la scène au point (x, y), en coordonnées de la mosaïque.
    ushort getSceneValue(int x, int y, int channel) {
        const int pattern = (x * (7 + 3 * channel) + y * (11 + 5 * channel) + (x * y) % 97 * 13) % PATTERN_MODULO;
        return static_cast<ushort>(pattern * PATTERN_GAIN + x * PATTERN_SLOPE_X + y * 3);
    }

    // Image 16 bits de la scène vue par une tuile : deux tuiles qui se chevauchent montrent les mêmes pixels de la scène.
    cv::Mat makeTileImage(const TileSpec& spec) {
        cv::Mat image(spec.size, CV_16UC3);
        for (int y = 0; y < image.rows; ++y)
            for (int x = 0; x < image.cols; ++x)
                for (int channel = 0; channel < 3; ++channel)
                    image.at<cv::Vec3w>(y, x)[channel] =
                        cv::saturate_cast<ushort>(getSceneValue(spec.position.x + x, spec.position.y + y, channel) * spec.exposureGain);
        return image;
    }

    // Prépare les tuiles à l'aide de ImagePretreatmentClass.
    bool prepareTiles(const StepsNs::GraphCutInput& input, GraphCutNs::PreprocessedTiles& tiles) {
        GraphCutNs::ImagePretreatmentClass imagePretreatment;
        return imagePretreatment.processImages(input.positions, input.tilePaths, input.scale, tiles) >= 0;
    }

    // Nom de fichier lisible pour l'étiquette "rLL_cCC" : "tile_C<colonne>_R<ligne>.tif". GraphCut ne lit pas ce nom.
    // Les deux nombres sont lus autour des séparateurs, pour ne pas dépendre de leur position exacte dans la chaîne.
    std::string makeTileFileName(const std::string& tileId) {
        const std::size_t separator = tileId.find("_c");
        const std::string row = tileId.substr(1, separator - 1);
        const std::string column = tileId.substr(separator + 2);
        return "tile_C" + column + "_R" + row + ".tif";
    }

    // Quatre tuiles en grille 2 x 2, avec des recouvrements horizontaux, verticaux et un point de jonction.
    std::vector<TileSpec> makeGridSpecs() {
        return {{"r00_c00", cv::Point(0, 0), GAIN_NEUTRAL},
                {"r00_c01", cv::Point(OVERLAP_STEP_X + 2, 3), GAIN_MEDIUM},
                {"r01_c00", cv::Point(2, OVERLAP_STEP_Y), GAIN_LOW},
                {"r01_c01", cv::Point(OVERLAP_STEP_X + GRID_SHIFT_X, OVERLAP_STEP_Y + GRID_SHIFT_Y), GAIN_HIGH}};
    }

    // Deux tuiles côte à côte, qui se chevauchent.
    std::vector<TileSpec> makePairSpecs() {
        return {{"r00_c00", cv::Point(0, 0), GAIN_NEUTRAL}, {"r00_c01", cv::Point(OVERLAP_STEP_X, 4), GAIN_MEDIUM}};
    }

    // Matrice 8 x 8 : la moitié gauche appartient à la tuile 0, la moitié droite à la tuile 1.
    constexpr int SPLIT_SIZE = 8;
    cv::Mat makeSplitIndexMatrix() {
        cv::Mat indexMatrix(SPLIT_SIZE, SPLIT_SIZE, CV_16U, cv::Scalar(GraphCutNs::NO_TILE));
        indexMatrix(cv::Rect(0, 0, SPLIT_SIZE / 2, SPLIT_SIZE)).setTo(0);
        indexMatrix(cv::Rect(SPLIT_SIZE / 2, 0, SPLIT_SIZE / 2, SPLIT_SIZE)).setTo(1);
        return indexMatrix;
    }

    // Tailles et coins des deux tuiles de makeSplitIndexMatrix().
    const std::vector<cv::Size> SPLIT_TILE_SIZES{cv::Size(SPLIT_SIZE / 2, SPLIT_SIZE), cv::Size(SPLIT_SIZE / 2, SPLIT_SIZE)};
    const std::vector<cv::Point> SPLIT_TILE_CORNERS{cv::Point(0, 0), cv::Point(SPLIT_SIZE / 2, 0)};

    double computeGridScale(const cv::UMat& firstMask, const cv::Size& firstTileSize) {
        const cv::Size maskSize = firstMask.size();
        return static_cast<double>(std::max(maskSize.width, maskSize.height)) /
               static_cast<double>(std::max(firstTileSize.width, firstTileSize.height));
    }

    std::vector<cv::Rect> buildTileRects(const GraphCutNs::PreprocessedTiles& tiles) {
        std::vector<cv::Rect> tileRects;
        tileRects.reserve(tiles.tileSizes.size());
        for (std::size_t i = 0; i < tiles.tileSizes.size(); ++i)
            tileRects.emplace_back(tiles.originalCorners[i], tiles.tileSizes[i]);
        return tileRects;
    }

    // Référence de l'ancienne projection pleine résolution pour vérifier l'équivalence sur le jeu existant.
    cv::Mat buildReferenceFullIndexMatrix(const cv::Mat& smallLabelMap,
                                          const std::vector<cv::Rect>& tileRects,
                                          double gridScale) {
        int canvasWidth = 0;
        int canvasHeight = 0;
        std::vector<cv::Point2f> centers;
        for (const cv::Rect& r : tileRects) {
            canvasWidth = std::max(canvasWidth, r.x + r.width);
            canvasHeight = std::max(canvasHeight, r.y + r.height);
            centers.emplace_back(static_cast<float>(r.x) + static_cast<float>(r.width) * 0.5F,
                                 static_cast<float>(r.y) + static_cast<float>(r.height) * 0.5F);
        }
        cv::Mat reference(canvasHeight, canvasWidth, CV_16U, cv::Scalar(GraphCutNs::NO_TILE));
        for (int y = 0; y < canvasHeight; ++y) {
            const int sy = std::min(smallLabelMap.rows - 1, static_cast<int>(y * gridScale));
            const auto* sRow = smallLabelMap.ptr<std::uint16_t>(sy);
            auto* rRow = reference.ptr<std::uint16_t>(y);
            for (int x = 0; x < canvasWidth; ++x) {
                const int sx = std::min(smallLabelMap.cols - 1, static_cast<int>(x * gridScale));
                const std::uint16_t wanted = sRow[sx];
                if (wanted < tileRects.size() && tileRects[wanted].contains(cv::Point(x, y))) {
                    rRow[x] = wanted;
                    continue;
                }
                float bestDist = 1e30F;
                std::uint16_t bestTile = GraphCutNs::NO_TILE;
                for (std::size_t i = 0; i < tileRects.size(); ++i) {
                    if (!tileRects[i].contains(cv::Point(x, y))) continue;
                    const float dist = wanted >= tileRects.size()
                        ? 0.0F
                        : static_cast<float>(cv::norm(centers[i] - centers[wanted]));
                    if (dist < bestDist) {
                        bestDist = dist;
                        bestTile = static_cast<std::uint16_t>(i);
                    }
                }
                rRow[x] = bestTile;
            }
        }
        return reference;
    }

    cv::Mat rasterizeTerritories(const std::vector<DataNs::TileTerritory>& territories, const cv::Size& canvasSize) {
        cv::Mat canvas(canvasSize, CV_16U, cv::Scalar(GraphCutNs::NO_TILE));
        for (const DataNs::TileTerritory& territory : territories) {
            for (std::size_t p = 0; p < territory.polygons.size(); ++p) {
                cv::Mat mask = cv::Mat::zeros(canvasSize, CV_8U);
                cv::drawContours(mask, std::vector<std::vector<cv::Point>>{territory.polygons[p]}, -1,
                                 cv::Scalar(255), cv::FILLED, cv::LINE_8);
                if (p < territory.holes.size() && !territory.holes[p].empty()) {
                    cv::drawContours(mask, territory.holes[p], -1, cv::Scalar(0), cv::FILLED, cv::LINE_8);
                    cv::drawContours(mask, territory.holes[p], -1, cv::Scalar(255), 1, cv::LINE_8);
                }
                canvas.setTo(static_cast<std::uint16_t>(territory.tileIndex), mask);
            }
        }
        return canvas;
    }

    bool contains(const std::string& text, const std::string& part) {
        return text.find(part) != std::string::npos;
    }

    // Fixture : un dossier temporaire propre à chaque test, qui reçoit les images synthétiques.
    class TileFilesTestClass : public ::testing::Test {

        protected:
            void SetUp() override {
                const ::testing::TestInfo* testInfo = ::testing::UnitTest::GetInstance()->current_test_info();
                std::string directoryName = std::string("kikirpa_") + testInfo->test_suite_name() + "_" + testInfo->name();
                std::replace(directoryName.begin(), directoryName.end(), '/', '_');   
                tileDirectory = std::filesystem::temp_directory_path() / directoryName;
                std::filesystem::remove_all(tileDirectory);
                std::filesystem::create_directories(tileDirectory);
            }

            void TearDown() override {
                std::filesystem::remove_all(tileDirectory);
            }

            // Écrit les images des tuiles et renvoie l'entrée du step correspondante (chemins et positions).
            StepsNs::GraphCutInput writeTiles(const std::vector<TileSpec>& specs, double scale) const {
                StepsNs::GraphCutInput input;
                input.scale = scale;
                for (const TileSpec& spec : specs) {
                    const std::string path = (tileDirectory / makeTileFileName(spec.id)).string();
                    const bool isWritten = cv::imwrite(path, makeTileImage(spec));
                    EXPECT_TRUE(isWritten) << "Unable to write " << path;

                    // L'identifiant d'une position est celui de sa tuile : son rang dans la liste.
                    input.positions.push_back({static_cast<int>(input.tilePaths.size()), cv::Point2d(spec.position.x, spec.position.y)});
                    input.tilePaths.push_back(path);
                }
                return input;
            }

            std::filesystem::path tileDirectory;

    };

    // Les noms des suites de tests restent ceux d'origine grâce à ces alias.
    using GraphCutStepTest = TileFilesTestClass;
    using GraphCutSeamFinderTest = TileFilesTestClass;

    class GraphCutScaleTestClass : public TileFilesTestClass, public ::testing::WithParamInterface<double> {};
    using GraphCutScaleTest = GraphCutScaleTestClass;

}

// ---------------------------------------------------------------------------------------------------------------------
// Step : contrôles des entrées
// ---------------------------------------------------------------------------------------------------------------------

TEST(GraphCutStepChecksTest, ExecuteFailsWhenNoTileIsProvided) {
    StepsNs::GraphCutStepClass step{StepsNs::GraphCutInput{}};

    const bool isSuccessful = step.execute();

    EXPECT_FALSE(isSuccessful);
    EXPECT_TRUE(contains(step.getResult()["error"], "No tile provided"));
}

TEST(GraphCutStepChecksTest, ExecuteFailsWhenPositionCountDiffersFromTileCount) {
    StepsNs::GraphCutInput input;
    input.tilePaths = {"a_C00_R00.tif", "a_C01_R00.tif"};
    input.positions = {{0, cv::Point2d(0, 0)}};
    StepsNs::GraphCutStepClass step(input);

    const bool isSuccessful = step.execute();

    EXPECT_FALSE(isSuccessful);
    const std::string error = step.getResult()["error"];
    EXPECT_TRUE(contains(error, "number of positions (1)")) << error;
    EXPECT_TRUE(contains(error, "number of tile paths (2)")) << error;
}

TEST(GraphCutStepChecksTest, ExecuteFailsWhenTooManyTilesAreProvided) {
    constexpr std::size_t TILE_COUNT = static_cast<std::size_t>(GraphCutNs::NO_TILE);
    StepsNs::GraphCutInput input;
    input.tilePaths.assign(TILE_COUNT, "a_C00_R00.tif");
    input.positions.assign(TILE_COUNT, {0, cv::Point2d(0, 0)});
    StepsNs::GraphCutStepClass step(input);

    const bool isSuccessful = step.execute();

    EXPECT_FALSE(isSuccessful);
    EXPECT_TRUE(contains(step.getResult()["error"], "got 65535, max 65534")) << step.getResult()["error"];
}

class GraphCutInvalidScaleTestClass : public ::testing::TestWithParam<double> {};
using GraphCutInvalidScaleTest = GraphCutInvalidScaleTestClass;

TEST_P(GraphCutInvalidScaleTest, ExecuteFailsWhenScaleIsOutOfRange) {
    StepsNs::GraphCutInput input;
    input.tilePaths = {"a_C00_R00.tif"};
    input.positions = {{0, cv::Point2d(0, 0)}};
    input.scale = GetParam();
    StepsNs::GraphCutStepClass step(input);

    const bool isSuccessful = step.execute();

    EXPECT_FALSE(isSuccessful);
    EXPECT_TRUE(contains(step.getResult()["error"], "Reduction scale must be")) << step.getResult()["error"];
}

INSTANTIATE_TEST_SUITE_P(OutOfRangeScales, GraphCutInvalidScaleTest, ::testing::Values(0.0, -SCALE_HALF, SCALE_TOO_LARGE));

// ---------------------------------------------------------------------------------------------------------------------
// Step : exécution sur des tuiles synthétiques
// ---------------------------------------------------------------------------------------------------------------------

TEST_F(GraphCutStepTest, ExecuteFailsWhenATileFileCannotBeRead) {
    StepsNs::GraphCutInput input = writeTiles(makePairSpecs(), DEFAULT_SCALE);
    input.tilePaths[1] = (tileDirectory / "missing_C01_R00.tif").string();
    StepsNs::GraphCutStepClass step(input);

    const bool isSuccessful = step.execute();

    EXPECT_FALSE(isSuccessful);
    EXPECT_TRUE(contains(step.getResult()["error"], "Image pretreatment error")) << step.getResult()["error"];
    EXPECT_TRUE(step.getOutput().territories.empty());
}

// Le rapport appartient à l'exécution : un échec après un succès ne garde pas l'ancien rapport, et un nouveau succès
// ne garde pas l'erreur de l'échec.
TEST_F(GraphCutStepTest, ExecuteResetsTheReportOfThePreviousRun) {
    const StepsNs::GraphCutInput input = writeTiles(makePairSpecs(), DEFAULT_SCALE);
    StepsNs::GraphCutStepClass step(input);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    ASSERT_TRUE(step.getResult().contains("refinedSeams"));

    const std::filesystem::path tilePath(input.tilePaths[1]);
    const std::filesystem::path hiddenPath = tilePath.string() + ".hidden";
    std::filesystem::rename(tilePath, hiddenPath);
    EXPECT_FALSE(step.execute());
    EXPECT_TRUE(step.getResult().contains("error"));
    EXPECT_FALSE(step.getResult().contains("refinedSeams")) << step.getResult().dump();
    EXPECT_FALSE(step.getResult().contains("warnings")) << step.getResult().dump();

    std::filesystem::rename(hiddenPath, tilePath);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_FALSE(step.getResult().contains("error")) << step.getResult().dump();
    EXPECT_TRUE(step.getResult().contains("refinedSeams"));
}

// Dans le pipeline, chaque position est associée à sa tuile par TileClass::getId() : une tuile sans position fait échouer le step.
TEST_F(GraphCutStepTest, ExecuteFailsWhenATilePositionIsMissing) {
    const StepsNs::GraphCutInput written = writeTiles(makePairSpecs(), DEFAULT_SCALE);
    DataNs::TileList tiles;
    for (std::size_t tileIndex = 0; tileIndex < written.tilePaths.size(); ++tileIndex)
        tiles.push_back(std::make_shared<DataNs::TileClass>(static_cast<int>(tileIndex), written.tilePaths[tileIndex], "",
                                                            TILE_SIZE.width, TILE_SIZE.height, CV_16UC3));
    constexpr int UNKNOWN_TILE_ID = 9;   // aucune tuile n'a cet identifiant
    std::vector<DataNs::TilePositionData> positions = written.positions;
    positions[1].tileId = UNKNOWN_TILE_ID;
    StepNs::DataStoreClass dataStore;
    dataStore.add("tiles", tiles);
    dataStore.add("positions", positions);
    StepsNs::GraphCutStepClass step{StepsNs::GraphCutInput{}};
    step.setDataStore(dataStore);

    const bool isSuccessful = step.execute();

    EXPECT_FALSE(isSuccessful);
    EXPECT_TRUE(contains(step.getResult()["error"], "no position provided for tile 1")) << step.getResult()["error"];
}

// Le nom des fichiers n'est plus lu : une tuile peut porter n'importe quel nom.
TEST_F(GraphCutStepTest, ExecuteAcceptsAnyTileFileName) {
    StepsNs::GraphCutInput input = writeTiles(makePairSpecs(), DEFAULT_SCALE);
    const std::string freeNamePath = (tileDirectory / "1_no filter f8.tif").string();
    std::filesystem::rename(input.tilePaths[0], freeNamePath);
    input.tilePaths[0] = freeNamePath;
    StepsNs::GraphCutStepClass step(input);

    const bool isSuccessful = step.execute();

    ASSERT_TRUE(isSuccessful) << step.getResult().dump();
    EXPECT_EQ(step.getOutput().territories.size(), 2u);
}

TEST_F(GraphCutStepTest, ExecuteReturnsOneTerritoryPerTileInTileOrder) {
    StepsNs::GraphCutStepClass step(writeTiles(makeGridSpecs(), DEFAULT_SCALE));

    const bool isSuccessful = step.execute();

    ASSERT_TRUE(isSuccessful) << step.getResult().dump();
    const std::vector<DataNs::TileTerritory>& territories = step.getOutput().territories;
    ASSERT_EQ(territories.size(), 4u);
    for (std::size_t tileIndex = 0; tileIndex < territories.size(); ++tileIndex) {
        EXPECT_EQ(territories[tileIndex].tileIndex, static_cast<int>(tileIndex));
        EXPECT_FALSE(territories[tileIndex].polygons.empty()) << "tile " << tileIndex;
    }
    EXPECT_EQ(step.getResult()["territories"], 4);
}

TEST_F(GraphCutStepTest, ExecuteStoresTerritoriesInTheDataStore) {
    StepNs::DataStoreClass dataStore;
    StepsNs::GraphCutStepClass step(writeTiles(makePairSpecs(), DEFAULT_SCALE));
    step.setDataStore(dataStore);

    const bool isSuccessful = step.execute();

    ASSERT_TRUE(isSuccessful) << step.getResult().dump();
    ASSERT_TRUE(dataStore.has("territories"));
    EXPECT_EQ(dataStore.get<std::vector<DataNs::TileTerritory>>("territories").size(), 2u);
}

TEST_F(GraphCutStepTest, ExecuteReadsTilesAndPositionsFromTheDataStore) {
    const StepsNs::GraphCutInput written = writeTiles(makePairSpecs(), DEFAULT_SCALE);
    DataNs::TileList tiles;
    for (std::size_t tileIndex = 0; tileIndex < written.tilePaths.size(); ++tileIndex)
        tiles.push_back(std::make_shared<DataNs::TileClass>(static_cast<int>(tileIndex), written.tilePaths[tileIndex], "",
                                                            TILE_SIZE.width, TILE_SIZE.height, CV_16UC3));
    StepNs::DataStoreClass dataStore;
    dataStore.add("tiles", tiles);
    dataStore.add("positions", written.positions);
    StepsNs::GraphCutStepClass step{StepsNs::GraphCutInput{}};
    step.setDataStore(dataStore);

    const bool isSuccessful = step.execute();

    ASSERT_TRUE(isSuccessful) << step.getResult().dump();
    EXPECT_EQ(step.getOutput().territories.size(), 2u);
}

// ---------------------------------------------------------------------------------------------------------------------
// Coupe de graphe : carte de provenance réduite (CV_16U) et équivalence des territoires
// ---------------------------------------------------------------------------------------------------------------------

TEST_P(GraphCutScaleTest, TerritoriesTileTheMosaicExactly) {
    const StepsNs::GraphCutInput input = writeTiles(makeGridSpecs(), GetParam());
    GraphCutNs::PreprocessedTiles tiles;
    ASSERT_TRUE(prepareTiles(input, tiles));

    GraphCutNs::GraphCutSeamFinderClass graphCut;
    cv::Mat smallLabelMap;
    GraphCutNs::FullResolutionGeometry fullRes{tiles.tileSizes, tiles.originalCorners};
    GraphCutNs::ReducedGrid reducedGrid{input.scale, tiles.cornersSmall, tiles.masksUmatSmall};

    ASSERT_TRUE(graphCut.computeSeamline(input.tilePaths, fullRes, reducedGrid, smallLabelMap))
        << graphCut.getErrorMessage();
    EXPECT_EQ(smallLabelMap.type(), CV_16U);

    const std::vector<cv::Rect> tileRects = buildTileRects(tiles);
    const double gridScale = computeGridScale(tiles.masksUmatSmall[0], tiles.tileSizes[0]);
    const std::vector<DataNs::TileTerritory> territories = graphCut.extractPolygons(smallLabelMap, tileRects, gridScale);

    EXPECT_EQ(territories.size(), 4u);
    for (const auto& territory : territories) {
        EXPECT_FALSE(territory.polygons.empty());
    }

    const GraphCutNs::SeamCheck check = graphCut.verifyTiling(territories, tileRects);
    EXPECT_TRUE(check.isExactTiling);
    EXPECT_EQ(check.overlapPixelCount, 0);
    EXPECT_EQ(check.gapPixelCount, 0);
    EXPECT_EQ(check.differentPixelCount, 0);

    // Vérification de la conservation du centre dans les territoires vectorisés.
    int canvasW = 0;
    int canvasH = 0;
    for (const cv::Rect& r : tileRects) {
        canvasW = std::max(canvasW, r.br().x);
        canvasH = std::max(canvasH, r.br().y);
    }
    const cv::Mat recomposed = rasterizeTerritories(territories, cv::Size(canvasW, canvasH));
    for (std::size_t i = 0; i < tiles.tileSizes.size(); ++i) {
        const cv::Point center = tiles.originalCorners[i] + cv::Point(tiles.tileSizes[i].width / 2, tiles.tileSizes[i].height / 2);
        EXPECT_EQ(recomposed.at<std::uint16_t>(center.y, center.x), static_cast<std::uint16_t>(i))
            << "La tuile " << i << " a perdu son centre.";
    }
}

TEST_P(GraphCutScaleTest, EveryPixelGoesToATileThatCoversIt) {
    const StepsNs::GraphCutInput input = writeTiles(makeGridSpecs(), GetParam());
    GraphCutNs::PreprocessedTiles tiles;
    ASSERT_TRUE(prepareTiles(input, tiles));

    GraphCutNs::GraphCutSeamFinderClass graphCut;
    cv::Mat smallLabelMap;
    GraphCutNs::FullResolutionGeometry fullRes{tiles.tileSizes, tiles.originalCorners};
    GraphCutNs::ReducedGrid reducedGrid{input.scale, tiles.cornersSmall, tiles.masksUmatSmall};

    ASSERT_TRUE(graphCut.computeSeamline(input.tilePaths, fullRes, reducedGrid, smallLabelMap))
        << graphCut.getErrorMessage();

    const std::vector<cv::Rect> tileRects = buildTileRects(tiles);
    const double gridScale = computeGridScale(tiles.masksUmatSmall[0], tiles.tileSizes[0]);
    const std::vector<DataNs::TileTerritory> territories = graphCut.extractPolygons(smallLabelMap, tileRects, gridScale);
    const GraphCutNs::SeamCheck check = graphCut.verifyTiling(territories, tileRects);
    EXPECT_TRUE(check.isExactTiling);
    EXPECT_EQ(check.overlapPixelCount, 0);
    EXPECT_EQ(check.gapPixelCount, 0);
    EXPECT_EQ(check.differentPixelCount, 0);
}

TEST_P(GraphCutScaleTest, TerritoriesMatchReferenceMappingOnExistingDataset) {
    const StepsNs::GraphCutInput input = writeTiles(makeGridSpecs(), GetParam());
    GraphCutNs::PreprocessedTiles tiles;
    ASSERT_TRUE(prepareTiles(input, tiles));

    GraphCutNs::GraphCutSeamFinderClass graphCut;
    cv::Mat smallLabelMap;
    GraphCutNs::FullResolutionGeometry fullRes{tiles.tileSizes, tiles.originalCorners};
    GraphCutNs::ReducedGrid reducedGrid{input.scale, tiles.cornersSmall, tiles.masksUmatSmall};

    ASSERT_TRUE(graphCut.computeSeamline(input.tilePaths, fullRes, reducedGrid, smallLabelMap))
        << graphCut.getErrorMessage();

    const std::vector<cv::Rect> tileRects = buildTileRects(tiles);
    const double gridScale = computeGridScale(tiles.masksUmatSmall[0], tiles.tileSizes[0]);
    const std::vector<DataNs::TileTerritory> territories = graphCut.extractPolygons(smallLabelMap, tileRects, gridScale);
    const cv::Mat reference = buildReferenceFullIndexMatrix(smallLabelMap, tileRects, gridScale);
    const cv::Mat actual = rasterizeTerritories(territories, reference.size());

    EXPECT_EQ(cv::countNonZero(actual != reference), 0);
}

INSTANTIATE_TEST_SUITE_P(Scales, GraphCutScaleTest, ::testing::Values(1.0, SCALE_HALF, SCALE_THIRD));

TEST_F(GraphCutSeamFinderTest, ComputeSeamlineLeavesPixelsCoveredByNoTileUnassigned) {
    // Deux tuiles en diagonale, sans recouvrement : le coin supérieur droit de la mosaïque n'est couvert par aucune tuile.
    const cv::Point farCorner(OVERLAP_STEP_X + TILE_SIZE.width, OVERLAP_STEP_Y + TILE_SIZE.height);
    const StepsNs::GraphCutInput input = writeTiles({{"r00_c00", cv::Point(0, 0), 1.0}, {"r01_c01", farCorner, 1.0}}, DEFAULT_SCALE);
    GraphCutNs::PreprocessedTiles tiles;
    ASSERT_TRUE(prepareTiles(input, tiles));

    // On sabote le chemin de la tuile isolée. Si l'algorithme tente de la lire, la coupe échouera.
    std::vector<std::string> hackedPaths = input.tilePaths;
    hackedPaths[1] = (tileDirectory / "this_file_does_not_exist.tif").string();

    GraphCutNs::GraphCutSeamFinderClass graphCut;
    cv::Mat smallLabelMap;
    GraphCutNs::FullResolutionGeometry fullRes{tiles.tileSizes, tiles.originalCorners};
    GraphCutNs::ReducedGrid reducedGrid{input.scale, tiles.cornersSmall, tiles.masksUmatSmall};

    // Le succès garantit que la tuile isolée n'a jamais été ouverte (car NOT_USED)
    ASSERT_TRUE(graphCut.computeSeamline(hackedPaths, fullRes, reducedGrid, smallLabelMap))
        << graphCut.getErrorMessage();

    EXPECT_EQ(smallLabelMap.at<std::uint16_t>(0, 0), 0);
    EXPECT_EQ(smallLabelMap.at<std::uint16_t>(tiles.cornersSmall[1].y, tiles.cornersSmall[1].x), 1);
    EXPECT_EQ(smallLabelMap.at<std::uint16_t>(0, smallLabelMap.cols - 1), GraphCutNs::NO_TILE);
    EXPECT_EQ(smallLabelMap.at<std::uint16_t>(smallLabelMap.rows - 1, 0), GraphCutNs::NO_TILE);
}

TEST_F(GraphCutSeamFinderTest, ComputeSeamlineGivesTheWholeMosaicToASingleTile) {
    const StepsNs::GraphCutInput input = writeTiles({{"r00_c00", cv::Point(0, 0), 1.0}}, DEFAULT_SCALE);
    GraphCutNs::PreprocessedTiles tiles;
    ASSERT_TRUE(prepareTiles(input, tiles));

    GraphCutNs::GraphCutSeamFinderClass graphCut;
    cv::Mat smallLabelMap;
    GraphCutNs::FullResolutionGeometry fullRes{tiles.tileSizes, tiles.originalCorners};
    GraphCutNs::ReducedGrid reducedGrid{input.scale, tiles.cornersSmall, tiles.masksUmatSmall};

    ASSERT_TRUE(graphCut.computeSeamline(input.tilePaths, fullRes, reducedGrid, smallLabelMap))
        << graphCut.getErrorMessage();

    EXPECT_EQ(smallLabelMap.size(), tiles.masksUmatSmall[0].size());
    EXPECT_EQ(cv::countNonZero(smallLabelMap), 0);
}

// ---------------------------------------------------------------------------------------------------------------------
// Coupe de graphe : cas d'erreur de computeSeamline
// ---------------------------------------------------------------------------------------------------------------------

TEST(GraphCutClassErrorTest, ComputeSeamlineFailsWithoutTiles) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    cv::Mat smallLabelMap;

    std::vector<cv::Size> emptySizes;
    std::vector<cv::Point> emptyCorners;
    std::vector<cv::UMat> emptyMasks;

    GraphCutNs::FullResolutionGeometry fullRes{emptySizes, emptyCorners};
    GraphCutNs::ReducedGrid reducedGrid{DEFAULT_SCALE, emptyCorners, emptyMasks};

    const bool isSuccessful = graphCut.computeSeamline({}, fullRes, reducedGrid, smallLabelMap);

    EXPECT_FALSE(isSuccessful);
    EXPECT_TRUE(contains(graphCut.getErrorMessage(), "Tile count must be between 1 and 65534")) << graphCut.getErrorMessage();
}

TEST(GraphCutClassErrorTest, ComputeSeamlineFailsWhenTileCountReachesTheReservedValue) {
    constexpr std::size_t TILE_COUNT = static_cast<std::size_t>(GraphCutNs::NO_TILE);
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    const std::vector<std::string> paths(TILE_COUNT, "a_C00_R00.tif");

    std::vector<cv::Size> sizes(TILE_COUNT, TILE_SIZE);
    std::vector<cv::Point> corners(TILE_COUNT, cv::Point(0, 0));
    std::vector<cv::UMat> masks(TILE_COUNT);

    GraphCutNs::FullResolutionGeometry fullRes{sizes, corners};
    GraphCutNs::ReducedGrid reducedGrid{DEFAULT_SCALE, corners, masks};

    cv::Mat smallLabelMap;

    const bool isSuccessful = graphCut.computeSeamline(paths, fullRes, reducedGrid, smallLabelMap);

    EXPECT_FALSE(isSuccessful);
    EXPECT_TRUE(contains(graphCut.getErrorMessage(), "got 65535")) << graphCut.getErrorMessage();
}

TEST(GraphCutClassErrorTest, ComputeSeamlineFailsWhenListsDoNotMatchTheTileCount) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;

    std::vector<cv::Size> sizes(2, TILE_SIZE);
    std::vector<cv::Point> corners(2, cv::Point(0, 0));
    std::vector<cv::UMat> masks(2);

    GraphCutNs::FullResolutionGeometry fullRes{sizes, corners};
    GraphCutNs::ReducedGrid reducedGrid{DEFAULT_SCALE, corners, masks};

    cv::Mat smallLabelMap;

    const bool isSuccessful = graphCut.computeSeamline({"only_one_C00_R00.tif"}, fullRes, reducedGrid, smallLabelMap);

    EXPECT_FALSE(isSuccessful);
    EXPECT_TRUE(contains(graphCut.getErrorMessage(), "one entry per tile size")) << graphCut.getErrorMessage();
}

TEST_F(GraphCutSeamFinderTest, ComputeSeamlineNamesTheUnreadableTileInTheErrorMessage) {
    StepsNs::GraphCutInput input = writeTiles(makePairSpecs(), DEFAULT_SCALE);
    GraphCutNs::PreprocessedTiles tiles;
    ASSERT_TRUE(prepareTiles(input, tiles));

    const std::string missingPath = (tileDirectory / "gone_C01_R00.tif").string();
    input.tilePaths[1] = missingPath;

    GraphCutNs::GraphCutSeamFinderClass graphCut;
    cv::Mat smallLabelMap;
    GraphCutNs::FullResolutionGeometry fullRes{tiles.tileSizes, tiles.originalCorners};
    GraphCutNs::ReducedGrid reducedGrid{input.scale, tiles.cornersSmall, tiles.masksUmatSmall};

    const bool isSuccessful = graphCut.computeSeamline(input.tilePaths, fullRes, reducedGrid, smallLabelMap);

    EXPECT_FALSE(isSuccessful);
    EXPECT_TRUE(contains(graphCut.getErrorMessage(), missingPath)) << graphCut.getErrorMessage();
}

TEST_F(GraphCutSeamFinderTest, ErrorMessageIsClearedByASuccessfulCall) {
    const StepsNs::GraphCutInput input = writeTiles(makePairSpecs(), DEFAULT_SCALE);
    GraphCutNs::PreprocessedTiles tiles;
    ASSERT_TRUE(prepareTiles(input, tiles));

    GraphCutNs::GraphCutSeamFinderClass graphCut;
    cv::Mat smallLabelMap;

    std::vector<cv::Size> emptySizes;
    std::vector<cv::Point> emptyCorners;
    std::vector<cv::UMat> emptyMasks;
    GraphCutNs::FullResolutionGeometry emptyFullRes{emptySizes, emptyCorners};
    GraphCutNs::ReducedGrid emptyReducedGrid{DEFAULT_SCALE, emptyCorners, emptyMasks};

    ASSERT_FALSE(graphCut.computeSeamline({}, emptyFullRes, emptyReducedGrid, smallLabelMap));
    ASSERT_FALSE(graphCut.getErrorMessage().empty());

    GraphCutNs::FullResolutionGeometry fullRes{tiles.tileSizes, tiles.originalCorners};
    GraphCutNs::ReducedGrid reducedGrid{input.scale, tiles.cornersSmall, tiles.masksUmatSmall};

    const bool isSuccessful = graphCut.computeSeamline(input.tilePaths, fullRes, reducedGrid, smallLabelMap);

    EXPECT_TRUE(isSuccessful);
    EXPECT_TRUE(graphCut.getErrorMessage().empty());
}

// ---------------------------------------------------------------------------------------------------------------------
// Polygones des territoires : matrices construites à la main, sans image
// ---------------------------------------------------------------------------------------------------------------------

TEST(GraphCutPolygonsTest, ExtractPolygonsGivesOnePolygonPerTileForASplitMosaic) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;

    std::vector<cv::Rect> splitRects = {
        cv::Rect(SPLIT_TILE_CORNERS[0], SPLIT_TILE_SIZES[0]),
        cv::Rect(SPLIT_TILE_CORNERS[1], SPLIT_TILE_SIZES[1])
    };

    const std::vector<DataNs::TileTerritory> territories = graphCut.extractPolygons(makeSplitIndexMatrix(), splitRects);

    ASSERT_EQ(territories.size(), 2u);
    for (int tileIndex = 0; tileIndex < 2; ++tileIndex) {
        EXPECT_EQ(territories[tileIndex].tileIndex, tileIndex);
        EXPECT_EQ(territories[tileIndex].polygons.size(), 1u);
        EXPECT_TRUE(territories[tileIndex].holes[0].empty());
    }
}

TEST(GraphCutPolygonsTest, ExtractPolygonsReportsAHoleInsideATerritory) {
    constexpr int SIZE = 9;
    constexpr int HOLE_SIZE = 3;
    cv::Mat indexMatrix(SIZE, SIZE, CV_16U, cv::Scalar(0));
    indexMatrix(cv::Rect(HOLE_SIZE, HOLE_SIZE, HOLE_SIZE, HOLE_SIZE)).setTo(1);

    GraphCutNs::GraphCutSeamFinderClass graphCut;

    std::vector<cv::Rect> splitRects = {
        cv::Rect(0, 0, SIZE, SIZE),
        cv::Rect(HOLE_SIZE, HOLE_SIZE, HOLE_SIZE, HOLE_SIZE)
    };

    const std::vector<DataNs::TileTerritory> territories = graphCut.extractPolygons(indexMatrix, splitRects);

    ASSERT_EQ(territories.size(), 2u);
    ASSERT_EQ(territories[0].polygons.size(), 1u);
    EXPECT_EQ(territories[0].holes[0].size(), 1u);
    ASSERT_EQ(territories[1].polygons.size(), 1u);
    EXPECT_TRUE(territories[1].holes[0].empty());
}

TEST(GraphCutPolygonsTest, ExtractPolygonsGivesAnEmptyTerritoryToATileAbsentFromTheMap) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;

    std::vector<cv::Rect> splitRects = {
        cv::Rect(SPLIT_TILE_CORNERS[0], SPLIT_TILE_SIZES[0]),
        cv::Rect(SPLIT_TILE_CORNERS[1], SPLIT_TILE_SIZES[1]),
        cv::Rect(0, 0, SPLIT_SIZE, SPLIT_SIZE)
    };

    const std::vector<DataNs::TileTerritory> territories = graphCut.extractPolygons(makeSplitIndexMatrix(), splitRects);

    ASSERT_EQ(territories.size(), 3u);
    EXPECT_EQ(territories[2].tileIndex, 2);
    EXPECT_TRUE(territories[2].polygons.empty());
}

TEST(GraphCutPolygonsTest, ExtractPolygonsReturnsNothingForZeroTiles) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    std::vector<cv::Rect> emptyRects;
    EXPECT_TRUE(graphCut.extractPolygons(makeSplitIndexMatrix(), emptyRects).empty());
}

// ---------------------------------------------------------------------------------------------------------------------
// Nouvelles garanties : RAM bornée (100k x 100k), 300 tuiles (CV_16U), raffinement pleine résolution, intensité, pyramide
// ---------------------------------------------------------------------------------------------------------------------

namespace {

// MemoryScopeClass écrit 0 quand la RSS est illisible : une différence nulle ne prouverait alors rien. Le contrôle
// mémoire est signalé comme non fait au lieu de passer, et les contrôles fonctionnels du test restent actifs.
void expectRssDeltaBelow(const nlohmann::json& measurement, double limitMib) {
    const double beforeMib = measurement.at("beforeMib").get<double>();
    if (beforeMib <= 0.0) {
        std::cout << "[  SKIPPED ] RSS non mesurable sur cette plateforme : contrôle mémoire non effectué\n";
        return;
    }
    EXPECT_LT(measurement.at("peakMib").get<double>() - beforeMib, limitMib) << measurement.dump();
}

}

TEST_F(GraphCutStepTest, BoundedMemoryOn100kCanvas) {
    constexpr int HUGE_CANVAS = 100000;
    const cv::Point clusterOffset(HUGE_CANVAS - TILE_SIZE.width - OVERLAP_STEP_X,
                                  HUGE_CANVAS - TILE_SIZE.height - 4);
    const std::vector<TileSpec> specs{
        {"r00_c00", cv::Point(0, 0), GAIN_NEUTRAL},
        {"r00_c01", cv::Point(OVERLAP_STEP_X, 4), GAIN_MEDIUM},
        {"r99_c98", clusterOffset, GAIN_LOW},
        {"r99_c99", clusterOffset + cv::Point(OVERLAP_STEP_X, 4), GAIN_HIGH}};
    const StepsNs::GraphCutInput input = writeTiles(specs, StepsNs::DEFAULT_GRAPH_CUT_SCALE);
    StepsNs::GraphCutStepClass step(input);

    nlohmann::json memoryJson;
    bool isSuccessful = false;
    {
        MemoryNs::MemoryScopeClass memoryScope(memoryJson, "graphcut100k");
        isSuccessful = step.execute();
    }

    ASSERT_TRUE(isSuccessful) << step.getResult().dump();
    ASSERT_EQ(step.getOutput().territories.size(), 4u);
    for (std::size_t i = 0; i < 4; ++i)
        EXPECT_FALSE(step.getOutput().territories[i].polygons.empty());

    expectRssDeltaBelow(memoryJson["graphcut100k"], 150.0);

    GraphCutNs::PreprocessedTiles tiles;
    ASSERT_TRUE(prepareTiles(input, tiles));
    GraphCutNs::GraphCutSeamFinderClass verifier;
    const GraphCutNs::SeamCheck check = verifier.verifyTiling(step.getOutput().territories, buildTileRects(tiles));
    EXPECT_TRUE(check.isExactTiling);
    EXPECT_EQ(check.overlapPixelCount, 0);
    EXPECT_EQ(check.gapPixelCount, 0);
    EXPECT_EQ(check.differentPixelCount, 0);

    // Vérifie aussi extractPolygons directement sur un canevas de 100 000 x 100 000 à échelle 0.01.
    constexpr double TINY_SCALE = 0.01;
    cv::Mat smallMap(1000, 1000, CV_16U, cv::Scalar(GraphCutNs::NO_TILE));
    smallMap(cv::Rect(0, 0, 10, 10)).setTo(0);
    smallMap(cv::Rect(990, 990, 10, 10)).setTo(1);
    const std::vector<cv::Rect> hugeRects{
        cv::Rect(0, 0, 1000, 1000),
        cv::Rect(99000, 99000, 1000, 1000)};
    nlohmann::json extractMem;
    std::vector<DataNs::TileTerritory> hugeTerritories;
    {
        MemoryNs::MemoryScopeClass memoryScope(extractMem, "extract100k");
        hugeTerritories = verifier.extractPolygons(smallMap, hugeRects, TINY_SCALE);
    }
    expectRssDeltaBelow(extractMem["extract100k"], 100.0);
    EXPECT_TRUE(verifier.verifyTiling(hugeTerritories, hugeRects).isExactTiling);
}

// Une composante connexe dont la carte réduite dépasse le seuil de 16 millions de pixels alors que les tuiles n'en
// portent que 80 000 : deux bandes en L (5000 x 8 et 8 x 5000) qui partagent un coin de 8 x 8. À l'échelle 1.0, la
// boîte englobante fait 5000 x 5000 = 25 millions de pixels, ce qui force la coupe paire par paire et la
// vectorisation par blocs, sans carte réduite globale. La paire de tuiles éloignées du test ci-dessus ne couvre que
// des composantes disjointes, pas cette branche.
TEST_F(GraphCutStepTest, LargeConnectedComponentUsesBlockwisePath) {
    constexpr int BAND_LENGTH = 5000;
    constexpr int BAND_WIDTH = 8;
    const std::vector<TileSpec> specs{
        {"r00_c00", cv::Point(0, 0), GAIN_NEUTRAL, cv::Size(BAND_LENGTH, BAND_WIDTH)},
        {"r01_c00", cv::Point(0, 0), GAIN_MEDIUM, cv::Size(BAND_WIDTH, BAND_LENGTH)}};
    const StepsNs::GraphCutInput input = writeTiles(specs, 1.0);
    StepsNs::GraphCutStepClass step(input);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    ASSERT_EQ(step.getOutput().territories.size(), 2u);
    for (const DataNs::TileTerritory& territory : step.getOutput().territories)
        EXPECT_EQ(territory.polygons.size(), 1u);   // une bande, une région : un seul contour, pas un par bloc

    const std::vector<cv::Rect> tileRects{cv::Rect(cv::Point(0, 0), specs[0].size),
                                          cv::Rect(cv::Point(0, 0), specs[1].size)};
    GraphCutNs::GraphCutSeamFinderClass verifier;
    const GraphCutNs::SeamCheck check = verifier.verifyTiling(step.getOutput().territories, tileRects);
    EXPECT_TRUE(check.isExactTiling);
    EXPECT_EQ(check.overlapPixelCount, 0);
    EXPECT_EQ(check.gapPixelCount, 0);
    EXPECT_EQ(check.differentPixelCount, 0);
}

// Même composante trop grande pour une carte réduite globale, mais à l'échelle 0.25 : la couture A | B (vallée fine,
// comme dans RefinesCoarseSeamToSmoothFullResPath) doit être affinée par la branche par blocs. Deux bandes de
// 16 400 px reliées à A et à B portent la boîte englobante réduite à environ 4160 x 4130 = 17 millions de pixels.
TEST_F(GraphCutStepTest, LargeConnectedComponentRefinesSeamsBelowFullScale) {
    constexpr int W = 160;
    constexpr int H = 120;
    constexpr int STEP_X = 100;
    constexpr int OVERLAP_W = W - STEP_X;
    constexpr int BAND_LENGTH = 16400;
    constexpr int BAND_WIDTH = 8;
    constexpr int VALUE_A = 10000;
    constexpr int VALUE_B = 50000;
    cv::Mat tileA(H, W, CV_16UC3, cv::Scalar(VALUE_A, VALUE_A, VALUE_A));
    cv::Mat tileB(H, W, CV_16UC3, cv::Scalar(VALUE_B, VALUE_B, VALUE_B));
    auto valleyX = [=](int y) { return 20 + (y * 20) / H; };
    for (int y = 0; y < H; ++y) {
        const int vx = valleyX(y);
        for (int ox = std::max(0, vx - 5); ox <= std::min(OVERLAP_W - 1, vx + 5); ++ox) {
            const int dist = std::abs(ox - vx);
            tileA.at<cv::Vec3w>(y, STEP_X + ox) = cv::Vec3w(30000 - dist * 400, 30000 - dist * 400, 30000 - dist * 400);
            tileB.at<cv::Vec3w>(y, ox) = cv::Vec3w(30000 + dist * 400, 30000 + dist * 400, 30000 + dist * 400);
        }
    }
    // Bandes de la couleur de la tuile qu'elles touchent : la bande horizontale part du bord droit de B, la verticale
    // du bas de A.
    const cv::Mat bandH(BAND_WIDTH, BAND_LENGTH, CV_16UC3, cv::Scalar(VALUE_B, VALUE_B, VALUE_B));
    const cv::Mat bandV(BAND_LENGTH, BAND_WIDTH, CV_16UC3, cv::Scalar(VALUE_A, VALUE_A, VALUE_A));
    const cv::Point bandHPosition(STEP_X + W - 10, 0);
    const cv::Point bandVPosition(0, H - 8);
    const std::vector<std::pair<std::string, const cv::Mat*>> files{
        {"large_A.tif", &tileA}, {"large_B.tif", &tileB}, {"large_H.tif", &bandH}, {"large_V.tif", &bandV}};
    StepsNs::GraphCutInput input;
    for (const auto& [name, image] : files) {
        input.tilePaths.push_back((tileDirectory / name).string());
        ASSERT_TRUE(cv::imwrite(input.tilePaths.back(), *image));
    }
    input.positions = {{0, {0.0, 0.0}, 0.0},
                       {1, {static_cast<double>(STEP_X), 0.0}, 0.0},
                       {2, cv::Point2d(bandHPosition), 0.0},
                       {3, cv::Point2d(bandVPosition), 0.0}};
    input.scale = StepsNs::DEFAULT_GRAPH_CUT_SCALE;

    StepsNs::GraphCutStepClass step(input);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const auto& result = step.getResult();
    EXPECT_GE(result["refinedSeams"].get<int>(), 1) << result.dump();
    EXPECT_EQ(result["skippedSeams"].get<std::size_t>(), result["warnings"].size()) << result.dump();

    // La couture A | B suit la vallée en pleine résolution, sans l'escalier de 4 px de la grille réduite.
    const cv::Mat recomposed = rasterizeTerritories(step.getOutput().territories, cv::Size(STEP_X + W, H));
    int maxDeviation = 0;
    for (int y = 0; y < H; ++y) {
        int seamX = -1;
        for (int x = STEP_X - 1; x < W; ++x) {
            if (recomposed.at<std::uint16_t>(y, x) == 0 && recomposed.at<std::uint16_t>(y, x + 1) == 1) {
                seamX = x;
                break;
            }
        }
        ASSERT_GE(seamX, STEP_X) << "row " << y;
        maxDeviation = std::max(maxDeviation, std::abs((seamX - STEP_X) - valleyX(y)));
    }
    EXPECT_LE(maxDeviation, 2);

    const std::vector<cv::Rect> tileRects{cv::Rect(0, 0, W, H), cv::Rect(STEP_X, 0, W, H),
                                          cv::Rect(bandHPosition, bandH.size()), cv::Rect(bandVPosition, bandV.size())};
    GraphCutNs::GraphCutSeamFinderClass verifier;
    const GraphCutNs::SeamCheck check = verifier.verifyTiling(step.getOutput().territories, tileRects);
    EXPECT_TRUE(check.isExactTiling);
    EXPECT_EQ(check.overlapPixelCount, 0);
    EXPECT_EQ(check.gapPixelCount, 0);
    EXPECT_EQ(check.differentPixelCount, 0);
}

TEST_F(GraphCutStepTest, Handles300SyntheticTiles) {
    constexpr int GRID_COLS = 20;
    constexpr int GRID_ROWS = 15;
    constexpr int MINI_W = 40;
    constexpr int MINI_H = 30;
    constexpr int STEP_X = 30;
    constexpr int STEP_Y = 22;

    StepsNs::GraphCutInput input;
    input.scale = SCALE_HALF;
    std::vector<cv::Rect> expectedRects;
    for (int r = 0; r < GRID_ROWS; ++r) {
        for (int c = 0; c < GRID_COLS; ++c) {
            const cv::Point pos(c * STEP_X, r * STEP_Y);
            cv::Mat tile(MINI_H, MINI_W, CV_16UC3);
            for (int y = 0; y < MINI_H; ++y)
                for (int x = 0; x < MINI_W; ++x)
                    for (int ch = 0; ch < 3; ++ch)
                        tile.at<cv::Vec3w>(y, x)[ch] = getSceneValue(pos.x + x, pos.y + y, ch);
            const std::string path =
                (tileDirectory / ("grid_C" + std::to_string(c) + "_R" + std::to_string(r) + ".tif")).string();
            ASSERT_TRUE(cv::imwrite(path, tile));
            input.positions.push_back({static_cast<int>(input.tilePaths.size()), cv::Point2d(pos.x, pos.y)});
            input.tilePaths.push_back(path);
            expectedRects.emplace_back(pos, cv::Size(MINI_W, MINI_H));
        }
    }

    StepsNs::GraphCutStepClass step(input);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    const std::vector<DataNs::TileTerritory>& territories = step.getOutput().territories;
    ASSERT_EQ(territories.size(), 300u);
    for (std::size_t i = 0; i < 300u; ++i) {
        EXPECT_EQ(territories[i].tileIndex, static_cast<int>(i));
        EXPECT_FALSE(territories[i].polygons.empty()) << "tile " << i;
    }

    GraphCutNs::GraphCutSeamFinderClass verifier;
    const GraphCutNs::SeamCheck check = verifier.verifyTiling(territories, expectedRects);
    EXPECT_TRUE(check.isExactTiling);
    EXPECT_EQ(check.overlapPixelCount, 0);
    EXPECT_EQ(check.gapPixelCount, 0);
    EXPECT_EQ(check.differentPixelCount, 0);
}

TEST_F(GraphCutSeamFinderTest, RefinesCoarseSeamToSmoothFullResPath) {
    // Deux tuiles 160x120 qui se chevauchent sur 60x120 : une bande diagonale de 10 px où A et B sont proches
    // (visible à l'échelle 0.25) contient une vallée fine de 1 px de large où A == B exactement.
    constexpr int W = 160;
    constexpr int H = 120;
    constexpr int STEP_X = 100;
    constexpr int OVERLAP_W = W - STEP_X;
    cv::Mat tileA(H, W, CV_16UC3, cv::Scalar(10000, 10000, 10000));
    cv::Mat tileB(H, W, CV_16UC3, cv::Scalar(50000, 50000, 50000));
    auto valleyX = [=](int y) { return 20 + (y * 20) / H; };
    for (int y = 0; y < H; ++y) {
        const int vx = valleyX(y);
        for (int ox = std::max(0, vx - 5); ox <= std::min(OVERLAP_W - 1, vx + 5); ++ox) {
            const int dist = std::abs(ox - vx);
            tileA.at<cv::Vec3w>(y, STEP_X + ox) = cv::Vec3w(30000 - dist * 400, 30000 - dist * 400, 30000 - dist * 400);
            tileB.at<cv::Vec3w>(y, ox) = cv::Vec3w(30000 + dist * 400, 30000 + dist * 400, 30000 + dist * 400);
        }
    }
    const std::string pathA = (tileDirectory / "smooth_A.tif").string();
    const std::string pathB = (tileDirectory / "smooth_B.tif").string();
    ASSERT_TRUE(cv::imwrite(pathA, tileA));
    ASSERT_TRUE(cv::imwrite(pathB, tileB));

    StepsNs::GraphCutInput input;
    input.tilePaths = {pathA, pathB};
    input.positions = {{0, {0.0, 0.0}, 0.0}, {1, {static_cast<double>(STEP_X), 0.0}, 0.0}};
    input.scale = StepsNs::DEFAULT_GRAPH_CUT_SCALE;

    StepsNs::GraphCutStepClass step(input);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_EQ(step.getResult()["refinedSeams"], 1) << step.getResult().dump();
    EXPECT_EQ(step.getResult()["skippedSeams"], 0) << step.getResult().dump();
    EXPECT_TRUE(step.getResult()["warnings"].empty()) << step.getResult().dump();

    const cv::Mat recomposed = rasterizeTerritories(step.getOutput().territories, cv::Size(STEP_X + W, H));
    int maxDeviation = 0;
    for (int y = 0; y < H; ++y) {
        int seamX = -1;
        for (int x = STEP_X - 1; x < W; ++x) {
            if (recomposed.at<std::uint16_t>(y, x) == 0 && recomposed.at<std::uint16_t>(y, x + 1) == 1) {
                seamX = x;
                break;
            }
        }
        ASSERT_GE(seamX, STEP_X) << "row " << y;
        maxDeviation = std::max(maxDeviation, std::abs((seamX - STEP_X) - valleyX(y)));
    }
    EXPECT_LE(maxDeviation, 2);
}

TEST_F(GraphCutSeamFinderTest, RefinesVerticalNeighboursHorizontalSeam) {
    constexpr int W = 120;
    constexpr int H = 160;
    constexpr int STEP_Y = 100;
    constexpr int OVERLAP_H = H - STEP_Y;
    cv::Mat tileA(H, W, CV_16UC3, cv::Scalar(10000, 10000, 10000));
    cv::Mat tileB(H, W, CV_16UC3, cv::Scalar(50000, 50000, 50000));
    auto valleyY = [=](int x) { return 20 + (x * 20) / W; };
    for (int x = 0; x < W; ++x) {
        const int vy = valleyY(x);
        for (int oy = std::max(0, vy - 5); oy <= std::min(OVERLAP_H - 1, vy + 5); ++oy) {
            const int dist = std::abs(oy - vy);
            tileA.at<cv::Vec3w>(STEP_Y + oy, x) = cv::Vec3w(30000 - dist * 400, 30000 - dist * 400, 30000 - dist * 400);
            tileB.at<cv::Vec3w>(oy, x) = cv::Vec3w(30000 + dist * 400, 30000 + dist * 400, 30000 + dist * 400);
        }
    }
    const std::string pathA = (tileDirectory / "hsmooth_A.tif").string();
    const std::string pathB = (tileDirectory / "hsmooth_B.tif").string();
    ASSERT_TRUE(cv::imwrite(pathA, tileA));
    ASSERT_TRUE(cv::imwrite(pathB, tileB));

    StepsNs::GraphCutInput input;
    input.tilePaths = {pathA, pathB};
    input.positions = {{0, {0.0, 0.0}, 0.0}, {1, {0.0, static_cast<double>(STEP_Y)}, 0.0}};
    input.scale = StepsNs::DEFAULT_GRAPH_CUT_SCALE;

    StepsNs::GraphCutStepClass step(input);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    const cv::Mat recomposed = rasterizeTerritories(step.getOutput().territories, cv::Size(W, STEP_Y + H));
    int maxDeviation = 0;
    for (int x = 0; x < W; ++x) {
        int seamY = -1;
        for (int y = STEP_Y - 1; y < H; ++y) {
            if (recomposed.at<std::uint16_t>(y, x) == 0 && recomposed.at<std::uint16_t>(y + 1, x) == 1) {
                seamY = y;
                break;
            }
        }
        ASSERT_GE(seamY, STEP_Y) << "col " << x;
        maxDeviation = std::max(maxDeviation, std::abs((seamY - STEP_Y) - valleyY(x)));
    }
    EXPECT_LE(maxDeviation, 2);
}

TEST_F(GraphCutStepTest, AppliesIntensityCorrectionBeforeSeamCost) {
    // Tuile 0 à gain 1.0, tuile 1 à gain 2.0 :
    // - moitié gauche du recouvrement (ox < 20) : tileB = 2 * tileA (coïncide après division par gain 2.0) ;
    // - moitié droite du recouvrement (ox >= 20) : tileB = 1 * tileA (coïnciderait sans correction, mais diffère après).
    // Avec correction d'intensité, la couture doit donc passer dans la moitié gauche (x < STEP_X + 20).
    constexpr int W = 120;
    constexpr int H = 90;
    constexpr int STEP_X = 80;
    constexpr int HALF_OVERLAP = (W - STEP_X) / 2;
    cv::Mat tileA(H, W, CV_16UC3);
    cv::Mat tileB(H, W, CV_16UC3);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            for (int ch = 0; ch < 3; ++ch) {
                const ushort sceneA = cv::saturate_cast<ushort>(8000 + (getSceneValue(x, y, ch) % 16000));
                const ushort sceneB = cv::saturate_cast<ushort>(8000 + (getSceneValue(STEP_X + x, y, ch) % 16000));
                tileA.at<cv::Vec3w>(y, x)[ch] = sceneA;
                const double factor = (x < HALF_OVERLAP) ? 2.0 : 1.0;
                tileB.at<cv::Vec3w>(y, x)[ch] = cv::saturate_cast<ushort>(sceneB * factor);
            }
        }
    }

    const std::string pathA = (tileDirectory / "corr_A.tif").string();
    const std::string pathB = (tileDirectory / "corr_B.tif").string();
    ASSERT_TRUE(cv::imwrite(pathA, tileA));
    ASSERT_TRUE(cv::imwrite(pathB, tileB));

    DataNs::TileList tiles{
        std::make_shared<DataNs::TileClass>(0, pathA, "", W, H, CV_16UC3),
        std::make_shared<DataNs::TileClass>(1, pathB, "", W, H, CV_16UC3)};
    const std::vector<DataNs::TilePositionData> positions{{0, {0.0, 0.0}, 0.0}, {1, {static_cast<double>(STEP_X), 0.0}, 0.0}};
    DataNs::IntensityCorrection correction;
    correction.tileGains = {1.0, 2.0};
    correction.fieldStrength = 0.0;

    StepNs::DataStoreClass dataStore;
    dataStore.add("tiles", tiles);
    dataStore.add("positions", positions);
    dataStore.add("intensityCorrection", correction);

    StepsNs::GraphCutStepClass step;
    step.setDataStore(dataStore);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    const cv::Mat recomposed = rasterizeTerritories(step.getOutput().territories, cv::Size(STEP_X + W, H));
    const cv::Rect rightOverlap(STEP_X + HALF_OVERLAP, 0, HALF_OVERLAP, H);
    // La moitié droite du recouvrement doit être entièrement attribuée à la tuile 1 (la couture est passée à gauche).
    EXPECT_EQ(cv::countNonZero(recomposed(rightOverlap) == 0), 0);

    GraphCutNs::GraphCutSeamFinderClass verifier;
    const GraphCutNs::SeamCheck check =
        verifier.verifyTiling(step.getOutput().territories, {cv::Rect(0, 0, W, H), cv::Rect(STEP_X, 0, W, H)});
    EXPECT_TRUE(check.isExactTiling);
}

TEST_F(GraphCutStepTest, ReadsPyramidLevelAndAppliesAreaResize) {
    constexpr int W = 128;
    constexpr int H = 96;
    cv::Mat source(H, W, CV_16UC3);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            for (int ch = 0; ch < 3; ++ch)
                source.at<cv::Vec3w>(y, x)[ch] = getSceneValue(x, y, ch);

    const std::filesystem::path srcPath = tileDirectory / "pyramid_src.tif";
    ASSERT_TRUE(cv::imwrite(srcPath.string(), source));
    IONs::PyramidCacheEntry entry;
    std::string cacheError;
    ASSERT_TRUE(IONs::preparePyramidCache(srcPath, tileDirectory / "cache", entry, cacheError)) << cacheError;
    // La source disparaît : une lecture qui contournerait le cache (repli sur l'image de l'œuvre) échouerait.
    ASSERT_TRUE(std::filesystem::remove(srcPath));
    ASSERT_FALSE(std::filesystem::exists(srcPath));

    const GraphCutNs::SmallTileRequest req{
        srcPath.string(), entry.pyramidPath.string(), cv::Size(32, 24), 0.25, 1.0, 0.0};
    const cv::Mat smallFloat = GraphCutNs::ImagePretreatmentClass::readSmallTile(req);

    ASSERT_EQ(smallFloat.size(), cv::Size(32, 24));
    EXPECT_EQ(smallFloat.type(), CV_32FC3);

    // Doit correspondre à deux réductions INTER_AREA successives (niveau 2 de la pyramide).
    cv::Mat expected;
    cv::cvtColor(source, expected, cv::COLOR_BGR2RGB);
    cv::resize(expected, expected, cv::Size(), 0.5, 0.5, cv::INTER_AREA);
    cv::resize(expected, expected, cv::Size(), 0.5, 0.5, cv::INTER_AREA);
    expected.convertTo(expected, CV_32FC3, 255.0 / 65535.0);
    EXPECT_LE(cv::norm(smallFloat, expected, cv::NORM_INF), 1e-3);
}

// ---------------------------------------------------------------------------------------------------------------------
// Revue : identité des tuiles, polygones hors tuiles, correction directe et DataStore
// ---------------------------------------------------------------------------------------------------------------------

namespace {

    // Territoire d'un seul rectangle plein, publié sous l'identifiant `tileId`.
    DataNs::TileTerritory makeRectTerritory(int tileId, const cv::Rect& rect) {
        DataNs::TileTerritory territory;
        territory.tileIndex = tileId;
        territory.polygons.push_back({rect.tl(), cv::Point(rect.br().x - 1, rect.y),
                                      cv::Point(rect.br().x - 1, rect.br().y - 1), cv::Point(rect.x, rect.br().y - 1)});
        territory.holes.emplace_back();
        return territory;
    }

    const std::vector<cv::Rect> SIDE_BY_SIDE_RECTS{cv::Rect(0, 0, 10, 10), cv::Rect(10, 0, 10, 10)};

    std::vector<DataNs::TileTerritory> makeSideBySideTerritories() {
        return {makeRectTerritory(0, SIDE_BY_SIDE_RECTS[0]), makeRectTerritory(1, SIDE_BY_SIDE_RECTS[1])};
    }

}

TEST(GraphCutVerifyTilingTest, AcceptsTerritoriesPublishedUnderTheirOwnIds) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    EXPECT_TRUE(graphCut.verifyTiling(makeSideBySideTerritories(), SIDE_BY_SIDE_RECTS).isExactTiling);
}

TEST(GraphCutVerifyTilingTest, RejectsSwappedTileIds) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    std::vector<DataNs::TileTerritory> territories = makeSideBySideTerritories();
    territories[0].tileIndex = 1;
    territories[1].tileIndex = 0;

    EXPECT_FALSE(graphCut.verifyTiling(territories, SIDE_BY_SIDE_RECTS).isExactTiling);
}

TEST(GraphCutVerifyTilingTest, RejectsDuplicateAndOutOfRangeTileIds) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    std::vector<DataNs::TileTerritory> duplicated = makeSideBySideTerritories();
    duplicated[1].tileIndex = 0;
    EXPECT_FALSE(graphCut.verifyTiling(duplicated, SIDE_BY_SIDE_RECTS).isExactTiling);

    std::vector<DataNs::TileTerritory> outOfRange = makeSideBySideTerritories();
    outOfRange[1].tileIndex = 7;
    EXPECT_FALSE(graphCut.verifyTiling(outOfRange, SIDE_BY_SIDE_RECTS).isExactTiling);
}

TEST(GraphCutVerifyTilingTest, RejectsAPolygonInABlockWithoutAnyTile) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    std::vector<DataNs::TileTerritory> territories = makeSideBySideTerritories();
    const int farAway = 3 * DataNs::BLOCK_SIZE;
    const DataNs::TileTerritory stray = makeRectTerritory(1, cv::Rect(farAway, farAway, 6, 6));
    territories[1].polygons.push_back(stray.polygons[0]);
    territories[1].holes.emplace_back();

    const GraphCutNs::SeamCheck check = graphCut.verifyTiling(territories, SIDE_BY_SIDE_RECTS);

    EXPECT_FALSE(check.isExactTiling);
    EXPECT_GT(check.differentPixelCount, 0);
}

TEST(GraphCutVerifyTilingTest, RejectsAPolygonOverhangingItsTileInsideTheSameBlock) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    std::vector<DataNs::TileTerritory> territories = makeSideBySideTerritories();
    territories[0] = makeRectTerritory(0, cv::Rect(0, 0, 10, 14));   // dépasse la tuile 0 vers le bas

    const GraphCutNs::SeamCheck check = graphCut.verifyTiling(territories, SIDE_BY_SIDE_RECTS);

    EXPECT_FALSE(check.isExactTiling);
    EXPECT_GT(check.differentPixelCount, 0);
}

// Deux contours d'une même tuile qui se recouvrent (colonnes 0 à 2 et 1 à 3) : l'assemblage les réunit, ce n'est
// pas un chevauchement entre territoires.
TEST(GraphCutVerifyTilingTest, AcceptsOverlappingOutlinesOfTheSameTile) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    const std::vector<cv::Rect> tileRects{cv::Rect(0, 0, 4, 4)};
    DataNs::TileTerritory territory = makeRectTerritory(0, cv::Rect(0, 0, 3, 4));
    territory.polygons.push_back(makeRectTerritory(0, cv::Rect(1, 0, 3, 4)).polygons[0]);
    territory.holes.emplace_back();

    const GraphCutNs::SeamCheck check = graphCut.verifyTiling({territory}, tileRects);

    EXPECT_TRUE(check.isExactTiling);
    EXPECT_EQ(check.overlapPixelCount, 0);
}

// Trois tuiles revendiquent le même carré de 4 x 4 : 16 pixels se chevauchent, pas 32.
TEST(GraphCutVerifyTilingTest, CountsEachOverlappingPixelOnce) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    const cv::Rect square(0, 0, 4, 4);
    const std::vector<cv::Rect> tileRects{square, square, square};

    const GraphCutNs::SeamCheck check = graphCut.verifyTiling(
        {makeRectTerritory(0, square), makeRectTerritory(1, square), makeRectTerritory(2, square)}, tileRects);

    EXPECT_FALSE(check.isExactTiling);
    EXPECT_EQ(check.overlapPixelCount, square.area());
}

// Un contour à cheval sur deux blocs (x = BLOCK_SIZE) est redessiné dans chacun : ses sommets et son trou ne
// comptent qu'une fois.
TEST(GraphCutVerifyTilingTest, CountsHolesAndVerticesOncePerPolygon) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    const cv::Rect tileRect(0, 0, DataNs::BLOCK_SIZE + 100, 20);
    DataNs::TileTerritory territory = makeRectTerritory(0, tileRect);
    const int holeX = DataNs::BLOCK_SIZE + 20;
    territory.holes[0].push_back({cv::Point(holeX, 5), cv::Point(holeX + 5, 5), cv::Point(holeX + 5, 10),
                                  cv::Point(holeX, 10)});

    const GraphCutNs::SeamCheck check = graphCut.verifyTiling({territory}, {tileRect});

    EXPECT_EQ(check.polygonCount, 1);
    EXPECT_EQ(check.holeCount, 1);
    EXPECT_EQ(check.vertexCount, 8);
}

// Le territoire d'une tuile plus grande qu'un bloc reste d'un seul tenant : un polygone par région connexe, et non
// un par bloc de BLOCK_SIZE.
TEST(GraphCutExtractPolygonsTest, KeepsOneOutlinePerConnectedRegionAcrossBlocks) {
    GraphCutNs::GraphCutSeamFinderClass graphCut;
    constexpr double SCALE = 0.25;
    const std::vector<cv::Rect> tileRects{cv::Rect(0, 0, 3 * DataNs::BLOCK_SIZE + 40, 2 * DataNs::BLOCK_SIZE + 10)};
    const cv::Mat smallMap(cvCeil(tileRects[0].height * SCALE), cvCeil(tileRects[0].width * SCALE), CV_16U,
                           cv::Scalar(0));

    const std::vector<DataNs::TileTerritory> territories = graphCut.extractPolygons(smallMap, tileRects, SCALE);

    ASSERT_EQ(territories.size(), 1u);
    EXPECT_EQ(territories[0].polygons.size(), 1u);
    ASSERT_EQ(territories[0].holes.size(), 1u);
    EXPECT_TRUE(territories[0].holes[0].empty());
    EXPECT_TRUE(graphCut.verifyTiling(territories, tileRects).isExactTiling);
}

// Les tuiles du DataStore remplacent celles de l'entrée directe : la correction d'intensité de l'entrée directe
// (ici un nombre de gains qui ne correspond pas) ne doit pas leur être appliquée.
TEST_F(GraphCutStepTest, ExecuteIgnoresDirectIntensityCorrectionWhenStoredTilesReplaceTheDirectOnes) {
    const StepsNs::GraphCutInput written = writeTiles(makePairSpecs(), DEFAULT_SCALE);
    DataNs::TileList tiles;
    for (std::size_t tileIndex = 0; tileIndex < written.tilePaths.size(); ++tileIndex)
        tiles.push_back(std::make_shared<DataNs::TileClass>(static_cast<int>(tileIndex), written.tilePaths[tileIndex], "",
                                                            TILE_SIZE.width, TILE_SIZE.height, CV_16UC3));
    StepNs::DataStoreClass dataStore;
    dataStore.add("tiles", tiles);
    dataStore.add("positions", written.positions);

    StepsNs::GraphCutInput direct;
    DataNs::IntensityCorrection mismatching;
    mismatching.tileGains = {1.0, 1.0, 1.0, 1.0, 1.0};
    direct.intensityCorrection = mismatching;
    StepsNs::GraphCutStepClass step{direct};
    step.setDataStore(dataStore);

    const bool isSuccessful = step.execute();

    ASSERT_TRUE(isSuccessful) << step.getResult().dump();
    EXPECT_EQ(step.getOutput().territories.size(), 2u);
}

TEST_F(GraphCutSeamFinderTest, CoarseToFineAvoidsHighContrastObstacleAndIsDeterministic) {
    // Recouvrement de 360x450 = 162 000 px (> COARSE_TO_FINE_THRESHOLD = 120 000 px) : active la passe grossier->fin.
    // Hors d'une vallée diagonale étroite (où A == B exactement au centre), les deux tuiles ont un fort contraste
    // (10000 vs 50000) : la coupe grossier->fin doit suivre la vallée au pixel près et rester déterministe.
    constexpr int W = 600;
    constexpr int H = 450;
    constexpr int STEP_X = 240;
    constexpr int OVERLAP_W = W - STEP_X;
    cv::Mat tileA(H, W, CV_16UC3, cv::Scalar(10000, 10000, 10000));
    cv::Mat tileB(H, W, CV_16UC3, cv::Scalar(50000, 50000, 50000));
    auto valleyX = [=](int y) { return 120 + (y * 120) / H; };
    for (int y = 0; y < H; ++y) {
        const int vx = valleyX(y);
        for (int ox = std::max(0, vx - 8); ox <= std::min(OVERLAP_W - 1, vx + 8); ++ox) {
            const int dist = std::abs(ox - vx);
            tileA.at<cv::Vec3w>(y, STEP_X + ox) = cv::Vec3w(30000 - dist * 400, 30000 - dist * 400, 30000 - dist * 400);
            tileB.at<cv::Vec3w>(y, ox) = cv::Vec3w(30000 + dist * 400, 30000 + dist * 400, 30000 + dist * 400);
        }
    }

    const std::string pathA = (tileDirectory / "c2f_A.tif").string();
    const std::string pathB = (tileDirectory / "c2f_B.tif").string();
    ASSERT_TRUE(cv::imwrite(pathA, tileA));
    ASSERT_TRUE(cv::imwrite(pathB, tileB));

    StepsNs::GraphCutInput input;
    input.tilePaths = {pathA, pathB};
    input.positions = {{0, {0.0, 0.0}, 0.0}, {1, {static_cast<double>(STEP_X), 0.0}, 0.0}};
    input.scale = 1.0;

    StepsNs::GraphCutStepClass firstRun(input);
    ASSERT_TRUE(firstRun.execute()) << firstRun.getResult().dump();
    StepsNs::GraphCutStepClass secondRun(input);
    ASSERT_TRUE(secondRun.execute()) << secondRun.getResult().dump();

    const std::vector<cv::Rect> tileRects{cv::Rect(0, 0, W, H), cv::Rect(STEP_X, 0, W, H)};
    GraphCutNs::GraphCutSeamFinderClass verifier;
    const GraphCutNs::SeamCheck check = verifier.verifyTiling(firstRun.getOutput().territories, tileRects);
    EXPECT_TRUE(check.isExactTiling);
    EXPECT_EQ(check.overlapPixelCount, 0);
    EXPECT_EQ(check.gapPixelCount, 0);
    EXPECT_EQ(check.differentPixelCount, 0);

    const cv::Size canvasSize(STEP_X + W, H);
    const cv::Mat labels1 = rasterizeTerritories(firstRun.getOutput().territories, canvasSize);
    const cv::Mat labels2 = rasterizeTerritories(secondRun.getOutput().territories, canvasSize);
    EXPECT_EQ(cv::countNonZero(labels1 != labels2), 0);

    int maxDeviation = 0;
    for (int y = 0; y < H; ++y) {
        int seamX = -1;
        for (int x = STEP_X - 1; x < W; ++x) {
            if (labels1.at<std::uint16_t>(y, x) == 0 && labels1.at<std::uint16_t>(y, x + 1) == 1) {
                seamX = x;
                break;
            }
        }
        ASSERT_GE(seamX, STEP_X) << "row " << y;
        maxDeviation = std::max(maxDeviation, std::abs((seamX - STEP_X) - valleyX(y)));
    }
    EXPECT_LE(maxDeviation, 2);
}

TEST_F(GraphCutSeamFinderTest, CoarseToFineMultiTileIntersectionPreservesExactTilingAndQuality) {
    // Grille 2x2 à l'échelle 1.0 où chaque paire adjacente dépasse 120 000 px de recouvrement, avec intersection
    // centrale à 4 tuiles et une zone perturbée à fort contraste sur l'un des recouvrements.
    constexpr int W = 520;
    constexpr int H = 520;
    constexpr int STEP_X = 200;
    constexpr int STEP_Y = 200;
    const std::vector<TileSpec> specs{
        {"r00_c00", cv::Point(0, 0), GAIN_NEUTRAL, cv::Size(W, H)},
        {"r00_c01", cv::Point(STEP_X, 0), GAIN_NEUTRAL, cv::Size(W, H)},
        {"r01_c00", cv::Point(0, STEP_Y), GAIN_NEUTRAL, cv::Size(W, H)},
        {"r01_c01", cv::Point(STEP_X, STEP_Y), GAIN_NEUTRAL, cv::Size(W, H)}};

    StepsNs::GraphCutInput input;
    input.scale = 1.0;
    std::vector<cv::Rect> expectedRects;
    for (std::size_t idx = 0; idx < specs.size(); ++idx) {
        cv::Mat img = makeTileImage(specs[idx]);
        if (idx == 0) {
            // Crée un défaut localisé dans la zone d'intersection 4-tuiles sur la tuile 0 uniquement.
            img(cv::Rect(STEP_X + 60, STEP_Y + 60, 80, 80)).setTo(cv::Scalar(60000, 2000, 2000));
        }
        const std::string path = (tileDirectory / ("grid_c2f_" + makeTileFileName(specs[idx].id))).string();
        ASSERT_TRUE(cv::imwrite(path, img));
        input.tilePaths.push_back(path);
        input.positions.push_back({static_cast<int>(idx), cv::Point2d(specs[idx].position.x, specs[idx].position.y), 0.0});
        expectedRects.emplace_back(specs[idx].position, specs[idx].size);
    }

    struct ScopedCvThreads {
        int previous = cv::getNumThreads();
        explicit ScopedCvThreads(int count) { cv::setNumThreads(count); }
        ~ScopedCvThreads() { cv::setNumThreads(previous); }
        ScopedCvThreads(const ScopedCvThreads&) = delete;
        ScopedCvThreads& operator=(const ScopedCvThreads&) = delete;
    };

    const cv::Size canvasSize(STEP_X + W, STEP_Y + H);
    cv::Mat serialLabels;
    {
        const ScopedCvThreads serialScope(1);
        StepsNs::GraphCutStepClass serialStep(input);
        ASSERT_TRUE(serialStep.execute()) << serialStep.getResult().dump();
        serialLabels = rasterizeTerritories(serialStep.getOutput().territories, canvasSize);
    }

    const ScopedCvThreads parallelScope(std::max(2, cv::getNumThreads()));
    StepsNs::GraphCutStepClass step(input);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    const std::vector<DataNs::TileTerritory>& territories = step.getOutput().territories;
    ASSERT_EQ(territories.size(), 4u);
    for (std::size_t i = 0; i < 4u; ++i) {
        EXPECT_FALSE(territories[i].polygons.empty()) << "tile " << i;
    }

    GraphCutNs::GraphCutSeamFinderClass verifier;
    const GraphCutNs::SeamCheck check = verifier.verifyTiling(territories, expectedRects);
    EXPECT_TRUE(check.isExactTiling);
    EXPECT_EQ(check.overlapPixelCount, 0);
    EXPECT_EQ(check.gapPixelCount, 0);
    EXPECT_EQ(check.differentPixelCount, 0);

    // La tuile 0 ne doit pas s'approprier son défaut localisé à fort contraste dans l'intersection à 4 tuiles,
    // et l'ordonnancement parallèle des paires disjointes (0,3) et (1,2) doit produire exactement les mêmes labels
    // que l'exécution sérielle à 1 fil.
    const cv::Mat labels = rasterizeTerritories(territories, canvasSize);
    EXPECT_EQ(cv::countNonZero(serialLabels != labels), 0);
    const cv::Rect defectCore(STEP_X + 70, STEP_Y + 70, 60, 60);
    EXPECT_EQ(cv::countNonZero(labels(defectCore) == 0), 0);
}

TEST_F(GraphCutSeamFinderTest, NoisyRakingLightOverlapProducesCleanSingleSeamWithoutIslands) {
    constexpr int W = 800;
    constexpr int H = 600;
    constexpr int STEP_X = 480;
    cv::Mat base(H, STEP_X + W, CV_16UC3, cv::Scalar(5000, 4000, 3000));
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < base.cols; ++x) {
            const int wave = ((x / 16 + y / 16) % 2 == 0) ? 1200 : 0;
            base.at<cv::Vec3w>(y, x) = cv::Vec3w(static_cast<ushort>(5000 + wave),
                                                 static_cast<ushort>(4000 + wave),
                                                 static_cast<ushort>(3000 + wave));
        }
    }

    cv::Mat tileA = base(cv::Rect(0, 0, W, H)).clone();
    cv::Mat tileB = base(cv::Rect(STEP_X, 0, W, H)).clone();
    // Ajoute des micro-reflets/bruits alternés opposés sur A et B (lumière rasante sur texture sombre).
    int speckleIndex = 0;
    for (int y = 16; y + 12 < H; y += 32) {
        for (int ox = 16; ox + 12 < W - STEP_X; ox += 32) {
            cv::Mat& target = (speckleIndex++ % 2 == 0) ? tileA : tileB;
            const int localX = (&target == &tileA) ? (STEP_X + ox) : ox;
            target(cv::Rect(localX, y, 8, 8)).setTo(cv::Scalar(32000, 28000, 20000));
        }
    }

    const std::string pathA = (tileDirectory / "raking_A.tif").string();
    const std::string pathB = (tileDirectory / "raking_B.tif").string();
    ASSERT_TRUE(cv::imwrite(pathA, tileA));
    ASSERT_TRUE(cv::imwrite(pathB, tileB));

    for (double scale : {0.25, 1.0}) {
        StepsNs::GraphCutInput input;
        input.tilePaths = {pathA, pathB};
        input.positions = {{0, {0.0, 0.0}, 0.0}, {1, {static_cast<double>(STEP_X), 0.0}, 0.0}};
        input.scale = scale;

        StepsNs::GraphCutStepClass step(input);
        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        const auto& territories = step.getOutput().territories;
        ASSERT_EQ(territories.size(), 2u);
        for (const auto& territory : territories) {
            ASSERT_EQ(territory.polygons.size(), 1u) << "scale=" << scale;
            ASSERT_EQ(territory.holes.size(), 1u) << "scale=" << scale;
            EXPECT_TRUE(territory.holes[0].empty()) << "scale=" << scale;
        }

        GraphCutNs::GraphCutSeamFinderClass verifier;
        const auto check = verifier.verifyTiling(territories, {cv::Rect(0, 0, W, H), cv::Rect(STEP_X, 0, W, H)});
        EXPECT_TRUE(check.isExactTiling) << "scale=" << scale;
        EXPECT_EQ(check.overlapPixelCount, 0) << "scale=" << scale;
        EXPECT_EQ(check.gapPixelCount, 0) << "scale=" << scale;
        EXPECT_EQ(check.differentPixelCount, 0) << "scale=" << scale;

        if (scale < 1.0) {
            EXPECT_EQ(step.getResult().value("refinedSeams", 0), 1);
            EXPECT_EQ(step.getResult().value("skippedSeams", -1), 0);
        }
    }
}

TEST_F(GraphCutSeamFinderTest, BlurredNeighborShiftsGraphCutTerritoryToSharperTileWithoutHoles) {
    constexpr int W = 600;
    constexpr int H = 400;
    constexpr int STEP_X = 360;
    constexpr int OVERLAP_W = W - STEP_X;
    cv::Mat fullSharp(H, STEP_X + W, CV_16UC3);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < fullSharp.cols; ++x) {
            const ushort val = ((x / 6 + y / 6) % 2 == 0) ? 15000 : 45000;
            fullSharp.at<cv::Vec3w>(y, x) = cv::Vec3w(val, val, val);
        }
    }
    cv::Mat tileA = fullSharp(cv::Rect(0, 0, W, H)).clone();
    cv::Mat tileB = fullSharp(cv::Rect(STEP_X, 0, W, H)).clone();
    cv::GaussianBlur(tileB, tileB, cv::Size(0, 0), 2.5);

    const std::string pathA = (tileDirectory / "sharp_A.tif").string();
    const std::string pathB = (tileDirectory / "blur_B.tif").string();
    ASSERT_TRUE(cv::imwrite(pathA, tileA));
    ASSERT_TRUE(cv::imwrite(pathB, tileB));

    StepsNs::GraphCutInput input;
    input.tilePaths = {pathA, pathB};
    input.positions = {{0, {0.0, 0.0}, 0.0}, {1, {static_cast<double>(STEP_X), 0.0}, 0.0}};
    input.scale = 1.0;

    StepsNs::GraphCutStepClass step(input);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const auto& territories = step.getOutput().territories;
    ASSERT_EQ(territories.size(), 2u);
    for (const auto& territory : territories) {
        ASSERT_EQ(territory.polygons.size(), 1u);
        ASSERT_EQ(territory.holes.size(), 1u);
        EXPECT_TRUE(territory.holes[0].empty());
    }

    const cv::Mat labels = rasterizeTerritories(territories, cv::Size(STEP_X + W, H));
    const int ownedByA = cv::countNonZero(labels(cv::Rect(STEP_X, 0, OVERLAP_W, H)) == 0);
    EXPECT_GT(ownedByA, (OVERLAP_W * H * 7) / 10);
}

// NOLINTEND(readability-magic-numbers,readability-function-size,misc-include-cleaner)
