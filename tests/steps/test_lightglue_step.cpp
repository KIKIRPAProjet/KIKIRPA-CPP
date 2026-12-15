// tests/steps/test_lightglue_step.cpp
#include <gtest/gtest.h>
#include "algorithms/stitching/feature_matcher.h"
#include "algorithms/stitching/lightglue/lightglue_matcher.h"
#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/match_refinement.h"
#include "core/data/algorithm_types.h"
#include "core/io/pyramidal_tiff_writer.h"
#include "core/step/data_store.h"
#include "steps/lightglue_step.h"
#include "steps/matching_step_utils.h"
#include "core/pipeline/pipeline_builder.h"
#include "core/data/tile.h"
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <memory>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

using Json = nlohmann::json;
namespace {
constexpr float LOCAL_TRANSLATION = 2.f;
constexpr double TEXTURE_SIGMA = 2.0;
constexpr int TEXTURE_HEIGHT = 560;
constexpr int TEXTURE_WIDTH = 740;
constexpr int TEXTURE_SEED = 12345;
constexpr double PIXEL_MINIMUM = 2000.0;
constexpr double PIXEL_MAXIMUM = 60000.0;
constexpr double DEPTH_SCALE = 257.0;
constexpr int TILE_WIDTH = 400;
constexpr int TILE_HEIGHT = 300;
constexpr int HORIZONTAL_SHIFT = 320;
constexpr int VERTICAL_SHIFT = 240;
constexpr int OVERLAP_WIDTH = 80;
constexpr int REGION_HEIGHT = 60;
constexpr int AUTOMATIC_RAIL_MARGIN = 48;
constexpr int REGION_WIDTH = 50;
constexpr int TRANSVERSE_SHIFT = 7;
constexpr int BLANK_PIXEL = 2000;
constexpr float POINT_A = 12.f;
constexpr float POINT_B = 10.f;
constexpr float LOW_CONFIDENCE = 0.1f;
constexpr float INVALID_CONFIDENCE = 1.1f;
constexpr float RESTORED_POINT_A_X = 332.f;
constexpr float RESTORED_POINT_A_Y = 252.f;
constexpr float RESTORED_TRANSLATION_X = 322.f;
constexpr float RESTORED_TRANSLATION_Y = 242.f;
constexpr float POINT_A_Y = 13.f;
constexpr float POINT_B_Y = 11.f;
constexpr float RESTORED_POINT_B_Y = 18.f;
constexpr float TRANSVERSE_RESIDUAL = 5.f;
constexpr double FRACTIONAL_COUNT = 2.5;
constexpr double NOMINAL_OVERLAP = 0.2;
constexpr double ALTERNATE_OVERLAP = 0.3;
constexpr double INVALID_OVERLAP_MAGNITUDE = 0.1;
constexpr int LIGHTGLUE_PARAMETER_COUNT = 6;
constexpr float ALTERNATE_MIN_CONFIDENCE = 0.65f;
constexpr float CONFIDENCE_EPSILON = 1e-6f;
constexpr double INVALID_HIGH_CONFIDENCE = 1.1;
constexpr double INVALID_LOW_CONFIDENCE = -0.1;

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}
struct Fixtures {
    std::filesystem::path directory;
    cv::Mat source;
    Fixtures() {
        directory = std::filesystem::temp_directory_path() /
            ("lightglue-review-" + std::to_string(std::chrono::high_resolution_clock::now().time_since_epoch().count()));
        require(std::filesystem::create_directory(directory), "create fixtures");
        cv::Mat noise(TEXTURE_HEIGHT, TEXTURE_WIDTH, CV_32F);
        cv::RNG rng(TEXTURE_SEED);
        rng.fill(noise, cv::RNG::UNIFORM, 0.0, 1.0);
        cv::GaussianBlur(noise, noise, cv::Size(), TEXTURE_SIGMA);
        cv::normalize(noise, noise, PIXEL_MINIMUM, PIXEL_MAXIMUM, cv::NORM_MINMAX);
        noise.convertTo(source, CV_16U);
    }
    ~Fixtures() { std::error_code ec; std::filesystem::remove_all(directory, ec); }
    std::shared_ptr<DataNs::TileClass> tile(int id, cv::Point origin, int depth = CV_16U) {
        cv::Mat image;
        source(cv::Rect(origin.x, origin.y, TILE_WIDTH, TILE_HEIGHT)).convertTo(image, depth, depth == CV_8U ? 1.0 / DEPTH_SCALE : 1.0);
        const auto file = directory / (std::to_string(id) + ".tif");
        require(cv::imwrite(file.string(), image), "write tile");
        return std::make_shared<DataNs::TileClass>(id, file, "", image.cols, image.rows, image.type());
    }
    DataNs::TileList grid(int depth = CV_16U) {
        DataNs::TileList tiles{tile(0, {0, 0}, depth), tile(1, {HORIZONTAL_SHIFT, 0}, depth), tile(2, {0, VERTICAL_SHIFT}, depth), tile(3, {HORIZONTAL_SHIFT, VERTICAL_SHIFT}, depth)};
        tiles[0]->setNeighbours(nullptr, tiles[1].get(), nullptr, tiles[2].get());
        tiles[1]->setNeighbours(tiles[0].get(), nullptr, nullptr, tiles[3].get());
        tiles[2]->setNeighbours(nullptr, tiles[3].get(), tiles[0].get(), nullptr);
        tiles[3]->setNeighbours(tiles[2].get(), nullptr, tiles[1].get(), nullptr);
        return tiles;
    }
};
enum class Mode : unsigned char { Valid, Fail, SecondFails, Throw, InvalidScore, Nan, Outside, OutsideWithEnoughValid, Mismatch };
struct State {
    int calls = 0, creations = 0;
    Mode mode = Mode::Valid;
    float score = LOW_CONFIDENCE;
    std::vector<cv::Mat> seenRegionsA;
    std::vector<cv::Mat> seenRegionsB;
    float lastMinConfidence = -1.f;
    std::size_t lastMaxMatches = 0U;
};
class TestMatcherClass : public StitchingNs::FeatureMatcherClass {
    std::shared_ptr<State> state;
public:
    explicit TestMatcherClass(std::shared_ptr<State> s) : state(std::move(s)) {}
    bool match(const cv::Mat& a, const cv::Mat& b, const DataNs::PairContext& context, DataNs::Matches& out) override {
        ++state->calls;
        state->seenRegionsA.push_back(a.clone());
        state->seenRegionsB.push_back(b.clone());
        // Vérifie que l'estimation réelle découpe les deux axes et transmet des bandes de même taille.
        require(a.size() == b.size(), "equal common regions");
        require(context.direction == DataNs::Direction::Right ? a.cols == OVERLAP_WIDTH + AUTOMATIC_RAIL_MARGIN && a.rows == TILE_HEIGHT
                                                                  : a.cols == TILE_WIDTH && a.rows == REGION_HEIGHT + AUTOMATIC_RAIL_MARGIN,
                "matcher must receive overlap bands, never full tiles");
        if (state->mode == Mode::Throw) throw std::runtime_error("inference failure");
        if (state->mode == Mode::Fail || (state->mode == Mode::SecondFails && state->calls == 2)) return false;
        for (int i = 0; i < 4; ++i) {
            out.pointsInA.emplace_back(POINT_A + static_cast<float>(i), POINT_A);
            out.pointsInB.emplace_back(POINT_B + static_cast<float>(i), POINT_B);
            out.confidenceScores.push_back(state->score);
        }
        out.translationX = out.translationY = LOCAL_TRANSLATION;
        if (state->mode == Mode::InvalidScore) out.confidenceScores[0] = INVALID_CONFIDENCE;
        if (state->mode == Mode::Nan) out.confidenceScores[0] = std::numeric_limits<float>::quiet_NaN();
        if (state->mode == Mode::Outside) out.pointsInA[0].x = static_cast<float>(a.cols);
        if (state->mode == Mode::OutsideWithEnoughValid) {
            out.pointsInA.emplace_back(static_cast<float>(a.cols), POINT_A);
            out.pointsInB.emplace_back(POINT_B, POINT_B);
            out.confidenceScores.push_back(state->score);
        }
        if (state->mode == Mode::Mismatch) out.pointsInB.pop_back();
        return true;
    }
};
StepsNs::LightGlueStepClass::MatcherFactory factory(const std::shared_ptr<State>& state) {
    return [state](const Json& params) {
        require(params.at("model_path").is_string(), "adapter to matcher model_path");
        require(params.at("min_confidence").is_number(), "adapter to matcher min_confidence");
        require(params.at("max_matches").is_number_integer(), "adapter to matcher max_matches");
        state->lastMinConfidence = params.at("min_confidence").get<float>();
        state->lastMaxMatches = params.at("max_matches").get<std::size_t>();
        ++state->creations;
        return std::make_unique<TestMatcherClass>(state);
    };
}
void checkCoordinates(const std::vector<DataNs::PairMatches>& pairs) {
    for (const auto& pair : pairs) {
        const auto& m = pair.featureMatches;
        const bool right = pair.direction == DataNs::Direction::Right;
        require(m.pointsInA[0].x == (right ? RESTORED_POINT_A_X - AUTOMATIC_RAIL_MARGIN : POINT_A) &&
                m.pointsInA[0].y == (right ? POINT_A : RESTORED_POINT_A_Y - AUTOMATIC_RAIL_MARGIN),
                "A points restored to tile coordinates");
        require(m.pointsInB[0].x == POINT_B && m.pointsInB[0].y == POINT_B, "B points restored");
        require(m.translationX == (right ? RESTORED_TRANSLATION_X - AUTOMATIC_RAIL_MARGIN : LOCAL_TRANSLATION) &&
                m.translationY == (right ? LOCAL_TRANSLATION : RESTORED_TRANSLATION_Y - AUTOMATIC_RAIL_MARGIN), "translation restored");
        require(m.confidenceScores[0] == LOW_CONFIDENCE, "step accepts finite scores below matcher threshold");
    }
}
void checkOutput(const StepsNs::LightGlueStepClass& step, const StepNs::DataStoreClass& data) {
    const Json serialized = step.getOutput();
    require(serialized.at("key") == "matches" && serialized.at("type") == "PairMatches" &&
            serialized.at("value").size() == 4, "key/value/type serialization");
    require(serialized["value"][0]["matches"]["pointsInA"][0] == Json::array({RESTORED_POINT_A_X - AUTOMATIC_RAIL_MARGIN, POINT_A}), "serialized full coordinates");
    require(step.getResult().at("pairs") == 4 && step.getResult().at("failures").empty() &&
            !step.getResult().contains("value") && step.getResult().dump().find("pointsInA") == std::string::npos,
            "log contains summary only");
    require(data.get<std::vector<DataNs::PairMatches>>("matches").size() == 4, "typed output published");
}
void cropsAndCoordinates(Fixtures& fixtures) {
    for (int depth : {CV_8U, CV_16U}) {
        auto state = std::make_shared<State>();
        StepsNs::LightGlueStepClass step({"fixture.onnx"}, factory(state));
        StepNs::DataStoreClass data;
        data.replace("tiles", fixtures.grid(depth));
        step.setDataStore(data);
        require(step.execute(), step.getResult().dump());
        const auto& pairs = step.getOutput().value;
        require(pairs.size() == 4 && state->calls == 4, "four neighbor pairs");
        checkCoordinates(pairs);
        checkOutput(step, data);
        require(step.execute() && state->creations == 1, "reuse model session");
        require(std::abs(state->lastMinConfidence - StepsNs::LightGlueInput::DEFAULT_MIN_CONFIDENCE) < CONFIDENCE_EPSILON,
                "default minConfidence forwarded");
        step.importConfig({{"parameters", {{{"name", "modelPath"}, {"valueType", "string"}, {"value", "other.onnx"}}}}});
        require(step.execute() && state->creations == 2, "reload changed model");
        step.importConfig({{"parameters", {{{"name", "minConfidence"}, {"valueType", "float"}, {"value", ALTERNATE_MIN_CONFIDENCE}}}}});
        require(step.execute() && state->creations == 3, "reload changed minConfidence");
        require(std::abs(state->lastMinConfidence - ALTERNATE_MIN_CONFIDENCE) < CONFIDENCE_EPSILON, "updated minConfidence forwarded");
    }
}
void checkMatcherFailures(StepsNs::LightGlueStepClass& step, const std::shared_ptr<State>& state,
                          const StepNs::DataStoreClass& data) {
    state->mode = Mode::SecondFails;
    require(step.execute() && step.getOutput().value.size() == 3, "one failed pair does not discard successes");
    require(step.getResult()["failures"].size() == 1 && step.getResult()["failures"][0]["idA"] == 0 &&
            step.getResult()["failures"][0]["idB"] == 2, "failed pair identified");
    for (auto mode : {Mode::Fail, Mode::Throw, Mode::InvalidScore, Mode::Nan, Mode::Outside, Mode::Mismatch}) {
        state->mode = mode;
        require(!step.execute(), "all pairs failed");
        require(step.getResult()["pairs"] == 0 && step.getResult()["failures"].size() == 4 &&
                step.getResult().contains("error"), "failures summarized");
        require(data.get<std::vector<DataNs::PairMatches>>("matches").empty() && step.getOutput().value.empty(), "no stale results");
    }
    state->mode = Mode::Valid;
    require(step.execute() && step.getResult()["failures"].empty() && !step.getResult().contains("error"), "clean retry");
}
void pairFailures(Fixtures& fixtures) {
    auto state = std::make_shared<State>();
    StepsNs::LightGlueStepClass step({"fixture.onnx"}, factory(state));
    StepNs::DataStoreClass data;
    data.replace("tiles", fixtures.grid());
    step.setDataStore(data);
    checkMatcherFailures(step, state, data);
    auto tiles = fixtures.grid();
    std::filesystem::remove(tiles[3]->getSource());
    data.replace("tiles", tiles);
    require(step.execute() && step.getOutput().value.size() == 2 && step.getResult()["failures"].size() == 2,
            "unreadable image fails only its pairs");
    cv::Mat blank(TILE_HEIGHT, TILE_WIDTH, CV_16U, cv::Scalar(BLANK_PIXEL));
    require(cv::imwrite(tiles[0]->getSource().string(), blank) &&
            cv::imwrite(tiles[1]->getSource().string(), blank), "write unmeasurable tiles");
    data.replace("tiles", DataNs::TileList{tiles[0], tiles[1]});
    tiles[0]->setNeighbours(nullptr, tiles[1].get(), nullptr, nullptr);
    tiles[1]->setNeighbours(tiles[0].get(), nullptr, nullptr, nullptr);
    const int calls = state->calls;
    require(step.execute() && state->calls == calls + 1 && step.getOutput().value.size() == 1U,
            "failed overlap estimation falls back to nominal band and invokes matcher");
}
void sharedCoordinateConversion() {
    DataNs::Matches matches;
    matches.pointsInA = {{POINT_A, POINT_A_Y}};
    matches.pointsInB = {{POINT_B, POINT_B_Y}};
    matches.confidenceScores = {0.f};
    matches.translationX = matches.translationY = LOCAL_TRANSLATION;
    require(StepsNs::filterInvalidMatches(matches, {REGION_WIDTH, REGION_HEIGHT}, {REGION_WIDTH, REGION_HEIGHT}) == 0,
            "valid points are retained");
    StepsNs::restoreCoordinates(matches, {HORIZONTAL_SHIFT, 0, REGION_WIDTH, REGION_HEIGHT}, {0, TRANSVERSE_SHIFT, REGION_WIDTH, REGION_HEIGHT});
    require(matches.pointsInA[0].x == RESTORED_POINT_A_X && matches.pointsInB[0].y == RESTORED_POINT_B_Y &&
            matches.translationX == RESTORED_TRANSLATION_X && matches.translationY == -TRANSVERSE_RESIDUAL,
            "different origins in A and B, including negative transverse translation");
    require(StepsNs::filterInvalidMatches(matches, {TILE_WIDTH, TILE_HEIGHT}, {TILE_WIDTH, TILE_HEIGHT}) == 0,
            "restored points remain within tile bounds");
    const auto json = StepsNs::serializeOutput("matches", {{0, 1, DataNs::Direction::Right, matches}}, "PairMatches");
    require(json["value"][0]["matches"]["pointsInB"][0] == Json::array({POINT_B, RESTORED_POINT_B_Y}), "serialize B origin");
}
void checkInvalidDomain(Fixtures& fixtures) {
    auto state = std::make_shared<State>();
    StepsNs::LightGlueStepClass tested({"fixture.onnx"}, factory(state));
    StepNs::DataStoreClass data;
    data.replace("tiles", fixtures.grid());
    tested.setDataStore(data);
    for (double overlap : {0.0, 1.0, -INVALID_OVERLAP_MAGNITUDE}) {
        tested.importConfig({{"parameters", {{{"valueType", "float"}, {"name", "overlap"}, {"value", overlap}}}}});
        require(!tested.execute() && tested.getResult().contains("error"), "domain validation");
    }
    tested.importConfig({{"parameters", {{{"valueType", "float"}, {"name", "overlap"}, {"value", NOMINAL_OVERLAP}}}}});
    for (double confidence : {INVALID_LOW_CONFIDENCE, INVALID_HIGH_CONFIDENCE}) {
        tested.importConfig({{"parameters", {{{"valueType", "float"}, {"name", "minConfidence"}, {"value", confidence}}}}});
        require(!tested.execute() && tested.getResult().contains("error"), "minConfidence domain validation");
    }
    StepsNs::LightGlueStepClass invalid({"fixture.onnx", 0}, factory(state));
    invalid.setDataStore(data);
    require(!invalid.execute() && state->creations == 0, "constructor domain validation before loading model");
    data.replace("tiles", DataNs::TileList{nullptr, nullptr});
    StepsNs::LightGlueStepClass malformed({"fixture.onnx"}, factory(state));
    malformed.setDataStore(data);
    require(!malformed.execute(), "invalid tile graph");
}
void configurationAndRegistry(Fixtures& fixtures) {
    auto step = PipelineNs::createStep("lightglue");
    require(dynamic_cast<StepsNs::LightGlueStepClass*>(step.get()), "registered factory");
    Json script = {{"pipeline", {{"steps", Json::array({Json{{"name", "import"}}, Json{{"name", "lightglue"},
        {"parameters", {{{"valueType", "string"}, {"name", "modelPath"}, {"value", "fixture.onnx"}}}}}})}}}};
    const auto pipeline = PipelineNs::buildPipeline(script);
    require(pipeline.getSteps().size() == 2 && pipeline.getSteps()[1]->getConfigJson()["parameters"].size() == LIGHTGLUE_PARAMETER_COUNT,
            "JSON builds import -> lightglue and preserves defaults");
    const auto reject = [&](const Json& cfg) {
        bool rejected = false;
        try { step->importConfig(cfg); } catch (const std::invalid_argument&) { rejected = true; }
        require(rejected, "invalid import rejected by Step");
    };
    reject({{"parameters", {{{"valueType", "string"}, {"name", "model_path"}, {"value", "old.onnx"}}}}});
    reject({{"parameters", {{{"valueType", "int"}, {"name", "minMatches"}, {"value", FRACTIONAL_COUNT}}}}});
    reject({{"parameters", {{{"valueType", "float"}, {"name", "overlap"}, {"value", NOMINAL_OVERLAP}},
                          {{"valueType", "float"}, {"name", "overlap"}, {"value", ALTERNATE_OVERLAP}}}}});
    checkInvalidDomain(fixtures);
}
}
TEST(LightGlueStepTest, SharedCoordinates) { sharedCoordinateConversion(); }
TEST(LightGlueStepTest, CropsAndCoordinates) { Fixtures fixtures; cropsAndCoordinates(fixtures); }
TEST(LightGlueStepTest, PairFailuresAndRetry) { Fixtures fixtures; pairFailures(fixtures); }
TEST(LightGlueStepTest, ConfigurationAndRegistry) { Fixtures fixtures; configurationAndRegistry(fixtures); }

