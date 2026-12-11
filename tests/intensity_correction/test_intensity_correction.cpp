// tests/intensity_correction/test_intensity_correction.cpp
// Step intensity-correction : paramètres, échecs et estimation d'un gain connu sur de vraies tuiles 16 bits.
#include "core/data/algorithm_types.h"
#include "algorithms/brightness_equalization/output.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/cost_catalog.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/solver.h"
#include "core/data/tile.h"
#include "core/pipeline/pipeline.h"
#include "core/pipeline/pipeline_builder.h"
#include "core/step/data_store.h"
#include "core/io/pyramid_cache.h"
#include "core/io/tile_pixel_reader.h"
#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "steps/dynamic_programming_dijkstra_step.h"
#include "steps/intensity_correction_step.h"

#include <gtest/gtest.h>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <cmath>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

    using Json = nlohmann::json;
    namespace fs = std::filesystem;

    constexpr int RNG_SEED = 12345;
    constexpr int UNKNOWN_TILE_ID_A = 7;      // identifiants absents de la liste de tuiles
    constexpr int UNKNOWN_TILE_ID_B = 8;
    constexpr int TILE_WIDTH = 400;           // px
    constexpr int TILE_HEIGHT = 300;          // px
    constexpr int TILE_OFFSET_X = 200;        // px : coin de B dans A (recouvrement de 50 %)
    constexpr double OVERLAP_FRACTION = 0.5;  // recouvrement nominal donné à la corrélation de phase
    constexpr double TEXTURE_BLUR_SIGMA = 2.0;
    constexpr double TEXTURE_MIN = 2000.0;    // valeurs 16 bits : la plage laisse de la marge pour le gain sans saturer
    constexpr double TEXTURE_MAX = 40000.0;
    constexpr double TILE_B_GAIN = 1.25;      // B est 25 % plus lumineuse que A
    constexpr double GAIN_TOLERANCE = 0.02;   // erreur relative acceptée sur le rapport des gains
    constexpr double DIJKSTRA_FIELD_STRENGTH = 0.75;
    constexpr double NO_OVERLAP_GAP = 10.0;

    // Deux tuiles 16 bits img_C00_R00.tif et img_C01_R00.tif découpées dans la même texture : dans le recouvrement,
    // B vaut exactement TILE_B_GAIN fois A.
    void createTiles(const fs::path& directory, double tileBStorageScale = 1.0) {
        fs::remove_all(directory);
        fs::create_directories(directory);
        cv::Mat texture(TILE_HEIGHT, TILE_OFFSET_X + TILE_WIDTH, CV_32F);
        cv::RNG rng(RNG_SEED);
        rng.fill(texture, cv::RNG::UNIFORM, 0.0, 1.0);
        cv::GaussianBlur(texture, texture, cv::Size(), TEXTURE_BLUR_SIGMA);
        cv::normalize(texture, texture, TEXTURE_MIN, TEXTURE_MAX, cv::NORM_MINMAX);

        cv::Mat tileA, tileB;
        texture(cv::Rect(0, 0, TILE_WIDTH, TILE_HEIGHT)).convertTo(tileA, CV_16U);
        texture(cv::Rect(TILE_OFFSET_X, 0, TILE_WIDTH, TILE_HEIGHT)).convertTo(tileB, CV_16U, TILE_B_GAIN * tileBStorageScale);
        cv::imwrite((directory / "img_C00_R00.tif").string(), tileA);
        cv::imwrite((directory / "img_C01_R00.tif").string(), tileB);
    }

    DataNs::TileList makeRepeatedDijkstraTiles(const fs::path& directory) {
        createTiles(directory);
        const fs::path cacheDirectory = directory / "pyramids";
        IONs::PyramidCacheEntry entries[2];
        for (int index = 0; index < 2; ++index) {
            const fs::path source = directory / (index == 0 ? "img_C00_R00.tif" : "img_C01_R00.tif");
            std::string errorMessage;
            const bool prepared = IONs::preparePyramidCache(source, cacheDirectory, entries[index], errorMessage);
            EXPECT_TRUE(prepared) << errorMessage;
            if (!prepared) return {};
        }

        DataNs::TileList tiles;
        for (int id = 0; id < 4; ++id) {
            const IONs::PyramidCacheEntry& entry = entries[id % 2];
            const fs::path source = directory / (id % 2 == 0 ? "img_C00_R00.tif" : "img_C01_R00.tif");
            tiles.push_back(std::make_shared<DataNs::TileClass>(
                id, source, entry.pyramidPath, entry.width, entry.height, entry.type));
            tiles.back()->setGridPosition(id / 2, id % 2);
        }
        tiles[0]->setNeighbours(nullptr, tiles[1].get(), nullptr, tiles[2].get());
        tiles[1]->setNeighbours(tiles[0].get(), nullptr, nullptr, tiles[3].get());
        tiles[2]->setNeighbours(nullptr, tiles[3].get(), tiles[0].get(), nullptr);
        tiles[3]->setNeighbours(tiles[2].get(), nullptr, tiles[1].get(), nullptr);
        return tiles;
    }

    bool executeDijkstraStep(const DataNs::TileList& tiles,
                             const std::vector<DataNs::TilePositionData>& positions,
                             StepsNs::DynamicProgrammingDijkstraStepClass& step) {
        StepNs::DataStoreClass dataStore;
        dataStore.add("tiles", tiles);
        dataStore.add("positions", positions);
        DataNs::IntensityCorrection correction;
        correction.tileGains.assign(tiles.size(), 1.0);
        dataStore.add("intensityCorrection", correction);
        step.setDataStore(dataStore);
        return step.execute();
    }

    Json parameter(const std::string& valueType, const std::string& name, const Json& value) {
        return { {"valueType", valueType}, {"name", name}, {"value", value} };
    }

    // Script import -> phase-correlation -> intensity-correction. std::vector et non Json : avec nlohmann,
    // {x} à un seul élément ne donne pas un tableau.
    Json buildScript(const fs::path& directory, const std::string& method) {
        const std::vector<Json> steps = {
            {{"name", "import"}, {"parameters", std::vector<Json>{parameter("string", "path", directory.string())}}},
            {{"name", "phase-correlation"}, {"parameters", std::vector<Json>{parameter("float", "overlap", OVERLAP_FRACTION)}}},
            {{"name", "absolute-pos"}, {"parameters", std::vector<Json>{}}},
            {{"name", "intensity-correction"}, {"parameters", std::vector<Json>{parameter("string", "method", method)}}} };
        return { {"pipeline", {{"steps", steps}}} };
    }

    // Exécute le pipeline réel sur des tuiles fraîches et renvoie la correction estimée.
    // Si le pipeline échoue, son journal est affiché et la correction renvoyée est vide.
    // Le dossier porte le nom du test : ctest lance chaque test dans son propre processus, parfois en parallèle.
    DataNs::IntensityCorrection runPipeline(const std::string& method) {
        const fs::path directory = fs::temp_directory_path() /
            ("kikirpa_test_intensity_correction_" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
        createTiles(directory);
        PipelineNs::PipelineClass pipeline = PipelineNs::buildPipeline(buildScript(directory, method));
        std::string journal;
        const bool succeeded = pipeline.run([&](const std::string& message) { journal += message + "\n"; });
        EXPECT_TRUE(succeeded) << journal;
        DataNs::IntensityCorrection correction;
        if (succeeded) correction = pipeline.getDataStore().get<DataNs::IntensityCorrection>("intensityCorrection");
        fs::remove_all(directory);
        return correction;
    }

    // Configure un step seul avec les paramètres donnés, puis l'exécute sur le DataStoreClass donné.
    bool executeStep(StepsNs::IntensityCorrectionStepClass& step, StepNs::DataStoreClass& dataStore,
        const std::vector<Json>& parameters = {}) {
        step.importConfig({ {"name", "intensity-correction"}, {"parameters", parameters} });
        step.setDataStore(dataStore);
        return step.execute();
    }

    std::string errorOf(const StepsNs::IntensityCorrectionStepClass& step) {
        return step.getResult().value("error", "");
    }

}

