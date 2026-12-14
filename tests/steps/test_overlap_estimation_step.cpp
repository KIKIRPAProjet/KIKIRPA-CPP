// tests/steps/test_overlap_estimation_step.cpp
// Tests unitaires pour OverlapEstimationStepClass (steps/overlap_estimation_step.h).
// GoogleTest, ctest -L unit : sans DataStore, paramètres invalides, paires horizontale et verticale,
// grille 2×2, paire sans recouvrement estimable, lecture des seules bandes de recouvrement (même résultat que sur les
// tuiles entières, masque extérieur, paires de géométrie incompatible).

#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/preparation.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "core/data/algorithm_types.h"
#include "core/io/pyramidal_tiff_writer.h"
#include "core/pipeline/pipeline.h"
#include "core/pipeline/pipeline_builder.h"
#include "core/data/tile.h"
#include "core/step/data_store.h"
#include "steps/overlap_estimation_step.h"
#include "steps/phase_correlation_step.h"
#include "steps/sift_step.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace {

// Constantes du banc de test
constexpr int TILE_WIDTH  = 384;
constexpr int TILE_SHIFT  = 307;   // 384 × (1 − 0.2) = 307 px → recouvrement nominal 20 %
constexpr int MASK_TEST_TILE_SIDE = 64;
constexpr int MASK_TEST_BACKGROUND_VALUE = 100;
constexpr int MASK_TEST_EDGE_X = 16;
constexpr int MASK_TEST_EDGE_Y = 10;
constexpr int MASK_TEST_EDGE_HEIGHT = 10;
constexpr int MASK_TEST_INTERIOR_X = 32;
constexpr int MASK_TEST_INTERIOR_Y = 50;
constexpr int MASK_TEST_INTERIOR_WIDTH = 5;
constexpr int MASK_TEST_INTERIOR_HEIGHT = 14;
constexpr unsigned char MASK_OUTSIDE_VALUE = 255;
constexpr int TEXTURE_SIZE = TILE_SHIFT + TILE_WIDTH;
constexpr int TEXTURE_SEED = 42;
constexpr int TEXTURE_MIN = 20;
constexpr int TEXTURE_MAX = 220;
constexpr double TEXTURE_SIGMA = 1.0;
constexpr double DEPTH_SCALE = 257.0;
constexpr float TEST_OVERLAP = 0.2f;
constexpr float TRANSLATION_TOLERANCE = 2.f;
constexpr double FULL_TILE_TOLERANCE = 0.1;   // px : lecture des bandes et des tuiles entières doivent s'accorder
constexpr int BLACK_BAR_Y = 100;              // zone noire reliée au bord gauche de A, jusque dans sa bande nominale
constexpr int BLACK_BAR_HEIGHT = 10;
constexpr int BLACK_BAR_END_X = 340;
constexpr int SHORT_TILE_HEIGHT = 300;        // tuile moins haute que ses voisines
constexpr float EMPTY_BAND_OVERLAP = 0.001f;
constexpr int TILE_ID_A = 1;
constexpr int TILE_ID_B = 2;
constexpr int TILE_ID_C = 3;
constexpr int TILE_ID_D = 4;

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

// Dossier temporaire isolé, supprimé à la destruction.
struct Directory {
    std::filesystem::path path;
    Directory() {
        const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() / ("overlap-estimation-step-" + std::to_string(stamp));
        require(std::filesystem::create_directory(path), "create isolated test directory");
    }
    ~Directory() { std::error_code error; std::filesystem::remove_all(path, error); }
};

// Texture aléatoire de taille TEXTURE_SIZE × TEXTURE_SIZE.
cv::Mat makeTexture(int depth = CV_8U) {
    cv::Mat source(TEXTURE_SIZE, TEXTURE_SIZE, CV_8UC1);
    cv::RNG random(TEXTURE_SEED);
    random.fill(source, cv::RNG::UNIFORM, TEXTURE_MIN, TEXTURE_MAX);
    cv::GaussianBlur(source, source, cv::Size(3, 3), TEXTURE_SIGMA);
    if (depth == CV_16U) source.convertTo(source, CV_16U, DEPTH_SCALE);
    return source;
}

// Enregistre `image` (et son cache pyramidal) sous le nom de la cellule (col, row), et renvoie son handle.
std::shared_ptr<DataNs::TileClass> saveImage(const Directory& dir, const cv::Mat& image, cv::Point cell, int tileId) {
    const auto file = dir.path / ("img_C" + std::to_string(cell.x) + "_R" + std::to_string(cell.y) + ".tif");
    require(cv::imwrite(file.string(), image), "write tile fixture");
    const auto pyramid = dir.path / ("cache_" + file.filename().string());
    std::string errorMessage;
    require(IONs::createPyramidalTiledTiff(image, pyramid, errorMessage), "write tile cache: " + errorMessage);
    return std::make_shared<DataNs::TileClass>(tileId, file, pyramid, image.cols, image.rows, image.type());
}

// Enregistre une tuile découpée dans source à la cellule (col, row), et renvoie son handle.
std::shared_ptr<DataNs::TileClass> saveTile(const Directory& dir, const cv::Mat& source,
                                             cv::Point cell, int tileId) {
    const cv::Mat image = source(cv::Rect(cell.x * TILE_SHIFT, cell.y * TILE_SHIFT, TILE_WIDTH, TILE_WIDTH)).clone();
    return saveImage(dir, image, cell, tileId);
}