TEST(LightGlueStepTest, ModelLoadFailureClearsPreviousResults) {
    Fixtures fixtures;
    StepNs::DataStoreClass data;
    data.replace("tiles", fixtures.grid());
    data.replace("matches", std::vector<DataNs::PairMatches>{{0, 1, DataNs::Direction::Right, {}}});
    StepsNs::LightGlueStepClass step({"/missing/lightglue-model.onnx"});
    step.setDataStore(data);
    EXPECT_FALSE(step.execute());
    EXPECT_TRUE(step.getResult().contains("error"));
    EXPECT_TRUE(step.getOutput().value.empty());
    EXPECT_TRUE(data.get<std::vector<DataNs::PairMatches>>("matches").empty());
}

namespace {

void appendValidMatch(DataNs::Matches& matches, int validIndex) {
    const auto offset = static_cast<float>(validIndex);
    matches.pointsInA.emplace_back(POINT_A + offset, POINT_A_Y);
    matches.pointsInB.emplace_back(POINT_B + offset, POINT_B_Y);
    matches.confidenceScores.push_back(LOW_CONFIDENCE * static_cast<float>(validIndex + 1));
}

void appendInvalidMatch(DataNs::Matches& matches, cv::Point2f pointA, float confidence) {
    matches.pointsInA.push_back(pointA);
    matches.pointsInB.emplace_back(POINT_B, POINT_B_Y);
    matches.confidenceScores.push_back(confidence);
}

DataNs::Matches buildMixedMatches() {
    DataNs::Matches matches;
    appendInvalidMatch(matches, {static_cast<float>(REGION_WIDTH), POINT_A_Y}, LOW_CONFIDENCE);
    appendValidMatch(matches, 0);
    appendValidMatch(matches, 1);
    appendInvalidMatch(matches, {std::numeric_limits<float>::quiet_NaN(), POINT_A_Y}, LOW_CONFIDENCE);
    appendValidMatch(matches, 2);
    appendInvalidMatch(matches, {POINT_A, POINT_A_Y}, INVALID_CONFIDENCE);
    appendValidMatch(matches, 3);
    matches.translationX = std::numeric_limits<float>::quiet_NaN();
    matches.translationY = std::numeric_limits<float>::quiet_NaN();
    return matches;
}

}   // namespace

