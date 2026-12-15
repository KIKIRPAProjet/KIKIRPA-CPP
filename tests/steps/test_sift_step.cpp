#include "algorithms/stitching/match_refinement.h"
#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "algorithms/stitching/robust_normalization.h"
#include "algorithms/stitching/sift/sift_matcher.h"
#include "core/data/algorithm_types.h"
#include "core/data/artwork_mask.h"
#include "core/step/data_store.h"
#include "steps/matching_step_utils.h"
#include "steps/overlap_estimation_step.h"
#include "steps/sift_step.h"
#include "core/pipeline/pipeline_builder.h"
#include <cstddef>
#include <gtest/gtest.h>
#include "steps/import_step.h"
#include "core/pipeline/pipeline.h"
#include "core/data/tile.h"
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core.hpp>
#include <memory>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>
#include <utility>

using Json = nlohmann::json;

namespace {
constexpr int INLIER_RATIO_DENOMINATOR = 5;
constexpr int TEXTURE_MINIMUM = 30;
constexpr int TEXTURE_SIZE = 576;
constexpr int TEXTURE_SEED = 2026;
constexpr int TEXTURE_MAXIMUM = 230;
constexpr double TEXTURE_SIGMA = 0.6;
constexpr double DEPTH_SCALE = 257.0;
constexpr float TEST_OVERLAP = 0.5f;
constexpr int MAXIMUM_FEATURES = 1000;
constexpr int TILE_WIDTH = 384;
constexpr int TILE_SHIFT = 192;
constexpr float EXPECTED_SHIFT = 192.f;
constexpr float TRANSLATION_TOLERANCE = 2.f;
constexpr int TILE_ID_A = 10;
constexpr int TILE_ID_B = 20;
constexpr int TILE_ID_C = 30;
constexpr int TILE_ID_D = 40;
constexpr unsigned long long OVERFLOW_COUNT = 4294967296ULL;
constexpr int EXCESSIVE_MATCH_COUNT = 1001;
constexpr double FRACTIONAL_FEATURE_COUNT = 4.5;
constexpr int BLANK_PIXEL = 100;
constexpr int MIN_MATCHES_PARAMETER_INDEX = 5;
constexpr int PARAMETER_COUNT = 8;

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

void runStep(StepsNs::SiftStepClass& step, const std::string& context) {
    const bool ok = step.execute();
    require(ok, context + ": " + step.getResult().dump());
}

struct Directory {
    std::filesystem::path path;
    Directory() {
        const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() / ("sift-step-" + std::to_string(stamp));
        require(std::filesystem::create_directory(path), "create isolated test directory");
    }
    ~Directory() { std::error_code error; std::filesystem::remove_all(path, error); }
};

cv::Mat texture(int depth = CV_8U, bool color = false) {
    cv::Mat source(TEXTURE_SIZE, TEXTURE_SIZE, CV_8UC1);
    cv::RNG random(TEXTURE_SEED);
    random.fill(source, cv::RNG::UNIFORM, TEXTURE_MINIMUM, TEXTURE_MAXIMUM);
    cv::GaussianBlur(source, source, cv::Size(3, 3), TEXTURE_SIGMA);
    if (color) cv::cvtColor(source, source, cv::COLOR_GRAY2BGR);
    if (depth == CV_16U) source.convertTo(source, CV_16U, DEPTH_SCALE);
    return source;
}

std::shared_ptr<DataNs::TileClass> saveTile(const Directory& dir, const cv::Mat& source, cv::Point cell, int id) {
    const auto file = dir.path / ("img_C" + std::to_string(cell.x) + "_R" + std::to_string(cell.y) + ".tif");
    const cv::Mat image = source(cv::Rect(cell.x * TILE_SHIFT, cell.y * TILE_SHIFT, TILE_WIDTH, TILE_WIDTH)).clone();
    require(cv::imwrite(file.string(), image), "write TIFF fixture");
    return std::make_shared<DataNs::TileClass>(id, file, std::filesystem::path{}, image.cols, image.rows, image.type());
}

StepsNs::SiftInput parameters() {
    StepsNs::SiftInput input;
    input.overlap = TEST_OVERLAP;
    input.maxFeatures = MAXIMUM_FEATURES;
    input.claheClipLimit = 0.0;
    return input;
}

void checkTranslation(const DataNs::PairMatches& pair, float dx, float dy) {
    const auto& m = pair.featureMatches;
    require(m.pointsInA.size() >= 4 && m.pointsInA.size() == m.pointsInB.size() &&
            m.pointsInA.size() == m.confidenceScores.size(), "complete correspondence vectors");
    require(std::abs(m.translationX - dx) < TRANSLATION_TOLERANCE && std::abs(m.translationY - dy) < TRANSLATION_TOLERANCE, "translation in original tile coordinates");
    size_t correct = 0;
    for (size_t i = 0; i < m.pointsInA.size(); ++i) {
        const auto delta = m.pointsInA[i] - m.pointsInB[i];
        if (std::abs(delta.x - dx) < TRANSLATION_TOLERANCE && std::abs(delta.y - dy) < TRANSLATION_TOLERANCE) ++correct;
        require(std::isfinite(m.confidenceScores[i]) && m.confidenceScores[i] >= 0.f && m.confidenceScores[i] <= 1.f, "valid SIFT score");
    }
    require(correct * INLIER_RATIO_DENOMINATOR >= m.pointsInA.size() * 4, "at least 80% geometrically correct correspondences");
}

void horizontalAndPixelFormats() {
    for (const int depth : {CV_8U, CV_16U}) for (const bool color : {false, true}) {
        Directory dir;
        const auto source = texture(depth, color);
        auto a = saveTile(dir, source, {0, 0}, TILE_ID_A), b = saveTile(dir, source, {1, 0}, TILE_ID_B);
        a->setNeighbours(nullptr, b.get(), nullptr, nullptr);
        b->setNeighbours(a.get(), nullptr, nullptr, nullptr);
        StepNs::DataStoreClass data;
        data.replace("tiles", DataNs::TileList{b, a});
        StepsNs::SiftStepClass step(parameters());
        step.setDataStore(data);
        runStep(step, "horizontal pair");
        const auto& pairs = data.get<std::vector<DataNs::PairMatches>>("matches");
        require(pairs.size() == 1 && pairs[0].tileIdA == TILE_ID_A && pairs[0].tileIdB == TILE_ID_B, "original tile ids");
        require(pairs[0].direction == DataNs::Direction::Right, "horizontal direction");
        checkTranslation(pairs[0], EXPECTED_SHIFT, 0.f);
        const Json serialized = step.getOutput();
        const Json decoded = Json::parse(serialized.dump());
        require(decoded.size() == 3 && decoded.at("key") == "matches" && decoded.at("type") == "PairMatches",
                "key/value/type envelope");
        const auto& first = decoded.at("value").at(0);
        require(first.at("tileIdA") == TILE_ID_A && first.at("tileIdB") == TILE_ID_B && first.at("direction") == "right", "pair identity JSON");
        require(first.at("matches").at("pointsInA").at(0).size() == 2, "JSON point coordinate pairs");
        require(step.getResult().at("pairs") == 1 && step.getResult().at("failures").empty() &&
                step.getResult().dump().find("pointsInA") == std::string::npos && !step.getResult().contains("value"),
                "result contains summary only");
    }
}

void verticalAndGrid() {
    Directory dir;
    const auto source = texture();
    auto a = saveTile(dir, source, {0, 0}, TILE_ID_A), b = saveTile(dir, source, {1, 0}, TILE_ID_B);
    auto c = saveTile(dir, source, {0, 1}, TILE_ID_C), d = saveTile(dir, source, {1, 1}, TILE_ID_D);
    a->setNeighbours(nullptr, b.get(), nullptr, c.get());
    b->setNeighbours(a.get(), nullptr, nullptr, d.get());
    c->setNeighbours(nullptr, d.get(), a.get(), nullptr);
    d->setNeighbours(c.get(), nullptr, b.get(), nullptr);
    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{d, b, a, c});
    StepsNs::SiftStepClass step(parameters());
    step.setDataStore(data);
    runStep(step, "grid");
    require(step.getOutput().value.size() == 4, "four unique grid pairs");
    std::set<std::pair<int, int>> seen;
    for (const auto& pair : step.getOutput().value) {
        require(seen.emplace(pair.tileIdA, pair.tileIdB).second, "no duplicate pair");
        const bool horizontal = pair.direction == DataNs::Direction::Right;
        checkTranslation(pair, horizontal ? EXPECTED_SHIFT : 0.f, horizontal ? 0.f : EXPECTED_SHIFT);
    }
}