// Translation de B dans A mesurée sur les tuiles entières, comme avant la lecture ciblée des bandes.
std::optional<cv::Point2d> estimateOnFullTiles(const cv::Mat& imageA, const cv::Mat& imageB,
                                               DataNs::Direction direction) {
    PhaseCorrelationNs::Parameters parameters;
    parameters.automaticRailMarginFraction = StepsNs::OVERLAP_ESTIMATION_MARGIN_FRACTION;
    OverlapEstimationNs::OverlapEstimatorClass estimator(parameters);
    const auto estimate = estimator.estimate(imageA, imageB, {direction, TEST_OVERLAP, std::nullopt});
    if (!estimate.has_value()) {
        ADD_FAILURE() << estimator.getFailureReason();
        return std::nullopt;
    }
    return estimate->translationBInA;
}

StepsNs::OverlapEstimationInput defaultParameters() {
    StepsNs::OverlapEstimationInput input;
    input.overlap = TEST_OVERLAP;
    return input;
}

// === Tests ===

// Sans DataStore, le step doit échouer proprement.
TEST(OverlapEstimationStepTest, FailsWithoutDataStore) {
    StepsNs::OverlapEstimationStepClass step;
    EXPECT_FALSE(step.execute());
    EXPECT_FALSE(step.getResult().at("error").get<std::string>().empty());
}

// overlap invalide : hors de ]0, 1[.
TEST(OverlapEstimationStepTest, RejectsInvalidOverlap) {
    Directory dir;
    const auto source = makeTexture();
    auto tileA = saveTile(dir, source, {0, 0}, TILE_ID_A);
    auto tileB = saveTile(dir, source, {1, 0}, TILE_ID_B);
    tileA->setNeighbours(nullptr, tileB.get(), nullptr, nullptr);
    tileB->setNeighbours(tileA.get(), nullptr, nullptr, nullptr);

    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{tileA, tileB});

    StepsNs::OverlapEstimationInput input = defaultParameters();
    input.overlap = 0.f;   // invalide
    StepsNs::OverlapEstimationStepClass step(input);
    step.setDataStore(data);
    EXPECT_FALSE(step.execute());
    EXPECT_FALSE(step.getResult().at("error").get<std::string>().empty());
}

// Paire horizontale (voisine de droite) : un seul PairOverlapEstimate attendu.
TEST(OverlapEstimationStepTest, ProducesOneEstimateForHorizontalPair) {
    Directory dir;
    const auto source = makeTexture();
    auto tileA = saveTile(dir, source, {0, 0}, TILE_ID_A);
    auto tileB = saveTile(dir, source, {1, 0}, TILE_ID_B);
    tileA->setNeighbours(nullptr, tileB.get(), nullptr, nullptr);
    tileB->setNeighbours(tileA.get(), nullptr, nullptr, nullptr);

    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{tileA, tileB});

    StepsNs::OverlapEstimationStepClass step(defaultParameters());
    step.setDataStore(data);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    const auto& estimates = step.getOutput().value;
    ASSERT_EQ(estimates.size(), 1u);
    EXPECT_EQ(estimates[0].tileIdA, TILE_ID_A);
    EXPECT_EQ(estimates[0].tileIdB, TILE_ID_B);
    EXPECT_EQ(estimates[0].direction, DataNs::Direction::Right);
    // La zone commune doit être non vide.
    EXPECT_FALSE(estimates[0].commonAreaInA.empty());
    EXPECT_FALSE(estimates[0].commonAreaInB.empty());
    EXPECT_EQ(estimates[0].commonAreaInA.size(), estimates[0].commonAreaInB.size());
    // La translation estimée doit être cohérente avec TILE_SHIFT.
    EXPECT_NEAR(estimates[0].estimate.translationBInA.x,
                static_cast<double>(TILE_SHIFT), static_cast<double>(TRANSLATION_TOLERANCE));
    const auto fullTileTranslation = estimateOnFullTiles(source(cv::Rect(0, 0, TILE_WIDTH, TILE_WIDTH)),
                                                         source(cv::Rect(TILE_SHIFT, 0, TILE_WIDTH, TILE_WIDTH)),
                                                         DataNs::Direction::Right);
    if (!fullTileTranslation.has_value()) return;
    EXPECT_NEAR(estimates[0].estimate.translationBInA.x, fullTileTranslation->x, FULL_TILE_TOLERANCE);
    EXPECT_NEAR(estimates[0].estimate.translationBInA.y, fullTileTranslation->y, FULL_TILE_TOLERANCE);
    // Le step doit écrire la clé dans le DataStore.
    EXPECT_EQ(step.getResult().at("pairs").get<std::size_t>(), 1u);
    const auto& stored = data.get<DataNs::OverlapEstimates>("overlapEstimates");
    ASSERT_EQ(stored.size(), 1u);
}

// Paire verticale (voisine du dessous) : un seul PairOverlapEstimate attendu.
TEST(OverlapEstimationStepTest, ProducesOneEstimateForVerticalPair) {
    Directory dir;
    const auto source = makeTexture();
    auto tileA = saveTile(dir, source, {0, 0}, TILE_ID_A);
    auto tileB = saveTile(dir, source, {0, 1}, TILE_ID_C);
    tileA->setNeighbours(nullptr, nullptr, nullptr, tileB.get());
    tileB->setNeighbours(nullptr, nullptr, tileA.get(), nullptr);

    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{tileA, tileB});

    StepsNs::OverlapEstimationStepClass step(defaultParameters());
    step.setDataStore(data);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    const auto& estimates = step.getOutput().value;
    ASSERT_EQ(estimates.size(), 1u);
    EXPECT_EQ(estimates[0].direction, DataNs::Direction::Bottom);
    EXPECT_NEAR(estimates[0].estimate.translationBInA.y,
                static_cast<double>(TILE_SHIFT), static_cast<double>(TRANSLATION_TOLERANCE));
    const auto fullTileTranslation = estimateOnFullTiles(source(cv::Rect(0, 0, TILE_WIDTH, TILE_WIDTH)),
                                                         source(cv::Rect(0, TILE_SHIFT, TILE_WIDTH, TILE_WIDTH)),
                                                         DataNs::Direction::Bottom);
    if (!fullTileTranslation.has_value()) return;
    EXPECT_NEAR(estimates[0].estimate.translationBInA.x, fullTileTranslation->x, FULL_TILE_TOLERANCE);
    EXPECT_NEAR(estimates[0].estimate.translationBInA.y, fullTileTranslation->y, FULL_TILE_TOLERANCE);
}