TEST(LightGlueStepTest, FilterInvalidMatchesDropsOnlyBadPointsAndRecomputesTranslation) {
    DataNs::Matches matches = buildMixedMatches();
    const std::size_t removed = StepsNs::filterInvalidMatches(matches, {REGION_WIDTH, REGION_HEIGHT}, {REGION_WIDTH, REGION_HEIGHT});
    EXPECT_EQ(removed, 3U);
    ASSERT_EQ(matches.pointsInA.size(), 4U);
    EXPECT_EQ(matches.pointsInB.size(), 4U);
    EXPECT_EQ(matches.confidenceScores.size(), 4U);
    for (int index = 0; index < 4; ++index) {
        const auto offset = static_cast<float>(index);
        EXPECT_FLOAT_EQ(matches.pointsInA[index].x, POINT_A + offset);
        EXPECT_FLOAT_EQ(matches.pointsInA[index].y, POINT_A_Y);
        EXPECT_FLOAT_EQ(matches.pointsInB[index].x, POINT_B + offset);
        EXPECT_FLOAT_EQ(matches.pointsInB[index].y, POINT_B_Y);
        EXPECT_FLOAT_EQ(matches.confidenceScores[index], LOW_CONFIDENCE * static_cast<float>(index + 1));
    }
    EXPECT_FLOAT_EQ(matches.translationX, LOCAL_TRANSLATION);
    EXPECT_FLOAT_EQ(matches.translationY, LOCAL_TRANSLATION);

    matches.pointsInB.pop_back();
    EXPECT_THROW(StepsNs::filterInvalidMatches(matches, {REGION_WIDTH, REGION_HEIGHT}, {REGION_WIDTH, REGION_HEIGHT}), std::runtime_error);
}

TEST(LightGlueStepTest, PairWithOutOfBoundsPointIsKeptWithRemainingValidPoints) {
    Fixtures fixtures;
    auto state = std::make_shared<State>();
    state->mode = Mode::OutsideWithEnoughValid;
    StepsNs::LightGlueStepClass step({"fixture.onnx"}, factory(state));
    StepNs::DataStoreClass data;
    data.replace("tiles", fixtures.grid());
    step.setDataStore(data);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const auto& pairs = step.getOutput().value;
    ASSERT_EQ(pairs.size(), 4U);
    EXPECT_TRUE(step.getResult().at("failures").empty());
    EXPECT_EQ(step.getResult().at("removedMatches"), 4U);
    for (const auto& pair : pairs) EXPECT_EQ(pair.featureMatches.pointsInA.size(), 4U);
    checkCoordinates(pairs);
}

