// tests/steps/test_manual_matches_step.cpp
// Step manual-matches (tâche 7) : remplace les points des paires corrigées à la main et recalcule leur translation
// par la médiane, ajoute une paire que l'appariement a écartée, laisse les autres paires inchangées, refuse une
// correction invalide sans toucher à matches.

#include "steps/manual_matches_step.h"

#include "algorithms/stitching/match_refinement.h"
#include "core/checkpoint/checkpoint.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/pyramid_cache.h"
#include "core/io/pyramidal_tiff_writer.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/unicode_path.h"
#include <tiff.h>
#include <tiffio.h>
#include "core/step/data_store.h"
#include "steps/absolute_pos_step.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace {

    using Json = nlohmann::json;

    // Translation trouvée par l'appariement, et translation juste saisie à la main.
    constexpr float MATCHED_SHIFT_X = 320.0F;
    constexpr float MATCHED_SHIFT_Y = 0.0F;
    constexpr float TRUE_SHIFT_X = 400.0F;
    constexpr float TRUE_SHIFT_Y = 7.0F;
    // Point volontairement faux : la médiane doit l'ignorer.
    constexpr float WRONG_SHIFT_X = 900.0F;
    constexpr float WRONG_SHIFT_Y = 300.0F;
    constexpr float POINT_X = 10.0F;
    constexpr float POINT_Y = 20.0F;
    constexpr float POINT_STEP = 50.0F;
    constexpr float MATCH_SCORE = 0.5F;
    constexpr int MATCHED_POINT_COUNT = 4;
    constexpr double TOLERANCE = 1e-4;
    constexpr int TILE_WIDTH = 1000;
    constexpr int TILE_HEIGHT = 800;
    constexpr int UNKNOWN_TILE_ID = 9;

    struct TestDirectory {
        std::filesystem::path path;
        TestDirectory() {
            const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
            path = std::filesystem::temp_directory_path() / ("manual-matches-step-test-" + std::to_string(stamp));
            std::filesystem::create_directories(path);
        }
        ~TestDirectory() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
        TestDirectory(const TestDirectory&) = delete;
        TestDirectory& operator=(const TestDirectory&) = delete;
        TestDirectory(TestDirectory&&) = delete;
        TestDirectory& operator=(TestDirectory&&) = delete;
    };

    // Grille de 2 × 2 tuiles, identifiants ligne par ligne :
    //   0 1
    //   2 3
    DataNs::TileList makeGrid() {
        DataNs::TileList tiles;
        for (int tileId = 0; tileId < 4; ++tileId) {
            const std::string name = "tile_" + std::to_string(tileId) + ".tif";
            tiles.push_back(std::make_shared<DataNs::TileClass>(tileId, name, "cache.tif", TILE_WIDTH, TILE_HEIGHT, CV_8UC1));
            tiles.back()->setGridPosition(tileId / 2, tileId % 2);
        }
        tiles[0]->setNeighbours(nullptr, tiles[1].get(), nullptr, tiles[2].get());
        tiles[1]->setNeighbours(tiles[0].get(), nullptr, nullptr, tiles[3].get());
        tiles[2]->setNeighbours(nullptr, tiles[3].get(), tiles[0].get(), nullptr);
        tiles[3]->setNeighbours(tiles[2].get(), nullptr, tiles[1].get(), nullptr);
        return tiles;
    }

    // Paire telle que l'appariement la produit : MATCHED_POINT_COUNT points décalés de (MATCHED_SHIFT_X, MATCHED_SHIFT_Y).
    DataNs::PairMatches makeMatchedPair(int tileIdA, int tileIdB, DataNs::Direction direction) {
        DataNs::PairMatches pair;
        pair.tileIdA = tileIdA;
        pair.tileIdB = tileIdB;
        pair.direction = direction;
        for (int index = 0; index < MATCHED_POINT_COUNT; ++index) {
            const cv::Point2f pointB(POINT_X + (static_cast<float>(index) * POINT_STEP), POINT_Y);
            pair.featureMatches.pointsInB.push_back(pointB);
            pair.featureMatches.pointsInA.emplace_back(pointB.x + MATCHED_SHIFT_X, pointB.y + MATCHED_SHIFT_Y);
            pair.featureMatches.confidenceScores.push_back(MATCH_SCORE);
        }
        pair.featureMatches.translationX = MATCHED_SHIFT_X;
        pair.featureMatches.translationY = MATCHED_SHIFT_Y;
        return pair;
    }

    // Les paires (1, 3) et (2, 3) ont été écartées par l'appariement : la tuile 3 n'est reliée à aucune autre.
    std::vector<DataNs::PairMatches> twoPairs() {
        return {makeMatchedPair(0, 1, DataNs::Direction::Right), makeMatchedPair(0, 2, DataNs::Direction::Bottom)};
    }

    // Correction de la paire (tileIdA, tileIdB) : deux points justes et un point faux.
    Json correctionWithOneWrongPoint(int tileIdA, int tileIdB) {
        Json pointsInA = Json::array();
        Json pointsInB = Json::array();
        for (int index = 0; index < 2; ++index) {
            const float pointBX = POINT_X + (static_cast<float>(index) * POINT_STEP);
            pointsInB.push_back({pointBX, POINT_Y});
            pointsInA.push_back({pointBX + TRUE_SHIFT_X, POINT_Y + TRUE_SHIFT_Y});
        }
        pointsInB.push_back({POINT_X, POINT_Y});
        pointsInA.push_back({POINT_X + WRONG_SHIFT_X, POINT_Y + WRONG_SHIFT_Y});
        return {{"tileIdA", tileIdA}, {"tileIdB", tileIdB}, {"pointsInA", pointsInA}, {"pointsInB", pointsInB}};
    }

    // La même correction saisie dans l'autre sens : B devient A, avec ses points.
    Json reversed(const Json& correction) {
        return {{"tileIdA", correction.at("tileIdB")}, {"tileIdB", correction.at("tileIdA")},
                {"pointsInA", correction.at("pointsInB")}, {"pointsInB", correction.at("pointsInA")}};
    }

    // La paire n'a pas bougé : mêmes points, mêmes scores, même translation que makeMatchedPair.
    void expectUnchanged(const DataNs::PairMatches& pair) {
        EXPECT_EQ(pair.featureMatches.pointsInA.size(), static_cast<std::size_t>(MATCHED_POINT_COUNT));
        EXPECT_NEAR(pair.featureMatches.translationX, MATCHED_SHIFT_X, TOLERANCE);
        EXPECT_NEAR(pair.featureMatches.translationY, MATCHED_SHIFT_Y, TOLERANCE);
        for (const float score : pair.featureMatches.confidenceScores) EXPECT_NEAR(score, MATCH_SCORE, TOLERANCE);
    }

    // La paire a pris la translation saisie à la main, malgré le point faux, et ses points ont confiance 1.
    void expectCorrected(const DataNs::PairMatches& pair) {
        EXPECT_NEAR(pair.featureMatches.translationX, TRUE_SHIFT_X, TOLERANCE);
        EXPECT_NEAR(pair.featureMatches.translationY, TRUE_SHIFT_Y, TOLERANCE);
        ASSERT_EQ(pair.featureMatches.pointsInA.size(), 3U);
        ASSERT_EQ(pair.featureMatches.pointsInB.size(), 3U);
        for (const float score : pair.featureMatches.confidenceScores) EXPECT_NEAR(score, 1.0F, TOLERANCE);
    }

    void fillStore(StepNs::DataStoreClass& store) {
        store.replace("tiles", makeGrid());
        store.replace("matches", twoPairs());
    }

    // Exécute manual-matches avec ces corrections sur la grille et ses deux paires ; renvoie le résultat de execute().
    bool runWithCorrections(const Json& corrections, StepNs::DataStoreClass& store, Json& stepResult) {
        fillStore(store);
        StepsNs::ManualMatchesStepClass step(StepsNs::ManualMatchesInput{corrections});
        step.setDataStore(store);
        const bool succeeded = step.execute();
        stepResult = step.getResult();
        return succeeded;
    }

}