// Une zone noire reliée au bord gauche de A traverse le bord de découpe de la bande lue : seule la tuile entière
// montre qu'elle est hors de l'œuvre. Le step doit alors mesurer sur les tuiles entières, comme avant.
TEST(OverlapEstimationStepTest, MatchesFullTilesWhenABlackAreaCrossesTheBandCutEdge) {
    Directory dir;
    cv::Mat source = makeTexture();
    source(cv::Rect(0, BLACK_BAR_Y, BLACK_BAR_END_X, BLACK_BAR_HEIGHT)).setTo(cv::Scalar(0));
    auto tileA = saveTile(dir, source, {0, 0}, TILE_ID_A);
    auto tileB = saveTile(dir, source, {1, 0}, TILE_ID_B);
    tileA->setNeighbours(nullptr, tileB.get(), nullptr, nullptr);
    tileB->setNeighbours(tileA.get(), nullptr, nullptr, nullptr);

    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{tileA, tileB});
    StepsNs::OverlapEstimationStepClass step(defaultParameters());
    step.setDataStore(data);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    const auto& estimates = step.getOutput().value;
    ASSERT_EQ(estimates.size(), 1u);
    const auto fullTileTranslation = estimateOnFullTiles(source(cv::Rect(0, 0, TILE_WIDTH, TILE_WIDTH)),
                                                         source(cv::Rect(TILE_SHIFT, 0, TILE_WIDTH, TILE_WIDTH)),
                                                         DataNs::Direction::Right);
    if (!fullTileTranslation.has_value()) return;
    EXPECT_NEAR(estimates[0].estimate.translationBInA.x, fullTileTranslation->x, FULL_TILE_TOLERANCE);
    EXPECT_NEAR(estimates[0].estimate.translationBInA.y, fullTileTranslation->y, FULL_TILE_TOLERANCE);
}

// Ce sur quoi le step s'appuie : estimateBands() refuse les bandes dont le masque extérieur est incomplet et demande
// les tuiles entières, sur lesquelles estimate() mesure normalement.
TEST(OverlapEstimationBandPreparationTest, EstimateBandsAsksForFullTilesWhenABlackAreaCrossesTheCutEdge) {
    cv::Mat source = makeTexture();
    source(cv::Rect(0, BLACK_BAR_Y, BLACK_BAR_END_X, BLACK_BAR_HEIGHT)).setTo(cv::Scalar(0));
    const cv::Mat imageA = source(cv::Rect(0, 0, TILE_WIDTH, TILE_WIDTH));
    const cv::Mat imageB = source(cv::Rect(TILE_SHIFT, 0, TILE_WIDTH, TILE_WIDTH));
    const cv::Size tileSize(TILE_WIDTH, TILE_WIDTH);
    PhaseCorrelationNs::Parameters parameters;
    parameters.automaticRailMarginFraction = StepsNs::OVERLAP_ESTIMATION_MARGIN_FRACTION;
    const double margin =
        PhaseCorrelationNs::PreparationClass::computeRailMargin(tileSize, DataNs::Direction::Right, parameters);
    const auto rectangles = PhaseCorrelationNs::PreparationClass::nominalBandRects(DataNs::Direction::Right, tileSize,
                                                                                   TEST_OVERLAP, margin);
    const DataNs::PairContext context{DataNs::Direction::Right, TEST_OVERLAP, std::nullopt};
    OverlapEstimationNs::OverlapEstimatorClass estimator(parameters);

    EXPECT_FALSE(estimator.estimateBands({imageA(rectangles.readA), imageB(rectangles.readB), tileSize, rectangles},
                                         context).has_value());
    EXPECT_TRUE(estimator.requiresFullTiles());
    EXPECT_TRUE(estimator.estimate(imageA, imageB, context).has_value()) << estimator.getFailureReason();
    EXPECT_FALSE(estimator.requiresFullTiles());
}

// Deux tuiles voisines de tailles différentes : seule leur paire échoue, les autres estimations sont publiées.
TEST(OverlapEstimationBandPreparationTest, RequestsFullTilesWhenTheSaturationCeilingIsAmbiguous) {
    constexpr int SENSOR_CEILING_12_BIT = 4095;
    constexpr int SENSOR_CEILING_16_BIT = 65535;
    const cv::Size tileSize(TILE_WIDTH, TILE_WIDTH);
    cv::Mat tileA(tileSize, CV_16UC1, cv::Scalar(MASK_TEST_BACKGROUND_VALUE));
    const cv::Mat tileB = tileA.clone();
    const auto rectangles = PhaseCorrelationNs::PreparationClass::nominalBandRects(
        DataNs::Direction::Right, tileSize, TEST_OVERLAP, 0.0);
    tileA(rectangles.readA).setTo(cv::Scalar(SENSOR_CEILING_12_BIT));
    tileA.at<unsigned short>(0, 0) = SENSOR_CEILING_16_BIT;

    const DataNs::PairContext context{DataNs::Direction::Right, TEST_OVERLAP, std::nullopt};
    OverlapEstimationNs::OverlapEstimatorClass estimator({});
    EXPECT_FALSE(estimator.estimateBands({tileA(rectangles.readA), tileB(rectangles.readB), tileSize, rectangles},
                                         context).has_value());
    EXPECT_TRUE(estimator.requiresFullTiles());
}