namespace {

DataNs::OverlapEstimates makeGridEstimates() {
    const auto overlap = static_cast<float>(NOMINAL_OVERLAP);
    return {{0, 1, DataNs::Direction::Right, {{static_cast<double>(HORIZONTAL_SHIFT), 0.0}, overlap, 1.0}, {}, {}},
            {0, 2, DataNs::Direction::Bottom, {{0.0, static_cast<double>(VERTICAL_SHIFT)}, overlap, 1.0}, {}, {}},
            {1, 3, DataNs::Direction::Bottom, {{0.0, static_cast<double>(VERTICAL_SHIFT)}, overlap, 1.0}, {}, {}},
            {2, 3, DataNs::Direction::Right, {{static_cast<double>(HORIZONTAL_SHIFT), 0.0}, overlap, 1.0}, {}, {}}};
}

void expectSameRegionsAndTranslations(const State& first, const State& second,
                                      const std::vector<DataNs::PairMatches>& pairsA,
                                      const std::vector<DataNs::PairMatches>& pairsB) {
    ASSERT_EQ(first.seenRegionsA.size(), second.seenRegionsA.size());
    for (std::size_t index = 0; index < first.seenRegionsA.size(); ++index) {
        EXPECT_EQ(cv::countNonZero(first.seenRegionsA[index] != second.seenRegionsA[index]), 0);
        EXPECT_EQ(cv::countNonZero(first.seenRegionsB[index] != second.seenRegionsB[index]), 0);
    }
    ASSERT_EQ(pairsA.size(), pairsB.size());
    for (std::size_t index = 0; index < pairsA.size(); ++index) {
        EXPECT_FLOAT_EQ(pairsA[index].featureMatches.translationX, pairsB[index].featureMatches.translationX);
        EXPECT_FLOAT_EQ(pairsA[index].featureMatches.translationY, pairsB[index].featureMatches.translationY);
    }
}

std::shared_ptr<DataNs::TileClass> makeCachedTile(Fixtures& fixtures, int id, cv::Point origin) {
    const auto rawTile = fixtures.tile(id, origin);
    const cv::Mat pixels = StepsNs::readImage(*rawTile);
    const auto pyramidPath = fixtures.directory / ("pyr_" + std::to_string(id) + ".tif");
    std::string error;
    require(IONs::createPyramidalTiledTiff(pixels, pyramidPath, error), "create pyramid: " + error);
    return std::make_shared<DataNs::TileClass>(
        id, rawTile->getSource(), pyramidPath, pixels.cols, pixels.rows, pixels.type());
}

DataNs::TileList makeCachedGrid(Fixtures& fixtures) {
    DataNs::TileList cached;
    cached.reserve(4);
    cached.push_back(makeCachedTile(fixtures, 0, {0, 0}));
    cached.push_back(makeCachedTile(fixtures, 1, {HORIZONTAL_SHIFT, 0}));
    cached.push_back(makeCachedTile(fixtures, 2, {0, VERTICAL_SHIFT}));
    cached.push_back(makeCachedTile(fixtures, 3, {HORIZONTAL_SHIFT, VERTICAL_SHIFT}));
    cached[0]->setNeighbours(nullptr, cached[1].get(), nullptr, cached[2].get());
    cached[1]->setNeighbours(cached[0].get(), nullptr, nullptr, cached[3].get());
    cached[2]->setNeighbours(nullptr, cached[3].get(), cached[0].get(), nullptr);
    cached[3]->setNeighbours(cached[2].get(), nullptr, cached[1].get(), nullptr);
    return cached;
}

void expectDirectRegionReads(const DataNs::TileList& tiles, const DataNs::OverlapEstimates& estimates) {
    auto state = std::make_shared<State>();
    TestMatcherClass matcher(state);
    OverlapEstimationNs::OverlapEstimatorClass estimator;
    const StepsNs::PairMatchingConfig config{static_cast<float>(NOMINAL_OVERLAP), 0.f, 4, "match failed"};
    const StepsNs::PairMatchingContext context{config, matcher, estimator, &estimates};
    for (const auto& pair : StepsNs::collectPairs(tiles)) {
        const StepsNs::PairMeasurement measurement = StepsNs::measurePair(pair, context);
        ASSERT_TRUE(measurement.value.has_value()) << measurement.error;
        EXPECT_TRUE(measurement.usedDirectRegionRead);
    }
}

}   // namespace


TEST(LightGlueStepTest, FirstPassUsesBandsWithoutLoadingFullTiles) {
    Fixtures fixtures;
    const auto tiles = makeCachedGrid(fixtures);
    OverlapEstimationNs::OverlapEstimatorClass estimator;
    StepsNs::MatchingReadCache cache;
    const auto pairs = StepsNs::collectPairs(tiles);
    const auto overlap = static_cast<float>(NOMINAL_OVERLAP);
    const auto estimate = StepsNs::estimateMatchingOverlap(pairs.front(),
        {DataNs::Direction::Right, overlap, std::nullopt}, estimator, cache);
    if (!estimate.has_value()) {
        ADD_FAILURE() << estimator.getFailureReason();
        return;
    }
    EXPECT_DOUBLE_EQ(estimate->translationBInA.x, HORIZONTAL_SHIFT);
    EXPECT_DOUBLE_EQ(estimate->translationBInA.y, 0.0);
    EXPECT_TRUE(cache.first.pixels.empty());
    EXPECT_TRUE(cache.second.pixels.empty());
}

TEST(LightGlueStepTest, CommonReadMarginStaysInsideBothTilesAndKeepsEqualSizes) {
    constexpr int MARGIN = 12;
    constexpr int NARROWER_TILE_WIDTH = 390;
    const auto [areaA, areaB] = StepsNs::computeMatchingAreas(
        {TILE_WIDTH, TILE_HEIGHT}, {NARROWER_TILE_WIDTH, TILE_HEIGHT},
        {{HORIZONTAL_SHIFT, TRANSVERSE_SHIFT}, MARGIN});
    EXPECT_EQ(areaA, cv::Rect(HORIZONTAL_SHIFT - MARGIN, 0, OVERLAP_WIDTH + MARGIN, TILE_HEIGHT));
    EXPECT_EQ(areaB, cv::Rect(0, 0, OVERLAP_WIDTH + MARGIN, TILE_HEIGHT));
}

TEST(LightGlueStepTest, RegionReadingWithOverlapEstimatesMatchesBandPass) {
    Fixtures fixtures;
    const auto tiles = makeCachedGrid(fixtures);
    const auto estimates = makeGridEstimates();
    expectDirectRegionReads(tiles, estimates);
    expectDirectRegionReads(tiles, {});

    auto stateWithoutEstimates = std::make_shared<State>();
    StepsNs::LightGlueStepClass stepWithoutEstimates({"fixture.onnx"}, factory(stateWithoutEstimates));
    StepNs::DataStoreClass dataWithoutEstimates;
    dataWithoutEstimates.replace("tiles", tiles);
    stepWithoutEstimates.setDataStore(dataWithoutEstimates);
    ASSERT_TRUE(stepWithoutEstimates.execute()) << stepWithoutEstimates.getResult().dump();

    auto stateWithEstimates = std::make_shared<State>();
    StepsNs::LightGlueStepClass stepWithEstimates({"fixture.onnx"}, factory(stateWithEstimates));
    StepNs::DataStoreClass dataWithEstimates;
    dataWithEstimates.replace("tiles", tiles);
    dataWithEstimates.replace("overlapEstimates", estimates);
    stepWithEstimates.setDataStore(dataWithEstimates);
    ASSERT_TRUE(stepWithEstimates.execute()) << stepWithEstimates.getResult().dump();

    expectSameRegionsAndTranslations(*stateWithoutEstimates, *stateWithEstimates,
                                     stepWithoutEstimates.getOutput().value, stepWithEstimates.getOutput().value);
}

TEST(LightGlueStepTest, FullResolutionRefinementUnderHalfPixel) {
    constexpr double TRUE_DX = 42.35;   // décalage fractionnaire : impose l'interpolation parabolique sous-pixel
    constexpr double TRUE_DY = 7.4;
    constexpr double SIMULATED_SCALE = 2.5;
    constexpr float COARSE_ERROR_X = 2.f;
    constexpr float COARSE_ERROR_Y = -2.f;
    constexpr float SUBPIXEL_TOLERANCE = 0.25f;
    constexpr int ROW_START = 60;
    constexpr int ROW_END = 220;
    constexpr int ROW_STEP = 40;
    constexpr int COL_START = 90;
    constexpr int COL_END = 310;
    constexpr int COL_STEP = 55;
    constexpr float MATCH_CONFIDENCE = 0.95f;

    Fixtures fixtures;
    const cv::Mat stripA = fixtures.source(cv::Rect(0, 0, TILE_WIDTH, TILE_HEIGHT)).clone();
    const cv::Mat shiftMatrix = cv::Mat(cv::Matx23d(1.0, 0.0, TRUE_DX, 0.0, 1.0, TRUE_DY));
    cv::Mat stripB;
    cv::warpAffine(fixtures.source, stripB, shiftMatrix, cv::Size(TILE_WIDTH, TILE_HEIGHT),
                   cv::INTER_CUBIC | cv::WARP_INVERSE_MAP);

    DataNs::Matches matches;
    for (int row = ROW_START; row <= ROW_END; row += ROW_STEP) {
        for (int col = COL_START; col <= COL_END; col += COL_STEP) {
            matches.pointsInA.emplace_back(static_cast<float>(col), static_cast<float>(row));
            matches.pointsInB.emplace_back(static_cast<float>(col - TRUE_DX) + COARSE_ERROR_X,
                                           static_cast<float>(row - TRUE_DY) + COARSE_ERROR_Y);
            matches.confidenceScores.push_back(MATCH_CONFIDENCE);
        }
    }

    StitchingNs::refineMatchesAtFullResolution(stripA, stripB, matches, SIMULATED_SCALE);
    EXPECT_LT(std::abs(matches.translationX - static_cast<float>(TRUE_DX)), SUBPIXEL_TOLERANCE);
    EXPECT_LT(std::abs(matches.translationY - static_cast<float>(TRUE_DY)), SUBPIXEL_TOLERANCE);
}