// Médiane : le point faux ne déplace pas la tuile. Seule la paire corrigée change.
TEST(ManualMatchesStep, MedianIgnoresOneWrongPointAndKeepsOtherPairs) {
    StepNs::DataStoreClass store;
    Json stepResult;
    ASSERT_TRUE(runWithCorrections(Json::array({correctionWithOneWrongPoint(0, 1)}), store, stepResult))
        << stepResult.dump();

    const auto& pairs = store.get<std::vector<DataNs::PairMatches>>("matches");
    ASSERT_EQ(pairs.size(), 2U);
    expectCorrected(pairs.at(0));
    expectUnchanged(pairs.at(1));
    ASSERT_EQ(stepResult.at("correctedPairs").size(), 1U);
    EXPECT_FALSE(stepResult.at("correctedPairs").at(0).at("added").get<bool>());
}

// Une paire écartée par l'appariement est ajoutée à la fin de matches, avec la direction de B par rapport à A.
TEST(ManualMatchesStep, AddsAPairMissingFromMatches) {
    StepNs::DataStoreClass store;
    Json stepResult;
    ASSERT_TRUE(runWithCorrections(Json::array({correctionWithOneWrongPoint(1, 3)}), store, stepResult))
        << stepResult.dump();

    const auto& pairs = store.get<std::vector<DataNs::PairMatches>>("matches");
    ASSERT_EQ(pairs.size(), 3U);
    expectUnchanged(pairs.at(0));
    expectUnchanged(pairs.at(1));
    const DataNs::PairMatches& added = pairs.at(2);
    EXPECT_EQ(added.tileIdA, 1);
    EXPECT_EQ(added.tileIdB, 3);
    EXPECT_EQ(added.direction, DataNs::Direction::Bottom);
    expectCorrected(added);
    EXPECT_TRUE(stepResult.at("correctedPairs").at(0).at("added").get<bool>());
}