TEST(IntensityCorrectionStepTest, IsRegisteredUnderItsName) {
    const auto step = PipelineNs::createStep("intensity-correction");
    ASSERT_NE(step, nullptr);
    EXPECT_EQ(step->getConfigJson().at("name"), "intensity-correction");
}

TEST(IntensityCorrectionStepTest, RecoversKnownTileGain) {
    const DataNs::IntensityCorrection correction = runPipeline("gain");

    ASSERT_EQ(correction.tileGains.size(), 2u);
    // Le gain d'une tuile est sa luminosité relative (la correction divise par le gain) : B étant TILE_B_GAIN fois
    // plus lumineuse que A, gainB / gainA = TILE_B_GAIN.
    const double estimatedRatio = correction.tileGains[1] / correction.tileGains[0];
    EXPECT_NEAR(estimatedRatio / TILE_B_GAIN, 1.0, GAIN_TOLERANCE);
    EXPECT_DOUBLE_EQ(correction.fieldStrength, 0.0);   // la méthode "gain" n'estime pas de champ d'éclairage
    EXPECT_TRUE(correction.isolatedTileIndices.empty());
}

TEST(IntensityCorrectionStepTest, ReadsSourceWhenPyramidCacheIsInvalid) {
    const fs::path directory = fs::temp_directory_path() / "kikirpa_test_intensity_invalid_tile_cache";
    createTiles(directory);
    // Un TIFF avec un seul niveau ne constitue pas un cache pyramidal valide.
    const fs::path invalidCache = directory / "single_level_cache.tif";
    fs::copy_file(directory / "img_C00_R00.tif", invalidCache);
    const DataNs::TileList tiles{
        std::make_shared<DataNs::TileClass>(0, directory / "img_C00_R00.tif",
            invalidCache, TILE_WIDTH, TILE_HEIGHT, CV_16UC1),
        std::make_shared<DataNs::TileClass>(1, directory / "img_C01_R00.tif",
            invalidCache, TILE_WIDTH, TILE_HEIGHT, CV_16UC1)
    };

    StepNs::DataStoreClass store;
    store.add("tiles", tiles);
    store.add("matches", std::vector<DataNs::PairMatches>{{0, 1, DataNs::Direction::Right, {}}});
    store.add("positions", std::vector<DataNs::TilePositionData>{
        {0, {0.0, 0.0}, 0.0}, {1, {TILE_OFFSET_X, 0.0}, 0.0}
    });
    StepsNs::IntensityCorrectionStepClass step;
    const bool succeeded = executeStep(step, store, {parameter("string", "method", "gain")});
    fs::remove_all(directory);

    ASSERT_TRUE(succeeded) << errorOf(step);
    const auto& correction = store.get<DataNs::IntensityCorrection>("intensityCorrection");
    ASSERT_EQ(correction.tileGains.size(), 2u);
    EXPECT_NEAR(correction.tileGains[1] / correction.tileGains[0] / TILE_B_GAIN, 1.0, GAIN_TOLERANCE);
    EXPECT_TRUE(correction.isolatedTileIndices.empty());
}