namespace {

constexpr std::uint8_t PROTO_WIRE_VARINT = 0U;
constexpr std::uint8_t PROTO_WIRE_BYTES = 2U;
constexpr std::uint8_t PROTO_VARINT_MASK = 0x7FU;
constexpr std::uint8_t PROTO_VARINT_MORE = 0x80U;
constexpr unsigned int PROTO_VARINT_SHIFT = 7U;
constexpr std::uint64_t ONNX_IR_VERSION = 7U;
constexpr std::uint64_t ONNX_OPSET_VERSION = 14U;
constexpr std::uint64_t ONNX_TYPE_FLOAT = 1U;
constexpr std::uint64_t ONNX_TYPE_INT32 = 6U;
constexpr std::uint64_t ONNX_TYPE_INT64 = 7U;
constexpr std::uint32_t FIELD_MODEL_IR = 1U;
constexpr std::uint32_t FIELD_MODEL_GRAPH = 7U;
constexpr std::uint32_t FIELD_MODEL_OPSET = 8U;
constexpr std::uint32_t FIELD_OPSET_VERSION = 2U;
constexpr std::uint32_t FIELD_GRAPH_NODE = 1U;
constexpr std::uint32_t FIELD_GRAPH_NAME = 2U;
constexpr std::uint32_t FIELD_GRAPH_INITIALIZER = 5U;
constexpr std::uint32_t FIELD_GRAPH_INPUT = 11U;
constexpr std::uint32_t FIELD_GRAPH_OUTPUT = 12U;
constexpr std::uint32_t FIELD_NODE_OP_TYPE = 4U;
constexpr std::uint32_t FIELD_TENSOR_NAME = 8U;
constexpr std::uint32_t FIELD_TENSOR_RAW_DATA = 9U;

using ByteBuffer = std::vector<std::uint8_t>;

void appendVarint(ByteBuffer& out, std::uint64_t value) {
    while (value >= PROTO_VARINT_MORE) {
        out.push_back(static_cast<std::uint8_t>((value & PROTO_VARINT_MASK) | PROTO_VARINT_MORE));
        value >>= PROTO_VARINT_SHIFT;
    }
    out.push_back(static_cast<std::uint8_t>(value));
}

void appendTag(ByteBuffer& out, std::uint32_t fieldNumber, std::uint8_t wireType) {
    appendVarint(out, (static_cast<std::uint64_t>(fieldNumber) << 3U) | wireType);
}

struct VarintField {
    std::uint32_t fieldNumber;
    std::uint64_t value;
};

void appendVarintField(ByteBuffer& out, VarintField field) {
    appendTag(out, field.fieldNumber, PROTO_WIRE_VARINT);
    appendVarint(out, field.value);
}

void appendBytesField(ByteBuffer& out, std::uint32_t fieldNumber, const void* data, std::size_t size) {
    appendTag(out, fieldNumber, PROTO_WIRE_BYTES);
    appendVarint(out, size);
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    out.insert(out.end(), bytes, bytes + size);
}

void appendStringField(ByteBuffer& out, std::uint32_t fieldNumber, const std::string& text) {
    appendBytesField(out, fieldNumber, text.data(), text.size());
}

void appendMessageField(ByteBuffer& out, std::uint32_t fieldNumber, const ByteBuffer& message) {
    appendBytesField(out, fieldNumber, message.data(), message.size());
}

ByteBuffer encodeValueInfo(const std::string& name, std::uint64_t elemType, const std::vector<int64_t>& dims) {
    ByteBuffer shape;
    for (int64_t dimValue : dims) {
        ByteBuffer dim;
        if (dimValue >= 0) {
            appendVarintField(dim, {1U, static_cast<std::uint64_t>(dimValue)});
        } else {
            appendStringField(dim, 2U, "dyn");
        }
        appendMessageField(shape, 1U, dim);
    }
    ByteBuffer tensorType;
    appendVarintField(tensorType, {1U, elemType});
    appendMessageField(tensorType, 2U, shape);
    ByteBuffer typeProto;
    appendMessageField(typeProto, 1U, tensorType);
    ByteBuffer info;
    appendStringField(info, 1U, name);
    appendMessageField(info, 2U, typeProto);
    return info;
}

template <typename Element>
ByteBuffer encodeTensor(const std::string& name, std::uint64_t elemType, const std::vector<int64_t>& dims,
                        const std::vector<Element>& values) {
    ByteBuffer tensor;
    for (int64_t dim : dims) {
        appendVarintField(tensor, {1U, static_cast<std::uint64_t>(dim)});
    }
    appendVarintField(tensor, {2U, elemType});
    appendStringField(tensor, FIELD_TENSOR_NAME, name);
    appendBytesField(tensor, FIELD_TENSOR_RAW_DATA, values.data(), values.size() * sizeof(Element));
    return tensor;
}

ByteBuffer encodeIdentityNode(const std::string& inputName, const std::string& outputName) {
    ByteBuffer node;
    appendStringField(node, 1U, inputName);
    appendStringField(node, 2U, outputName);
    appendStringField(node, FIELD_NODE_OP_TYPE, "Identity");
    return node;
}

void appendKeypointsInitializer(ByteBuffer& graph, std::uint64_t keypointsType,
                                const std::vector<int64_t>& keypointsInt64) {
    const std::vector<int64_t> dims = {2, 4, 2};
    if (keypointsType == ONNX_TYPE_FLOAT) {
        std::vector<float> values;
        values.reserve(keypointsInt64.size());
        for (int64_t coord : keypointsInt64) values.push_back(static_cast<float>(coord));
        appendMessageField(graph, FIELD_GRAPH_INITIALIZER, encodeTensor("kpts_init", keypointsType, dims, values));
        return;
    }
    if (keypointsType == ONNX_TYPE_INT32) {
        std::vector<std::int32_t> values;
        values.reserve(keypointsInt64.size());
        for (int64_t coord : keypointsInt64) values.push_back(static_cast<std::int32_t>(coord));
        appendMessageField(graph, FIELD_GRAPH_INITIALIZER, encodeTensor("kpts_init", keypointsType, dims, values));
        return;
    }
    appendMessageField(graph, FIELD_GRAPH_INITIALIZER, encodeTensor("kpts_init", keypointsType, dims, keypointsInt64));
}

constexpr int64_t SYNTHETIC_KP_A0_X = 20;
constexpr int64_t SYNTHETIC_KP_A0_Y = 20;
constexpr int64_t SYNTHETIC_KP_A1_X = 36;
constexpr int64_t SYNTHETIC_KP_A1_Y = 36;
constexpr int64_t SYNTHETIC_KP_B0_X = 16;
constexpr int64_t SYNTHETIC_KP_B0_Y = 18;
constexpr int64_t SYNTHETIC_KP_B1_X = 32;
constexpr int64_t SYNTHETIC_KP_B1_Y = 34;
constexpr float SYNTHETIC_SCORE_HIGH_0 = 0.95f;
constexpr float SYNTHETIC_SCORE_HIGH_1 = 0.96f;
constexpr float SYNTHETIC_SCORE_HIGH_2 = 0.97f;
constexpr float SYNTHETIC_SCORE_LOW = 0.50f;

struct SyntheticBatchModelSpec {
    int64_t channels;
    std::uint64_t keypointsType;
};

void appendIdentityBatchNodes(ByteBuffer& graph, const std::string& graphName) {
    appendMessageField(graph, FIELD_GRAPH_NODE, encodeIdentityNode("kpts_init", "keypoints"));
    appendMessageField(graph, FIELD_GRAPH_NODE, encodeIdentityNode("matches_init", "matches"));
    appendMessageField(graph, FIELD_GRAPH_NODE, encodeIdentityNode("scores_init", "mscores"));
    appendStringField(graph, FIELD_GRAPH_NAME, graphName);
}

std::filesystem::path writeOnnxGraphModel(const std::filesystem::path& path, const ByteBuffer& graph) {
    ByteBuffer opset;
    appendVarintField(opset, {FIELD_OPSET_VERSION, ONNX_OPSET_VERSION});
    ByteBuffer model;
    appendVarintField(model, {FIELD_MODEL_IR, ONNX_IR_VERSION});
    appendMessageField(model, FIELD_MODEL_GRAPH, graph);
    appendMessageField(model, FIELD_MODEL_OPSET, opset);

    std::ofstream stream(path, std::ios::binary);
    stream.write(reinterpret_cast<const char*>(model.data()), static_cast<std::streamsize>(model.size()));
    require(stream.good(), "write synthetic ONNX model");
    return path;
}

std::filesystem::path writeSyntheticBatchModel(const std::filesystem::path& path, SyntheticBatchModelSpec spec) {
    // Ordre volontairement permuté pour l'image B afin de vérifier l'offset keypointCount + triple[2].
    const std::vector<int64_t> keypoints = {
        SYNTHETIC_KP_A0_X, SYNTHETIC_KP_A0_Y, SYNTHETIC_KP_A1_X, SYNTHETIC_KP_A0_Y,
        SYNTHETIC_KP_A0_X, SYNTHETIC_KP_A1_Y, SYNTHETIC_KP_A1_X, SYNTHETIC_KP_A1_Y,
        SYNTHETIC_KP_B1_X, SYNTHETIC_KP_B1_Y, SYNTHETIC_KP_B0_X, SYNTHETIC_KP_B1_Y,
        SYNTHETIC_KP_B1_X, SYNTHETIC_KP_B0_Y, SYNTHETIC_KP_B0_X, SYNTHETIC_KP_B0_Y,
    };
    const std::vector<int64_t> matches = {0, 0, 3, 0, 1, 2, 0, 2, 1, 0, 3, 0};
    const std::vector<float> scores = {
        SYNTHETIC_SCORE_HIGH_0, SYNTHETIC_SCORE_HIGH_1, SYNTHETIC_SCORE_HIGH_2, SYNTHETIC_SCORE_LOW};

    ByteBuffer graph;
    appendIdentityBatchNodes(graph, "batch_test");
    appendKeypointsInitializer(graph, spec.keypointsType, keypoints);
    appendMessageField(graph, FIELD_GRAPH_INITIALIZER, encodeTensor("matches_init", ONNX_TYPE_INT64, {4, 3}, matches));
    appendMessageField(graph, FIELD_GRAPH_INITIALIZER, encodeTensor("scores_init", ONNX_TYPE_FLOAT, {4}, scores));
    appendMessageField(graph, FIELD_GRAPH_INPUT, encodeValueInfo("images", ONNX_TYPE_FLOAT, {2, spec.channels, -1, -1}));
    appendMessageField(graph, FIELD_GRAPH_OUTPUT, encodeValueInfo("keypoints", spec.keypointsType, {2, 4, 2}));
    appendMessageField(graph, FIELD_GRAPH_OUTPUT, encodeValueInfo("matches", ONNX_TYPE_INT64, {4, 3}));
    appendMessageField(graph, FIELD_GRAPH_OUTPUT, encodeValueInfo("mscores", ONNX_TYPE_FLOAT, {4}));
    return writeOnnxGraphModel(path, graph);
}

std::pair<cv::Mat, cv::Mat> makeShiftedRgbStrips(const Fixtures& fixtures) {
    constexpr int STRIP_SIZE = 64;
    constexpr int SHIFT_X = 4;
    constexpr int SHIFT_Y = 2;
    cv::Mat source8Bit;
    fixtures.source.convertTo(source8Bit, CV_8U, 1.0 / DEPTH_SCALE);
    cv::Mat rgb;
    cv::cvtColor(source8Bit, rgb, cv::COLOR_GRAY2RGB);
    return {rgb(cv::Rect(0, 0, STRIP_SIZE, STRIP_SIZE)).clone(),
            rgb(cv::Rect(SHIFT_X, SHIFT_Y, STRIP_SIZE, STRIP_SIZE)).clone()};
}

void verifySyntheticBatchModel(const std::filesystem::path& modelPath, const cv::Mat& stripA, const cv::Mat& stripB) {
    constexpr float EXPECTED_DX = 4.f;
    constexpr float EXPECTED_DY = 2.f;
    constexpr float TOLERANCE = 0.5f;
    LightGlueNs::LightGlueMatcherClass matcher(Json{{"model_path", modelPath.string()}});
    DataNs::Matches matches;
    ASSERT_TRUE(matcher.match(stripA, stripB, {}, matches));
    ASSERT_EQ(matches.pointsInA.size(), 3U);
    ASSERT_EQ(matches.pointsInB.size(), 3U);
    ASSERT_EQ(matches.confidenceScores.size(), 3U);
    EXPECT_LT(std::abs(matches.translationX - EXPECTED_DX), TOLERANCE);
    EXPECT_LT(std::abs(matches.translationY - EXPECTED_DY), TOLERANCE);
}

}   // namespace