// Une correction saisie dans l'autre sens, (1, 0) pour la paire (0, 1), corrige la paire existante sans en ajouter.
TEST(ManualMatchesStep, ReversedCorrectionUpdatesTheExistingPair) {
    StepNs::DataStoreClass store;
    Json stepResult;
    ASSERT_TRUE(runWithCorrections(Json::array({reversed(correctionWithOneWrongPoint(0, 1))}), store, stepResult))
        << stepResult.dump();

    const auto& pairs = store.get<std::vector<DataNs::PairMatches>>("matches");
    ASSERT_EQ(pairs.size(), 2U);
    EXPECT_EQ(pairs.at(0).tileIdA, 0);
    EXPECT_EQ(pairs.at(0).tileIdB, 1);
    expectCorrected(pairs.at(0));
    expectUnchanged(pairs.at(1));
    EXPECT_EQ(stepResult.at("correctedPairs").at(0).at("idA").get<int>(), 0);
}

// Sans correction, matches est transmis tel quel.
TEST(ManualMatchesStep, EmptyCorrectionsPassMatchesThrough) {
    StepNs::DataStoreClass store;
    Json stepResult;
    ASSERT_TRUE(runWithCorrections(Json::array(), store, stepResult)) << stepResult.dump();
    const auto& pairs = store.get<std::vector<DataNs::PairMatches>>("matches");
    ASSERT_EQ(pairs.size(), 2U);
    for (const DataNs::PairMatches& pair : pairs) expectUnchanged(pair);
}

// Une correction invalide fait échouer le step avec un message, sans modifier matches.
TEST(ManualMatchesStep, RejectsInvalidCorrectionsWithoutChangingMatches) {
    const Json valid = correctionWithOneWrongPoint(0, 1);
    Json emptyPoints = valid;
    emptyPoints["pointsInA"] = Json::array();
    Json differentSizes = valid;
    differentSizes["pointsInB"].erase(0);
    Json malformedPoint = valid;
    malformedPoint["pointsInA"][0] = {POINT_X};

    const std::vector<Json> invalidCorrections = {
        Json::array({correctionWithOneWrongPoint(0, UNKNOWN_TILE_ID)}),   // tuile absente de tiles
        Json::array({correctionWithOneWrongPoint(0, 3)}),                 // tuiles en diagonale, non voisines
        Json::array({correctionWithOneWrongPoint(1, 1)}),                 // deux fois la même tuile
        Json::array({valid, valid}),                                      // paire corrigée deux fois
        Json::array({valid, reversed(valid)}),                            // la même, une fois dans chaque sens
        Json::array({emptyPoints}),
        Json::array({correctionWithOneWrongPoint(1, 3), emptyPoints}),    // une paire ajoutée, puis une erreur
        Json::array({differentSizes}),
        Json::array({malformedPoint}),
        Json::object(),                                                   // corrections n'est pas un tableau
    };
    for (const Json& corrections : invalidCorrections) {
        StepNs::DataStoreClass store;
        Json stepResult;
        EXPECT_FALSE(runWithCorrections(corrections, store, stepResult)) << corrections.dump();
        EXPECT_FALSE(stepResult.at("error").get<std::string>().empty()) << corrections.dump();
        const auto& pairs = store.get<std::vector<DataNs::PairMatches>>("matches");
        EXPECT_EQ(pairs.size(), 2U) << corrections.dump();
        for (const DataNs::PairMatches& pair : pairs) expectUnchanged(pair);
    }
}

// Cas de la tâche 7 : la tuile 3 a perdu toutes ses paires, absolute-pos la signale isolée (posée sur la grille
// nominale). La paire (1, 3) saisie à la main la relie de nouveau, et absolute-pos la place à la position de la
// tuile 1 plus la translation saisie.
TEST(ManualMatchesStep, AddedPairReconnectsATileForAbsolutePos) {
    StepNs::DataStoreClass store;
    fillStore(store);
    StepsNs::AbsolutePosStepClass absolutePos;
    absolutePos.setDataStore(store);
    ASSERT_TRUE(absolutePos.execute()) << absolutePos.getResult().dump();
    EXPECT_EQ(absolutePos.getResult()["isolatedTiles"], Json::array({3}));

    StepsNs::ManualMatchesStepClass manualMatches(
        StepsNs::ManualMatchesInput{Json::array({correctionWithOneWrongPoint(1, 3)})});
    manualMatches.setDataStore(store);
    ASSERT_TRUE(manualMatches.execute()) << manualMatches.getResult().dump();
    ASSERT_TRUE(absolutePos.execute()) << absolutePos.getResult().dump();

    const auto& positions = store.get<std::vector<DataNs::TilePositionData>>("positions");
    ASSERT_EQ(positions.size(), 4U);
    EXPECT_EQ(positions.at(3).tileId, 3);
    EXPECT_NEAR(positions.at(3).position.x, MATCHED_SHIFT_X + TRUE_SHIFT_X, TOLERANCE);
    EXPECT_NEAR(positions.at(3).position.y, MATCHED_SHIFT_Y + TRUE_SHIFT_Y, TOLERANCE);
    EXPECT_TRUE(absolutePos.getResult()["isolatedTiles"].empty());
}