TEST(IntensityCorrectionStepTest, FusesTilesUsingTheirImportedDepths) {
    constexpr int EFFECTIVE_DEPTH = 12;
    constexpr double MAXIMUM_12_BIT = 4095.0;
    constexpr double MAXIMUM_16_BIT = 65535.0;
    const auto directory = fs::temp_directory_path() / "kikirpa_test_intensity_imported_depth";
    createTiles(directory, MAXIMUM_12_BIT / MAXIMUM_16_BIT);

    auto script = buildScript(directory, "gain");
    const Json tiles = Json::array({
        {{"file", "img_C00_R00.tif"}, {"row", 0}, {"column", 0}},
        {{"file", "img_C01_R00.tif"}, {"row", 0}, {"column", 1}, {"effectiveBitDepth", EFFECTIVE_DEPTH}}
    });
    auto& steps = script["pipeline"]["steps"];
    steps[0]["parameters"].push_back(parameter("json", "tiles", tiles));
    steps.push_back({{"name", "dynamic-programming-dijkstra"}, {"parameters", Json::array()}});
    steps.push_back({{"name", "fusion"}, {"parameters", Json::array({
        parameter("string", "cacheDirectory", (directory / "fusion").string())})}});
    auto pipeline = PipelineNs::buildPipeline(script);
    std::string journal;
    const bool succeeded = pipeline.run([&](const std::string& message) { journal += message + '\n'; });
    const auto& store = pipeline.getDataStore();
    const cv::Mat source = cv::imread((directory / "img_C01_R00.tif").string(), cv::IMREAD_UNCHANGED);
    cv::Mat mosaic;
    if (succeeded)
        mosaic = cv::imread(store.get<DataNs::Mosaic>("mosaic").imagePath.string(), cv::IMREAD_UNCHANGED);
    fs::remove_all(directory);
    ASSERT_TRUE(succeeded) << journal;
    ASSERT_FALSE(source.empty());
    ASSERT_FALSE(mosaic.empty());

    const auto& importedTiles = store.get<DataNs::TileList>("tiles");
    ASSERT_EQ(importedTiles.size(), 2u);
    EXPECT_EQ(importedTiles[0]->getEffectiveBitDepth(), 0);
    EXPECT_EQ(importedTiles[1]->getEffectiveBitDepth(), EFFECTIVE_DEPTH);
    EXPECT_EQ(mosaic.size(), cv::Size(TILE_WIDTH + TILE_OFFSET_X, TILE_HEIGHT));
    // À droite du bord de A, la mosaïque ne contient que des pixels de B.
    const cv::Point probeInB(TILE_OFFSET_X + TILE_OFFSET_X / 2, TILE_HEIGHT / 2);
    const cv::Point probeInMosaic = probeInB + cv::Point(TILE_OFFSET_X, 0);
    ASSERT_TRUE(cv::Rect(cv::Point(), mosaic.size()).contains(probeInMosaic));
    const double input = cv::mean(source(cv::Rect(probeInB, cv::Size(1, 1))))[0];
    const double expected = input * MAXIMUM_16_BIT / MAXIMUM_12_BIT / std::sqrt(TILE_B_GAIN);
    const double actual = cv::mean(mosaic(cv::Rect(probeInMosaic, cv::Size(1, 1))))[0];
    EXPECT_NEAR(actual / expected, 1.0, GAIN_TOLERANCE);
}