TEST(OverlapEstimationStepTest, MeasuresPairsWithDifferentTileSizes) {
    Directory dir;
    const auto source = makeTexture();
    auto tileA = saveTile(dir, source, {0, 0}, TILE_ID_A);
    auto tileB = saveTile(dir, source, {1, 0}, TILE_ID_B);
    auto tileC = saveImage(dir, source(cv::Rect(0, TILE_SHIFT, TILE_WIDTH, SHORT_TILE_HEIGHT)).clone(), {0, 1},
                           TILE_ID_C);
    tileA->setNeighbours(nullptr, tileB.get(), nullptr, tileC.get());
    tileB->setNeighbours(tileA.get(), nullptr, nullptr, nullptr);
    tileC->setNeighbours(nullptr, nullptr, tileA.get(), nullptr);

    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{tileA, tileB, tileC});
    StepsNs::OverlapEstimationStepClass step(defaultParameters());
    step.setDataStore(data);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    const auto& estimates = step.getOutput().value;
    ASSERT_EQ(estimates.size(), 2u) << step.getResult().dump();
    EXPECT_EQ(estimates[0].tileIdB, TILE_ID_B);
    EXPECT_EQ(estimates[1].tileIdB, TILE_ID_C);
    EXPECT_NEAR(estimates[1].estimate.translationBInA.y, TILE_SHIFT, TRANSLATION_TOLERANCE);
}

// Un recouvrement horizontal trop petit pour donner une bande d'un pixel : les paires horizontales échouent, ce qui
// arrête le step avec un message demandant d'augmenter le recouvrement horizontal ; rien n'est publié.
TEST(OverlapEstimationStepTest, StopsWhenAnOverlapIsNotFound) {
    Directory dir;
    const auto source = makeTexture();
    auto tileA = saveTile(dir, source, {0, 0}, TILE_ID_A);
    auto tileB = saveTile(dir, source, {1, 0}, TILE_ID_B);
    auto tileC = saveTile(dir, source, {0, 1}, TILE_ID_C);
    auto tileD = saveTile(dir, source, {1, 1}, TILE_ID_D);
    tileA->setNeighbours(nullptr, tileB.get(), nullptr, tileC.get());
    tileB->setNeighbours(tileA.get(), nullptr, nullptr, tileD.get());
    tileC->setNeighbours(nullptr, tileD.get(), tileA.get(), nullptr);
    tileD->setNeighbours(tileC.get(), nullptr, tileB.get(), nullptr);

    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{tileA, tileB, tileC, tileD});
    StepsNs::OverlapEstimationInput input = defaultParameters();
    input.overlap = EMPTY_BAND_OVERLAP;     // 384 × 0,001 < 1 px
    input.verticalOverlap = TEST_OVERLAP;
    StepsNs::OverlapEstimationStepClass step(input);
    step.setDataStore(data);
    ASSERT_FALSE(step.execute()) << step.getResult().dump();

    const std::string error = step.getResult().at("error").get<std::string>();
    EXPECT_NE(error.find("augmentez le recouvrement horizontal"), std::string::npos) << error;
    EXPECT_EQ(error.find("augmentez le recouvrement vertical"), std::string::npos) << error;
    EXPECT_EQ(step.getResult().at("failures").size(), 2u);
    EXPECT_TRUE(data.get<DataNs::OverlapEstimates>("overlapEstimates").empty());
}

// Grille 2 × 2 dont les paires horizontales (A-B, C-D) n'ont pas de bande nominale : leur recouvrement n'est pas trouvé.
struct GridWithMissingHorizontalOverlaps {
    Directory dir;
    StepNs::DataStoreClass data;
    StepsNs::OverlapEstimationStepClass step;

    GridWithMissingHorizontalOverlaps() : step(missingHorizontalInput()) {
        const auto source = makeTexture();
        auto tileA = saveTile(dir, source, {0, 0}, TILE_ID_A);
        auto tileB = saveTile(dir, source, {1, 0}, TILE_ID_B);
        auto tileC = saveTile(dir, source, {0, 1}, TILE_ID_C);
        auto tileD = saveTile(dir, source, {1, 1}, TILE_ID_D);
        tileA->setNeighbours(nullptr, tileB.get(), nullptr, tileC.get());
        tileB->setNeighbours(tileA.get(), nullptr, nullptr, tileD.get());
        tileC->setNeighbours(nullptr, tileD.get(), tileA.get(), nullptr);
        tileD->setNeighbours(tileC.get(), nullptr, tileB.get(), nullptr);
        data.replace("tiles", DataNs::TileList{tileA, tileB, tileC, tileD});
        step.setDataStore(data);
    }

    static StepsNs::OverlapEstimationInput missingHorizontalInput() {
        StepsNs::OverlapEstimationInput input = defaultParameters();
        input.overlap = EMPTY_BAND_OVERLAP;
        input.verticalOverlap = TEST_OVERLAP;
        return input;
    }
};