void invalidInputs() {
    StepsNs::SiftStepClass step(parameters());
    require(!step.execute(), "unattached StepNs::DataStoreClass");
    StepNs::DataStoreClass data;
    step.setDataStore(data);
    require(!step.execute(), "missing tiles");
    data.replace("tiles", 3);
    require(!step.execute(), "wrong input type");
    auto a = std::make_shared<DataNs::TileClass>(1, "not-read.tif", "", TILE_WIDTH, TILE_WIDTH, CV_8UC1);
    auto b = std::make_shared<DataNs::TileClass>(2, "not-read.tif", "", TILE_WIDTH, TILE_WIDTH, CV_8UC1);
    data.replace("tiles", DataNs::TileList{a, nullptr});
    require(!step.execute(), "null tile");
    data.replace("tiles", DataNs::TileList{a, a});
    require(!step.execute(), "duplicate tile");
    auto duplicate = std::make_shared<DataNs::TileClass>(1, "not-read.tif", "", TILE_WIDTH, TILE_WIDTH, CV_8UC1);
    data.replace("tiles", DataNs::TileList{a, duplicate});
    require(!step.execute(), "duplicate ids");
    data.replace("tiles", DataNs::TileList{a, b});
    require(!step.execute(), "no neighbors");
    a->setNeighbours(nullptr, a.get(), nullptr, nullptr);
    require(!step.execute(), "self neighbor");
    a->setNeighbours(nullptr, duplicate.get(), nullptr, nullptr);
    require(!step.execute(), "neighbor outside DataNs::TileList");
    a->setNeighbours(nullptr, b.get(), nullptr, b.get());
    require(!step.execute(), "same neighbor as right and bottom");
    a->setNeighbours(nullptr, b.get(), nullptr, nullptr);
    require(!step.execute(), "unreadable file");
    require(step.getOutput().value.empty() && data.get<std::vector<DataNs::PairMatches>>("matches").empty(), "no stale result");
}

void expectInvalidConfig(StepsNs::SiftStepClass& step, const Json& config) {
    bool rejected = false;
    try {
        step.importConfig(config);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected, "invalid configuration must be rejected");
}