// Reprise : modifier une correction invalide le checkpoint de manual-matches, donc ce step et les suivants sont
// refaits, sans refaire l'import ni l'appariement (leurs checkpoints ne dépendent pas des corrections).
TEST(ManualMatchesStep, ChangedCorrectionInvalidatesItsCheckpoint) {
    TestDirectory directory;
    StepNs::DataStoreClass store;
    fillStore(store);
    StepsNs::ManualMatchesStepClass step(StepsNs::ManualMatchesInput{Json::array({correctionWithOneWrongPoint(0, 1)})});
    step.setDataStore(store);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    const CheckpointNs::CheckpointClass checkpoint(directory.path);
    std::string failureReason;
    ASSERT_TRUE(checkpoint.save(0, step, store, failureReason)) << failureReason;
    EXPECT_TRUE(checkpoint.valid(0, step));

    const StepsNs::ManualMatchesStepClass changedStep(
        StepsNs::ManualMatchesInput{Json::array({correctionWithOneWrongPoint(1, 3)})});
    EXPECT_FALSE(checkpoint.valid(0, changedStep));

    StepNs::DataStoreClass restored;
    checkpoint.load(0, step, "matches", "PairMatches", restored);
    EXPECT_NEAR(restored.get<std::vector<DataNs::PairMatches>>("matches").at(0).featureMatches.translationX,
                TRUE_SHIFT_X, TOLERANCE);
}

// Un checkpoint de manual-matches écrit avant #327 (manifest sans "formatVersion") relirait ses paires corrigées
// comme automatiques : il n'est plus reconnu, et le step est refait à la reprise.
TEST(ManualMatchesStep, CheckpointWrittenBeforePairSourcesIsInvalid) {
    TestDirectory directory;
    StepNs::DataStoreClass store;
    fillStore(store);
    StepsNs::ManualMatchesStepClass step(StepsNs::ManualMatchesInput{Json::array({correctionWithOneWrongPoint(0, 1)})});
    step.setDataStore(store);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_EQ(store.get<std::vector<DataNs::PairMatches>>("matches").at(0).source, DataNs::MatchSource::Manual);
    EXPECT_EQ(store.get<std::vector<DataNs::PairMatches>>("matches").at(1).source, DataNs::MatchSource::Automatic);

    const CheckpointNs::CheckpointClass checkpoint(directory.path);
    std::string failureReason;
    ASSERT_TRUE(checkpoint.save(0, step, store, failureReason)) << failureReason;
    ASSERT_TRUE(checkpoint.valid(0, step));

    const std::filesystem::path manifestPath = directory.path / "00_manual-matches" / "manifest.json";
    Json manifest;
    {
        std::ifstream input(manifestPath);
        input >> manifest;
    }
    manifest.erase("formatVersion");
    std::ofstream(manifestPath) << manifest.dump();
    EXPECT_FALSE(checkpoint.valid(0, step));
}

namespace {

    constexpr int CANVAS_SEED = 424242;
    constexpr double COARSE_BLUR_SIGMA = 10.0;
    constexpr double FINE_BLUR_SIGMA = 2.2;
    constexpr double COARSE_WEIGHT = 0.65;
    constexpr double FINE_WEIGHT = 0.35;
    constexpr double NORM_MIN = 30.0;
    constexpr double NORM_MAX = 225.0;
    constexpr int CIRCLE_OFFSET_X = 40;
    constexpr int CIRCLE_OFFSET_Y = 25;
    constexpr int CIRCLE_RADIUS = 14;
    constexpr double CIRCLE_VALUE = 240.0;
    constexpr int RECT_OFFSET_X = 18;
    constexpr int RECT_OFFSET_Y = 10;
    constexpr int RECT_WIDTH = 26;
    constexpr int RECT_HEIGHT = 18;
    constexpr double RECT_VALUE = 20.0;
    constexpr double DEPTH_16_SCALE = 257.0;
    constexpr double GREEN_SCALE = 0.92;
    constexpr double GREEN_OFFSET = 1200.0;
    constexpr double BLUE_SCALE = 0.85;
    constexpr double BLUE_OFFSET = 2400.0;
    constexpr int CANVAS_SIZE_LARGE = 1200;
    constexpr int CROP_SIZE_LARGE = 760;
    constexpr int CANVAS_SIZE_MEDIUM = 1100;
    constexpr int CROP_SIZE_MEDIUM = 700;
    constexpr int STRIPES_SIZE = 600;
    constexpr double STRIPE_MIDPOINT = 127.5;
    constexpr double STRIPE_AMPLITUDE = 100.0;
    constexpr double TWO_PI = 2.0 * 3.14159265358979323846;
    constexpr double STRIPE_PERIOD = 16.0;