TEST(LightGlueStepTest, BatchModelSupportsInt64AndFloatKeypoints) {
    Fixtures fixtures;
    const auto [stripA, stripB] = makeShiftedRgbStrips(fixtures);

    const auto superpointV2 = writeSyntheticBatchModel(
        fixtures.directory / "superpoint_v2_int64.onnx", {1, ONNX_TYPE_INT64});
    verifySyntheticBatchModel(superpointV2, stripA, stripB);

    const auto diskV2 = writeSyntheticBatchModel(
        fixtures.directory / "disk_v2_int64.onnx", {3, ONNX_TYPE_INT64});
    verifySyntheticBatchModel(diskV2, stripA, stripB);

    const auto alikedV3 = writeSyntheticBatchModel(
        fixtures.directory / "aliked_v3_float.onnx", {3, ONNX_TYPE_FLOAT});
    verifySyntheticBatchModel(alikedV3, stripA, stripB);

    const auto invalidModel = writeSyntheticBatchModel(
        fixtures.directory / "invalid_int32.onnx", {3, ONNX_TYPE_INT32});
    LightGlueNs::LightGlueMatcherClass invalidMatcher(Json{{"model_path", invalidModel.string()}});
    DataNs::Matches ignored;
    EXPECT_THROW(invalidMatcher.match(stripA, stripB, {}, ignored), std::runtime_error);
}

namespace {

constexpr int SYNTHETIC_STRIP_SIZE = 64;
constexpr std::size_t DEFAULT_TOP_CAP = 150U;
constexpr std::size_t ABOVE_CAP_VALID_COUNT = 180U;
constexpr std::size_t BELOW_MIN_CONF_COUNT = 10U;
constexpr std::size_t SUB_CAP_COUNT = 10U;
constexpr std::size_t CUSTOM_CAP_COUNT = 25U;
constexpr std::size_t VALID_WITH_OUTLIERS_COUNT = 160U;
constexpr std::size_t OUT_OF_BOUNDS_HIGH_SCORE_COUNT = 20U;
constexpr float SUB_CAP_SCORE = 0.80f;
constexpr float BELOW_DEFAULT_SCORE = 0.50f;
constexpr float BASE_VALID_SCORE = 0.61f;
constexpr float SCORE_STEP = 0.002f;
constexpr float OUT_OF_BOUNDS_SCORE = 0.99f;
constexpr float TIED_SCORE = 0.855f;
constexpr float INVALID_COORD_HIGH = 80.0f;
constexpr float TEST_COORD_X_OFFSET = 10.0f;
constexpr float TEST_COORD_Y_OFFSET = 12.0f;
constexpr float SUBPIXEL_MATCH_OFFSET = 0.5f;
constexpr double FRACTIONAL_MAX_MATCHES = 1.5;
constexpr std::size_t SYNTHETIC_GRID_STRIDE = 50U;
constexpr int UNIFORM_PIXEL_VALUE = 128;

struct SyntheticMatchEntry {
    float ax;
    float ay;
    float bx;
    float by;
    float score;
};

struct PackedBatchTensors {
    std::vector<float> keypoints;
    std::vector<int64_t> matches;
    std::vector<float> scores;
};

PackedBatchTensors packCustomBatchTensors(const std::vector<SyntheticMatchEntry>& entries) {
    const std::size_t count = entries.size();
    PackedBatchTensors packed;
    packed.keypoints.assign(2U * count * 2U, 0.f);
    packed.matches.reserve(count * 3U);
    packed.scores.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        const std::size_t offsetA = index * 2U;
        const std::size_t offsetB = (count + index) * 2U;
        packed.keypoints[offsetA] = entries[index].ax;
        packed.keypoints[offsetA + 1U] = entries[index].ay;
        packed.keypoints[offsetB] = entries[index].bx;
        packed.keypoints[offsetB + 1U] = entries[index].by;
        packed.matches.push_back(0);
        packed.matches.push_back(static_cast<int64_t>(index));
        packed.matches.push_back(static_cast<int64_t>(index));
        packed.scores.push_back(entries[index].score);
    }
    return packed;
}