void checkInvalidSchema(StepsNs::SiftStepClass& step, const Json& original) {
    Json cfg = original;
    cfg["parameters"][1]["value"] = FRACTIONAL_FEATURE_COUNT;
    expectInvalidConfig(step, cfg);
    cfg = original;
    cfg["parameters"].push_back(cfg["parameters"][0]);
    expectInvalidConfig(step, cfg);
    cfg = original;
    cfg["parameters"][1]["valueType"] = "float";
    expectInvalidConfig(step, cfg);
    cfg = original;
    cfg["parameters"][1]["name"] = "max_features";
    expectInvalidConfig(step, cfg);
    StepsNs::SiftStepClass defaults;
    defaults.importConfig({{"name", "sift"}, {"parameters", {{{"valueType", "int"}, {"name", "maxFeatures"}, {"value", MAXIMUM_FEATURES}}}}});
    require(defaults.getConfigJson()["parameters"].size() == PARAMETER_COUNT, "missing parameters retain defaults");
}

void invalidOptions() {
    StepsNs::SiftStepClass step(parameters());
    StepNs::DataStoreClass data;
    step.setDataStore(data);
    const Json original = step.getConfigJson();
    const std::vector<std::pair<int, Json>> invalid = {
        {0, 0}, {0, 1}, {1, 0}, {1, OVERFLOW_COUNT}, {2, 0}, {2, 1},
        {3, -1}, {4, -1}, {MIN_MATCHES_PARAMETER_INDEX, 3}, {MIN_MATCHES_PARAMETER_INDEX, EXCESSIVE_MATCH_COUNT}
    };
    for (const auto& change : invalid) {
        Json cfg = original;
        cfg["parameters"][change.first]["value"] = change.second;
        step.importConfig(cfg);
        require(!step.execute() && step.getResult().contains("error"), "reject invalid domain value");
        const auto name = cfg.at("parameters").at(change.first).at("name").get<std::string>();
        require(step.getResult().at("error").get<std::string>().find(name) != std::string::npos,
                "invalid parameter named in diagnostic");
    }
    checkInvalidSchema(step, original);
}

void failureAndRetry() {
    Directory dir;
    const auto source = texture();
    auto a = saveTile(dir, source, {0, 0}, TILE_ID_A), b = saveTile(dir, source, {1, 0}, TILE_ID_B);
    a->setNeighbours(nullptr, b.get(), nullptr, nullptr);
    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{a, b});
    StepsNs::SiftStepClass step(parameters());
    step.setDataStore(data);
    require(step.execute(), "initial success");
    auto missing = std::make_shared<DataNs::TileClass>(TILE_ID_C, dir.path / "absent.tif", "", TILE_WIDTH, TILE_WIDTH, CV_8UC1);
    b->setNeighbours(nullptr, missing.get(), nullptr, nullptr);
    data.replace("tiles", DataNs::TileList{a, b, missing});
    require(step.execute(), "later failed pair preserves earlier success");
    require(step.getResult().at("pairs") == 1 && step.getResult().at("failures").size() == 1 &&
            step.getResult().at("failures").at(0).at("idB") == TILE_ID_C, "failed pair identified");
    require(step.getOutput().value.size() == 1 && data.get<std::vector<DataNs::PairMatches>>("matches").size() == 1,
            "successful pair published");
    b->setNeighbours(nullptr, nullptr, nullptr, nullptr);
    data.replace("tiles", DataNs::TileList{a, b});
    require(step.execute() && !step.getResult().contains("error"), "clean retry");
    cv::Mat uniform(TILE_WIDTH, TILE_WIDTH, CV_8UC1, cv::Scalar(BLANK_PIXEL));
    require(cv::imwrite(a->getSource().string(), uniform) && cv::imwrite(b->getSource().string(), uniform), "write featureless fixtures");
    require(!step.execute() && step.getOutput().value.empty() && step.getResult()["failures"].size() == 1 &&
            step.getResult().contains("error") && data.get<std::vector<DataNs::PairMatches>>("matches").empty(),
            "all failed pairs clear stale results");
}

void importPipeline() {
    Directory dir;
    const auto source = texture(CV_16U);
    saveTile(dir, source, {0, 0}, TILE_ID_A);
    saveTile(dir, source, {1, 0}, TILE_ID_B);
    PipelineNs::PipelineClass pipeline;
    pipeline.addStep(std::make_unique<StepsNs::ImportStepClass>(StepsNs::ImportInput{dir.path.string()}));
    pipeline.addStep(std::make_unique<StepsNs::SiftStepClass>(parameters()));
    require(pipeline.run(), "real StepsNs::ImportStepClass -> StepsNs::SiftStepClass pipeline");
    const auto& pairs = pipeline.getDataStore().get<std::vector<DataNs::PairMatches>>("matches");
    require(pairs.size() == 1 && pairs[0].tileIdA == 0 && pairs[0].tileIdB == 1, "import ids consumed");
    checkTranslation(pairs[0], EXPECTED_SHIFT, 0.f);
}
} // namespace

TEST(SiftStepTest, HorizontalFormatsAndSerialization) { horizontalAndPixelFormats(); }
TEST(SiftStepTest, VerticalAndGrid) { verticalAndGrid(); }
TEST(SiftStepTest, InvalidInputs) { invalidInputs(); }
TEST(SiftStepTest, InvalidParameters) { invalidOptions(); }
TEST(SiftStepTest, PartialFailureAndRetry) { failureAndRetry(); }
TEST(SiftStepTest, ImportPipeline) { importPipeline(); }
TEST(SiftStepTest, JsonRegistryAndRoundTrip) {
    const Json script = {{"pipeline", {{"steps", Json::array({Json{{"name", "import"}}, Json{{"name", "sift"},
        {"parameters", {{{"valueType", "int"}, {"name", "maxFeatures"}, {"value", MAXIMUM_FEATURES}}}}}})}}}};
    const auto pipeline = PipelineNs::buildPipeline(script);
    ASSERT_EQ(pipeline.getSteps().size(), 2);
    EXPECT_NE(dynamic_cast<StepsNs::SiftStepClass*>(pipeline.getSteps()[1].get()), nullptr);
    EXPECT_EQ(pipeline.getSteps()[1]->getConfigJson()["parameters"].size(), PARAMETER_COUNT);
    EXPECT_EQ(PipelineNs::buildPipeline(pipeline.exportConfig()).exportConfig(), pipeline.exportConfig());
}