    cv::Mat convertCanvasToType(const cv::Mat& combined, int matType) {
        if (matType == CV_8UC1) {
            cv::Mat out;
            combined.convertTo(out, CV_8UC1);
            return out;
        }
        cv::Mat gray16;
        combined.convertTo(gray16, CV_16UC1, DEPTH_16_SCALE);
        cv::Mat rgb16;
        std::vector<cv::Mat> channels{
            gray16,
            gray16 * GREEN_SCALE + GREEN_OFFSET,
            gray16 * BLUE_SCALE + BLUE_OFFSET,
        };
        cv::merge(channels, rgb16);
        return rgb16;
    }

    cv::Mat makeTexturedCanvas(cv::Size size, int matType) {
        cv::Mat base(size, CV_32FC1);
        cv::RNG rng(CANVAS_SEED);
        rng.fill(base, cv::RNG::UNIFORM, 0.0f, 1.0f);

        cv::Mat coarse;
        cv::Mat fine;
        cv::GaussianBlur(base, coarse, cv::Size(0, 0), COARSE_BLUR_SIGMA);
        cv::GaussianBlur(base, fine, cv::Size(0, 0), FINE_BLUR_SIGMA);
        cv::Mat combined = COARSE_WEIGHT * coarse + FINE_WEIGHT * fine;
        cv::normalize(combined, combined, NORM_MIN, NORM_MAX, cv::NORM_MINMAX);

        // Ajoute quelques repères asymétriques à fort contraste pour un pic d'unicité net à grande et petite échelle.
        cv::circle(combined, cv::Point(size.width / 2 - CIRCLE_OFFSET_X, size.height / 2 - CIRCLE_OFFSET_Y),
                   CIRCLE_RADIUS, cv::Scalar(CIRCLE_VALUE), -1);
        cv::rectangle(combined,
                      cv::Rect(size.width / 2 + RECT_OFFSET_X, size.height / 2 + RECT_OFFSET_Y, RECT_WIDTH, RECT_HEIGHT),
                      cv::Scalar(RECT_VALUE), -1);
        return convertCanvasToType(combined, matType);
    }

    std::pair<cv::Mat, cv::Mat> extractShiftedPair(const cv::Mat& canvas, int cropSize, cv::Point2d shift) {
        constexpr double ORIGIN = 180.0;
        const cv::Matx23d mapA(1.0, 0.0, ORIGIN, 0.0, 1.0, ORIGIN);
        const cv::Matx23d mapB(1.0, 0.0, ORIGIN + shift.x, 0.0, 1.0, ORIGIN + shift.y);
        cv::Mat imageA;
        cv::Mat imageB;
        cv::warpAffine(canvas, imageA, mapA, cv::Size(cropSize, cropSize), cv::INTER_CUBIC | cv::WARP_INVERSE_MAP);
        cv::warpAffine(canvas, imageB, mapB, cv::Size(cropSize, cropSize), cv::INTER_CUBIC | cv::WARP_INVERSE_MAP);
        return {imageA, imageB};
    }

}

TEST(ManualPointRefinement, RecoversLargeShiftWithSubpixelAccuracy) {
    constexpr double TRUE_DX = 42.35;
    constexpr double TRUE_DY = -27.25;
    const cv::Mat canvas = makeTexturedCanvas(cv::Size(CANVAS_SIZE_LARGE, CANVAS_SIZE_LARGE), CV_8UC1);
    const auto [imageA, imageB] = extractShiftedPair(canvas, CROP_SIZE_LARGE, cv::Point2d(TRUE_DX, TRUE_DY));

    const cv::Point2f pointA(380.0F, 380.0F);
    const cv::Point2f expectedB(static_cast<float>(pointA.x - TRUE_DX),
                                static_cast<float>(pointA.y - TRUE_DY));
    const cv::Point2f impreciseClickB(expectedB.x + 65.0F, expectedB.y - 48.0F);

    const auto result = StitchingNs::refineManualPointFromImages(imageA, imageB, {pointA, impreciseClickB});
    ASSERT_TRUE(result.refined);
    EXPECT_FLOAT_EQ(result.pointA.x, pointA.x);
    EXPECT_FLOAT_EQ(result.pointA.y, pointA.y);
    EXPECT_NEAR(result.pointA.x - result.pointB.x, TRUE_DX, 0.5);
    EXPECT_NEAR(result.pointA.y - result.pointB.y, TRUE_DY, 0.5);
    EXPECT_GE(result.nccScore, 0.65);
}