// Les deux paires sans recouvrement ont des points saisis à la main (l'une dans l'autre sens) : le step continue,
// publie les paires mesurées et signale les paires laissées aux corrections manuelles.
TEST(OverlapEstimationStepTest, ContinuesWhenTheMissingPairsHaveManualPoints) {
    GridWithMissingHorizontalOverlaps grid;
    grid.step.setManuallyCorrectedPairs({{TILE_ID_B, TILE_ID_A}, {TILE_ID_C, TILE_ID_D}});
    ASSERT_TRUE(grid.step.execute()) << grid.step.getResult().dump();

    const auto& estimates = grid.step.getOutput().value;
    ASSERT_EQ(estimates.size(), 2u);
    for (const auto& estimate : estimates) EXPECT_EQ(estimate.direction, DataNs::Direction::Bottom);
    EXPECT_EQ(grid.step.getResult().at("failures").size(), 2u);
    EXPECT_EQ(grid.step.getResult().at("manualPairs").size(), 2u);
    EXPECT_EQ(grid.data.get<DataNs::OverlapEstimates>("overlapEstimates").size(), 2u);
}

// Une seule des deux paires a des points : l'autre arrête toujours le step, et seule elle est citée.
TEST(OverlapEstimationStepTest, StillStopsForAMissingPairWithoutManualPoints) {
    GridWithMissingHorizontalOverlaps grid;
    grid.step.setManuallyCorrectedPairs({{TILE_ID_A, TILE_ID_B}});
    ASSERT_FALSE(grid.step.execute()) << grid.step.getResult().dump();

    const std::string error = grid.step.getResult().at("error").get<std::string>();
    const std::string missingPair = "(" + std::to_string(TILE_ID_C) + "-" + std::to_string(TILE_ID_D) + ")";
    EXPECT_NE(error.find(missingPair), std::string::npos) << error;
    EXPECT_EQ(error.find(std::to_string(TILE_ID_A) + "-" + std::to_string(TILE_ID_B)), std::string::npos) << error;
}

// À la reprise, les paires non mesurées sont revérifiées avec les corrections du moment : une correction retirée
// arrête le calcul avec le même message ; des points modifiés sur les mêmes paires ne changent rien.
TEST(OverlapEstimationStepTest, RestoredResultIsRecheckedWithTheCurrentCorrections) {
    GridWithMissingHorizontalOverlaps grid;
    grid.step.setManuallyCorrectedPairs({{TILE_ID_A, TILE_ID_B}, {TILE_ID_C, TILE_ID_D}});
    ASSERT_TRUE(grid.step.execute()) << grid.step.getResult().dump();
    StepsNs::OverlapEstimationStepClass restored(GridWithMissingHorizontalOverlaps::missingHorizontalInput());
    restored.restoreResult(grid.step.getResult());

    restored.setManuallyCorrectedPairs({{TILE_ID_A, TILE_ID_B}, {TILE_ID_C, TILE_ID_D}});
    EXPECT_TRUE(restored.checkRestoredResult().empty()) << restored.getResult().dump();

    restored.setManuallyCorrectedPairs({{TILE_ID_A, TILE_ID_B}});
    const std::string error = restored.checkRestoredResult();
    const std::string missingPair = "(" + std::to_string(TILE_ID_C) + "-" + std::to_string(TILE_ID_D) + ")";
    EXPECT_NE(error.find(missingPair), std::string::npos) << error;
    EXPECT_NE(error.find("augmentez le recouvrement horizontal"), std::string::npos) << error;
    EXPECT_EQ(restored.getResult().at("error").get<std::string>(), error);
    EXPECT_EQ(restored.getResult().at("manualPairs").size(), 1U);
}

constexpr double MANUAL_POINT_X_IN_A = 10.0;    // point saisi à la main, dans la tuile 1
constexpr double MANUAL_POINT_X_IN_B = 110.0;   // le même point, dans la tuile 0
constexpr double MANUAL_POINT_Y = 20.0;

// buildPipeline donne à overlap-estimation les paires corrigées de manual-matches, sans toucher à ses paramètres
// (son checkpoint reste valide quand une correction change).
TEST(OverlapEstimationStepTest, BuildPipelineSharesManualCorrections) {
    const auto stepJson = [](const std::string& name) { return PipelineNs::createStep(name)->getConfigJson(); };
    nlohmann::json manualMatches = stepJson("manual-matches");
    for (auto& parameter : manualMatches.at("parameters"))
        if (parameter.at("name") == "corrections")
            parameter["value"] = nlohmann::json::array({{{"tileIdA", 1}, {"tileIdB", 0},
                                                         {"pointsInA", {{MANUAL_POINT_X_IN_A, MANUAL_POINT_Y}}},
                                                         {"pointsInB", {{MANUAL_POINT_X_IN_B, MANUAL_POINT_Y}}}}});
    const nlohmann::json script = {{"pipeline", {{"steps", {stepJson("import"), stepJson("overlap-estimation"),
                                                            stepJson("phase-correlation"), manualMatches}}}}};
    const nlohmann::json defaultOverlapParameters = stepJson("overlap-estimation").at("parameters");

    const PipelineNs::PipelineClass pipeline = PipelineNs::buildPipeline(script);
    const auto* overlapStep = dynamic_cast<const StepsNs::OverlapEstimationStepClass*>(pipeline.getSteps().at(1).get());
    ASSERT_NE(overlapStep, nullptr);
    const std::set<std::pair<int, int>> expected{{0, 1}};
    EXPECT_EQ(overlapStep->getManuallyCorrectedPairs(), expected);
    EXPECT_EQ(overlapStep->getConfigJson().at("parameters"), defaultOverlapParameters);
}