namespace {

void expectIdenticalPairs(const std::vector<DataNs::PairMatches>& expected,
                          const std::vector<DataNs::PairMatches>& actual) {
    ASSERT_EQ(expected.size(), 4U);
    ASSERT_EQ(actual.size(), expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        EXPECT_EQ(actual[index].tileIdA, expected[index].tileIdA);
        EXPECT_EQ(actual[index].tileIdB, expected[index].tileIdB);
        EXPECT_FLOAT_EQ(actual[index].featureMatches.translationX, expected[index].featureMatches.translationX);
        EXPECT_FLOAT_EQ(actual[index].featureMatches.translationY, expected[index].featureMatches.translationY);
        EXPECT_EQ(actual[index].featureMatches.pointsInA, expected[index].featureMatches.pointsInA);
        EXPECT_EQ(actual[index].featureMatches.pointsInB, expected[index].featureMatches.pointsInB);
    }
}

}   // namespace

TEST(SiftStepTest, RegionReadingWithOverlapEstimatesGivesIdenticalTranslations) {
    Directory dir;
    const auto source = texture(CV_16U, true);
    for (int row = 0; row < 2; ++row)
        for (int col = 0; col < 2; ++col) saveTile(dir, source, {col, row}, row * 2 + col);

    StepsNs::ImportInput importInput;
    importInput.path = dir.path.string();
    importInput.cacheDirectory = (dir.path / "cache").string();

    PipelineNs::PipelineClass withoutEstimate;
    withoutEstimate.addStep(std::make_unique<StepsNs::ImportStepClass>(importInput));
    withoutEstimate.addStep(std::make_unique<StepsNs::SiftStepClass>(parameters()));
    ASSERT_TRUE(withoutEstimate.run());

    StepsNs::OverlapEstimationInput overlapInput;
    overlapInput.overlap = TEST_OVERLAP;
    PipelineNs::PipelineClass withEstimate;
    withEstimate.addStep(std::make_unique<StepsNs::ImportStepClass>(importInput));
    withEstimate.addStep(std::make_unique<StepsNs::OverlapEstimationStepClass>(overlapInput));
    withEstimate.addStep(std::make_unique<StepsNs::SiftStepClass>(parameters()));
    ASSERT_TRUE(withEstimate.run());

    EXPECT_EQ(withEstimate.getSteps()[2]->getResult().at("directRegionPairs"), 4U);
    expectIdenticalPairs(withoutEstimate.getDataStore().get<std::vector<DataNs::PairMatches>>("matches"),
                         withEstimate.getDataStore().get<std::vector<DataNs::PairMatches>>("matches"));
    EXPECT_EQ(withEstimate.getSteps()[2]->getResult().at("removedMatches"), 0U);
}

TEST(SiftStepTest, RebuildsEstimatedCropFromDecodedDimensionsOnFallback) {
    constexpr int STALE_WIDTH = TILE_WIDTH + 64;
    Directory dir;
    const auto source = texture();
    const auto pathA = dir.path / "stale_dimensions.png";
    const cv::Mat imageA = source(cv::Rect(0, 0, TILE_WIDTH, TILE_WIDTH));
    ASSERT_TRUE(cv::imwrite(pathA.string(), imageA));

    const auto tileA = std::make_shared<DataNs::TileClass>(
        TILE_ID_A, pathA, std::filesystem::path{}, STALE_WIDTH, TILE_WIDTH, imageA.type());
    const auto tileB = saveTile(dir, source, {1, 0}, TILE_ID_B);
    tileA->setNeighbours(nullptr, tileB.get(), nullptr, nullptr);

    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{tileA, tileB});
    data.replace("overlapEstimates", DataNs::OverlapEstimates{{
        TILE_ID_A, TILE_ID_B, DataNs::Direction::Right, {{EXPECTED_SHIFT, 0.0}, TEST_OVERLAP, 1.0}, {}, {}
    }});
    StepsNs::SiftStepClass sift(parameters());
    sift.setDataStore(data);
    ASSERT_TRUE(sift.execute()) << sift.getResult().dump();
    ASSERT_EQ(sift.getOutput().value.size(), 1U);
    EXPECT_EQ(sift.getResult().at("directRegionPairs"), 0U);
    checkTranslation(sift.getOutput().value.front(), EXPECTED_SHIFT, 0.f);
}