TEST(IntensityCorrectionStepTest, KeepsGainsCenteredOnOne) {
    const DataNs::IntensityCorrection correction = runPipeline("gain-and-field");

    ASSERT_EQ(correction.tileGains.size(), 2u);
    const double logSum = std::log(correction.tileGains[0]) + std::log(correction.tileGains[1]);
    EXPECT_NEAR(logSum, 0.0, 1e-6);   // la moyenne des logarithmes des gains est nulle
}

TEST(IntensityCorrectionStepTest, RejectsUnknownMethod) {
    StepsNs::IntensityCorrectionStepClass step;
    StepNs::DataStoreClass dataStore;
    dataStore.add("tiles", DataNs::TileList{});
    dataStore.add("matches", std::vector<DataNs::PairMatches>{});
    dataStore.add("positions", std::vector<DataNs::TilePositionData>{});

    EXPECT_FALSE(executeStep(step, dataStore, { parameter("string", "method", "foo") }));
    EXPECT_NE(errorOf(step).find("foo"), std::string::npos);
}

TEST(IntensityCorrectionStepTest, FailsWithoutMatches) {
    StepsNs::IntensityCorrectionStepClass step;
    StepNs::DataStoreClass dataStore;
    dataStore.add("tiles", DataNs::TileList{});

    EXPECT_FALSE(executeStep(step, dataStore));
    EXPECT_NE(errorOf(step).find("matches"), std::string::npos);
}

TEST(IntensityCorrectionStepTest, FailsOnUnknownTileId) {
    StepsNs::IntensityCorrectionStepClass step;
    StepNs::DataStoreClass dataStore;
    dataStore.add("tiles", DataNs::TileList{});   // aucune tuile : tout identifiant des matches est inconnu
    dataStore.add("matches", std::vector<DataNs::PairMatches>{{UNKNOWN_TILE_ID_A, UNKNOWN_TILE_ID_B, DataNs::Direction::Right, {}}});
    dataStore.add("positions", std::vector<DataNs::TilePositionData>{});

    EXPECT_FALSE(executeStep(step, dataStore));
    EXPECT_NE(errorOf(step).find("unknown tile id " + std::to_string(UNKNOWN_TILE_ID_A)), std::string::npos);
}