// Région lue à partir de la colonne MASK_TEST_EDGE_X : son bord gauche est un bord de découpe.
std::optional<PhaseCorrelationNs::OrientedPair> orientCutRegions(const cv::Mat& tileA, const cv::Mat& tileB) {
    const cv::Size tileSize = tileA.size();
    return PhaseCorrelationNs::PreparationClass::orientPair(
        tileA(cv::Rect(MASK_TEST_EDGE_X, 0, MASK_TEST_TILE_SIDE / 2, MASK_TEST_TILE_SIDE)),
        tileB(cv::Rect(0, 0, MASK_TEST_TILE_SIDE / 2, MASK_TEST_TILE_SIDE)),
        {DataNs::Direction::Right, TEST_OVERLAP, std::nullopt}, {tileSize, {MASK_TEST_EDGE_X, 0}, {0, 0}});
}

// Une zone noire reliée au bord gauche de la tuile seulement hors de la région lue : le masque de la région ne peut
// pas le savoir, et doit le signaler.
TEST(OverlapEstimationBandPreparationTest, FlagsBlackAreasReachingATileEdgeOutsideTheRead) {
    const cv::Size tileSize(MASK_TEST_TILE_SIDE, MASK_TEST_TILE_SIDE);
    cv::Mat tileA(tileSize, CV_8UC1, cv::Scalar(MASK_TEST_BACKGROUND_VALUE));
    const cv::Mat tileB(tileSize, CV_8UC1, cv::Scalar(MASK_TEST_BACKGROUND_VALUE));
    tileA(cv::Rect(0, MASK_TEST_INTERIOR_Y, MASK_TEST_INTERIOR_X, MASK_TEST_EDGE_HEIGHT)).setTo(cv::Scalar(0));

    const auto pair = orientCutRegions(tileA, tileB);
    if (!pair.has_value()) {
        ADD_FAILURE() << "expected valid oriented pair";
        return;
    }
    EXPECT_FALSE(pair->isOutsideMaskComplete);
}

// Une zone noire qui touche le bord haut de la tuile dans la région lue : le masque de la région est complet.
TEST(OverlapEstimationBandPreparationTest, MasksBlackAreasReachingATileEdgeInsideTheRead) {
    const cv::Size tileSize(MASK_TEST_TILE_SIDE, MASK_TEST_TILE_SIDE);
    cv::Mat tileA(tileSize, CV_8UC1, cv::Scalar(MASK_TEST_BACKGROUND_VALUE));
    const cv::Mat tileB(tileSize, CV_8UC1, cv::Scalar(MASK_TEST_BACKGROUND_VALUE));
    tileA(cv::Rect(MASK_TEST_INTERIOR_X, 0, MASK_TEST_INTERIOR_WIDTH, MASK_TEST_EDGE_HEIGHT)).setTo(cv::Scalar(0));

    const auto pair = orientCutRegions(tileA, tileB);
    if (!pair.has_value()) {
        ADD_FAILURE() << "expected valid oriented pair";
        return;
    }
    EXPECT_TRUE(pair->isOutsideMaskComplete);
    EXPECT_EQ(pair->outsideMaskA.at<uchar>(0, MASK_TEST_INTERIOR_X - MASK_TEST_EDGE_X), MASK_OUTSIDE_VALUE);
}

TEST(OverlapEstimationBandPreparationTest, MasksOpaqueBlackRgbaAtRealEdgesAndFlagsCutEdges) {
    constexpr int OPAQUE_ALPHA = 255;
    const cv::Size tileSize(MASK_TEST_TILE_SIDE, MASK_TEST_TILE_SIDE);
    const cv::Scalar color(MASK_TEST_BACKGROUND_VALUE, MASK_TEST_BACKGROUND_VALUE,
                           MASK_TEST_BACKGROUND_VALUE, OPAQUE_ALPHA);
    const cv::Scalar opaqueBlack(0, 0, 0, OPAQUE_ALPHA);
    cv::Mat tileA(tileSize, CV_8UC4, color);
    const cv::Mat tileB(tileSize, CV_8UC4, color);
    tileA(cv::Rect(MASK_TEST_INTERIOR_X, 0, MASK_TEST_INTERIOR_WIDTH, MASK_TEST_EDGE_HEIGHT)).setTo(opaqueBlack);
    tileA(cv::Rect(0, MASK_TEST_INTERIOR_Y, MASK_TEST_INTERIOR_X, MASK_TEST_EDGE_HEIGHT)).setTo(opaqueBlack);

    const auto regionalPair = orientCutRegions(tileA, tileB);
    if (!regionalPair.has_value()) {
        ADD_FAILURE() << "expected valid regionalPair";
        return;
    }
    EXPECT_FALSE(regionalPair->isOutsideMaskComplete);
    EXPECT_EQ(regionalPair->outsideMaskA.at<uchar>(0, MASK_TEST_INTERIOR_X - MASK_TEST_EDGE_X), MASK_OUTSIDE_VALUE);
    EXPECT_EQ(regionalPair->outsideMaskA.at<uchar>(MASK_TEST_INTERIOR_Y, 0), 0);

    const auto fullPair = PhaseCorrelationNs::PreparationClass::orientPair(
        tileA, tileB, {DataNs::Direction::Right, TEST_OVERLAP, std::nullopt});
    if (!fullPair.has_value()) {
        ADD_FAILURE() << "expected valid fullPair";
        return;
    }
    EXPECT_TRUE(fullPair->isOutsideMaskComplete);
    EXPECT_EQ(fullPair->outsideMaskA.at<uchar>(MASK_TEST_INTERIOR_Y, MASK_TEST_EDGE_X), MASK_OUTSIDE_VALUE);
}