TEST(SiftStepTest, RobustNormalizationIgnoresHotPixelAndBlackBorder) {
    constexpr int IMAGE_SIDE = 256;
    constexpr int BORDER_WIDTH = 24;
    constexpr int ARTWORK_LOW = 2000;
    constexpr int ARTWORK_HIGH = 6000;
    constexpr int HOT_PIXEL_VALUE = 65535;
    constexpr int INTERIOR_SHADOW_POS = 128;
    constexpr int MIN_DYNAMIC_RANGE = 200;
    constexpr uchar MASK_ACTIVE = 255;

    cv::Mat image(IMAGE_SIDE, IMAGE_SIDE, CV_16UC1, cv::Scalar(0));
    cv::RNG random(TEXTURE_SEED);
    cv::Mat interior = image(cv::Rect(BORDER_WIDTH, BORDER_WIDTH,
                                      IMAGE_SIDE - 2 * BORDER_WIDTH, IMAGE_SIDE - 2 * BORDER_WIDTH));
    random.fill(interior, cv::RNG::UNIFORM, ARTWORK_LOW, ARTWORK_HIGH);
    image.at<std::uint16_t>(INTERIOR_SHADOW_POS, INTERIOR_SHADOW_POS) = 0;   // ombre interne : reste masquée à 255
    image.at<std::uint16_t>(BORDER_WIDTH + 4, BORDER_WIDTH + 4) = HOT_PIXEL_VALUE;

    const cv::Mat mask = DataNs::computeArtworkMask(image);
    EXPECT_EQ(mask.at<uchar>(0, 0), 0);
    EXPECT_EQ(mask.at<uchar>(INTERIOR_SHADOW_POS, INTERIOR_SHADOW_POS), MASK_ACTIVE);

    const cv::Mat normalized = StitchingNs::robustTo8Bit(image, mask);
    ASSERT_EQ(normalized.type(), CV_8UC1);
    // Exclut les deux valeurs extrêmes (ombre 0 et pixel chaud) pour vérifier la dynamique des pixels de l'œuvre.
    cv::Mat artworkWithoutOutliers = mask.clone();
    artworkWithoutOutliers.at<uchar>(INTERIOR_SHADOW_POS, INTERIOR_SHADOW_POS) = 0;
    artworkWithoutOutliers.at<uchar>(BORDER_WIDTH + 4, BORDER_WIDTH + 4) = 0;
    double minVal = 0.0;
    double maxVal = 0.0;
    cv::minMaxLoc(normalized, &minVal, &maxVal, nullptr, nullptr, artworkWithoutOutliers);
    EXPECT_GE(maxVal - minVal, MIN_DYNAMIC_RANGE);
}

TEST(SiftStepTest, RobustNormalizationMasksOpaqueBlackBorderInRgba) {
    constexpr int IMAGE_SIDE = 256;
    constexpr int BORDER_WIDTH = 64;
    constexpr int ARTWORK_LOW = 2000;
    constexpr int ARTWORK_HIGH = 6000;
    constexpr int OPAQUE_ALPHA_16BIT = 65535;
    constexpr int MIN_DYNAMIC_RANGE = 200;

    cv::Mat rgba(IMAGE_SIDE, IMAGE_SIDE, CV_16UC4, cv::Scalar(0, 0, 0, OPAQUE_ALPHA_16BIT));
    cv::Mat interior = rgba(cv::Rect(BORDER_WIDTH, BORDER_WIDTH,
                                     IMAGE_SIDE - 2 * BORDER_WIDTH, IMAGE_SIDE - 2 * BORDER_WIDTH));
    cv::RNG random(TEXTURE_SEED);
    random.fill(interior, cv::RNG::UNIFORM, cv::Scalar(ARTWORK_LOW, ARTWORK_LOW, ARTWORK_LOW, OPAQUE_ALPHA_16BIT),
                cv::Scalar(ARTWORK_HIGH, ARTWORK_HIGH, ARTWORK_HIGH, OPAQUE_ALPHA_16BIT));

    const cv::Mat mask = DataNs::computeArtworkMask(rgba);
    EXPECT_EQ(mask.at<uchar>(0, 0), 0);

    const cv::Mat normalized = StitchingNs::robustTo8Bit(rgba, mask);
    ASSERT_EQ(normalized.type(), CV_8UC4);
    cv::Mat grey;
    cv::cvtColor(normalized, grey, cv::COLOR_RGBA2GRAY);
    double minVal = 0.0;
    double maxVal = 0.0;
    cv::minMaxLoc(grey, &minVal, &maxVal, nullptr, nullptr, mask);
    EXPECT_GE(maxVal - minVal, MIN_DYNAMIC_RANGE);
}

TEST(SiftStepTest, HotPixelPreservesSiftMatches) {
    constexpr int ARTWORK_LOW = 2000;
    constexpr int ARTWORK_HIGH = 6000;
    constexpr int HOT_PIXEL_VALUE = 65535;
    constexpr int HOT_PIXEL_MARGIN = 10;
    constexpr std::size_t MIN_HOT_PIXEL_MATCHES = 20;
    constexpr double CLAHE_LIMIT = 2.0;

    cv::Mat source(TEXTURE_SIZE, TEXTURE_SIZE, CV_16UC1);
    cv::RNG random(TEXTURE_SEED);
    random.fill(source, cv::RNG::UNIFORM, ARTWORK_LOW, ARTWORK_HIGH);
    cv::GaussianBlur(source, source, cv::Size(3, 3), TEXTURE_SIGMA);

    cv::Mat stripA = source(cv::Rect(TILE_SHIFT, 0, TILE_SHIFT, TILE_WIDTH)).clone();
    cv::Mat stripB = source(cv::Rect(TILE_SHIFT, 0, TILE_SHIFT, TILE_WIDTH)).clone();
    stripA.at<std::uint16_t>(HOT_PIXEL_MARGIN, HOT_PIXEL_MARGIN) = HOT_PIXEL_VALUE;
    stripB.at<std::uint16_t>(TILE_WIDTH - HOT_PIXEL_MARGIN, TILE_SHIFT - HOT_PIXEL_MARGIN) = HOT_PIXEL_VALUE;

    SiftNs::SiftMatcherClass matcher(Json{{"max_features", MAXIMUM_FEATURES}, {"clahe_clip_limit", CLAHE_LIMIT}});
    DataNs::Matches matches;
    ASSERT_TRUE(matcher.match(stripA, stripB, {DataNs::Direction::Right, TEST_OVERLAP, std::nullopt}, matches));
    EXPECT_GE(matches.pointsInA.size(), MIN_HOT_PIXEL_MATCHES);
    EXPECT_LT(std::abs(matches.translationX), TRANSLATION_TOLERANCE);
    EXPECT_LT(std::abs(matches.translationY), TRANSLATION_TOLERANCE);
}