TEST(IntensityCorrectionStepTest, RejectsInvalidAlgorithmParameter) {
    StepsNs::IntensityCorrectionStepClass step;
    StepNs::DataStoreClass dataStore;
    dataStore.add("tiles", DataNs::TileList{});
    dataStore.add("matches", std::vector<DataNs::PairMatches>{});
    dataStore.add("positions", std::vector<DataNs::TilePositionData>{});

    EXPECT_FALSE(executeStep(step, dataStore, { parameter("int", "iterationCount", 0) }));
    EXPECT_NE(errorOf(step).find("invalid parameters"), std::string::npos);
}

// La sortie du step est bien celle que lit le step dynamic-programming-dijkstra (type, clé et sens de la division).
TEST(IntensityCorrectionStepTest, FeedsDynamicProgrammingDijkstraStep) {
    const fs::path directory = fs::temp_directory_path() / "kikirpa_test_intensity_to_dijkstra";
    createTiles(directory);
    PipelineNs::PipelineClass pipeline = PipelineNs::buildPipeline(buildScript(directory, "gain"));
    std::string journal;
    ASSERT_TRUE(pipeline.run([&](const std::string& message) { journal += message + '\n'; })) << journal;

    const StepNs::DataStoreClass& pipelineStore = pipeline.getDataStore();
    StepNs::DataStoreClass dijkstraStore;
    dijkstraStore.add("tiles", pipelineStore.get<DataNs::TileList>("tiles"));
    dijkstraStore.add("positions", std::vector<DataNs::TilePositionData>{
        {0, cv::Point2d(0.0, 0.0), 0.0}, {1, cv::Point2d(TILE_OFFSET_X, 0.0), 0.0} });
    DataNs::IntensityCorrection correction =
        pipelineStore.get<DataNs::IntensityCorrection>("intensityCorrection");
    correction.fieldStrength = DIJKSTRA_FIELD_STRENGTH;
    dijkstraStore.add("intensityCorrection", correction);

    StepsNs::DynamicProgrammingDijkstraStepClass dijkstraStep;
    dijkstraStep.setDataStore(dijkstraStore);
    EXPECT_TRUE(dijkstraStep.execute()) << dijkstraStep.getResult().dump();
    EXPECT_EQ(dijkstraStep.getOutput().seamlines.size(), 1u);
    EXPECT_TRUE(dijkstraStep.getOutput().fallbackPairs.empty());

    const DataNs::TileList tiles = pipelineStore.get<DataNs::TileList>("tiles");
    const cv::Mat imageA = IONs::readTileLevel(tiles[0]->getSource(), tiles[0]->getTiff(), 0);
    const cv::Mat imageB = IONs::readTileLevel(tiles[1]->getSource(), tiles[1]->getTiff(), 0);
    const auto [areaA, areaB] = OverlapEstimationNs::OverlapEstimatorClass::computeCommonAreas(
        imageA.size(), imageB.size(), cv::Point2d(TILE_OFFSET_X, 0.0));
    const cv::Mat correctedA = BrightnessEqualizationNs::OutputClass::correctRegion(
        imageA(areaA), {areaA.tl(), imageA.size()}, correction.tileGains[0], correction.fieldStrength);
    const cv::Mat correctedB = BrightnessEqualizationNs::OutputClass::correctRegion(
        imageB(areaB), {areaB.tl(), imageB.size()}, correction.tileGains[1], correction.fieldStrength);
    const auto expectedPath = DynamicProgrammingDijkstraNs::solveEdge(
        DynamicProgrammingDijkstraNs::computeCost(correctedA, correctedB,
            DynamicProgrammingDijkstraNs::CostFunction::ColorGradient,
            DynamicProgrammingDijkstraNs::CostMapParameters()).treated,
        DynamicProgrammingDijkstraNs::SolverMethod::DynamicProgramming).path;
    ASSERT_EQ(dijkstraStep.getOutput().seamlines.front().points.size(), expectedPath.size());
    for (std::size_t i = 0; i < expectedPath.size(); ++i)
        EXPECT_EQ(dijkstraStep.getOutput().seamlines.front().points[i],
                  cv::Point2d(TILE_OFFSET_X + expectedPath[i].x, expectedPath[i].y));
    fs::remove_all(directory);
}