TEST(OverlapEstimationBandPreparationTest, IgnoresArtificialReadEdgesWhenMaskingOutsidePixels) {
    const cv::Size tileSize(MASK_TEST_TILE_SIDE, MASK_TEST_TILE_SIDE);
    cv::Mat tileA(tileSize, CV_8UC1, cv::Scalar(MASK_TEST_BACKGROUND_VALUE));
    cv::Mat tileB(tileSize, CV_8UC1, cv::Scalar(MASK_TEST_BACKGROUND_VALUE));
    cv::rectangle(tileA, cv::Rect(MASK_TEST_EDGE_X, MASK_TEST_EDGE_Y, 1, MASK_TEST_EDGE_HEIGHT), cv::Scalar(0), cv::FILLED);
    cv::rectangle(tileA, cv::Rect(MASK_TEST_INTERIOR_X, MASK_TEST_INTERIOR_Y, MASK_TEST_INTERIOR_WIDTH,
                                  MASK_TEST_INTERIOR_HEIGHT),
                  cv::Scalar(0), cv::FILLED);

    const auto pair = orientCutRegions(tileA, tileB);

    if (!pair.has_value()) {
        ADD_FAILURE() << "expected valid oriented pair";
        return;
    }
    EXPECT_EQ(pair->outsideMaskA.at<uchar>(MASK_TEST_EDGE_Y, 0), 0);
    // Ce trait noir est sur le bord de découpe : la région seule ne dit pas s'il rejoint un bord réel de la tuile.
    EXPECT_FALSE(pair->isOutsideMaskComplete);
    EXPECT_EQ(pair->outsideMaskA.at<uchar>(MASK_TEST_INTERIOR_Y, MASK_TEST_INTERIOR_X - MASK_TEST_EDGE_X),
              MASK_OUTSIDE_VALUE);
}

// Grille 2×2 : quatre paires voisines (deux à droite, deux en dessous), toutes doivent être estimées.
TEST(OverlapEstimationStepTest, Produces4EstimatesForA2x2Grid) {
    Directory dir;
    const auto source = makeTexture();
    auto tileA = saveTile(dir, source, {0, 0}, TILE_ID_A);
    auto tileB = saveTile(dir, source, {1, 0}, TILE_ID_B);
    auto tileC = saveTile(dir, source, {0, 1}, TILE_ID_C);
    auto tileD = saveTile(dir, source, {1, 1}, TILE_ID_D);
    tileA->setNeighbours(nullptr, tileB.get(), nullptr, tileC.get());
    tileB->setNeighbours(tileA.get(), nullptr, nullptr, tileD.get());
    tileC->setNeighbours(nullptr, tileD.get(), tileA.get(), nullptr);
    tileD->setNeighbours(tileC.get(), nullptr, tileB.get(), nullptr);

    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{tileA, tileB, tileC, tileD});

    StepsNs::OverlapEstimationStepClass step(defaultParameters());
    step.setDataStore(data);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    // 4 arêtes dans une grille 2×2 : A-B, A-C, B-D, C-D → 4 paires Right/Bottom.
    const auto& estimates = step.getOutput().value;
    EXPECT_EQ(estimates.size(), 4u);
    EXPECT_EQ(step.getResult().at("pairs").get<std::size_t>(), 4u);
    EXPECT_TRUE(step.getResult().at("failures").empty());

    // Chaque zone commune doit avoir la même taille dans les deux tuiles de la paire.
    for (const auto& estimate : estimates) {
        EXPECT_EQ(estimate.commonAreaInA.size(), estimate.commonAreaInB.size());
        EXPECT_FALSE(estimate.commonAreaInA.empty());
    }
}

// La configuration par défaut doit pouvoir être lue par importConfig (aller-retour JSON).
TEST(OverlapEstimationStepTest, ConfigRoundTrip) {
    StepsNs::OverlapEstimationStepClass step;
    const auto exported = step.getConfigJson();
    // importConfig ne doit pas lever d'exception.
    EXPECT_NO_THROW(step.importConfig(exported));
    EXPECT_EQ(step.getConfigJson().at("name").get<std::string>(), "overlap-estimation");
}

// La sortie est bien enregistrée sous la clé "overlapEstimates" de type "OverlapEstimates".
TEST(OverlapEstimationStepTest, OutputKeyAndType) {
    StepsNs::OverlapEstimationStepClass step;
    EXPECT_EQ(step.getOutput().key, "overlapEstimates");
    EXPECT_EQ(step.getOutput().type, "OverlapEstimates");
}

// --- Branchement de overlapEstimates sur les steps d'appariement ---

constexpr float WRONG_NOMINAL_OVERLAP = 0.5f;   // recouvrement nominal faux : le vrai est de 20 %

// Une paire horizontale A | B, et une estimation de overlap-estimation donnant la translation de B dans A.
DataNs::TileList makeHorizontalPair(const Directory& dir, const cv::Mat& source) {
    auto tileA = saveTile(dir, source, {0, 0}, TILE_ID_A);
    auto tileB = saveTile(dir, source, {1, 0}, TILE_ID_B);
    tileA->setNeighbours(nullptr, tileB.get(), nullptr, nullptr);
    tileB->setNeighbours(tileA.get(), nullptr, nullptr, nullptr);
    return {tileA, tileB};
}

DataNs::OverlapEstimates makeEstimate(cv::Point2d translationBInA) {
    DataNs::PairOverlapEstimate pairEstimate;
    pairEstimate.tileIdA = TILE_ID_A;
    pairEstimate.tileIdB = TILE_ID_B;
    pairEstimate.direction = DataNs::Direction::Right;
    pairEstimate.estimate.translationBInA = translationBInA;
    return {pairEstimate};
}