TEST(SiftStepTest, RepeatedPatternHasNoManyToOneMatches) {
    constexpr int MOTIF_SIZE = 48;
    constexpr int REPEAT_COUNT = 6;
    constexpr int PATTERN_SIDE = MOTIF_SIZE * REPEAT_COUNT;
    constexpr int PERTURB_AMPLITUDE = 5;
    constexpr float QUANTIZE_SCALE = 100.f;

    cv::Mat motif(MOTIF_SIZE, MOTIF_SIZE, CV_8UC1);
    cv::RNG random(TEXTURE_SEED);
    random.fill(motif, cv::RNG::UNIFORM, TEXTURE_MINIMUM, TEXTURE_MAXIMUM);
    cv::GaussianBlur(motif, motif, cv::Size(3, 3), TEXTURE_SIGMA);

    cv::Mat repeatedA;
    cv::repeat(motif, REPEAT_COUNT, REPEAT_COUNT, repeatedA);
    // Bande unique ajoutée sur le bord pour garantir des correspondances valides tout en conservant le motif répété.
    cv::Mat uniqueBand = repeatedA(cv::Rect(0, 0, MOTIF_SIZE, PATTERN_SIDE));
    random.fill(uniqueBand, cv::RNG::UNIFORM, TEXTURE_MINIMUM, TEXTURE_MAXIMUM);
    cv::GaussianBlur(uniqueBand, uniqueBand, cv::Size(3, 3), TEXTURE_SIGMA);

    cv::Mat noise(PATTERN_SIDE, PATTERN_SIDE, CV_8SC1);
    random.fill(noise, cv::RNG::UNIFORM, -PERTURB_AMPLITUDE, PERTURB_AMPLITUDE);
    cv::Mat repeatedB;
    cv::add(repeatedA, noise, repeatedB, cv::noArray(), CV_8UC1);

    SiftNs::SiftMatcherClass matcher(Json{{"max_features", MAXIMUM_FEATURES}, {"clahe_clip_limit", 0.0}});
    DataNs::Matches matches;
    ASSERT_TRUE(matcher.match(repeatedA, repeatedB, {DataNs::Direction::Right, TEST_OVERLAP, std::nullopt}, matches));
    ASSERT_GE(matches.pointsInA.size(), 4U);

    auto quantize = [QUANTIZE_SCALE](const cv::Point2f& point) {
        return std::pair<int, int>{static_cast<int>(std::lround(point.x * QUANTIZE_SCALE)),
                                   static_cast<int>(std::lround(point.y * QUANTIZE_SCALE))};
    };
    std::set<std::pair<int, int>> uniqueInA;
    std::set<std::pair<int, int>> uniqueInB;
    for (std::size_t index = 0; index < matches.pointsInA.size(); ++index) {
        EXPECT_TRUE(uniqueInA.insert(quantize(matches.pointsInA[index])).second);
        EXPECT_TRUE(uniqueInB.insert(quantize(matches.pointsInB[index])).second);
    }
}

TEST(SiftStepTest, GridDistributionPreventsCornerConcentration) {
    constexpr int CORNER_SIDE = 96;
    constexpr int GRID_DIVISIONS = 4;
    constexpr int BUDGET = 160;
    constexpr int LOW_MIN = 110;
    constexpr int LOW_MAX = 145;
    constexpr int HIGH_MAX = 255;
    constexpr int MIN_POPULATED_CELLS = 8;

    cv::Mat image(TILE_WIDTH, TILE_WIDTH, CV_8UC1);
    cv::RNG random(TEXTURE_SEED);
    random.fill(image, cv::RNG::UNIFORM, LOW_MIN, LOW_MAX);
    cv::GaussianBlur(image, image, cv::Size(3, 3), TEXTURE_SIGMA);
    cv::Mat corner = image(cv::Rect(0, 0, CORNER_SIDE, CORNER_SIDE));
    random.fill(corner, cv::RNG::UNIFORM, 0, HIGH_MAX);

    SiftNs::SiftMatcherClass matcher(Json{{"max_features", BUDGET}, {"clahe_clip_limit", 0.0}});
    DataNs::Matches matches;
    ASSERT_TRUE(matcher.match(image, image, {DataNs::Direction::Right, TEST_OVERLAP, std::nullopt}, matches));

    std::set<int> populatedCells;
    for (const auto& point : matches.pointsInA) {
        const int col = std::clamp(static_cast<int>(point.x * GRID_DIVISIONS / TILE_WIDTH), 0, GRID_DIVISIONS - 1);
        const int row = std::clamp(static_cast<int>(point.y * GRID_DIVISIONS / TILE_WIDTH), 0, GRID_DIVISIONS - 1);
        populatedCells.insert(row * GRID_DIVISIONS + col);
    }
    EXPECT_GE(static_cast<int>(populatedCells.size()), MIN_POPULATED_CELLS);
}