TEST(IntensityCorrectionStepTest, IsolatesPairsWithoutOverlap) {
    const fs::path directory = fs::temp_directory_path() / "kikirpa_test_dijkstra_pair_without_overlap";
    createTiles(directory);
    PipelineNs::PipelineClass pipeline = PipelineNs::buildPipeline(buildScript(directory, "gain"));
    ASSERT_TRUE(pipeline.run([](const std::string&) {}));

    const StepNs::DataStoreClass& store = pipeline.getDataStore();
    const DataNs::TileList tiles = store.get<DataNs::TileList>("tiles");
    StepNs::DataStoreClass dijkstraStore;
    dijkstraStore.add("tiles", tiles);
    dijkstraStore.add("positions", std::vector<DataNs::TilePositionData>{
        {tiles[0]->getId(), {0.0, 0.0}, 0.0},
        {tiles[1]->getId(), {TILE_WIDTH + NO_OVERLAP_GAP, 0.0}, 0.0}
    });
    dijkstraStore.add("intensityCorrection",
        store.get<DataNs::IntensityCorrection>("intensityCorrection"));

    StepsNs::DynamicProgrammingDijkstraStepClass step;
    step.setDataStore(dijkstraStore);
    EXPECT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_TRUE(step.getOutput().seamlines.empty());
    ASSERT_EQ(step.getOutput().fallbackPairs.size(), 1u);
    EXPECT_EQ(step.getOutput().fallbackPairs.front(),
              std::make_pair(tiles[0]->getId(), tiles[1]->getId()));
    ASSERT_EQ(step.getResult()["fallbackPairs"].size(), 1u);
    fs::remove_all(directory);
}

TEST(DynamicProgrammingDijkstraStepTest, OffsetTileJunctionEndpointsShareMosaicCoordinates) {
    const fs::path directory = fs::temp_directory_path() / "kikirpa_test_dijkstra_offset_junctions";
    DataNs::TileList tiles = makeRepeatedDijkstraTiles(directory);
    ASSERT_EQ(tiles.size(), 4u);
    const std::vector<DataNs::TilePositionData> positions = {
        {0, {-100.8, -200.8}, 0.0}, {1, {219.4, -195.4}, 0.0},
        {2, {-95.7, 39.4}, 0.0}, {3, {224.2, 44.5}, 0.0}
    };

    StepsNs::DynamicProgrammingDijkstraStepClass step;
    const bool succeeded = executeDijkstraStep(tiles, positions, step);
    fs::remove_all(directory);
    ASSERT_TRUE(succeeded) << step.getResult().dump();
    ASSERT_EQ(step.getOutput().seamlines.size(), 4u);
    EXPECT_EQ(step.getOutput().territories.size(), tiles.size());
    EXPECT_TRUE(step.getOutput().fallbackPairs.empty());

    const DataNs::Seamline* top = nullptr;
    const DataNs::Seamline* bottom = nullptr;
    const DataNs::Seamline* left = nullptr;
    const DataNs::Seamline* right = nullptr;
    for (const DataNs::Seamline& seamline : step.getOutput().seamlines) {
        if (seamline.tileIdA == 0 && seamline.tileIdB == 1) top = &seamline;
        if (seamline.tileIdA == 2 && seamline.tileIdB == 3) bottom = &seamline;
        if (seamline.tileIdA == 0 && seamline.tileIdB == 2) left = &seamline;
        if (seamline.tileIdA == 1 && seamline.tileIdB == 3) right = &seamline;
    }
    ASSERT_NE(top, nullptr);
    ASSERT_NE(bottom, nullptr);
    ASSERT_NE(left, nullptr);
    ASSERT_NE(right, nullptr);
    ASSERT_FALSE(top->points.empty());
    ASSERT_FALSE(bottom->points.empty());
    ASSERT_FALSE(left->points.empty());
    ASSERT_FALSE(right->points.empty());
    EXPECT_EQ(top->points.back(), bottom->points.front());
    EXPECT_EQ(left->points.back(), right->points.front());
}