std::filesystem::path writeCustomBatchModel(const std::filesystem::path& path,
                                            const std::vector<SyntheticMatchEntry>& entries) {
    const int64_t count = static_cast<int64_t>(entries.size());
    const PackedBatchTensors packed = packCustomBatchTensors(entries);

    ByteBuffer graph;
    appendIdentityBatchNodes(graph, "custom_batch_test");
    appendMessageField(graph, FIELD_GRAPH_INITIALIZER, encodeTensor("kpts_init", ONNX_TYPE_FLOAT, {2, count, 2}, packed.keypoints));
    appendMessageField(graph, FIELD_GRAPH_INITIALIZER, encodeTensor("matches_init", ONNX_TYPE_INT64, {count, 3}, packed.matches));
    appendMessageField(graph, FIELD_GRAPH_INITIALIZER, encodeTensor("scores_init", ONNX_TYPE_FLOAT, {count}, packed.scores));
    appendMessageField(graph, FIELD_GRAPH_INPUT, encodeValueInfo("images", ONNX_TYPE_FLOAT, {2, 1, -1, -1}));
    appendMessageField(graph, FIELD_GRAPH_OUTPUT, encodeValueInfo("keypoints", ONNX_TYPE_FLOAT, {2, count, 2}));
    appendMessageField(graph, FIELD_GRAPH_OUTPUT, encodeValueInfo("matches", ONNX_TYPE_INT64, {count, 3}));
    appendMessageField(graph, FIELD_GRAPH_OUTPUT, encodeValueInfo("mscores", ONNX_TYPE_FLOAT, {count}));
    return writeOnnxGraphModel(path, graph);
}

std::pair<cv::Mat, cv::Mat> makeUniformStrips() {
    cv::Mat stripA(SYNTHETIC_STRIP_SIZE, SYNTHETIC_STRIP_SIZE, CV_8UC1, cv::Scalar(UNIFORM_PIXEL_VALUE));
    cv::Mat stripB(SYNTHETIC_STRIP_SIZE, SYNTHETIC_STRIP_SIZE, CV_8UC1, cv::Scalar(UNIFORM_PIXEL_VALUE));
    return {stripA, stripB};
}

}   // namespace

TEST(LightGlueStepTest, DefaultMinConfidenceIsZeroPointSixAndCapsAtTop150) {
    EXPECT_FLOAT_EQ(StepsNs::LightGlueInput::DEFAULT_MIN_CONFIDENCE, 0.6f);

    Fixtures fixtures;
    const auto [stripA, stripB] = makeUniformStrips();

    // 1) < 150 correspondances en ordre croissant : toutes conservées et triées par confiance décroissante.
    std::vector<SyntheticMatchEntry> subCapEntries;
    for (std::size_t i = 0; i < SUB_CAP_COUNT; ++i) {
        const float coord = TEST_COORD_X_OFFSET + static_cast<float>(i);
        const float score = BASE_VALID_SCORE + static_cast<float>(i) * SCORE_STEP;
        subCapEntries.push_back({coord, TEST_COORD_Y_OFFSET, coord - 1.0f, TEST_COORD_Y_OFFSET, score});
    }
    const auto subCapModel = writeCustomBatchModel(fixtures.directory / "sub_cap.onnx", subCapEntries);
    LightGlueNs::LightGlueMatcherClass subCapMatcher(Json{{"model_path", subCapModel.string()}});
    DataNs::Matches subCapMatches;
    ASSERT_TRUE(subCapMatcher.match(stripA, stripB, {}, subCapMatches));
    ASSERT_EQ(subCapMatches.pointsInA.size(), SUB_CAP_COUNT);
    ASSERT_EQ(subCapMatches.pointsInB.size(), SUB_CAP_COUNT);
    ASSERT_EQ(subCapMatches.confidenceScores.size(), SUB_CAP_COUNT);
    for (std::size_t i = 1; i < subCapMatches.confidenceScores.size(); ++i) {
        EXPECT_GE(subCapMatches.confidenceScores[i - 1U], subCapMatches.confidenceScores[i]);
    }
    EXPECT_FLOAT_EQ(subCapMatches.confidenceScores.front(),
                    BASE_VALID_SCORE + static_cast<float>(SUB_CAP_COUNT - 1U) * SCORE_STEP);
    EXPECT_FLOAT_EQ(subCapMatches.pointsInA.front().x,
                    TEST_COORD_X_OFFSET + static_cast<float>(SUB_CAP_COUNT - 1U));

    // 2) > 150 correspondances au-dessus de 0.6 (180 valides + 10 sous 0.6) : Top-150 décroissant + ordre déterministe.
    std::vector<SyntheticMatchEntry> aboveCapEntries;
    for (std::size_t i = 0; i < BELOW_MIN_CONF_COUNT; ++i) {
        const float coord = TEST_COORD_X_OFFSET + static_cast<float>(i);
        aboveCapEntries.push_back({coord, TEST_COORD_Y_OFFSET, coord, TEST_COORD_Y_OFFSET, BELOW_DEFAULT_SCORE});
    }
    for (std::size_t i = 0; i < ABOVE_CAP_VALID_COUNT; ++i) {
        const std::size_t colIndex = i % SYNTHETIC_GRID_STRIDE;
        const std::size_t rowIndex = i / SYNTHETIC_GRID_STRIDE;
        const float xA = 1.0f + static_cast<float>(colIndex);
        const float yA = 1.0f + static_cast<float>(rowIndex);
        // Inclut une paire d'égalités pour vérifier la stabilité déterministe (indices 100 et 101 à TIED_SCORE).
        const float score = (i == 100U || i == 101U) ? TIED_SCORE : BASE_VALID_SCORE + static_cast<float>(i) * SCORE_STEP;
        aboveCapEntries.push_back({xA, yA, xA + SUBPIXEL_MATCH_OFFSET, yA + SUBPIXEL_MATCH_OFFSET, score});
    }
    const auto aboveCapModel = writeCustomBatchModel(fixtures.directory / "above_cap.onnx", aboveCapEntries);
    LightGlueNs::LightGlueMatcherClass defaultCapMatcher(Json{{"model_path", aboveCapModel.string()}});
    DataNs::Matches topMatches;
    ASSERT_TRUE(defaultCapMatcher.match(stripA, stripB, {}, topMatches));
    ASSERT_EQ(topMatches.pointsInA.size(), DEFAULT_TOP_CAP);
    ASSERT_EQ(topMatches.pointsInB.size(), DEFAULT_TOP_CAP);
    ASSERT_EQ(topMatches.confidenceScores.size(), DEFAULT_TOP_CAP);
    for (std::size_t i = 1; i < topMatches.confidenceScores.size(); ++i) {
        EXPECT_GE(topMatches.confidenceScores[i - 1U], topMatches.confidenceScores[i]);
        EXPECT_GE(topMatches.confidenceScores[i], StepsNs::LightGlueInput::DEFAULT_MIN_CONFIDENCE);
    }
    // Vérifie synchronisation pointsInA / pointsInB / confidenceScores et élimination des 30 moins bons (>= 0.6).
    EXPECT_FLOAT_EQ(topMatches.confidenceScores.front(),
                    BASE_VALID_SCORE + static_cast<float>(ABOVE_CAP_VALID_COUNT - 1U) * SCORE_STEP);
    EXPECT_FLOAT_EQ(topMatches.pointsInB.front().x, topMatches.pointsInA.front().x + 0.5f);
    EXPECT_GT(topMatches.confidenceScores.back(),
              BASE_VALID_SCORE + static_cast<float>(ABOVE_CAP_VALID_COUNT - DEFAULT_TOP_CAP - 1U) * SCORE_STEP);

    // Vérifie que l'ordre d'origine est préservé sur les égalités (index 100 avant 101 -> xA = 1.0f avant 2.0f).
    std::vector<float> tiedAx;
    for (std::size_t i = 0; i < topMatches.confidenceScores.size(); ++i) {
        if (topMatches.confidenceScores[i] == TIED_SCORE) {
            tiedAx.push_back(topMatches.pointsInA[i].x);
        }
    }
    ASSERT_EQ(tiedAx.size(), 2U);
    EXPECT_FLOAT_EQ(tiedAx[0], 1.0f);
    EXPECT_FLOAT_EQ(tiedAx[1], 2.0f);

    // 3) max_matches configurable (25, et 0 = illimité) et rejet des valeurs invalides.
    LightGlueNs::LightGlueMatcherClass customCapMatcher(
        Json{{"model_path", aboveCapModel.string()}, {"max_matches", CUSTOM_CAP_COUNT}});
    DataNs::Matches customCapMatches;
    ASSERT_TRUE(customCapMatcher.match(stripA, stripB, {}, customCapMatches));
    EXPECT_EQ(customCapMatches.pointsInA.size(), CUSTOM_CAP_COUNT);

    LightGlueNs::LightGlueMatcherClass unlimitedMatcher(
        Json{{"model_path", aboveCapModel.string()}, {"max_matches", 0}});
    DataNs::Matches unlimitedMatches;
    ASSERT_TRUE(unlimitedMatcher.match(stripA, stripB, {}, unlimitedMatches));
    ASSERT_EQ(unlimitedMatches.pointsInA.size(), ABOVE_CAP_VALID_COUNT);
    for (std::size_t i = 1; i < unlimitedMatches.confidenceScores.size(); ++i) {
        EXPECT_GE(unlimitedMatches.confidenceScores[i - 1U], unlimitedMatches.confidenceScores[i]);
    }

    EXPECT_THROW(LightGlueNs::LightGlueMatcherClass(Json{{"model_path", aboveCapModel.string()}, {"max_matches", -1}}),
                 std::invalid_argument);
    EXPECT_THROW(LightGlueNs::LightGlueMatcherClass(
                     Json{{"model_path", aboveCapModel.string()}, {"max_matches", FRACTIONAL_MAX_MATCHES}}),
                 std::invalid_argument);
}

