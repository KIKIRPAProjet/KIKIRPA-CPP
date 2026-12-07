// tests/steps/test_overlap_estimation_step.cpp
// Tests unitaires pour OverlapEstimationStepClass (steps/overlap_estimation_step.h).
// GoogleTest, ctest -L unit : sans DataStore, paramètres invalides, paires horizontale et verticale,
// grille 2×2, paire sans recouvrement estimable.

#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/preparation.h"
#include "core/data/algorithm_types.h"
#include "core/io/pyramidal_tiff_writer.h"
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

#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {

// Constantes du banc de test
constexpr int TILE_WIDTH  = 384;
constexpr int TILE_SHIFT  = 307;   // 384 × (1 − 0.2) = 307 px → recouvrement nominal 20 %
constexpr int TEXTURE_SIZE = TILE_SHIFT + TILE_WIDTH;
constexpr int TEXTURE_SEED = 42;
constexpr int TEXTURE_MIN = 20;
constexpr int TEXTURE_MAX = 220;
constexpr double TEXTURE_SIGMA = 1.0;
constexpr double DEPTH_SCALE = 257.0;
constexpr float TEST_OVERLAP = 0.2f;
constexpr float TRANSLATION_TOLERANCE = 2.f;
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

// Enregistre une tuile découpée dans source à la cellule (col, row), et renvoie son handle.
std::shared_ptr<DataNs::TileClass> saveTile(const Directory& dir, const cv::Mat& source,
                                             cv::Point cell, int tileId) {
    const auto file = dir.path / ("img_C" + std::to_string(cell.x) + "_R" + std::to_string(cell.y) + ".tif");
    const cv::Mat image = source(cv::Rect(cell.x * TILE_SHIFT, cell.y * TILE_SHIFT, TILE_WIDTH, TILE_WIDTH)).clone();
    require(cv::imwrite(file.string(), image), "write tile fixture");
    const auto pyramid = dir.path / ("cache_" + file.filename().string());
    std::string errorMessage;
    require(IONs::createPyramidalTiledTiff(image, pyramid, errorMessage), "write tile cache: " + errorMessage);
    return std::make_shared<DataNs::TileClass>(tileId, file, pyramid, image.cols, image.rows, image.type());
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
    PhaseCorrelationNs::Parameters parameters;
    parameters.automaticRailMarginFraction = StepsNs::OVERLAP_ESTIMATION_MARGIN_FRACTION;
    OverlapEstimationNs::OverlapEstimatorClass fullTileEstimator(parameters);
    const cv::Mat imageA = source(cv::Rect(0, 0, TILE_WIDTH, TILE_WIDTH));
    const cv::Mat imageB = source(cv::Rect(TILE_SHIFT, 0, TILE_WIDTH, TILE_WIDTH));
    const auto fullTileEstimate = fullTileEstimator.estimate(
        imageA, imageB, {DataNs::Direction::Right, TEST_OVERLAP, std::nullopt});
    ASSERT_TRUE(fullTileEstimate) << fullTileEstimator.getFailureReason();
    EXPECT_NEAR(estimates[0].estimate.translationBInA.x, fullTileEstimate->translationBInA.x, 0.1);
    EXPECT_NEAR(estimates[0].estimate.translationBInA.y, fullTileEstimate->translationBInA.y, 0.1);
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
    PhaseCorrelationNs::Parameters parameters;
    parameters.automaticRailMarginFraction = StepsNs::OVERLAP_ESTIMATION_MARGIN_FRACTION;
    OverlapEstimationNs::OverlapEstimatorClass fullTileEstimator(parameters);
    const cv::Mat imageA = source(cv::Rect(0, 0, TILE_WIDTH, TILE_WIDTH));
    const cv::Mat imageB = source(cv::Rect(0, TILE_SHIFT, TILE_WIDTH, TILE_WIDTH));
    const auto fullTileEstimate = fullTileEstimator.estimate(
        imageA, imageB, {DataNs::Direction::Bottom, TEST_OVERLAP, std::nullopt});
    ASSERT_TRUE(fullTileEstimate) << fullTileEstimator.getFailureReason();
    EXPECT_NEAR(estimates[0].estimate.translationBInA.x, fullTileEstimate->translationBInA.x, 0.1);
    EXPECT_NEAR(estimates[0].estimate.translationBInA.y, fullTileEstimate->translationBInA.y, 0.1);
}

TEST(OverlapEstimationBandPreparationTest, IgnoresArtificialReadEdgesWhenMaskingOutsidePixels) {
    const cv::Size tileSize(64, 64);
    cv::Mat tileA(tileSize, CV_8UC1, cv::Scalar(100));
    cv::Mat tileB(tileSize, CV_8UC1, cv::Scalar(100));
    cv::rectangle(tileA, cv::Rect(16, 10, 1, 10), cv::Scalar(0), cv::FILLED);
    cv::rectangle(tileA, cv::Rect(32, 50, 5, 14), cv::Scalar(0), cv::FILLED);

    const auto pair = PhaseCorrelationNs::PreparationClass::orientPair(
        tileA(cv::Rect(16, 0, 32, 64)), tileB(cv::Rect(0, 0, 32, 64)),
        {DataNs::Direction::Right, TEST_OVERLAP, std::nullopt}, tileSize, {16, 0}, {0, 0});

    ASSERT_TRUE(pair);
    EXPECT_EQ(pair->outsideMaskA.at<uchar>(10, 0), 0);
    EXPECT_EQ(pair->outsideMaskA.at<uchar>(50, 16), 255);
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