TEST(SiftStepTest, LocalRefinementRecoversFullResSubpixelShift) {
    constexpr int TRUE_DX = 100;
    constexpr int TRUE_DY = 5;
    constexpr int SEARCH_RADIUS = 8;
    constexpr int ROW_START = 80;
    constexpr int ROW_END = 280;
    constexpr int ROW_STEP = 50;
    constexpr int COL_START = 160;
    constexpr int COL_END = 300;
    constexpr int COL_STEP = 70;
    constexpr float INITIAL_ERROR_X = 3.f;
    constexpr float INITIAL_ERROR_Y = -4.f;
    constexpr float SAMPLE_CONFIDENCE = 0.9f;
    constexpr float REFINED_TOLERANCE = 0.25f;

    const cv::Mat source = texture(CV_16U, false);
    const cv::Mat imageA = source(cv::Rect(0, 0, TILE_WIDTH, TILE_WIDTH)).clone();
    const cv::Mat imageB = source(cv::Rect(TRUE_DX, TRUE_DY, TILE_WIDTH, TILE_WIDTH)).clone();

    DataNs::Matches matches;
    for (int row = ROW_START; row <= ROW_END; row += ROW_STEP) {
        for (int col = COL_START; col <= COL_END; col += COL_STEP) {
            matches.pointsInA.emplace_back(static_cast<float>(col), static_cast<float>(row));
            matches.pointsInB.emplace_back(static_cast<float>(col - TRUE_DX) + INITIAL_ERROR_X,
                                           static_cast<float>(row - TRUE_DY) + INITIAL_ERROR_Y);
            matches.confidenceScores.push_back(SAMPLE_CONFIDENCE);
        }
    }

    StitchingNs::refineMatchesInRegions({imageA, {0, 0}}, {imageB, {0, 0}}, SEARCH_RADIUS, matches);
    EXPECT_NEAR(matches.translationX, static_cast<float>(TRUE_DX), REFINED_TOLERANCE);
    EXPECT_NEAR(matches.translationY, static_cast<float>(TRUE_DY), REFINED_TOLERANCE);
}

TEST(SiftStepTest, PyramidDetectionAndFullResRefinement) {
    constexpr int LARGE_TILE_SIDE = 1280;
    constexpr int SHIFT_X = 637;   // non multiple de 4 : teste la précision pleine résolution après niveau 2
    constexpr int SHIFT_Y = 3;
    constexpr int BLUR_KERNEL = 5;
    constexpr double LARGE_SIGMA = 1.2;
    constexpr double PEAK_RATIO = 10.0;
    constexpr float STRICT_TOLERANCE = 1.0f;

    cv::Mat source(LARGE_TILE_SIDE + SHIFT_Y, LARGE_TILE_SIDE + SHIFT_X, CV_8UC1);
    cv::RNG random(TEXTURE_SEED);
    random.fill(source, cv::RNG::UNIFORM, TEXTURE_MINIMUM, TEXTURE_MAXIMUM);
    cv::GaussianBlur(source, source, cv::Size(BLUR_KERNEL, BLUR_KERNEL), LARGE_SIGMA);

    Directory dir;
    const auto pathA = dir.path / "img_C0_R0.tif";
    const auto pathB = dir.path / "img_C1_R0.tif";
    const cv::Mat pixelsA = source(cv::Rect(0, 0, LARGE_TILE_SIDE, LARGE_TILE_SIDE)).clone();
    const cv::Mat pixelsB = source(cv::Rect(SHIFT_X, SHIFT_Y, LARGE_TILE_SIDE, LARGE_TILE_SIDE)).clone();
    require(cv::imwrite(pathA.string(), pixelsA) && cv::imwrite(pathB.string(), pixelsB), "write large fixtures");

    auto tileA = std::make_shared<DataNs::TileClass>(TILE_ID_A, pathA, std::filesystem::path{},
                                                     LARGE_TILE_SIDE, LARGE_TILE_SIDE, pixelsA.type());
    auto tileB = std::make_shared<DataNs::TileClass>(TILE_ID_B, pathB, std::filesystem::path{},
                                                     LARGE_TILE_SIDE, LARGE_TILE_SIDE, pixelsB.type());
    tileA->setNeighbours(nullptr, tileB.get(), nullptr, nullptr);

    const cv::Point2d approxTranslation(SHIFT_X + 1.0, SHIFT_Y - 1.0);
    const auto commonAreas = OverlapEstimationNs::OverlapEstimatorClass::computeCommonAreas(
        pixelsA.size(), pixelsB.size(), approxTranslation);
    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{tileA, tileB});
    data.replace("overlapEstimates", DataNs::OverlapEstimates{{
        TILE_ID_A, TILE_ID_B, DataNs::Direction::Right,
        {approxTranslation, TEST_OVERLAP, PEAK_RATIO}, commonAreas.first, commonAreas.second
    }});

    StepsNs::SiftStepClass step(parameters());
    step.setDataStore(data);
    runStep(step, "pyramid level 2 + local refinement");
    const auto& pairs = data.get<std::vector<DataNs::PairMatches>>("matches");
    ASSERT_EQ(pairs.size(), 1U);
    EXPECT_NEAR(pairs[0].featureMatches.translationX, static_cast<float>(SHIFT_X), STRICT_TOLERANCE);
    EXPECT_NEAR(pairs[0].featureMatches.translationY, static_cast<float>(SHIFT_Y), STRICT_TOLERANCE);
}

