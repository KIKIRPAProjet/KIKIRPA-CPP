// tests/steps/test_absolute_pos_step.cpp
#include "steps/absolute_pos_step.h"

#include "algorithms/stitching/positioning/position_solver.h"
#include "core/data/algorithm_types.h"
#include "core/data/pair_residual.h"
#include "core/checkpoint/checkpoint.h"
#include "core/pipeline/pipeline.h"
#include "core/data/tile.h"
#include "core/pipeline/pipeline_builder.h"
#include "core/step/data_store.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <nlohmann/json_fwd.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <system_error>
#include <utility>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

    constexpr int TILE_WIDTH = 100;
    constexpr int TILE_HEIGHT = 80;
    constexpr double TOLERANCE = 1e-8;
    constexpr float SHIFT = 10.0f;
    constexpr float INCONSISTENT_SHIFT = 23.0f;
    constexpr double ADJUSTED_FIRST = 11.0;
    constexpr double ADJUSTED_SECOND = 22.0;
    constexpr double ROTATION = 0.125;
    // Mesure qui contredit SHIFT de CONTRADICTION px.
    constexpr float CONTRADICTORY_SHIFT = 50.0f;
    constexpr double CONTRADICTION = 40.0;

    DataNs::TileList makeTiles(int count = 3) {
        DataNs::TileList tiles;
        for (int index = 0; index < count; ++index) {
            auto path = "tile_C0" + std::to_string(index + 1) + "_R01.tif";
            tiles.push_back(std::make_shared<DataNs::TileClass>(index, path, "cache.tif", TILE_WIDTH, TILE_HEIGHT, CV_8UC1));
        }
        return tiles;
    }

    DataNs::PairMatches makePair(int first, int second, cv::Point2f translation = {SHIFT, 0.0f}) {
        DataNs::PairMatches pair;
        pair.tileIdA = first;
        pair.tileIdB = second;
        pair.featureMatches.translationX = translation.x;
        pair.featureMatches.translationY = translation.y;
        return pair;
    }

    void fillStore(StepNs::DataStoreClass& store) {
        store.replace("tiles", makeTiles());
        store.replace("matches", std::vector<DataNs::PairMatches>{makePair(0, 1), makePair(1, 2)});
    }

    // Recouvrements nominaux des tests de grille : pas nominal de 100 × (1 − 0,2) = 80 px et 80 × (1 − 0,25) = 60 px.
    constexpr double NOMINAL_OVERLAP = 0.2;
    constexpr double NOMINAL_VERTICAL_OVERLAP = 0.25;
    constexpr float NOMINAL_STEP_X = 80.0f;
    constexpr float NOMINAL_STEP_Y = 60.0f;

    // Grille size × size, identifiants ligne par ligne comme import, case fixée par setGridPosition.
    DataNs::TileList makeGrid(int size) {
        DataNs::TileList tiles;
        for (int row = 0; row < size; ++row) {
            for (int column = 0; column < size; ++column) {
                auto path = "tile_C" + std::to_string(column + 1) + "_R" + std::to_string(row + 1) + ".tif";
                auto tile = std::make_shared<DataNs::TileClass>(row * size + column, path, "cache.tif", TILE_WIDTH, TILE_HEIGHT, CV_8UC1);
                tile->setGridPosition(row, column);
                tiles.push_back(tile);
            }
        }
        return tiles;
    }

    // Position vraie d'une tuile de la grille : pas de GRID_STEP_X × GRID_STEP_Y, un peu de travers, comme un rail réel.
    constexpr double GRID_STEP_X = 82.0;
    constexpr double GRID_STEP_Y = 61.0;
    constexpr double GRID_SKEW_X = 0.5;   // px de x par ligne
    constexpr double GRID_SKEW_Y = 0.3;   // px de y par colonne
    cv::Point2d truePosition(const DataNs::TileClass& tile) {
        return {tile.getGridColumn() * GRID_STEP_X + GRID_SKEW_X * tile.getGridRow(),
                tile.getGridRow() * GRID_STEP_Y - GRID_SKEW_Y * tile.getGridColumn()};
    }

    // Une paire par voisine droite et dessous d'une grille carrée (makeGrid), translation vraie + bruit déterministe
    // d'amplitude noiseAmplitude (px).
    std::vector<DataNs::PairMatches> makeGridPairs(const DataNs::TileList& tiles, double noiseAmplitude) {
        const int size = static_cast<int>(std::lround(std::sqrt(static_cast<double>(tiles.size()))));
        std::vector<DataNs::PairMatches> pairs;
        for (const auto& tile : tiles) {
            const int tileId = tile->getId();
            const bool hasRight = tile->getGridColumn() + 1 < size;
            const bool hasBottom = tile->getGridRow() + 1 < size;
            for (const int neighbourId : {hasRight ? tileId + 1 : -1, hasBottom ? tileId + size : -1}) {
                if (neighbourId < 0) continue;
                const double phase = static_cast<double>(pairs.size());
                const cv::Point2d noise(noiseAmplitude * std::sin(1.7 * phase + 0.3), noiseAmplitude * std::cos(2.3 * phase + 1.1));
                const cv::Point2d translation = truePosition(*tiles[static_cast<std::size_t>(neighbourId)]) - truePosition(*tile) + noise;
                pairs.push_back(makePair(tileId, neighbourId, cv::Point2f(static_cast<float>(translation.x), static_cast<float>(translation.y))));
            }
        }
        return pairs;
    }

    // Points d'une paire, tous de même score : seuls leur nombre et leur confiance comptent pour le poids.
    struct ScoredPoints {
        int count = 0;
        float confidence = 0.0f;
    };

    DataNs::PairMatches makeScoredPair(cv::Point2f translation, ScoredPoints points) {
        DataNs::PairMatches pair = makePair(0, 1, translation);
        pair.featureMatches.pointsInA.assign(static_cast<std::size_t>(points.count), cv::Point2f(1.0f, 1.0f));
        pair.featureMatches.pointsInB.assign(static_cast<std::size_t>(points.count), cv::Point2f(1.0f, 1.0f));
        pair.featureMatches.confidenceScores.assign(static_cast<std::size_t>(points.count), points.confidence);
        return pair;
    }

    // Grille 3 × 2 (tuiles 0 1 2 / 3 4 5) aux mesures exactes : deux boucles qui partagent la paire 1-4.
    constexpr std::size_t TWO_LOOP_TILE_COUNT = 6;
    constexpr double TWO_LOOP_STEP = 100.0;
    constexpr std::size_t CORNER_PAIR = 0;   // 0-1
    constexpr std::size_t MIDDLE_PAIR = 5;   // 1-4
    constexpr double WRONG_SHIFT = 200.0;    // erreur ajoutée à une mesure

    std::vector<PositioningNs::RelativeTilePosition> makeTwoLoopOffsets() {
        constexpr double STEP = TWO_LOOP_STEP;
        constexpr std::size_t LAST_TILE = TWO_LOOP_TILE_COUNT - 1;
        return {{0, 1, {STEP, 0.0}}, {1, 2, {STEP, 0.0}}, {3, 4, {STEP, 0.0}}, {4, LAST_TILE, {STEP, 0.0}},
                {0, 3, {0.0, STEP}}, {1, 4, {0.0, STEP}}, {2, LAST_TILE, {0.0, STEP}}};
    }

    nlohmann::json overlapParameters(double overlap, double verticalOverlap) {
        return {{"parameters", {{{"valueType", "float"}, {"name", "overlap"}, {"value", overlap}},
                                {{"valueType", "float"}, {"name", "verticalOverlap"}, {"value", verticalOverlap}}}}};
    }

    struct TestDirectory {
        std::filesystem::path path;
        TestDirectory() {
            auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
            path = std::filesystem::temp_directory_path() / ("absolute-pos-test-" + std::to_string(stamp));
            std::filesystem::create_directories(path);
        }
        ~TestDirectory() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    };

    TEST(AbsolutePosStep, PlacesAllTilesAndExportsOnlySummary) {
        StepNs::DataStoreClass store;
        fillStore(store);
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        auto positions = store.get<std::vector<DataNs::TilePositionData>>("positions");
        ASSERT_EQ(positions.size(), 3U);
        EXPECT_NEAR(positions[0].position.x, 0.0, TOLERANCE);
        EXPECT_NEAR(positions[1].position.x, SHIFT, TOLERANCE);
        EXPECT_NEAR(positions[2].position.x, 2 * SHIFT, TOLERANCE);
        EXPECT_EQ(positions[1].tileId, 1);   // TileClass::getId() de la tuile
        EXPECT_EQ(step.getOutput().key, "positions");
        EXPECT_EQ(step.getOutput().type, "Positions");
        EXPECT_EQ(step.getResult()["positions"], 3);
        EXPECT_FALSE(step.getResult().contains("value"));
    }

    TEST(AbsolutePosStep, AdjustsInconsistentCycleInsteadOfChoosingOnePath) {
        StepNs::DataStoreClass store;
        fillStore(store);
        store.replace("matches", std::vector<DataNs::PairMatches>{makePair(0, 1), makePair(1, 2), makePair(0, 2, {INCONSISTENT_SHIFT, 0.0f})});
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        EXPECT_NEAR(step.getOutput().value[1].position.x, ADJUSTED_FIRST, TOLERANCE);
        EXPECT_NEAR(step.getOutput().value[2].position.x, ADJUSTED_SECOND, TOLERANCE);
    }

    TEST(AbsolutePosStep, UsesConfiguredReferenceAndSignedVerticalTranslations) {
        StepNs::DataStoreClass store;
        fillStore(store);
        store.replace("matches", std::vector<DataNs::PairMatches>{makePair(0, 1, {0.0f, SHIFT}), makePair(1, 2, {0.0f, -SHIFT})});
        StepsNs::AbsolutePosStepClass step;
        step.importConfig({{"parameters", {{{"valueType", "int"}, {"name", "referenceTileId"}, {"value", 1}}}}});
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        EXPECT_NEAR(step.getOutput().value[0].position.y, -SHIFT, TOLERANCE);
        EXPECT_NEAR(step.getOutput().value[1].position.y, 0.0, TOLERANCE);
        EXPECT_NEAR(step.getOutput().value[2].position.y, -SHIFT, TOLERANCE);
    }

    TEST(AbsolutePosStep, IgnoresInvalidPairsWhenRemainingGraphIsConnected) {
        StepNs::DataStoreClass store;
        fillStore(store);
        auto pairs = store.get<std::vector<DataNs::PairMatches>>("matches");
        pairs.push_back(makePair(0, 3));
        pairs.push_back(makePair(0, 0));
        pairs.push_back(makePair(0, 2, {std::numeric_limits<float>::quiet_NaN(), 0.0f}));
        store.replace("matches", pairs);
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        EXPECT_EQ(step.getResult()["failures"].size(), 3U);
        EXPECT_EQ(step.getResult()["pairs"], 2);
        EXPECT_EQ(step.getResult()["failures"][0]["idB"], 3);
    }

    // Un échec (ici une référence inconnue) vide aussi les sorties d'une exécution réussie précédente.
    TEST(AbsolutePosStep, ClearsPreviousOutputAfterFailure) {
        StepNs::DataStoreClass store;
        fillStore(store);
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute());
        constexpr int UNKNOWN_TILE_ID = 7;
        step.importConfig({{"parameters", {{{"valueType", "int"}, {"name", "referenceTileId"}, {"value", UNKNOWN_TILE_ID}}}}});
        EXPECT_FALSE(step.execute());
        EXPECT_TRUE(step.getOutput().value.empty());
        EXPECT_TRUE(store.get<std::vector<DataNs::TilePositionData>>("positions").empty());
        EXPECT_TRUE(store.get<std::vector<DataNs::PairResidual>>("pairResiduals").empty());   // résidus vidés aussi après l'échec
        EXPECT_FALSE(step.getResult()["error"].get<std::string>().empty());
    }

    // Grille 3 × 3 dont la tuile centrale n'a aucune paire : le step réussit, la signale et la pose à sa position
    // nominale (pas de 100 × (1 − 0,2) = 80 px et de 80 × (1 − 0,25) = 60 px).
    TEST(AbsolutePosStep, PlacesTileWithoutPairsAtItsNominalGridPosition) {
        constexpr int SIZE = 3;
        constexpr int CENTER_TILE = 4;
        StepNs::DataStoreClass store;
        const auto tiles = makeGrid(SIZE);
        store.replace("tiles", tiles);
        std::vector<DataNs::PairMatches> pairs;
        for (const auto& tile : tiles) {
            const int tileId = tile->getId();
            if (tile->getGridColumn() + 1 < SIZE && tileId != CENTER_TILE && tileId + 1 != CENTER_TILE)
                pairs.push_back(makePair(tileId, tileId + 1, {NOMINAL_STEP_X, 0.0f}));
            if (tile->getGridRow() + 1 < SIZE && tileId != CENTER_TILE && tileId + SIZE != CENTER_TILE)
                pairs.push_back(makePair(tileId, tileId + SIZE, {0.0f, NOMINAL_STEP_Y}));
        }
        store.replace("matches", pairs);
        StepsNs::AbsolutePosStepClass step;
        step.importConfig(overlapParameters(NOMINAL_OVERLAP, NOMINAL_VERTICAL_OVERLAP));
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        EXPECT_EQ(step.getResult()["isolatedTiles"], nlohmann::json::array({CENTER_TILE}));
        EXPECT_TRUE(step.getResult()["rejectedPairs"].empty());
        ASSERT_EQ(step.getOutput().value.size(), 9U);
        EXPECT_NEAR(step.getOutput().value[CENTER_TILE].position.x, 80.0, TOLERANCE);
        EXPECT_NEAR(step.getOutput().value[CENTER_TILE].position.y, 60.0, TOLERANCE);
        EXPECT_NEAR(step.getOutput().value[8].position.x, 160.0, TOLERANCE);
    }

    // Le pas réel (82, 61) diffère du nominal (80, 60) : une tuile de coin isolée suit ses voisines placées,
    // à l'écart nominal de chacune, en moyenne : ((164, 61) + (0, 60) + (82, 122) + (80, 0)) / 2 = (163, 121,5).
    TEST(AbsolutePosStep, IsolatedTileFollowsItsPlacedGridNeighbours) {
        constexpr int SIZE = 3;
        constexpr int CORNER_TILE = 8;
        StepNs::DataStoreClass store;
        constexpr float MEASURED_STEP_X = 82.0f;
        constexpr float MEASURED_STEP_Y = 61.0f;
        const auto tiles = makeGrid(SIZE);
        store.replace("tiles", tiles);
        std::vector<DataNs::PairMatches> pairs;
        for (const auto& tile : tiles) {
            const int tileId = tile->getId();
            if (tile->getGridColumn() + 1 < SIZE && tileId + 1 != CORNER_TILE) pairs.push_back(makePair(tileId, tileId + 1, {MEASURED_STEP_X, 0.0f}));
            if (tile->getGridRow() + 1 < SIZE && tileId + SIZE != CORNER_TILE) pairs.push_back(makePair(tileId, tileId + SIZE, {0.0f, MEASURED_STEP_Y}));
        }
        store.replace("matches", pairs);
        StepsNs::AbsolutePosStepClass step;
        step.importConfig(overlapParameters(NOMINAL_OVERLAP, NOMINAL_VERTICAL_OVERLAP));
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        EXPECT_EQ(step.getResult()["isolatedTiles"], nlohmann::json::array({CORNER_TILE}));
        EXPECT_NEAR(step.getOutput().value[CORNER_TILE].position.x, 163.0, TOLERANCE);
        EXPECT_NEAR(step.getOutput().value[CORNER_TILE].position.y, 121.5, TOLERANCE);
    }

    // Grille 4 × 4, bruit de 0,3 px et une paire fausse de 200 px, à chaque place possible hors des coins : la paire
    // est retirée et listée, les autres gardent un résidu médian sous 1 px, et les positions restent à moins d'1 px de
    // la vérité. Une tuile de coin n'a que deux paires : si l'une est fausse, rien ne dit laquelle (une mesure contre
    // une), le solveur garde les deux ; ce cas est exclu.
    TEST(AbsolutePosStep, RejectsWrongPairAndKeepsMedianResidualBelowOnePixel) {
        constexpr int SIZE = 4;
        constexpr float WRONG_SHIFT = 200.0f;
        constexpr double NOISE_PIXELS = 0.3;
        const auto tiles = makeGrid(SIZE);
        const auto correctPairs = makeGridPairs(tiles, NOISE_PIXELS);
        const auto isCorner = [&tiles, lastIndex = SIZE - 1](int tileId) {
            const auto& tile = *tiles[static_cast<std::size_t>(tileId)];
            return (tile.getGridRow() == 0 || tile.getGridRow() == lastIndex) && (tile.getGridColumn() == 0 || tile.getGridColumn() == lastIndex);
        };
        int testedPairCount = 0;
        for (std::size_t wrongPair = 0; wrongPair < correctPairs.size(); ++wrongPair) {
            if (isCorner(correctPairs[wrongPair].tileIdA) || isCorner(correctPairs[wrongPair].tileIdB)) continue;
            ++testedPairCount;
            SCOPED_TRACE("wrong pair " + std::to_string(wrongPair));
            StepNs::DataStoreClass store;
            store.replace("tiles", tiles);
            auto pairs = correctPairs;
            pairs[wrongPair].featureMatches.translationX += WRONG_SHIFT;
            store.replace("matches", pairs);
            StepsNs::AbsolutePosStepClass step;
            step.setDataStore(store);
            ASSERT_TRUE(step.execute()) << step.getResult();
            const auto rejectedPairs = step.getResult()["rejectedPairs"];   // copie : getResult() renvoie une valeur
            ASSERT_EQ(rejectedPairs.size(), 1U) << rejectedPairs;
            EXPECT_EQ(rejectedPairs[0]["idA"], pairs[wrongPair].tileIdA);
            EXPECT_EQ(rejectedPairs[0]["idB"], pairs[wrongPair].tileIdB);
            EXPECT_GT(rejectedPairs[0]["residual"].get<double>(), 190.0);
            std::vector<double> keptResiduals;
            const auto& residuals = step.getOutput().residuals;
            for (std::size_t pairIndex = 0; pairIndex < residuals.size(); ++pairIndex)
                if (pairIndex != wrongPair) keptResiduals.push_back(residuals[pairIndex].residualNorm);
            const auto middle = keptResiduals.begin() + static_cast<std::ptrdiff_t>(keptResiduals.size() / 2);
            std::nth_element(keptResiduals.begin(), middle, keptResiduals.end());
            EXPECT_LT(*middle, 1.0);
            for (const auto& tile : tiles) {
                const cv::Point2d error = step.getOutput().value[static_cast<std::size_t>(tile->getId())].position -
                                          (truePosition(*tile) - truePosition(*tiles[0]));
                EXPECT_LT(std::hypot(error.x, error.y), 1.0) << "tile " << tile->getId();
            }
            EXPECT_TRUE(step.getResult()["isolatedTiles"].empty());
        }
        EXPECT_EQ(testedPairCount, 16);   // 24 paires, dont 8 touchent un coin
    }

    // Sans aberrant ni score (poids 1) et avec des résidus sous le seuil de Huber, les positions sont celles des
    // moindres carrés à poids égaux de l'ancienne version (SVD dense du système complet), à 1e-6 près.
    TEST(AbsolutePosStep, MatchesUnweightedLeastSquaresWithoutOutliers) {
        constexpr int SIZE = 4;
        StepNs::DataStoreClass store;
        constexpr double NOISE_PIXELS = 0.8;   // résidus sous le seuil de Huber (2,5 px)
        const auto tiles = makeGrid(SIZE);
        store.replace("tiles", tiles);
        const auto pairs = makeGridPairs(tiles, NOISE_PIXELS);
        store.replace("matches", pairs);
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();

        const int unknownCount = SIZE * SIZE - 1;   // tuile 0 = référence, en (0, 0)
        cv::Mat coefficients = cv::Mat::zeros(static_cast<int>(pairs.size()), unknownCount, CV_64F);
        cv::Mat measurements = cv::Mat::zeros(static_cast<int>(pairs.size()), 2, CV_64F);
        for (int row = 0; row < static_cast<int>(pairs.size()); ++row) {
            const auto& pair = pairs[static_cast<std::size_t>(row)];
            if (pair.tileIdA != 0) coefficients.at<double>(row, pair.tileIdA - 1) = -1.0;
            if (pair.tileIdB != 0) coefficients.at<double>(row, pair.tileIdB - 1) = 1.0;
            measurements.at<double>(row, 0) = pair.featureMatches.translationX;
            measurements.at<double>(row, 1) = pair.featureMatches.translationY;
        }
        cv::Mat expected;
        ASSERT_TRUE(cv::solve(coefficients, measurements, expected, cv::DECOMP_SVD));
        for (int tileId = 1; tileId < SIZE * SIZE; ++tileId) {
            EXPECT_NEAR(step.getOutput().value[static_cast<std::size_t>(tileId)].position.x, expected.at<double>(tileId - 1, 0), 1e-6);
            EXPECT_NEAR(step.getOutput().value[static_cast<std::size_t>(tileId)].position.y, expected.at<double>(tileId - 1, 1), 1e-6);
        }
        EXPECT_TRUE(step.getResult()["rejectedPairs"].empty());
    }

    // Deux mesures contradictoires de la même paire : 32 points de confiance 0,9 (10 px) contre 2 points de confiance
    // 0,3 (50 px). Rien d'autre ne dit laquelle est fausse : aucune n'est retirée, mais la paire sûre l'emporte (la
    // faible, de poids 0,1, perd encore son influence par Huber : la tuile reste à moins d'1 px de 10 px).
    TEST(AbsolutePosStep, ConfidentPairWinsOverContradictoryWeakPair) {
        StepNs::DataStoreClass store;
        store.replace("tiles", makeTiles(2));
        const std::vector<DataNs::PairMatches> pairs = {makeScoredPair({50.0f, 0.0f}, {2, 0.3f}),
                                                        makeScoredPair({SHIFT, 0.0f}, {32, 0.9f})};
        store.replace("matches", pairs);
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        EXPECT_NEAR(step.getOutput().value[1].position.x, SHIFT, 1.0);
        EXPECT_TRUE(step.getResult()["rejectedPairs"].empty());
    }

    // Une paire sans point (corrélation de phase non vérifiée) prend le poids médian des paires qui ont des points, pas
    // le poids maximal : 10 px (poids 0,8), 11 px (poids 0,2) et 12 px sans point (poids médian 0,5) donnent
    // (8 + 2,2 + 6) / 1,5 = 10,8 px ; avec un poids 1, la paire sans point tirerait à 11,1 px.
    TEST(AbsolutePosStep, PairWithoutPointsGetsTheMedianWeight) {
        constexpr float SECOND_SHIFT = 11.0f;
        constexpr float UNCHECKED_SHIFT = 12.0f;
        constexpr ScoredPoints CONFIDENT = {32, 0.8f};
        constexpr ScoredPoints DOUBTFUL = {32, 0.2f};
        constexpr double EXPECTED_X = 10.8;
        constexpr double FLOAT_SCORE_TOLERANCE = 1e-6;   // scores en float : 0,8f n'est pas exactement 0,8
        StepNs::DataStoreClass store;
        store.replace("tiles", makeTiles(2));
        const std::vector<DataNs::PairMatches> pairs = {makeScoredPair({SHIFT, 0.0f}, CONFIDENT),
                                                        makeScoredPair({SECOND_SHIFT, 0.0f}, DOUBTFUL),
                                                        makePair(0, 1, {UNCHECKED_SHIFT, 0.0f})};
        store.replace("matches", pairs);
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        EXPECT_NEAR(step.getOutput().value[1].position.x, EXPECTED_X, FLOAT_SCORE_TOLERANCE);
        EXPECT_TRUE(step.getResult()["rejectedPairs"].empty());
    }

    // La confiance de paire posée par vote-2d (#325) multiplie le poids : deux paires aux points identiques (32 points de
    // score 0,8), l'une à 10 px de confiance 0,8 (poids 0,64), l'autre à 11 px de confiance 0,2 (poids 0,16), donnent
    // (6,4 + 1,76) / 0,8 = 10,2 px ; sans cette confiance, les deux pèseraient autant (10,5 px).
    TEST(AbsolutePosStep, PairConfidenceFromVote2DScalesTheWeight) {
        constexpr float SECOND_SHIFT = 11.0f;
        constexpr ScoredPoints POINTS = {32, 0.8f};
        constexpr float HIGH_PAIR_CONFIDENCE = 0.8f;
        constexpr float LOW_PAIR_CONFIDENCE = 0.2f;
        constexpr double EXPECTED_X = 10.2;
        constexpr double FLOAT_SCORE_TOLERANCE = 1e-6;
        DataNs::PairMatches confident = makeScoredPair({SHIFT, 0.0f}, POINTS);
        confident.confidence = HIGH_PAIR_CONFIDENCE;
        DataNs::PairMatches ambiguous = makeScoredPair({SECOND_SHIFT, 0.0f}, POINTS);
        ambiguous.confidence = LOW_PAIR_CONFIDENCE;
        StepNs::DataStoreClass store;
        store.replace("tiles", makeTiles(2));
        store.replace("matches", std::vector<DataNs::PairMatches>{confident, ambiguous});
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        EXPECT_NEAR(step.getOutput().value[1].position.x, EXPECTED_X, FLOAT_SCORE_TOLERANCE);
        EXPECT_TRUE(step.getResult()["rejectedPairs"].empty());
    }

    // Une paire saisie à la main avec un seul point l'emporte sur une paire automatique sûre qui la contredit (32 points
    // de confiance 0,9) : c'est l'automatique qui est retirée, jamais la manuelle.
    TEST(AbsolutePosStep, ManualPairWithOnePointBeatsContradictoryAutomaticPair) {
        StepNs::DataStoreClass store;
        store.replace("tiles", makeTiles(2));
        constexpr ScoredPoints SINGLE_DOUBTFUL_POINT = {1, 0.1f};
        constexpr ScoredPoints CONFIDENT = {32, 0.9f};
        DataNs::PairMatches manual = makeScoredPair({SHIFT, 0.0f}, SINGLE_DOUBTFUL_POINT);
        manual.source = DataNs::MatchSource::Manual;
        store.replace("matches", std::vector<DataNs::PairMatches>{makeScoredPair({CONTRADICTORY_SHIFT, 0.0f}, CONFIDENT), manual});
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        EXPECT_NEAR(step.getOutput().value[1].position.x, SHIFT, TOLERANCE);
        const auto rejected = step.getResult()["rejectedPairs"];
        ASSERT_EQ(rejected.size(), 1U);
        EXPECT_NEAR(rejected[0]["residual"].get<double>(), CONTRADICTION, TOLERANCE);
        EXPECT_TRUE(step.getResult()["manualPairsInConflict"].empty());
    }

    // Deux saisies manuelles contradictoires (10 et 50 px) : aucune n'est retirée, la solution les départage à poids égal
    // (30 px) et toutes deux sont signalées, avec leur résidu de 20 px.
    TEST(AbsolutePosStep, ReportsManualPairsInConflictInsteadOfRejectingThem) {
        StepNs::DataStoreClass store;
        store.replace("tiles", makeTiles(2));
        std::vector<DataNs::PairMatches> pairs = {makePair(0, 1, {SHIFT, 0.0f}), makePair(0, 1, {CONTRADICTORY_SHIFT, 0.0f})};
        for (auto& pair : pairs) pair.source = DataNs::MatchSource::Manual;
        store.replace("matches", pairs);
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        EXPECT_NEAR(step.getOutput().value[1].position.x, (SHIFT + CONTRADICTORY_SHIFT) / 2, TOLERANCE);
        EXPECT_TRUE(step.getResult()["rejectedPairs"].empty());
        const auto conflicts = step.getResult()["manualPairsInConflict"];
        ASSERT_EQ(conflicts.size(), 2U);
        for (const auto& conflict : conflicts) EXPECT_NEAR(conflict["residual"].get<double>(), CONTRADICTION / 2, TOLERANCE);
    }

    TEST(AbsolutePosStep, RejectsInvalidRobustnessAndOverlapParameters) {
        StepNs::DataStoreClass store;
        fillStore(store);
        const std::vector<nlohmann::json> invalidParameters = {
            {{"valueType", "float"}, {"name", "huberThreshold"}, {"value", 0.0}},
            {{"valueType", "float"}, {"name", "rejectionThreshold"}, {"value", -1.0}},
            {{"valueType", "int"}, {"name", "huberIterations"}, {"value", -1}},
            {{"valueType", "float"}, {"name", "overlap"}, {"value", 1.5}},
        };
        for (const auto& parameter : invalidParameters) {
            StepsNs::AbsolutePosStepClass step;
            step.importConfig({{"parameters", {parameter}}});
            step.setDataStore(store);
            EXPECT_FALSE(step.execute()) << parameter;
            EXPECT_FALSE(step.getResult()["error"].get<std::string>().empty());
        }
    }

    TEST(AbsolutePosStep, PlacesSingleTileWithoutMeasurements) {
        StepNs::DataStoreClass store;
        store.replace("tiles", makeTiles(1));
        store.replace("matches", std::vector<DataNs::PairMatches>{});
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        ASSERT_EQ(step.getOutput().value.size(), 1U);
        EXPECT_EQ(step.getOutput().value[0].position, cv::Point2d(0.0, 0.0));
    }

    TEST(AbsolutePosStep, RejectsMissingInputsAndInvalidTileLists) {
        StepsNs::AbsolutePosStepClass step;
        EXPECT_FALSE(step.execute());
        StepNs::DataStoreClass store;
        step.setDataStore(store);
        EXPECT_FALSE(step.execute());
        fillStore(store);
        store.replace("tiles", DataNs::TileList{});
        EXPECT_FALSE(step.execute());
        store.replace("tiles", DataNs::TileList{nullptr});
        EXPECT_FALSE(step.execute());
        auto tiles = makeTiles();
        tiles[1] = tiles[0];
        store.replace("tiles", tiles);
        EXPECT_FALSE(step.execute());
    }

    TEST(AbsolutePosStep, RejectsUnknownReferenceAndInvalidParameterType) {
        StepNs::DataStoreClass store;
        fillStore(store);
        StepsNs::AbsolutePosStepClass step({3});
        step.setDataStore(store);
        EXPECT_FALSE(step.execute());
        EXPECT_THROW(step.importConfig({{"parameters", {{{"valueType", "int"}, {"name", "referenceTileId"}, {"value", "wrong"}}}}}), std::invalid_argument);
    }

    TEST(AbsolutePosStep, IsAvailableFromJsonRegistry) {
        auto step = PipelineNs::createStep("absolute-pos");
        EXPECT_EQ(step->getConfigJson()["outputs"][0]["dataType"], "Positions");
        EXPECT_EQ(step->getConfigJson()["inputs"][1]["dataType"], "PairMatches");
        step->importConfig({{"name", "absolute-pos"}, {"parameters", nlohmann::json::array()}});
    }

    // Chaque composante est résolue dans le repère de sa plus petite tuile ; seule celle de la référence est « connected ».
    TEST(PositionSolver, SolvesEachComponentFromItsOwnAnchor) {
        constexpr std::size_t TILE_COUNT = 5;
        const std::vector<PositioningNs::RelativeTilePosition> offsets = {{0, 1, {SHIFT, -SHIFT}}, {3, 2, {SHIFT, 0.0}}};
        auto solution = PositioningNs::solveRelativePositions(TILE_COUNT, offsets);
        EXPECT_EQ(solution.components, (std::vector<std::size_t>{0, 0, 1, 1, 2}));
        EXPECT_EQ(solution.connected, (std::vector<bool>{true, true, false, false, false}));
        EXPECT_NEAR(solution.positions[1].x, SHIFT, TOLERANCE);
        EXPECT_NEAR(solution.positions[1].y, -SHIFT, TOLERANCE);
        EXPECT_NEAR(solution.positions[2].x, 0.0, TOLERANCE);    // ancre de la composante 1
        EXPECT_NEAR(solution.positions[3].x, -SHIFT, TOLERANCE);
        EXPECT_THROW(PositioningNs::solveRelativePositions(0, {}), std::invalid_argument);
        EXPECT_THROW(PositioningNs::solveRelativePositions(1, offsets), std::invalid_argument);
        EXPECT_THROW(PositioningNs::solveRelativePositions(2, {{0, 1, {SHIFT, 0.0}, 0.0}}), std::invalid_argument);   // poids nul
        EXPECT_THROW(PositioningNs::solveRelativePositions(2, {{0, 1, {SHIFT, 0.0}}}, 0, {0, -1.0, 1.0}), std::invalid_argument);
    }

    // Moindres carrés pondérés : 10 px de poids 9 et 12 px de poids 1 donnent 10,2 px (résidus sous le seuil de Huber).
    TEST(PositionSolver, HeavierPairPullsTheSolutionTowardItsMeasurement) {
        const std::vector<PositioningNs::RelativeTilePosition> offsets = {{0, 1, {10.0, 0.0}, 9.0}, {0, 1, {12.0, 0.0}, 1.0}};
        const auto solution = PositioningNs::solveRelativePositions(2, offsets);
        EXPECT_NEAR(solution.positions[1].x, 10.2, TOLERANCE);
        EXPECT_EQ(solution.rejected, (std::vector<bool>{false, false}));
    }

    // Une mesure non rejetable n'est ni dépondérée par Huber ni retirée : face à une mesure de même poids qui la
    // contredit de 40 px, c'est l'autre qui part.
    TEST(PositionSolver, NeverRejectsNorDownweightsANonRejectableMeasurement) {
        std::vector<PositioningNs::RelativeTilePosition> offsets = {{0, 1, {CONTRADICTORY_SHIFT, 0.0}}, {0, 1, {SHIFT, 0.0}}};
        offsets[1].isRejectable = false;
        const auto solution = PositioningNs::solveRelativePositions(2, offsets);
        EXPECT_NEAR(solution.positions[1].x, SHIFT, TOLERANCE);
        EXPECT_EQ(solution.rejected, (std::vector<bool>{true, false}));
    }

    // Deux mesures contradictoires (10 et 50 px, même poids) seules à relier la tuile 2 : rien ne dit laquelle est
    // fausse, aucune n'est retirée et la tuile reste reliée à la référence, entre les deux (30 px).
    TEST(PositionSolver, KeepsTwoContradictoryMeasurementsThatNothingSeparates) {
        const std::vector<PositioningNs::RelativeTilePosition> offsets = {{0, 1, {SHIFT, 0.0}}, {1, 2, {SHIFT, 0.0}}, {1, 2, {50.0, 0.0}}};
        const auto solution = PositioningNs::solveRelativePositions(3, offsets);
        EXPECT_TRUE(solution.connected[2]);
        EXPECT_EQ(solution.rejected, (std::vector<bool>{false, false, false}));
        EXPECT_NEAR(solution.positions[2].x - solution.positions[1].x, 30.0, TOLERANCE);
    }

    // Boucle seule de 4 tuiles (grille 2 × 2) qui ne se ferme pas à 23 px, comme deux tuiles un peu tournées l'une par
    // rapport à l'autre : chaque paire n'est vérifiée que par les trois autres, ensemble. L'écart dit qu'une mesure est
    // fausse ou que les tuiles ne tiennent pas en translation, pas laquelle : aucune n'est retirée, même la plus faible
    // (poids 0,25), et l'écart est réparti au lieu de tomber sur une seule couture.
    TEST(PositionSolver, NeverRejectsAPairOfASingleLoop) {
        constexpr double STEP = 4000.0;
        constexpr double MISCLOSURE = 23.0;
        constexpr double WEAK_WEIGHT = 0.25;   // un seul point local : sqrt(1 / 16)
        std::vector<PositioningNs::RelativeTilePosition> offsets = {
            {0, 1, {STEP, 0.0}}, {0, 2, {0.0, STEP}, WEAK_WEIGHT}, {1, 3, {0.0, STEP}}, {2, 3, {STEP + MISCLOSURE, 0.0}}};
        const auto solution = PositioningNs::solveRelativePositions(4, offsets);
        EXPECT_EQ(solution.rejected, (std::vector<bool>(4, false)));
        for (const auto& offset : offsets) {
            const cv::Point2d residual = offset.translation - (solution.positions[offset.tileIndexB] - solution.positions[offset.tileIndexA]);
            EXPECT_LT(std::hypot(residual.x, residual.y), MISCLOSURE) << offset.tileIndexA << "-" << offset.tileIndexB;
        }
    }

    // Grille 3 × 2 (deux boucles qui partagent la paire 1-4) : une erreur de 200 px sur 1-4 contredit les deux boucles,
    // elle est retirée ; la même erreur sur 0-1, que seule la boucle de gauche vérifie avec 0-3 (tuile de coin), ne
    // désigne aucune paire : rien n'est retiré.
    TEST(PositionSolver, RejectsOnlyAPairThatTwoLoopsContradict) {
        auto offsets = makeTwoLoopOffsets();
        offsets[MIDDLE_PAIR].translation.x += WRONG_SHIFT;
        auto solution = PositioningNs::solveRelativePositions(TWO_LOOP_TILE_COUNT, offsets);
        std::vector<bool> expected(offsets.size(), false);
        expected[MIDDLE_PAIR] = true;
        EXPECT_EQ(solution.rejected, expected);
        EXPECT_NEAR(solution.positions[4].x, TWO_LOOP_STEP, TOLERANCE);
        offsets = makeTwoLoopOffsets();
        offsets[CORNER_PAIR].translation.x += WRONG_SHIFT;
        solution = PositioningNs::solveRelativePositions(TWO_LOOP_TILE_COUNT, offsets);
        EXPECT_EQ(solution.rejected, (std::vector<bool>(offsets.size(), false)));
    }

    // Même grille 3 × 2, erreur de 200 px sur 0-1, sans Huber : rien ne dit laquelle des trois paires 0-1, 0-3 et 3-4
    // est fausse. La paire 1-4, juste, est la seule que deux boucles vérifient, et faible (poids 0,1) elle prend un fort
    // résidu : 32 px si 0-1 est faible aussi, 87 px (le plus fort de tous) si 0-1 pèse autant que les autres. Son retrait
    // ne ferait pas disparaître l'écart : ce n'est pas elle qu'il désigne, et aucune paire n'est retirée.
    TEST(PositionSolver, KeepsACorrectPairNextToAnAmbiguousConflict) {
        constexpr double WEAK_WEIGHT = 0.1;
        PositioningNs::RobustSolverSettings settings;
        settings.huberIterations = 0;
        for (const double wrongPairWeight : {WEAK_WEIGHT, 1.0}) {
            auto offsets = makeTwoLoopOffsets();
            offsets[CORNER_PAIR].translation.x += WRONG_SHIFT;
            offsets[CORNER_PAIR].weight = wrongPairWeight;
            offsets[MIDDLE_PAIR].weight = WEAK_WEIGHT;
            const auto solution = PositioningNs::solveRelativePositions(TWO_LOOP_TILE_COUNT, offsets, 0, settings);
            EXPECT_EQ(solution.rejected, (std::vector<bool>(offsets.size(), false))) << "poids de 0-1 : " << wrongPairWeight;
        }
    }

    // Un conflit ambigu ne cache pas une paire fausse ailleurs. Grille 4 × 4 : 200 px d'erreur sur 0-1 (tuile de coin 0,
    // rien ne la départage de 0-4) et 60 px sur 10-11, que plusieurs boucles vérifient. Seule 10-11 est retirée.
    TEST(PositionSolver, RejectsAnIdentifiedPairDespiteAnAmbiguousConflictElsewhere) {
        constexpr std::size_t GRID_SIZE = 4;
        constexpr double STEP = 100.0;
        constexpr double SMALLER_ERROR = 60.0;
        constexpr std::size_t WRONG_TILE = 10;   // tuile de gauche de la paire 10-11
        std::vector<PositioningNs::RelativeTilePosition> offsets;
        std::vector<bool> expected;
        for (std::size_t tileIndex = 0; tileIndex < GRID_SIZE * GRID_SIZE; ++tileIndex) {
            if (tileIndex % GRID_SIZE + 1 < GRID_SIZE) {
                const double error = tileIndex == 0 ? WRONG_SHIFT : (tileIndex == WRONG_TILE ? SMALLER_ERROR : 0.0);
                offsets.push_back({tileIndex, tileIndex + 1, {STEP + error, 0.0}});
                expected.push_back(tileIndex == WRONG_TILE);
            }
            if (tileIndex + GRID_SIZE < GRID_SIZE * GRID_SIZE) {
                offsets.push_back({tileIndex, tileIndex + GRID_SIZE, {0.0, STEP}});
                expected.push_back(false);
            }
        }
        const auto solution = PositioningNs::solveRelativePositions(GRID_SIZE * GRID_SIZE, offsets);
        EXPECT_EQ(solution.rejected, expected);
    }

    // Une paire retirée par tour : sans Huber, 10, 12 et 200 px donnent d'abord 74 px. Retirer 200 puis 10 d'après ces
    // mêmes résidus laisserait 12 px ; recalculés sans 200, les deux restantes tiennent à 11 px (résidus de 1 px).
    TEST(PositionSolver, RecomputesResidualsAfterEachRejectedPair) {
        const std::vector<PositioningNs::RelativeTilePosition> offsets = {{0, 1, {10.0, 0.0}}, {0, 1, {12.0, 0.0}}, {0, 1, {200.0, 0.0}}};
        PositioningNs::RobustSolverSettings settings;
        settings.huberIterations = 0;
        const auto solution = PositioningNs::solveRelativePositions(2, offsets, 0, settings);
        EXPECT_NEAR(solution.positions[1].x, 11.0, TOLERANCE);
        EXPECT_EQ(solution.rejected, (std::vector<bool>{false, false, true}));
    }

    // Une composante isolée de deux tuiles garde sa forme interne (83 px mesurés) et se pose à l'écart nominal (80 px)
    // de sa voisine de grille déjà placée : tuile 2 en 82 + 80 = 162, tuile 3 en 162 + 83 = 245.
    TEST(PositionSolver, PlacesIsolatedComponentNextToItsPlacedGridNeighbour) {
        const std::vector<PositioningNs::RelativeTilePosition> offsets = {{0, 1, {82.0, 0.0}}, {2, 3, {83.0, 0.0}}};
        auto solution = PositioningNs::solveRelativePositions(4, offsets);
        const std::vector<cv::Point2d> nominal = {{0.0, 0.0}, {80.0, 0.0}, {160.0, 0.0}, {240.0, 0.0}};
        PositioningNs::placeComponentsOnGrid(solution, nominal, {{0, 1}, {1, 2}, {2, 3}});
        EXPECT_NEAR(solution.positions[2].x, 162.0, TOLERANCE);
        EXPECT_NEAR(solution.positions[3].x, 245.0, TOLERANCE);
        EXPECT_FALSE(solution.connected[2]);
        EXPECT_THROW(PositioningNs::placeComponentsOnGrid(solution, {{0.0, 0.0}}, {}), std::invalid_argument);
        EXPECT_THROW(PositioningNs::placeComponentsOnGrid(solution, nominal, {{0, 4}}), std::invalid_argument);
    }

    // Sans voisine de grille placée, une composante est alignée sur la grille nominale, décalée comme la référence.
    TEST(PositionSolver, AlignsComponentWithoutPlacedNeighbourOnTheShiftedGrid) {
        const std::vector<PositioningNs::RelativeTilePosition> offsets = {{0, 1, {82.0, 0.0}}};
        auto solution = PositioningNs::solveRelativePositions(3, offsets);
        const std::vector<cv::Point2d> nominal = {{0.0, 0.0}, {80.0, 0.0}, {400.0, 100.0}};
        PositioningNs::placeComponentsOnGrid(solution, nominal, {});
        // Décalage moyen de la référence : ((0 − 0) + (82 − 80)) / 2 = 1 px en x.
        EXPECT_NEAR(solution.positions[2].x, 401.0, TOLERANCE);
        EXPECT_NEAR(solution.positions[2].y, 100.0, TOLERANCE);
    }

    // Composantes {0}, {1, 2} (2 mesurée à 100 px de 1) et {3}, aucune voisine de grille de la référence. {1, 2} est
    // alignée sur la grille (moyenne de 400 − 0 et 480 − 100 : 390), puis la tuile 3 se pose contre sa voisine 2,
    // en 490 + (560 − 480) = 570, et non à sa position nominale 560.
    TEST(PositionSolver, PlacesComponentNextToAGroupAlignedOnTheGridBeforeIt) {
        auto solution = PositioningNs::solveRelativePositions(4, {{1, 2, {100.0, 0.0}}});
        const std::vector<cv::Point2d> nominal = {{0.0, 0.0}, {400.0, 0.0}, {480.0, 0.0}, {560.0, 0.0}};
        PositioningNs::placeComponentsOnGrid(solution, nominal, {{1, 2}, {2, 3}});
        EXPECT_NEAR(solution.positions[1].x, 390.0, TOLERANCE);
        EXPECT_NEAR(solution.positions[2].x, 490.0, TOLERANCE);
        EXPECT_NEAR(solution.positions[3].x, 570.0, TOLERANCE);
    }

    TEST(AbsolutePosStep, RestoresPositionsFromCheckpoint) {
        TestDirectory directory;
        StepNs::DataStoreClass store;
        fillStore(store);
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute());
        CheckpointNs::CheckpointClass checkpoint(directory.path);
        std::string failureReason;
        ASSERT_TRUE(checkpoint.save(0, step, store, failureReason)) << failureReason;
        ASSERT_TRUE(checkpoint.valid(0, step));
        StepNs::DataStoreClass restored;
        checkpoint.load(0, step, "positions", "Positions", restored);
        auto positions = restored.get<std::vector<DataNs::TilePositionData>>("positions");
        ASSERT_EQ(positions.size(), 3U);
        EXPECT_EQ(positions[2].tileId, 2);
        EXPECT_NEAR(positions[2].position.x, 2 * SHIFT, TOLERANCE);
    }

    // Les tuiles sont identifiées par TileClass::getId() : le nom du fichier source n'est pas lu.
    TEST(AbsolutePosStep, AcceptsAnyTileFileName) {
        StepNs::DataStoreClass store;
        fillStore(store);
        auto tiles = makeTiles();
        tiles[1] = std::make_shared<DataNs::TileClass>(1, "1_no filter f8 v30 20cm.tif", "cache.tif", TILE_WIDTH, TILE_HEIGHT, CV_8UC1);
        store.replace("tiles", tiles);
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        EXPECT_EQ(step.getOutput().value[1].tileId, 1);
    }

    TEST(AbsolutePosStep, RejectsOutOfRangeIntegerWithoutWrappingToDefaultReference) {
        StepNs::DataStoreClass store;
        fillStore(store);
        StepsNs::AbsolutePosStepClass step;
        step.importConfig({{"parameters", {{{"valueType", "int"}, {"name", "referenceTileId"},
                                            {"value", std::numeric_limits<unsigned long long>::max()}}}}});
        step.setDataStore(store);
        EXPECT_FALSE(step.execute());
    }

    TEST(AbsolutePosStep, DefaultReferenceUsesSmallestIdRatherThanInputOrder) {
        StepNs::DataStoreClass store;
        fillStore(store);
        auto tiles = makeTiles();
        std::swap(tiles[0], tiles[2]);
        store.replace("tiles", tiles);
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute());
        EXPECT_NEAR(step.getOutput().value[0].position.x, 2 * SHIFT, TOLERANCE);
        EXPECT_NEAR(step.getOutput().value[2].position.x, 0.0, TOLERANCE);
    }

    TEST(AbsolutePosStep, BuildsTypedPipelineWithExistingMatcher) {
        auto script = nlohmann::json{{"pipeline", {{"steps", {
            {{"name", "import"}}, {{"name", "phase-correlation"}}, {{"name", "absolute-pos"}}
        }}}}};
        auto pipeline = PipelineNs::buildPipeline(script);
        EXPECT_EQ(pipeline.getSteps().size(), 3U);
        EXPECT_EQ(pipeline.getSteps()[2]->getConfigJson()["name"], "absolute-pos");
        EXPECT_THROW(PipelineNs::buildPipeline({{"pipeline", {{"steps", {{{"name", "absolute-pos"}}}}}}}), std::invalid_argument);
    }

    // Boucle incohérente 10 / 10 / 23 : positions ajustées 0, 11, 22, d'où les résidus −1, −1 et +1 px.
    TEST(AbsolutePosStep, PublishesResidualOfEachPairAfterAdjustment) {
        StepNs::DataStoreClass store;
        fillStore(store);
        store.replace("matches", std::vector<DataNs::PairMatches>{makePair(0, 1), makePair(1, 2), makePair(0, 2, {INCONSISTENT_SHIFT, 0.0f})});
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult();
        const auto residuals = store.get<std::vector<DataNs::PairResidual>>("pairResiduals");
        ASSERT_EQ(residuals.size(), 3U);
        EXPECT_EQ(residuals[2].tileIdA, 0);
        EXPECT_EQ(residuals[2].tileIdB, 2);
        EXPECT_NEAR(residuals[0].residual.x, -1.0, TOLERANCE);   // 10 − 11
        EXPECT_NEAR(residuals[1].residual.x, -1.0, TOLERANCE);   // 10 − 11
        EXPECT_NEAR(residuals[2].residual.x, 1.0, TOLERANCE);    // 23 − 22
        EXPECT_NEAR(residuals[2].residualNorm, 1.0, TOLERANCE);
        EXPECT_EQ(step.getConfigJson()["outputs"][1]["dataType"], "PairResiduals");
    }

    // Les résidus sont sauvegardés puis relus par le checkpoint (chaîne sans boucle : résidus nuls).
    TEST(AbsolutePosStep, RestoresResidualsFromCheckpoint) {
        TestDirectory directory;
        StepNs::DataStoreClass store;
        fillStore(store);
        StepsNs::AbsolutePosStepClass step;
        step.setDataStore(store);
        ASSERT_TRUE(step.execute());
        CheckpointNs::CheckpointClass checkpoint(directory.path);
        std::string failureReason;
        ASSERT_TRUE(checkpoint.save(0, step, store, failureReason)) << failureReason;
        StepNs::DataStoreClass restored;
        checkpoint.load(0, step, "pairResiduals", "PairResiduals", restored);
        const auto residuals = restored.get<std::vector<DataNs::PairResidual>>("pairResiduals");
        ASSERT_EQ(residuals.size(), 2U);
        EXPECT_EQ(residuals[1].tileIdB, 2);
        EXPECT_NEAR(residuals[1].residualNorm, 0.0, TOLERANCE);
    }

}