TEST(ManualPointRefinement, WorksOn16BitRgbImages) {
    constexpr double TRUE_DX = -18.4;
    constexpr double TRUE_DY = 24.6;
    const cv::Mat canvas = makeTexturedCanvas(cv::Size(CANVAS_SIZE_MEDIUM, CANVAS_SIZE_MEDIUM), CV_16UC3);
    const auto [imageA, imageB] = extractShiftedPair(canvas, CROP_SIZE_MEDIUM, cv::Point2d(TRUE_DX, TRUE_DY));

    const cv::Point2f pointA(350.0F, 350.0F);
    const cv::Point2f impreciseClickB(static_cast<float>(pointA.x - TRUE_DX + 14.0),
                                      static_cast<float>(pointA.y - TRUE_DY - 11.0));

    const auto result = StitchingNs::refineManualPointFromImages(imageA, imageB, {pointA, impreciseClickB});
    ASSERT_TRUE(result.refined);
    EXPECT_NEAR(result.pointA.x - result.pointB.x, TRUE_DX, 0.5);
    EXPECT_NEAR(result.pointA.y - result.pointB.y, TRUE_DY, 0.5);
}

TEST(ManualPointRefinement, LeavesFlatRegionUntouched) {
    const cv::Mat flatA(600, 600, CV_8UC1, cv::Scalar(128));
    const cv::Mat flatB(600, 600, CV_8UC1, cv::Scalar(128));
    const cv::Point2f pointA(300.0F, 300.0F);
    const cv::Point2f clickB(312.5F, 289.25F);

    const auto result = StitchingNs::refineManualPointFromImages(flatA, flatB, {pointA, clickB});
    EXPECT_FALSE(result.refined);
    EXPECT_FLOAT_EQ(result.pointB.x, clickB.x);
    EXPECT_FLOAT_EQ(result.pointB.y, clickB.y);
}

TEST(ManualPointRefinement, RejectsPeriodicStripes) {
    cv::Mat stripes(STRIPES_SIZE, STRIPES_SIZE, CV_8UC1);
    for (int y = 0; y < stripes.rows; ++y) {
        auto* row = stripes.ptr<std::uint8_t>(y);
        for (int x = 0; x < stripes.cols; ++x) {
            row[x] = static_cast<std::uint8_t>(
                STRIPE_MIDPOINT + STRIPE_AMPLITUDE * std::sin(TWO_PI * x / STRIPE_PERIOD));
        }
    }
    const cv::Point2f pointA(300.0F, 300.0F);
    const cv::Point2f clickB(304.0F, 300.0F);

    const auto result = StitchingNs::refineManualPointFromImages(stripes, stripes, {pointA, clickB});
    EXPECT_FALSE(result.refined);
    EXPECT_FLOAT_EQ(result.pointB.x, clickB.x);
    EXPECT_FLOAT_EQ(result.pointB.y, clickB.y);
}

TEST(ManualMatchesStep, RefinesImpreciseClickOnRealTilesOnlyWhenEnabled) {
    TestDirectory directory;
    constexpr double TRUE_DX = 35.0;
    constexpr double TRUE_DY = -22.0;
    const cv::Mat canvas = makeTexturedCanvas(cv::Size(CANVAS_SIZE_LARGE, CANVAS_SIZE_LARGE), CV_8UC1);
    const auto [imageA, imageB] = extractShiftedPair(canvas, CROP_SIZE_LARGE, cv::Point2d(TRUE_DX, TRUE_DY));

    const std::filesystem::path pathA = directory.path / "tile_0.tif";
    const std::filesystem::path pathB = directory.path / "tile_1.tif";
    ASSERT_TRUE(cv::imwrite(pathA.string(), imageA));
    ASSERT_TRUE(cv::imwrite(pathB.string(), imageB));

    auto tile0 = std::make_shared<DataNs::TileClass>(0, pathA, std::filesystem::path(), imageA.cols, imageA.rows, CV_8UC1);
    auto tile1 = std::make_shared<DataNs::TileClass>(1, pathB, std::filesystem::path(), imageB.cols, imageB.rows, CV_8UC1);
    tile0->setGridPosition(0, 0);
    tile1->setGridPosition(0, 1);
    tile0->setNeighbours(nullptr, tile1.get(), nullptr, nullptr);
    tile1->setNeighbours(tile0.get(), nullptr, nullptr, nullptr);

    const float clickAX = 380.0F;
    const float clickAY = 380.0F;
    const float impreciseBX = static_cast<float>(clickAX - TRUE_DX + 38.0);
    const float impreciseBY = static_cast<float>(clickAY - TRUE_DY - 24.0);
    const Json corrections = Json::array({{{"tileIdA", 0},
                                           {"tileIdB", 1},
                                           {"pointsInA", {{clickAX, clickAY}}},
                                           {"pointsInB", {{impreciseBX, impreciseBY}}}}});

    {
        StepNs::DataStoreClass store;
        store.replace("tiles", DataNs::TileList{tile0, tile1});
        store.replace("matches", std::vector<DataNs::PairMatches>{});
        StepsNs::ManualMatchesStepClass stepRaw(StepsNs::ManualMatchesInput{corrections, false});
        stepRaw.setDataStore(store);
        ASSERT_TRUE(stepRaw.execute()) << stepRaw.getResult().dump();
        const auto& pair = store.get<std::vector<DataNs::PairMatches>>("matches").at(0);
        EXPECT_NEAR(pair.featureMatches.pointsInB.at(0).x, impreciseBX, TOLERANCE);
        EXPECT_NEAR(pair.featureMatches.pointsInB.at(0).y, impreciseBY, TOLERANCE);
    }

    {
        StepNs::DataStoreClass store;
        store.replace("tiles", DataNs::TileList{tile0, tile1});
        store.replace("matches", std::vector<DataNs::PairMatches>{});
        StepsNs::ManualMatchesStepClass stepRefined(StepsNs::ManualMatchesInput{corrections, true});
        stepRefined.setDataStore(store);
        ASSERT_TRUE(stepRefined.execute()) << stepRefined.getResult().dump();
        const auto& pair = store.get<std::vector<DataNs::PairMatches>>("matches").at(0);
        EXPECT_NEAR(pair.featureMatches.translationX, TRUE_DX, 0.5);
        EXPECT_NEAR(pair.featureMatches.translationY, TRUE_DY, 0.5);
        EXPECT_EQ(stepRefined.getResult().at("correctedPairs").at(0).at("refinedPoints").get<std::size_t>(), 1U);
    }
}