TEST(LightGlueStepTest, InvalidRestoredPointsDoNotEvictValidTopMatches) {
    Fixtures fixtures;
    const auto [stripA, stripB] = makeUniformStrips();

    std::vector<SyntheticMatchEntry> entries;
    // 20 points hors bornes (restorePoint() produira NaN) avec score très élevé 0.99.
    for (std::size_t i = 0; i < OUT_OF_BOUNDS_HIGH_SCORE_COUNT; ++i) {
        entries.push_back({INVALID_COORD_HIGH, INVALID_COORD_HIGH, TEST_COORD_X_OFFSET, TEST_COORD_Y_OFFSET, OUT_OF_BOUNDS_SCORE});
    }
    // 160 points valides entre 0.61 et ~0.93.
    for (std::size_t i = 0; i < VALID_WITH_OUTLIERS_COUNT; ++i) {
        const std::size_t colIndex = i % SYNTHETIC_GRID_STRIDE;
        const std::size_t rowIndex = i / SYNTHETIC_GRID_STRIDE;
        const float xA = 1.0f + static_cast<float>(colIndex);
        const float yA = 1.0f + static_cast<float>(rowIndex);
        entries.push_back({xA, yA, xA + 1.0f, yA, BASE_VALID_SCORE + static_cast<float>(i) * SCORE_STEP});
    }

    const auto modelPath = writeCustomBatchModel(fixtures.directory / "nan_eviction.onnx", entries);
    LightGlueNs::LightGlueMatcherClass matcher(Json{{"model_path", modelPath.string()}});
    DataNs::Matches matches;
    ASSERT_TRUE(matcher.match(stripA, stripB, {}, matches));
    ASSERT_EQ(matches.pointsInA.size(), DEFAULT_TOP_CAP);
    for (std::size_t i = 0; i < matches.pointsInA.size(); ++i) {
        EXPECT_TRUE(std::isfinite(matches.pointsInA[i].x));
        EXPECT_TRUE(std::isfinite(matches.pointsInA[i].y));
        EXPECT_TRUE(std::isfinite(matches.pointsInB[i].x));
        EXPECT_TRUE(std::isfinite(matches.pointsInB[i].y));
        EXPECT_LT(matches.confidenceScores[i], OUT_OF_BOUNDS_SCORE);
    }
}

namespace {

class RecordingFallbackMatcherClass : public StitchingNs::FeatureMatcherClass {
public:
    struct CapturedCall {
        cv::Size sizeA;
        cv::Size sizeB;
    };

    explicit RecordingFallbackMatcherClass(std::shared_ptr<std::vector<CapturedCall>> calls)
        : captured(std::move(calls)) {}

    bool match(const cv::Mat& imageA, const cv::Mat& imageB, const DataNs::PairContext& /*context*/,
               DataNs::Matches& matches) override {
        captured->push_back({imageA.size(), imageB.size()});
        for (int i = 0; i < 4; ++i) {
            matches.pointsInA.emplace_back(POINT_A + static_cast<float>(i), POINT_A);
            matches.pointsInB.emplace_back(POINT_B + static_cast<float>(i), POINT_B);
            matches.confidenceScores.push_back(SUB_CAP_SCORE);
        }
        matches.translationX = LOCAL_TRANSLATION;
        matches.translationY = LOCAL_TRANSLATION;
        return true;
    }

private:
    std::shared_ptr<std::vector<CapturedCall>> captured;
};

}   // namespace

TEST(LightGlueStepTest, FallsBackToNominalBandWhenOverlapEstimationFailsWithDifferentTileSizes) {
    constexpr int EXTRA_WIDTH = 1;
    constexpr int EXTRA_HEIGHT = 3;
    Fixtures fixtures;
    const cv::Mat blankA(TILE_HEIGHT, TILE_WIDTH, CV_16U, cv::Scalar(BLANK_PIXEL));
    const cv::Mat blankB(TILE_HEIGHT + EXTRA_HEIGHT, TILE_WIDTH + EXTRA_WIDTH, CV_16U, cv::Scalar(BLANK_PIXEL));
    const auto pathA = fixtures.directory / "diff_a.tif";
    const auto pathB = fixtures.directory / "diff_b.tif";
    ASSERT_TRUE(cv::imwrite(pathA.string(), blankA));
    ASSERT_TRUE(cv::imwrite(pathB.string(), blankB));

    auto tileA = std::make_shared<DataNs::TileClass>(0, pathA, std::filesystem::path(), blankA.cols, blankA.rows, blankA.type());
    auto tileB = std::make_shared<DataNs::TileClass>(1, pathB, std::filesystem::path(), blankB.cols, blankB.rows, blankB.type());
    tileA->setNeighbours(nullptr, tileB.get(), nullptr, nullptr);
    tileB->setNeighbours(tileA.get(), nullptr, nullptr, nullptr);

    auto recordedCalls = std::make_shared<std::vector<RecordingFallbackMatcherClass::CapturedCall>>();
    StepsNs::LightGlueStepClass step({"fixture.onnx"}, [recordedCalls](const Json&) {
        return std::make_unique<RecordingFallbackMatcherClass>(recordedCalls);
    });
    StepNs::DataStoreClass data;
    data.replace("tiles", DataNs::TileList{tileA, tileB});
    step.setDataStore(data);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    ASSERT_EQ(recordedCalls->size(), 1U);
    EXPECT_EQ(recordedCalls->at(0).sizeA, recordedCalls->at(0).sizeB);
    EXPECT_GE(recordedCalls->at(0).sizeA.width,
              OVERLAP_WIDTH + static_cast<int>(std::floor(StepsNs::NOMINAL_FALLBACK_MARGIN_FRACTION * TILE_WIDTH)));
    ASSERT_EQ(step.getOutput().value.size(), 1U);
    EXPECT_EQ(step.getOutput().value[0].featureMatches.pointsInA.size(), 4U);
}

TEST(LightGlueStepTest, ForwardsMaxMatchesAtLeastMinMatchesAndInvalidatesCache) {
    constexpr int SMALL_MIN_MATCHES = 4;
    constexpr int THRESHOLD_MIN_MATCHES = 150;
    constexpr int LARGE_MIN_MATCHES = 200;

    Fixtures fixtures;
    auto state = std::make_shared<State>();
    state->score = SUB_CAP_SCORE;
    StepsNs::LightGlueStepClass step({"fixture.onnx", SMALL_MIN_MATCHES}, factory(state));
    StepNs::DataStoreClass data;
    data.replace("tiles", fixtures.grid());
    step.setDataStore(data);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_EQ(state->creations, 1);
    EXPECT_EQ(state->lastMaxMatches, LightGlueNs::DEFAULT_MAXIMUM_MATCHES);

    Json config = step.getConfigJson();
    for (auto& parameter : config.at("parameters")) {
        if (parameter.value("name", "") == "minMatches") parameter["value"] = THRESHOLD_MIN_MATCHES;
    }
    step.importConfig(config);
    step.execute();
    EXPECT_EQ(state->creations, 1);
    EXPECT_EQ(state->lastMaxMatches, LightGlueNs::DEFAULT_MAXIMUM_MATCHES);

    for (auto& parameter : config.at("parameters")) {
        if (parameter.value("name", "") == "minMatches") parameter["value"] = LARGE_MIN_MATCHES;
    }
    step.importConfig(config);
    step.execute();
    EXPECT_EQ(state->creations, 2);
    EXPECT_EQ(state->lastMaxMatches, static_cast<std::size_t>(LARGE_MIN_MATCHES));
}