// Avec un recouvrement nominal faux, la corrélation de phase retrouve la bonne translation grâce à overlapEstimates.
TEST(OverlapEstimatesConsumptionTest, PhaseCorrelationStartsFromTheEstimatedTranslation) {
    Directory dir;
    StepNs::DataStoreClass data;
    data.replace("tiles", makeHorizontalPair(dir, makeTexture()));
    data.replace("overlapEstimates", makeEstimate(cv::Point2d(TILE_SHIFT, 0)));
    StepsNs::PhaseCorrelationInput input;
    input.overlap = WRONG_NOMINAL_OVERLAP;
    StepsNs::PhaseCorrelationStepClass step(input);
    step.setDataStore(data);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const auto& matches = data.get<std::vector<DataNs::PairMatches>>("matches");
    ASSERT_EQ(matches.size(), 1u);
    EXPECT_NEAR(matches[0].featureMatches.translationX, TILE_SHIFT, TRANSLATION_TOLERANCE);
}

// SIFT prend la zone commune donnée par overlapEstimates : une estimation qui n'en laisse aucune fait échouer la paire.
TEST(OverlapEstimatesConsumptionTest, SiftUsesTheEstimatedCommonArea) {
    Directory dir;
    StepNs::DataStoreClass data;
    data.replace("tiles", makeHorizontalPair(dir, makeTexture()));
    data.replace("overlapEstimates", makeEstimate(cv::Point2d(TILE_WIDTH + TILE_SHIFT, 0)));   // aucune zone commune
    StepsNs::SiftStepClass step;
    step.setDataStore(data);

    EXPECT_FALSE(step.execute());
    EXPECT_NE(step.getResult().dump().find("no common region"), std::string::npos) << step.getResult().dump();
}

}   // namespace

// Appariement : aucune paire mesurée n'arrête le step que si manual-matches ne fournit aucune paire.
TEST(OverlapEstimatesConsumptionTest, EmptyMatchesContinueOnlyWithManualPairs) {
    Directory dir;
    const DataNs::TileList tiles = makeHorizontalPair(dir, makeTexture());
    StepsNs::PhaseCorrelationInput input;
    input.overlap = EMPTY_BAND_OVERLAP;   // bande nominale vide : la paire n'est pas mesurable
    input.overlapCalibration = false;

    StepNs::DataStoreClass withoutCorrection;
    withoutCorrection.replace("tiles", tiles);
    StepsNs::PhaseCorrelationStepClass failing(input);
    failing.setDataStore(withoutCorrection);
    EXPECT_FALSE(failing.execute()) << failing.getResult().dump();
    EXPECT_EQ(failing.getResult().at("error").get<std::string>(), "no pair could be measured");

    StepNs::DataStoreClass withCorrection;
    withCorrection.replace("tiles", tiles);
    StepsNs::PhaseCorrelationStepClass continuing(input);
    continuing.setManuallyCorrectedPairs({{TILE_ID_A, TILE_ID_B}});
    continuing.setDataStore(withCorrection);
    ASSERT_TRUE(continuing.execute()) << continuing.getResult().dump();
    EXPECT_TRUE(withCorrection.get<std::vector<DataNs::PairMatches>>("matches").empty());
    EXPECT_TRUE(continuing.checkRestoredResult().empty());

    continuing.setManuallyCorrectedPairs({});   // correction retirée depuis : la reprise s'arrête
    EXPECT_EQ(continuing.checkRestoredResult(), "no pair could be measured");
}

// allowMissingOverlaps = true : publie les paires mesurées, garde les échecs dans result["failures"], et ne bloque
// ni execute() ni checkRestoredResult(). Sans cette clé dans un ancien JSON, le défaut reste false.
TEST(OverlapEstimationStepTest, AllowsMissingOverlapsWhenFlagIsEnabled) {
    GridWithMissingHorizontalOverlaps grid;
    StepsNs::OverlapEstimationInput tolerantInput = GridWithMissingHorizontalOverlaps::missingHorizontalInput();
    tolerantInput.allowMissingOverlaps = true;

    StepsNs::OverlapEstimationStepClass tolerantStep(tolerantInput);
    tolerantStep.setDataStore(grid.data);
    ASSERT_TRUE(tolerantStep.execute()) << tolerantStep.getResult().dump();

    const auto& estimates = tolerantStep.getOutput().value;
    ASSERT_EQ(estimates.size(), 2u);
    for (const auto& estimate : estimates) EXPECT_EQ(estimate.direction, DataNs::Direction::Bottom);
    EXPECT_EQ(tolerantStep.getResult().at("failures").size(), 2u);
    EXPECT_EQ(grid.data.get<DataNs::OverlapEstimates>("overlapEstimates").size(), 2u);
    EXPECT_TRUE(tolerantStep.checkRestoredResult().empty());

    // Rétrocompatibilité : un script sans le paramètre allowMissingOverlaps garde false (bloquant).
    StepsNs::OverlapEstimationStepClass legacyStep(GridWithMissingHorizontalOverlaps::missingHorizontalInput());
    legacyStep.importConfig({{"name", "overlap-estimation"},
                             {"parameters", {{{"valueType", "float"}, {"name", "overlap"}, {"value", EMPTY_BAND_OVERLAP}},
                                             {{"valueType", "float"}, {"name", "verticalOverlap"}, {"value", TEST_OVERLAP}}}}});
    legacyStep.setDataStore(grid.data);
    EXPECT_FALSE(legacyStep.execute());
    EXPECT_NE(legacyStep.getResult().at("error").get<std::string>().find("augmentez le recouvrement horizontal"),
              std::string::npos);
}