TEST(ManualPointRefinement, ClampsHugeSearchRadiusWithoutOverflow) {
    constexpr double TRUE_DX = 42.35;
    constexpr double TRUE_DY = -27.25;
    const cv::Mat canvas = makeTexturedCanvas(cv::Size(CANVAS_SIZE_LARGE, CANVAS_SIZE_LARGE), CV_8UC1);
    const auto [imageA, imageB] = extractShiftedPair(canvas, CROP_SIZE_LARGE, cv::Point2d(TRUE_DX, TRUE_DY));

    const cv::Point2f pointA(380.0F, 380.0F);
    const cv::Point2f expectedB(static_cast<float>(pointA.x - TRUE_DX),
                                static_cast<float>(pointA.y - TRUE_DY));
    const cv::Point2f impreciseClickB(expectedB.x + 65.0F, expectedB.y - 48.0F);

    const auto result = StitchingNs::refineManualPointFromImages(
        imageA, imageB, {pointA, impreciseClickB}, std::numeric_limits<int>::max());
    ASSERT_TRUE(result.refined);
    EXPECT_NEAR(result.pointA.x - result.pointB.x, TRUE_DX, 0.5);
    EXPECT_NEAR(result.pointA.y - result.pointB.y, TRUE_DY, 0.5);
}

TEST(ManualPointRefinement, RefinesUsingTiledTiffAndSplitPyramidCache) {
    TestDirectory directory;
    constexpr double TRUE_DX = 36.25;
    constexpr double TRUE_DY = -24.75;
    const cv::Mat canvas = makeTexturedCanvas(cv::Size(CANVAS_SIZE_LARGE, CANVAS_SIZE_LARGE), CV_8UC1);
    const auto [imageA, imageB] = extractShiftedPair(canvas, CROP_SIZE_LARGE, cv::Point2d(TRUE_DX, TRUE_DY));

    const std::filesystem::path sourceA = directory.path / "tiled_a.tif";
    const std::filesystem::path sourceB = directory.path / "tiled_b.tif";
    std::string error;
    ASSERT_TRUE(IONs::createPyramidalTiledTiff(imageA, sourceA, error, {{}, 1})) << error;
    ASSERT_TRUE(IONs::createPyramidalTiledTiff(imageB, sourceB, error, {{}, 1})) << error;
    ASSERT_TRUE(IONs::probeSource(sourceA).servesRegionsCheaply);
    ASSERT_TRUE(IONs::probeSource(sourceB).servesRegionsCheaply);

    const std::filesystem::path cacheDir = directory.path / "cache";
    IONs::PyramidCacheEntry entryA;
    IONs::PyramidCacheEntry entryB;
    ASSERT_TRUE(IONs::preparePyramidCache(sourceA, cacheDir, entryA, error)) << error;
    ASSERT_TRUE(IONs::preparePyramidCache(sourceB, cacheDir, entryB, error)) << error;
    ASSERT_TRUE(entryA.levelZeroInSource);
    ASSERT_TRUE(entryB.levelZeroInSource);

    const cv::Point2f pointA(380.0F, 380.0F);
    const cv::Point2f expectedB(static_cast<float>(pointA.x - TRUE_DX),
                                static_cast<float>(pointA.y - TRUE_DY));
    // Décalage > MANUAL_FINE_SEARCH_RADIUS_PX pour forcer la passe grossière (cache) puis fine (source niveau 0).
    const cv::Point2f impreciseClickB(expectedB.x + 54.0F, expectedB.y - 38.0F);

    const auto result = StitchingNs::refineInteractivePoint(
        {sourceA, entryA.pyramidPath}, {sourceB, entryB.pyramidPath}, {pointA, impreciseClickB});
    ASSERT_TRUE(result.refined);
    EXPECT_NEAR(result.pointA.x - result.pointB.x, TRUE_DX, 0.5);
    EXPECT_NEAR(result.pointA.y - result.pointB.y, TRUE_DY, 0.5);
    EXPECT_GE(result.nccScore, 0.65);
}

