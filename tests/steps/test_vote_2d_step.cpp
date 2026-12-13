// tests/steps/test_vote_2d_step.cpp
#include "steps/vote_2d_step.h"

#include "core/checkpoint/checkpoint.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/pipeline/pipeline.h"
#include "core/pipeline/pipeline_builder.h"
#include "core/step/data_store.h"
#include "steps/absolute_pos_step.h"
#include "steps/manual_matches_step.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/types.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {

    constexpr int INLIER_COUNT = 6;
    constexpr int OUTLIER_COUNT = 2;
    constexpr int HIGH_MIN_INLIERS = 50;
    constexpr float TRUE_SHIFT_X = 50.0f;
    constexpr float TRUE_SHIFT_Y = -30.0f;
    constexpr float OUTLIER_SHIFT_X = 240.0f;
    constexpr float OUTLIER_SHIFT_Y = 180.0f;
    constexpr float BASE_COORDINATE_X = 200.0f;
    constexpr float BASE_COORDINATE_Y = 150.0f;
    constexpr float COORDINATE_STEP = 10.0f;
    constexpr float INLIER_SCORE = 0.9f;
    constexpr float OUTLIER_SCORE = 0.2f;
    constexpr float SPREAD_OFFSET = 2.0f;
    constexpr float RELAXED_THRESHOLD = 3.5f;
    constexpr float INVALID_NEGATIVE = -1.0f;
    constexpr double TOLERANCE = 1e-4;
    constexpr int PIPELINE_TILE_WIDTH = 400;    // tuiles du test de bout en bout avec absolute-pos
    constexpr int PIPELINE_TILE_HEIGHT = 300;
    constexpr int PERIODIC_MODE_COUNT = 8;
    constexpr float PERIODIC_SHIFT_X = 150.0f;
    constexpr float CLOSE_PERIODIC_SHIFT_X = 54.0f;
    constexpr float DIAGONAL_PERIODIC_SHIFT_X = 52.25f;
    constexpr float DIAGONAL_PERIODIC_SHIFT_Y = -27.75f;
    constexpr float LIGHTGLUE_DOWNSCALE = 2.5f;
    constexpr float HALF_CONFIDENCE = 0.5f;
    constexpr float INVALID_HIGH_RATIO = 1.5f;
    constexpr float CLUSTER_LEFT_DX = 0.9f;
    constexpr float CLUSTER_RIGHT_DX = 3.0f;
    constexpr float EXPECTED_NO_PENALTY_CONFIDENCE = 0.1125f;
    constexpr int SPLIT_CLUSTER_COUNT = 7;
    constexpr float DIAGONAL_NOISE_PX = 1.6f;
    constexpr float MODERATE_SCORE = 0.40f;
    constexpr float PERIODIC_SCORE = 0.35f;
    constexpr float STRONG_OUTLIER_SCORE = 0.70f;
    constexpr float WEAK_INLIER_SCORE = 0.30f;
    constexpr float DOMINANT_OUTLIER_SCORE = 0.95f;

    struct TestDirectory {
        std::filesystem::path path;
        TestDirectory() {
            const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
            path = std::filesystem::temp_directory_path() / ("vote-2d-step-test-" + std::to_string(stamp));
            std::filesystem::create_directories(path);
        }
        ~TestDirectory() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    };

    struct PairFixture {
        int tileIdA = 0;
        int tileIdB = 1;
        int inlierCount = INLIER_COUNT;
        int outlierCount = OUTLIER_COUNT;
    };

    DataNs::PairMatches makePairWithOutliers(const PairFixture& fixture = {}) {
        DataNs::PairMatches pair;
        pair.tileIdA = fixture.tileIdA;
        pair.tileIdB = fixture.tileIdB;
        pair.direction = DataNs::Direction::Right;
        for (int index = 0; index < fixture.inlierCount; ++index) {
            const float offset = static_cast<float>(index) * COORDINATE_STEP;
            const cv::Point2f pointB(BASE_COORDINATE_X + offset, BASE_COORDINATE_Y + offset);
            pair.featureMatches.pointsInB.push_back(pointB);
            pair.featureMatches.pointsInA.emplace_back(pointB.x + TRUE_SHIFT_X, pointB.y + TRUE_SHIFT_Y);
            pair.featureMatches.confidenceScores.push_back(INLIER_SCORE);
        }
        for (int index = 0; index < fixture.outlierCount; ++index) {
            const float offset = static_cast<float>(index) * COORDINATE_STEP;
            const cv::Point2f pointB(BASE_COORDINATE_X + offset, BASE_COORDINATE_Y);
            pair.featureMatches.pointsInB.push_back(pointB);
            pair.featureMatches.pointsInA.emplace_back(pointB.x + OUTLIER_SHIFT_X + offset,
                                                       pointB.y + OUTLIER_SHIFT_Y - offset);
            pair.featureMatches.confidenceScores.push_back(OUTLIER_SCORE);
        }
        return pair;
    }

    std::vector<DataNs::PairMatches> twoPairs() {
        return {makePairWithOutliers({0, 1, INLIER_COUNT, OUTLIER_COUNT}),
                makePairWithOutliers({1, 2, 1, OUTLIER_COUNT})};
    }

    // Test 1 : Vérifie le filtrage nominal des points aberrants, la mise à jour de la translation (dx, dy) et le retrait des paires invalides.
    TEST(Vote2DStep, FiltersOutliersAndUpdatesTranslationInDataStore) {
        StepNs::DataStoreClass store;
        store.replace("matches", twoPairs());
        StepsNs::Vote2DStepClass step;
        step.setDataStore(store);

        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        const auto& kept = store.get<std::vector<DataNs::PairMatches>>("matches");
        ASSERT_EQ(kept.size(), 1U);
        EXPECT_EQ(kept[0].tileIdA, 0);
        EXPECT_EQ(kept[0].tileIdB, 1);
        EXPECT_EQ(kept[0].featureMatches.pointsInA.size(), static_cast<std::size_t>(INLIER_COUNT));
        EXPECT_EQ(kept[0].featureMatches.pointsInB.size(), static_cast<std::size_t>(INLIER_COUNT));
        EXPECT_EQ(kept[0].featureMatches.confidenceScores.size(), static_cast<std::size_t>(INLIER_COUNT));
        EXPECT_NEAR(kept[0].featureMatches.translationX, TRUE_SHIFT_X, TOLERANCE);
        EXPECT_NEAR(kept[0].featureMatches.translationY, TRUE_SHIFT_Y, TOLERANCE);
        EXPECT_EQ(step.getResult().at("kept").get<int>(), 1);
        EXPECT_EQ(step.getResult().at("removed").get<int>(), 1);
        EXPECT_EQ(step.getResult().at("failures").size(), 1U);
    }

    // Test 2 : Vérifie que Vote2D publie une liste vide (sans échouer) si aucune paire n'a assez d'inliers, afin que manual-matches puisse prendre le relais.
    TEST(Vote2DStep, PublishesEmptyMatchesWhenNoPairHasEnoughInliers) {
        StepNs::DataStoreClass store;
        store.replace("matches", twoPairs());
        StepsNs::Vote2DInput input;
        input.minInliers = HIGH_MIN_INLIERS;
        StepsNs::Vote2DStepClass step(input);
        step.setDataStore(store);

        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        EXPECT_EQ(step.getResult().at("kept").get<int>(), 0);
        EXPECT_EQ(step.getResult().at("failures").size(), 2U);
        EXPECT_TRUE(step.getOutput().value.empty());
        EXPECT_TRUE(store.get<std::vector<DataNs::PairMatches>>("matches").empty());
    }

    // Test 3 : Vérifie la prise en compte des paramètres injectés depuis le script JSON pour remplacer les valeurs par défaut.
    TEST(Vote2DStep, ReadsParametersFromScript) {
        DataNs::PairMatches pair = makePairWithOutliers({0, 1, 4, 0});
        pair.featureMatches.pointsInA[0].x += SPREAD_OFFSET;
        pair.featureMatches.pointsInA[1].x -= SPREAD_OFFSET;

        StepNs::DataStoreClass store;
        store.replace("matches", std::vector<DataNs::PairMatches>{pair});
        StepsNs::Vote2DStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        EXPECT_TRUE(store.get<std::vector<DataNs::PairMatches>>("matches").empty());

        store.replace("matches", std::vector<DataNs::PairMatches>{pair});
        step.importConfig({{"name", "vote-2d"},
                           {"parameters", {{{"valueType", "float"}, {"name", "seuil"}, {"value", RELAXED_THRESHOLD}},
                                           {{"valueType", "float"}, {"name", "case"}, {"value", RELAXED_THRESHOLD}},
                                           {{"valueType", "int"}, {"name", "minMatches"}, {"value", 3}},
                                           {{"valueType", "int"}, {"name", "minInliers"}, {"value", 4}}}}});
        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        EXPECT_EQ(store.get<std::vector<DataNs::PairMatches>>("matches").at(0).featureMatches.pointsInA.size(), 4U);
    }

    // Test 4 : Vérifie la validation des entrées (DataStore absent ou vide) et le rejet des paramètres hors bornes (seuil <= 0, case <= 0, minMatches < 2).
    TEST(Vote2DStep, RejectsInvalidParametersAndMissingInputs) {
        StepsNs::Vote2DStepClass stepWithoutStore;
        EXPECT_FALSE(stepWithoutStore.execute());

        StepNs::DataStoreClass emptyStore;
        stepWithoutStore.setDataStore(emptyStore);
        EXPECT_FALSE(stepWithoutStore.execute());

        StepNs::DataStoreClass store;
        store.replace("matches", twoPairs());
        StepsNs::Vote2DStepClass invalidSeuil(StepsNs::Vote2DInput{INVALID_NEGATIVE, 1.0f, 3, 3});
        invalidSeuil.setDataStore(store);
        EXPECT_FALSE(invalidSeuil.execute());

        StepsNs::Vote2DStepClass invalidCase(StepsNs::Vote2DInput{1.0f, 0.0f, 3, 3});
        invalidCase.setDataStore(store);
        EXPECT_FALSE(invalidCase.execute());

        StepsNs::Vote2DStepClass invalidMinMatches(StepsNs::Vote2DInput{1.0f, 1.0f, 1, 3});
        invalidMinMatches.setDataStore(store);
        EXPECT_FALSE(invalidMinMatches.execute());
    }

    // Test 5 : Vérifie l'élimination des points non finis (NaN / Inf) et le rejet des paires dont les scores de confiance sont désynchronisés.
    TEST(Vote2DStep, FiltersNonFinitePointsAndRejectsMismatchedScores) {
        DataNs::PairMatches pairWithNan = makePairWithOutliers({0, 1, INLIER_COUNT, 0});
        pairWithNan.featureMatches.pointsInA.emplace_back(std::numeric_limits<float>::quiet_NaN(), 0.0f);
        pairWithNan.featureMatches.pointsInB.emplace_back(BASE_COORDINATE_X, BASE_COORDINATE_Y);
        pairWithNan.featureMatches.confidenceScores.push_back(OUTLIER_SCORE);
        pairWithNan.featureMatches.pointsInA.emplace_back(BASE_COORDINATE_X, std::numeric_limits<float>::infinity());
        pairWithNan.featureMatches.pointsInB.emplace_back(BASE_COORDINATE_X, BASE_COORDINATE_Y);
        pairWithNan.featureMatches.confidenceScores.push_back(OUTLIER_SCORE);

        DataNs::PairMatches mismatchedScores = makePairWithOutliers({1, 2, INLIER_COUNT, 0});
        mismatchedScores.featureMatches.confidenceScores.pop_back();

        StepNs::DataStoreClass store;
        store.replace("matches", std::vector<DataNs::PairMatches>{pairWithNan, mismatchedScores});
        StepsNs::Vote2DStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        const auto& kept = store.get<std::vector<DataNs::PairMatches>>("matches");
        ASSERT_EQ(kept.size(), 1U);
        EXPECT_EQ(kept[0].featureMatches.pointsInA.size(), static_cast<std::size_t>(INLIER_COUNT));
        EXPECT_EQ(kept[0].featureMatches.confidenceScores.size(), static_cast<std::size_t>(INLIER_COUNT));
        EXPECT_EQ(step.getResult().at("removed").get<int>(), 1);
    }

    // Test 6 : Vérifie le contrôle structurel par buildPipeline (refus si aucune étape ne produit 'matches', acceptation après un matcher).
    TEST(Vote2DStep, IsRefusedWithoutAMatchingStepAndAcceptedAfterMatcher) {
        const nlohmann::json invalidScript = {
            {"pipeline", {{"steps", nlohmann::json::array({{{"name", "import"}}, {{"name", "vote-2d"}}})}}}};
        EXPECT_THROW(PipelineNs::buildPipeline(invalidScript), std::invalid_argument);

        const nlohmann::json validScript = {
            {"pipeline",
             {{"steps",
               nlohmann::json::array(
                   {{{"name", "import"}}, {{"name", "phase-correlation"}}, {{"name", "vote-2d"}}, {{"name", "absolute-pos"}}})}}}};
        const PipelineNs::PipelineClass pipeline = PipelineNs::buildPipeline(validScript);
        EXPECT_EQ(pipeline.getSteps().size(), 4U);
        EXPECT_EQ(PipelineNs::buildPipeline(pipeline.exportConfig()).exportConfig(), pipeline.exportConfig());
    }

    // Test 7 : Vérifie la sauvegarde sur disque et la restauration fidèle des paires filtrées via le système de Checkpoint.
    TEST(Vote2DStep, RestoresFilteredMatchesFromCheckpoint) {
        TestDirectory directory;
        StepNs::DataStoreClass store;
        store.replace("matches", twoPairs());
        StepsNs::Vote2DStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute());

        CheckpointNs::CheckpointClass checkpoint(directory.path);
        std::string failureReason;
        ASSERT_TRUE(checkpoint.save(0, step, store, failureReason)) << failureReason;
        ASSERT_TRUE(checkpoint.valid(0, step));

        StepNs::DataStoreClass restored;
        checkpoint.load(0, step, "matches", "PairMatches", restored);
        const auto& pairs = restored.get<std::vector<DataNs::PairMatches>>("matches");
        ASSERT_EQ(pairs.size(), 1U);
        EXPECT_EQ(pairs[0].featureMatches.pointsInA.size(), static_cast<std::size_t>(INLIER_COUNT));
        EXPECT_NEAR(pairs[0].featureMatches.translationX, TRUE_SHIFT_X, TOLERANCE);
        EXPECT_NEAR(pairs[0].featureMatches.translationY, TRUE_SHIFT_Y, TOLERANCE);
    }

    // Test 8 : Vérifie le rejet d'un motif périodique à deux modes égaux et sa désactivation par maxSecondPeakRatio = 1.0.
    TEST(Vote2DStep, RejectsAmbiguousPeriodicPatternAndAllowsDisabling) {
        DataNs::PairMatches periodicPair = makePairWithOutliers({0, 1, PERIODIC_MODE_COUNT, 0});
        for (int index = 0; index < PERIODIC_MODE_COUNT; ++index) {
            const float offset = static_cast<float>(index) * COORDINATE_STEP;
            const cv::Point2f pointB(BASE_COORDINATE_X + offset, BASE_COORDINATE_Y + COORDINATE_STEP + offset);
            periodicPair.featureMatches.pointsInB.push_back(pointB);
            periodicPair.featureMatches.pointsInA.emplace_back(pointB.x + PERIODIC_SHIFT_X, pointB.y + TRUE_SHIFT_Y);
            periodicPair.featureMatches.confidenceScores.push_back(INLIER_SCORE);
        }

        StepNs::DataStoreClass store;
        store.replace("matches", std::vector<DataNs::PairMatches>{periodicPair});
        StepsNs::Vote2DStepClass strictStep;
        strictStep.setDataStore(store);
        ASSERT_TRUE(strictStep.execute()) << strictStep.getResult().dump();
        EXPECT_TRUE(store.get<std::vector<DataNs::PairMatches>>("matches").empty());
        EXPECT_EQ(strictStep.getResult().at("failures").at(0).at("reason").get<std::string>(),
                  "ambiguous second peak (repetitive pattern)");

        store.replace("matches", std::vector<DataNs::PairMatches>{periodicPair});
        StepsNs::Vote2DInput relaxedInput;
        relaxedInput.maxSecondPeakRatio = 1.0f;
        StepsNs::Vote2DStepClass relaxedStep(relaxedInput);
        relaxedStep.setDataStore(store);
        ASSERT_TRUE(relaxedStep.execute()) << relaxedStep.getResult().dump();
        EXPECT_EQ(store.get<std::vector<DataNs::PairMatches>>("matches").size(), 1U);
    }

    // Test 9 : Vérifie l'adaptation du seuil et de la grille lorsque les correspondances viennent d'une image réduite.
    TEST(Vote2DStep, AdaptsThresholdAndCellSizeForDownscaledLightGlueMatches) {
        DataNs::PairMatches noisyPair = makePairWithOutliers({0, 1, INLIER_COUNT, 0});
        const std::array<cv::Point2f, INLIER_COUNT> jitter{
            cv::Point2f(SPREAD_OFFSET, 0.0f), cv::Point2f(-SPREAD_OFFSET, 0.0f),
            cv::Point2f(0.0f, SPREAD_OFFSET), cv::Point2f(0.0f, -SPREAD_OFFSET),
            cv::Point2f(DIAGONAL_NOISE_PX, DIAGONAL_NOISE_PX), cv::Point2f(-DIAGONAL_NOISE_PX, -DIAGONAL_NOISE_PX)};
        for (int index = 0; index < INLIER_COUNT; ++index) {
            noisyPair.featureMatches.pointsInA[static_cast<std::size_t>(index)] += jitter[static_cast<std::size_t>(index)];
        }

        StepNs::DataStoreClass fullResStore;
        fullResStore.replace("matches", std::vector<DataNs::PairMatches>{noisyPair});
        StepsNs::Vote2DStepClass fullResStep;
        fullResStep.setDataStore(fullResStore);
        ASSERT_TRUE(fullResStep.execute()) << fullResStep.getResult().dump();
        EXPECT_TRUE(fullResStore.get<std::vector<DataNs::PairMatches>>("matches").empty());

        noisyPair.featureMatches.downscaleFactor = LIGHTGLUE_DOWNSCALE;
        StepNs::DataStoreClass downscaledStore;
        downscaledStore.replace("matches", std::vector<DataNs::PairMatches>{noisyPair});
        StepsNs::Vote2DStepClass downscaledStep;
        downscaledStep.setDataStore(downscaledStore);
        ASSERT_TRUE(downscaledStep.execute()) << downscaledStep.getResult().dump();
        const auto& kept = downscaledStore.get<std::vector<DataNs::PairMatches>>("matches");
        ASSERT_EQ(kept.size(), 1U);
        EXPECT_EQ(kept[0].featureMatches.pointsInA.size(), static_cast<std::size_t>(INLIER_COUNT));
    }

    // Test 10 : Vérifie la persistance checkpoint de confidence et downscaleFactor.
    TEST(Vote2DStep, RestoresConfidenceAndDownscaleFactorFromCheckpoint) {
        TestDirectory directory;
        DataNs::PairMatches pair = makePairWithOutliers({0, 1, INLIER_COUNT, 0});
        pair.featureMatches.downscaleFactor = LIGHTGLUE_DOWNSCALE;

        StepNs::DataStoreClass store;
        store.replace("matches", std::vector<DataNs::PairMatches>{pair});
        StepsNs::Vote2DStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        const float expectedConfidence = store.get<std::vector<DataNs::PairMatches>>("matches").at(0).confidence;
        EXPECT_GT(expectedConfidence, 0.0f);
        EXPECT_LE(expectedConfidence, 1.0f);

        CheckpointNs::CheckpointClass checkpoint(directory.path);
        std::string failureReason;
        ASSERT_TRUE(checkpoint.save(0, step, store, failureReason)) << failureReason;
        StepNs::DataStoreClass restored;
        checkpoint.load(0, step, "matches", "PairMatches", restored);
        const auto& pairs = restored.get<std::vector<DataNs::PairMatches>>("matches");
        ASSERT_EQ(pairs.size(), 1U);
        EXPECT_FLOAT_EQ(pairs[0].featureMatches.downscaleFactor, LIGHTGLUE_DOWNSCALE);
        EXPECT_FLOAT_EQ(pairs[0].confidence, expectedConfidence);
    }

    // Test 12 : Vérifie qu'un score nul pèse 0 et qu'un outlier isolé ne déclenche pas de faux rejet de second pic.
    TEST(Vote2DStep, IgnoresZeroScoreOutliersAndSingleOutlierSecondPeak) {
        DataNs::PairMatches zeroScorePair = makePairWithOutliers({0, 1, 4, PERIODIC_MODE_COUNT});
        for (std::size_t index = 4; index < zeroScorePair.featureMatches.confidenceScores.size(); ++index) {
            zeroScorePair.featureMatches.pointsInA[index] =
                zeroScorePair.featureMatches.pointsInB[index] + cv::Point2f(OUTLIER_SHIFT_X, OUTLIER_SHIFT_Y);
            zeroScorePair.featureMatches.confidenceScores[index] = 0.0f;
        }
        StepNs::DataStoreClass zeroScoreStore;
        zeroScoreStore.replace("matches", std::vector<DataNs::PairMatches>{zeroScorePair});
        StepsNs::Vote2DStepClass zeroScoreStep;
        zeroScoreStep.setDataStore(zeroScoreStore);
        ASSERT_TRUE(zeroScoreStep.execute()) << zeroScoreStep.getResult().dump();
        EXPECT_NEAR(zeroScoreStore.get<std::vector<DataNs::PairMatches>>("matches").at(0).featureMatches.translationX,
                    TRUE_SHIFT_X, TOLERANCE);

        DataNs::PairMatches singleOutlierPair = makePairWithOutliers({0, 1, 3, 1});
        for (int index = 0; index < 3; ++index) {
            singleOutlierPair.featureMatches.confidenceScores[static_cast<std::size_t>(index)] = HALF_CONFIDENCE;
        }
        singleOutlierPair.featureMatches.confidenceScores.back() = INLIER_SCORE;
        StepNs::DataStoreClass singleOutlierStore;
        singleOutlierStore.replace("matches", std::vector<DataNs::PairMatches>{singleOutlierPair});
        StepsNs::Vote2DStepClass singleOutlierStep;
        singleOutlierStep.setDataStore(singleOutlierStore);
        ASSERT_TRUE(singleOutlierStep.execute()) << singleOutlierStep.getResult().dump();
        const auto& singleKept = singleOutlierStore.get<std::vector<DataNs::PairMatches>>("matches").at(0);
        EXPECT_EQ(singleKept.featureMatches.pointsInA.size(), 3U);
        EXPECT_NEAR(singleKept.confidence, EXPECTED_NO_PENALTY_CONFIDENCE, TOLERANCE);
    }

    // Test 12 : Vérifie le rejet du paramètre maxSecondPeakRatio hors bornes.
    TEST(Vote2DStep, RejectsInvalidSecondPeakRatio) {
        StepNs::DataStoreClass store;
        store.replace("matches", twoPairs());

        StepsNs::Vote2DInput zeroRatio;
        zeroRatio.maxSecondPeakRatio = 0.0f;
        StepsNs::Vote2DStepClass zeroRatioStep(zeroRatio);
        zeroRatioStep.setDataStore(store);
        EXPECT_FALSE(zeroRatioStep.execute());

        StepsNs::Vote2DInput highRatio;
        highRatio.maxSecondPeakRatio = INVALID_HIGH_RATIO;
        StepsNs::Vote2DStepClass highRatioStep(highRatio);
        highRatioStep.setDataStore(store);
        EXPECT_FALSE(highRatioStep.execute());
    }

    // Test 14 : Vérifie qu'un cluster étalé à cheval sur deux cellules n'est pas rejeté et qu'une paire 100% score nul échoue.
    TEST(Vote2DStep, AcceptsCellBoundarySplitClusterAndRejectsAllZeroScores) {
        DataNs::PairMatches splitCluster = makePairWithOutliers({0, 1, SPLIT_CLUSTER_COUNT, 0});
        for (int index = 0; index < SPLIT_CLUSTER_COUNT; ++index) {
            const float dxOffset = (index < 4) ? CLUSTER_LEFT_DX : CLUSTER_RIGHT_DX;
            splitCluster.featureMatches.pointsInA[static_cast<std::size_t>(index)].x =
                splitCluster.featureMatches.pointsInB[static_cast<std::size_t>(index)].x + TRUE_SHIFT_X + dxOffset;
        }
        StepNs::DataStoreClass clusterStore;
        clusterStore.replace("matches", std::vector<DataNs::PairMatches>{splitCluster});
        StepsNs::Vote2DStepClass clusterStep;
        clusterStep.setDataStore(clusterStore);
        ASSERT_TRUE(clusterStep.execute()) << clusterStep.getResult().dump();

        DataNs::PairMatches allZero = makePairWithOutliers({0, 1, INLIER_COUNT, 0});
        allZero.featureMatches.confidenceScores.assign(static_cast<std::size_t>(INLIER_COUNT), 0.0f);
        StepNs::DataStoreClass zeroStore;
        zeroStore.replace("matches", std::vector<DataNs::PairMatches>{allZero});
        StepsNs::Vote2DStepClass zeroStep;
        zeroStep.setDataStore(zeroStore);
        ASSERT_TRUE(zeroStep.execute()) << zeroStep.getResult().dump();
        EXPECT_TRUE(zeroStore.get<std::vector<DataNs::PairMatches>>("matches").empty());
    }

    // Test 15 : Vérifie que 2 outliers forts (< minInliers) ne masquent pas un vrai second pic périodique (>= minInliers).
    TEST(Vote2DStep, RejectsSecondPeakMaskedByHighScoreOutliers) {
        DataNs::PairMatches pair = makePairWithOutliers({0, 1, 4, 0});
        pair.featureMatches.confidenceScores.assign(4, MODERATE_SCORE);
        const auto addGroup = [&](int count, cv::Point2f shift, float score) {
            for (int index = 0; index < count; ++index) {
                const cv::Point2f pointB(BASE_COORDINATE_X + (static_cast<float>(index) * COORDINATE_STEP), BASE_COORDINATE_Y);
                pair.featureMatches.pointsInB.push_back(pointB);
                pair.featureMatches.pointsInA.push_back(pointB + shift);
                pair.featureMatches.confidenceScores.push_back(score);
            }
        };
        addGroup(3, {PERIODIC_SHIFT_X, TRUE_SHIFT_Y}, PERIODIC_SCORE);
        addGroup(2, {OUTLIER_SHIFT_X, OUTLIER_SHIFT_Y}, STRONG_OUTLIER_SCORE);
        StepNs::DataStoreClass store;
        store.replace("matches", std::vector<DataNs::PairMatches>{pair});
        StepsNs::Vote2DStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        EXPECT_TRUE(store.get<std::vector<DataNs::PairMatches>>("matches").empty());
        EXPECT_EQ(step.getResult().at("failures").at(0).at("reason").get<std::string>(),
                  "ambiguous second peak (repetitive pattern)");
    }

    // Test 16 : Vérifie qu'un outlier isolé très confiant ne vole pas le pic principal d'un cluster valide (>= minInliers).
    TEST(Vote2DStep, KeepsValidClusterWhenSingleOutlierHasHigherWeight) {
        DataNs::PairMatches pair = makePairWithOutliers({0, 1, 3, 1});
        for (int index = 0; index < 3; ++index) {
            pair.featureMatches.confidenceScores[static_cast<std::size_t>(index)] = WEAK_INLIER_SCORE;
        }
        pair.featureMatches.confidenceScores.back() = DOMINANT_OUTLIER_SCORE;
        StepNs::DataStoreClass store;
        store.replace("matches", std::vector<DataNs::PairMatches>{pair});
        StepsNs::Vote2DStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        const auto& kept = store.get<std::vector<DataNs::PairMatches>>("matches").at(0);
        EXPECT_EQ(kept.featureMatches.pointsInA.size(), 3U);
        EXPECT_NEAR(kept.featureMatches.translationX, TRUE_SHIFT_X, TOLERANCE);
        EXPECT_NEAR(kept.featureMatches.translationY, TRUE_SHIFT_Y, TOLERANCE);
    }

    // Test 17 : Vérifie que deux modes disjoints séparés de 4 px (50 vs 54, disques de rayon 1.5) sont rejetés comme ambigus.
    TEST(Vote2DStep, RejectsDistinctSecondPeakSeparatedByFourPixels) {
        DataNs::PairMatches closePeriodicPair = makePairWithOutliers({0, 1, PERIODIC_MODE_COUNT, 0});
        for (int index = 0; index < PERIODIC_MODE_COUNT; ++index) {
            const float offset = static_cast<float>(index) * COORDINATE_STEP;
            const cv::Point2f pointB(BASE_COORDINATE_X + offset, BASE_COORDINATE_Y + COORDINATE_STEP + offset);
            closePeriodicPair.featureMatches.pointsInB.push_back(pointB);
            closePeriodicPair.featureMatches.pointsInA.emplace_back(pointB.x + CLOSE_PERIODIC_SHIFT_X, pointB.y + TRUE_SHIFT_Y);
            closePeriodicPair.featureMatches.confidenceScores.push_back(INLIER_SCORE);
        }

        StepNs::DataStoreClass store;
        store.replace("matches", std::vector<DataNs::PairMatches>{closePeriodicPair});
        StepsNs::Vote2DStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        EXPECT_TRUE(store.get<std::vector<DataNs::PairMatches>>("matches").empty());
        EXPECT_EQ(step.getResult().at("failures").at(0).at("reason").get<std::string>(),
                  "ambiguous second peak (repetitive pattern)");
    }

    // Test 18 : Vérifie le rejet de deux modes disjoints en diagonale (50,-30 vs 52.25,-27.75) partageant une cellule 3x3.
    TEST(Vote2DStep, RejectsDistinctDiagonalSecondPeakSharingSmoothedCell) {
        DataNs::PairMatches diagonalPeriodicPair = makePairWithOutliers({0, 1, PERIODIC_MODE_COUNT, 0});
        for (int index = 0; index < PERIODIC_MODE_COUNT; ++index) {
            const float offset = static_cast<float>(index) * COORDINATE_STEP;
            const cv::Point2f pointB(BASE_COORDINATE_X + offset, BASE_COORDINATE_Y + COORDINATE_STEP + offset);
            diagonalPeriodicPair.featureMatches.pointsInB.push_back(pointB);
            diagonalPeriodicPair.featureMatches.pointsInA.emplace_back(
                pointB.x + DIAGONAL_PERIODIC_SHIFT_X, pointB.y + DIAGONAL_PERIODIC_SHIFT_Y);
            diagonalPeriodicPair.featureMatches.confidenceScores.push_back(INLIER_SCORE);
        }

        StepNs::DataStoreClass store;
        store.replace("matches", std::vector<DataNs::PairMatches>{diagonalPeriodicPair});
        StepsNs::Vote2DStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        EXPECT_TRUE(store.get<std::vector<DataNs::PairMatches>>("matches").empty());
        EXPECT_EQ(step.getResult().at("failures").at(0).at("reason").get<std::string>(),
                  "ambiguous second peak (repetitive pattern)");
    }

    // Test 19 : Bout en bout sur 2 tuiles — une paire ambiguë rejetée par Vote2D peut être sauvée par manual-matches.
    TEST(Vote2DStep, AmbiguousTwoTilePairIsSavedByManualMatchesInPipeline) {
        // Noms _C_R : absolute-pos en tire la case de grille pour poser une tuile isolée à sa position nominale.
        auto tile0 = std::make_shared<DataNs::TileClass>(0, std::filesystem::path("tile_C01_R01.tif"), std::filesystem::path(),
                                                         PIPELINE_TILE_WIDTH, PIPELINE_TILE_HEIGHT, CV_8UC1);
        auto tile1 = std::make_shared<DataNs::TileClass>(1, std::filesystem::path("tile_C02_R01.tif"), std::filesystem::path(),
                                                         PIPELINE_TILE_WIDTH, PIPELINE_TILE_HEIGHT, CV_8UC1);
        tile0->setNeighbours(nullptr, tile1.get(), nullptr, nullptr);
        tile1->setNeighbours(tile0.get(), nullptr, nullptr, nullptr);

        DataNs::PairMatches ambiguousPair = makePairWithOutliers({0, 1, PERIODIC_MODE_COUNT, 0});
        for (int index = 0; index < PERIODIC_MODE_COUNT; ++index) {
            const float offset = static_cast<float>(index) * COORDINATE_STEP;
            const cv::Point2f pointB(BASE_COORDINATE_X + offset, BASE_COORDINATE_Y + COORDINATE_STEP + offset);
            ambiguousPair.featureMatches.pointsInB.push_back(pointB);
            ambiguousPair.featureMatches.pointsInA.emplace_back(pointB.x + PERIODIC_SHIFT_X, pointB.y + TRUE_SHIFT_Y);
            ambiguousPair.featureMatches.confidenceScores.push_back(INLIER_SCORE);
        }

        const nlohmann::json manualCorrections = nlohmann::json::array({{
            {"tileIdA", 0}, {"tileIdB", 1},
            {"pointsInA", {{BASE_COORDINATE_X + TRUE_SHIFT_X, BASE_COORDINATE_Y + TRUE_SHIFT_Y}}},
            {"pointsInB", {{BASE_COORDINATE_X, BASE_COORDINATE_Y}}}}});

        StepNs::DataStoreClass store;
        store.replace("tiles", DataNs::TileList{tile0, tile1});
        store.replace("matches", std::vector<DataNs::PairMatches>{ambiguousPair});

        StepsNs::Vote2DStepClass voteStep;
        voteStep.setDataStore(store);
        ASSERT_TRUE(voteStep.execute()) << voteStep.getResult().dump();
        EXPECT_TRUE(store.get<std::vector<DataNs::PairMatches>>("matches").empty());
        EXPECT_EQ(voteStep.getResult().at("failures").at(0).at("reason").get<std::string>(),
                  "ambiguous second peak (repetitive pattern)");

        // Sans paire, absolute-pos réussit depuis #327 mais pose la tuile 1 à sa position nominale (tuile isolée).
        StepsNs::AbsolutePosStepClass posBeforeManual;
        posBeforeManual.setDataStore(store);
        ASSERT_TRUE(posBeforeManual.execute()) << posBeforeManual.getResult().dump();
        EXPECT_EQ(posBeforeManual.getResult().at("isolatedTiles"), nlohmann::json::array({1}));

        StepsNs::ManualMatchesStepClass manualStep(StepsNs::ManualMatchesInput{manualCorrections});
        manualStep.setDataStore(store);
        ASSERT_TRUE(manualStep.execute()) << manualStep.getResult().dump();

        StepsNs::AbsolutePosStepClass posAfterManual;
        posAfterManual.setDataStore(store);
        ASSERT_TRUE(posAfterManual.execute()) << posAfterManual.getResult().dump();
        EXPECT_TRUE(posAfterManual.getResult().at("isolatedTiles").empty());
        const auto& positions = store.get<std::vector<DataNs::TilePositionData>>("positions");
        ASSERT_EQ(positions.size(), 2U);
        EXPECT_NEAR(positions.at(1).position.x, TRUE_SHIFT_X, TOLERANCE);
        EXPECT_NEAR(positions.at(1).position.y, TRUE_SHIFT_Y, TOLERANCE);
    }

}