TEST(DynamicProgrammingDijkstraStepTest, DisjointJunctionOverlapsKeepIndependentSeams) {
    const fs::path directory = fs::temp_directory_path() / "kikirpa_test_dijkstra_disjoint_junction";
    DataNs::TileList tiles = makeRepeatedDijkstraTiles(directory);
    ASSERT_EQ(tiles.size(), 4u);
    constexpr double HORIZONTAL_OFFSET = 320.0;
    constexpr double VERTICAL_OFFSET = 240.0;
    constexpr double BOTTOM_ROW_SHIFT = 100.0;
    const std::vector<DataNs::TilePositionData> positions = {
        {0, {0.0, 0.0}, 0.0}, {1, {HORIZONTAL_OFFSET, 0.0}, 0.0},
        {2, {BOTTOM_ROW_SHIFT, VERTICAL_OFFSET}, 0.0},
        {3, {HORIZONTAL_OFFSET + BOTTOM_ROW_SHIFT, VERTICAL_OFFSET}, 0.0}
    };

    StepsNs::DynamicProgrammingDijkstraStepClass step;
    const bool succeeded = executeDijkstraStep(tiles, positions, step);
    fs::remove_all(directory);
    ASSERT_TRUE(succeeded) << step.getResult().dump();
    EXPECT_EQ(step.getOutput().seamlines.size(), 4u);
    EXPECT_TRUE(step.getOutput().fallbackPairs.empty()) << step.getResult().dump();
}

TEST(DynamicProgrammingDijkstraStepTest, OneRowOverlapStillProducesSeams) {
    const fs::path directory = fs::temp_directory_path() / "kikirpa_test_dijkstra_one_row_overlap";
    DataNs::TileList tiles = makeRepeatedDijkstraTiles(directory);
    ASSERT_EQ(tiles.size(), 4u);
    const std::vector<DataNs::TilePositionData> positions = {
        {0, {0.0, 0.0}, 0.0}, {1, {320.0, 299.0}, 0.0},
        {2, {5.0, 0.0}, 0.0}, {3, {325.0, 299.0}, 0.0}
    };

    StepsNs::DynamicProgrammingDijkstraStepClass step;
    const bool succeeded = executeDijkstraStep(tiles, positions, step);
    fs::remove_all(directory);
    ASSERT_TRUE(succeeded) << step.getResult().dump();
    EXPECT_EQ(step.getOutput().seamlines.size(), 4u);
    EXPECT_TRUE(step.getOutput().fallbackPairs.empty());
}

TEST(DynamicProgrammingDijkstraStepTest, SparseHighGridCoordinatesDoNotScanEmptyCells) {
    const fs::path directory = fs::temp_directory_path() / "kikirpa_test_dijkstra_sparse_grid";
    DataNs::TileList tiles = makeRepeatedDijkstraTiles(directory);
    ASSERT_EQ(tiles.size(), 4u);
    tiles.resize(2);
    constexpr int SPARSE_GRID_INDEX = 100000;
    tiles[0]->setGridPosition(SPARSE_GRID_INDEX, SPARSE_GRID_INDEX);
    tiles[1]->setGridPosition(SPARSE_GRID_INDEX, SPARSE_GRID_INDEX + 1);
    tiles[0]->setNeighbours(nullptr, tiles[1].get(), nullptr, nullptr);
    tiles[1]->setNeighbours(tiles[0].get(), nullptr, nullptr, nullptr);
    const std::vector<DataNs::TilePositionData> positions = {
        {0, {0.0, 0.0}, 0.0}, {1, {TILE_OFFSET_X, 0.0}, 0.0}
    };

    StepsNs::DynamicProgrammingDijkstraStepClass step;
    const bool succeeded = executeDijkstraStep(tiles, positions, step);
    fs::remove_all(directory);
    ASSERT_TRUE(succeeded) << step.getResult().dump();
    ASSERT_EQ(step.getOutput().seamlines.size(), 1u);
    EXPECT_TRUE(step.getOutput().fallbackPairs.empty());
}