namespace {
void writeLargeBlockTiff(const std::filesystem::path& path) {
    constexpr int SIDE = 2048;
    constexpr int CHANNELS = 3;
    constexpr int BITS = 16;
    const std::unique_ptr<TIFF, decltype(&TIFFClose)> file(IONs::openTiff(path, "w"), &TIFFClose);
    ASSERT_NE(file, nullptr);
    TIFFSetField(file.get(), TIFFTAG_IMAGEWIDTH, SIDE);
    TIFFSetField(file.get(), TIFFTAG_IMAGELENGTH, SIDE);
    TIFFSetField(file.get(), TIFFTAG_TILEWIDTH, SIDE);
    TIFFSetField(file.get(), TIFFTAG_TILELENGTH, SIDE);
    TIFFSetField(file.get(), TIFFTAG_SAMPLESPERPIXEL, CHANNELS);
    TIFFSetField(file.get(), TIFFTAG_BITSPERSAMPLE, BITS);
    TIFFSetField(file.get(), TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
    TIFFSetField(file.get(), TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
    TIFFSetField(file.get(), TIFFTAG_COMPRESSION, COMPRESSION_ADOBE_DEFLATE);
    std::vector<std::uint16_t> pixels(static_cast<std::size_t>(SIDE) * SIDE * CHANNELS);
    ASSERT_GT(TIFFWriteTile(file.get(), pixels.data(), 0, 0, 0, 0), 0);
}
}

TEST(ManualPointRefinement, OversizedCompressedBlockKeepsOriginalClick) {
    TestDirectory directory;
    const auto path = directory.path / "large_block.tif";
    ASSERT_NO_FATAL_FAILURE(writeLargeBlockTiff(path));
    ASSERT_TRUE(IONs::probeSource(path).servesRegionsCheaply);
    const StitchingNs::ManualTileSource tile{path, {}};
    const StitchingNs::ManualTileSource cache{{}, path};
    EXPECT_FALSE(StitchingNs::canRefineManualPointCheaply(cache, cache));
    EXPECT_FALSE(StitchingNs::canRefineManualPointCheaply(tile, tile));
    const StitchingNs::ManualPointPair points{{100.0F, 100.0F}, {100.0F + 1.0F, 100.0F}};
    const auto result = StitchingNs::refineInteractivePoint(tile, tile, points);
    EXPECT_FALSE(result.refined);
    EXPECT_EQ(result.pointB, points.pointB);
    EXPECT_LT(result.nccScore, 0.0);
}

TEST(ManualPointRefinement, CanRefineCheaplyRequiresPyramidOrTiledSource) {
    constexpr int SAMPLE_PIXEL = 128;
    TestDirectory directory;
    const cv::Mat sample(TILE_HEIGHT, TILE_WIDTH, CV_8UC1, cv::Scalar(SAMPLE_PIXEL));
    const std::filesystem::path pngA = directory.path / "a.png";
    const std::filesystem::path pngB = directory.path / "b.png";
    ASSERT_TRUE(cv::imwrite(pngA.string(), sample));
    ASSERT_TRUE(cv::imwrite(pngB.string(), sample));

    EXPECT_FALSE(StitchingNs::canRefineManualPointCheaply({pngA, {}}, {pngB, {}}));

    const std::filesystem::path tiledA = directory.path / "tiled_a.tif";
    const std::filesystem::path tiledB = directory.path / "tiled_b.tif";
    std::string error;
    ASSERT_TRUE(IONs::createPyramidalTiledTiff(sample, tiledA, error, {{}, 1})) << error;
    ASSERT_TRUE(IONs::createPyramidalTiledTiff(sample, tiledB, error, {{}, 1})) << error;

    EXPECT_TRUE(StitchingNs::canRefineManualPointCheaply({tiledA, {}}, {tiledB, {}}));
    EXPECT_FALSE(StitchingNs::canRefineManualPointCheaply({tiledA, {}}, {pngB, {}}));

    const std::filesystem::path cacheDir = directory.path / "cache";
    IONs::PyramidCacheEntry entryA;
    IONs::PyramidCacheEntry entryB;
    ASSERT_TRUE(IONs::preparePyramidCache(pngA, cacheDir, entryA, error)) << error;
    ASSERT_TRUE(IONs::preparePyramidCache(pngB, cacheDir, entryB, error)) << error;
    EXPECT_TRUE(StitchingNs::canRefineManualPointCheaply(
        {pngA, entryA.pyramidPath}, {pngB, entryB.pyramidPath}));
}