TEST(SiftStepTest, FallsBackToNominalBandWhenOverlapEstimationFails) {
    constexpr int EXTRA_WIDTH = 1;
    constexpr int EXTRA_HEIGHT = 3;
    constexpr int PATCH_X = 240;
    constexpr int PATCH_Y = 120;
    constexpr int PATCH_SIZE = 120;
    constexpr int BG_PIXEL = 0;
    constexpr double STRICT_VALID_FRACTION = 0.8;

    Directory dir;
    cv::Mat fullCanvas(TILE_WIDTH + EXTRA_HEIGHT, TILE_SHIFT + TILE_WIDTH + EXTRA_WIDTH, CV_8UC1, cv::Scalar(BG_PIXEL));
    cv::Mat patch(PATCH_SIZE, PATCH_SIZE, CV_8UC1);
    cv::RNG random(TEXTURE_SEED);
    random.fill(patch, cv::RNG::UNIFORM, TEXTURE_MINIMUM, TEXTURE_MAXIMUM);
    cv::GaussianBlur(patch, patch, cv::Size(3, 3), TEXTURE_SIGMA);
    patch.copyTo(fullCanvas(cv::Rect(PATCH_X, PATCH_Y, PATCH_SIZE, PATCH_SIZE)));

    const cv::Mat imageA = fullCanvas(cv::Rect(0, 0, TILE_WIDTH, TILE_WIDTH)).clone();
    const cv::Mat imageB = fullCanvas(cv::Rect(TILE_SHIFT, 0, TILE_WIDTH + EXTRA_WIDTH, TILE_WIDTH + EXTRA_HEIGHT)).clone();
    const auto pathA = dir.path / "sift_fallback_a.tif";
    const auto pathB = dir.path / "sift_fallback_b.tif";
    ASSERT_TRUE(cv::imwrite(pathA.string(), imageA));
    ASSERT_TRUE(cv::imwrite(pathB.string(), imageB));

    // Vérifie que l'estimateur interne échoue bien (trop de fond noir) et déclenche le fallback nominal.
    PhaseCorrelationNs::Parameters estimatorParams;
    estimatorParams.minimumValidFraction = STRICT_VALID_FRACTION;
    OverlapEstimationNs::OverlapEstimatorClass estimator(estimatorParams);
    ASSERT_FALSE(estimator.estimate(imageA, imageB, {DataNs::Direction::Right, TEST_OVERLAP, std::nullopt}).has_value());

    auto tileA = std::make_shared<DataNs::TileClass>(
        TILE_ID_A, pathA, std::filesystem::path{}, imageA.cols, imageA.rows, imageA.type());
    auto tileB = std::make_shared<DataNs::TileClass>(
        TILE_ID_B, pathB, std::filesystem::path{}, imageB.cols, imageB.rows, imageB.type());
    tileA->setNeighbours(nullptr, tileB.get(), nullptr, nullptr);
    tileB->setNeighbours(tileA.get(), nullptr, nullptr, nullptr);

    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{tileA, tileB});
    StepsNs::SiftStepClass step(parameters());
    step.setDataStore(data);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    ASSERT_EQ(step.getOutput().value.size(), 1U);
    checkTranslation(step.getOutput().value.front(), EXPECTED_SHIFT, 0.f);
}

TEST(SiftStep, NominalFallbackKeepsNonEmptyEqualBandsWhenTinyOverlapRoundsToZero) {
    constexpr int SMALL_TILE = 384;
    constexpr int UNEQUAL_B_WIDTH = 350;
    constexpr int UNEQUAL_A_HEIGHT = 300;
    constexpr int UNEQUAL_B_HEIGHT = 280;
    constexpr float TINY_OVERLAP = 0.001f;
    constexpr int EXPECTED_MIN_BAND = 38;

    const cv::Size equalSize(SMALL_TILE, SMALL_TILE);
    const auto cropRight = StepsNs::computeNominalFallbackCrop({DataNs::Direction::Right, equalSize, TINY_OVERLAP, 0.0});
    const auto [rightA, rightB] = StepsNs::computeMatchingAreas(equalSize, equalSize, cropRight);
    EXPECT_FALSE(rightA.empty());
    EXPECT_FALSE(rightB.empty());
    EXPECT_EQ(rightA.size(), rightB.size());
    EXPECT_GE(rightA.width, EXPECTED_MIN_BAND);

    const auto cropBottom =
        StepsNs::computeNominalFallbackCrop({DataNs::Direction::Bottom, equalSize, TINY_OVERLAP, 0.0});
    const auto [bottomA, bottomB] = StepsNs::computeMatchingAreas(equalSize, equalSize, cropBottom);
    EXPECT_FALSE(bottomA.empty());
    EXPECT_FALSE(bottomB.empty());
    EXPECT_EQ(bottomA.size(), bottomB.size());
    EXPECT_GE(bottomA.height, EXPECTED_MIN_BAND);

    const cv::Size sizeA(SMALL_TILE, UNEQUAL_A_HEIGHT);
    const cv::Size sizeB(UNEQUAL_B_WIDTH, UNEQUAL_B_HEIGHT);
    const auto cropUnequal = StepsNs::computeNominalFallbackCrop({DataNs::Direction::Right, sizeA, TINY_OVERLAP, 0.0});
    const auto [unequalA, unequalB] = StepsNs::computeMatchingAreas(sizeA, sizeB, cropUnequal);
    EXPECT_FALSE(unequalA.empty());
    EXPECT_FALSE(unequalB.empty());
    EXPECT_EQ(unequalA.size(), unequalB.size());
    EXPECT_GE(unequalA.width, EXPECTED_MIN_BAND);
}
