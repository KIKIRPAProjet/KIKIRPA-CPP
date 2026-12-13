#include "algorithms/seamline/dynamic_programming_dijkstra/junctions.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/cost_catalog.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/dijkstra.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/dynamic_programming.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/solver.h"

#include "test_maps.h"

#include <gtest/gtest.h>
#include <opencv2/core/base.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <optional>
#include <stdexcept>
#include <string>

using DynamicProgrammingDijkstraNs::CostFunction;
using DynamicProgrammingDijkstraNs::Endpoints;
using DynamicProgrammingDijkstraNs::Junction;
using DynamicProgrammingDijkstraNs::JunctionSet;
using DynamicProgrammingDijkstraNs::SeamGrid;
using DynamicProgrammingDijkstraNs::SolveResult;
using DynamicProgrammingDijkstraNs::SolverMethod;
using DynamicProgrammingDijkstraNs::buildEdgeKey;
using DynamicProgrammingDijkstraNs::chooseAllJunctions;
using DynamicProgrammingDijkstraNs::chooseJunctionPoint;
using DynamicProgrammingDijkstraNs::computeCost;
using DynamicProgrammingDijkstraNs::computeDirectionalDistance;
using DynamicProgrammingDijkstraNs::computeDynamicProgrammingDistanceFromTop;
using DynamicProgrammingDijkstraNs::computeDijkstraDistanceMap;
using DynamicProgrammingDijkstraNs::computeEdgeEndpoints;
using DynamicProgrammingDijkstraNs::getAllMethods;
using DynamicProgrammingDijkstraNs::getMethodName;
using DynamicProgrammingDijkstraNs::solveEdge;
using DynamicProgrammingDijkstraNs::solveGlobalNetwork;

namespace {

    constexpr int RANDOM_GRID_SEED = 7;
    constexpr double RANDOM_COST_MAX = 5.0;
    constexpr int RANDOM_HORIZONTAL_HEIGHT = 60;
    constexpr int RANDOM_HORIZONTAL_WIDTH = 12;
    constexpr int RANDOM_VERTICAL_HEIGHT = 50;
    constexpr int RANDOM_VERTICAL_WIDTH = 10;
    constexpr double RANDOM_HORIZONTAL_OVERLAP = 12.0;
    constexpr double RANDOM_VERTICAL_OVERLAP = 10.0;
    constexpr int EDGE_COUNT_TEST_ROWS = 5;
    constexpr double TWO_BY_TWO_OVERLAP = 20.0;
    constexpr int HORIZONTAL_MAP_HEIGHT = 30;
    constexpr int HORIZONTAL_MAP_WIDTH = 10;
    constexpr double HORIZONTAL_MAP_OVERLAP = 10.0;
    constexpr int VERTICAL_MAP_HEIGHT = 20;
    constexpr int VERTICAL_MAP_WIDTH = 8;
    constexpr double SHORT_VERTICAL_OVERLAP = 6.0;
    constexpr double LONG_VERTICAL_OVERLAP = 10.0;
    constexpr double VERTICAL_MAP_SCALE = 0.5;
    constexpr double UPPER_JUNCTION_ROW = 0.5;
    constexpr double UPPER_JUNCTION_COLUMN = 0.25;
    constexpr int RANDOM_PIXEL_MIN = 40;
    constexpr int RANDOM_PIXEL_MAX = 200;
    constexpr int COLOR_OFFSET = 50;
    constexpr int IMAGE_OVERLAP_HEIGHT = 60;
    constexpr int IMAGE_OVERLAP_WIDTH = 18;
    constexpr double IMAGE_OVERLAP_PIXELS = 18.0;
    constexpr int HORIZONTAL_MAP_VARIATION = 5;
    constexpr double MAZE_MAP_SCALE = 0.5;
    constexpr int HORIZONTAL_TOP_HEIGHT = 20;
    constexpr int HORIZONTAL_TOP_WIDTH = 8;
    constexpr int HORIZONTAL_TOP_PATTERN_A = 3;
    constexpr int HORIZONTAL_TOP_PATTERN_B = 5;
    constexpr double HORIZONTAL_TOP_OVERLAP = 30.0;
    constexpr int HORIZONTAL_BOTTOM_HEIGHT = 18;
    constexpr int HORIZONTAL_BOTTOM_WIDTH = 7;
    constexpr int HORIZONTAL_BOTTOM_PATTERN_A = 5;
    constexpr int HORIZONTAL_BOTTOM_PATTERN_B = 2;
    constexpr double HORIZONTAL_BOTTOM_OVERLAP = 34.0;
    constexpr int VERTICAL_LEFT_HEIGHT = 16;
    constexpr int VERTICAL_LEFT_WIDTH = 9;
    constexpr int VERTICAL_LEFT_PATTERN_A = 2;
    constexpr int VERTICAL_LEFT_PATTERN_B = 7;
    constexpr double VERTICAL_LEFT_OVERLAP = 22.0;
    constexpr int VERTICAL_RIGHT_HEIGHT = 15;
    constexpr int VERTICAL_RIGHT_WIDTH = 10;
    constexpr int VERTICAL_RIGHT_PATTERN_A = 4;
    constexpr int VERTICAL_RIGHT_PATTERN_B = 3;
    constexpr double VERTICAL_RIGHT_OVERLAP = 26.0;
    constexpr int VERTICAL_MAP_VARIATION = 7;

    cv::Point requireEndpoint(const std::optional<cv::Point>& endpoint) {
        if (!endpoint.has_value())
            throw std::runtime_error("Expected junction endpoint to be present");
        return endpoint.value();
    }

    // Grille 2×2 (une seule jonction J_0_0) : mêmes cartes que le calcul de référence Python.
    SeamGrid mazeGrid() {
        SeamGrid g;
        g.rowCount = 2;
        g.columnCount = 2;
        g.edges["H_0_0"] = {
            testmaps::maze(HORIZONTAL_TOP_HEIGHT, HORIZONTAL_TOP_WIDTH,
                HORIZONTAL_TOP_PATTERN_A, HORIZONTAL_TOP_PATTERN_B),
            HORIZONTAL_TOP_OVERLAP, MAZE_MAP_SCALE
        };
        g.edges["H_1_0"] = {
            testmaps::maze(HORIZONTAL_BOTTOM_HEIGHT, HORIZONTAL_BOTTOM_WIDTH,
                HORIZONTAL_BOTTOM_PATTERN_A, HORIZONTAL_BOTTOM_PATTERN_B),
            HORIZONTAL_BOTTOM_OVERLAP, MAZE_MAP_SCALE
        };
        g.edges["V_0_0"] = {
            testmaps::maze(VERTICAL_LEFT_HEIGHT, VERTICAL_LEFT_WIDTH,
                VERTICAL_LEFT_PATTERN_A, VERTICAL_LEFT_PATTERN_B),
            VERTICAL_LEFT_OVERLAP, MAZE_MAP_SCALE
        };
        g.edges["V_0_1"] = {
            testmaps::maze(VERTICAL_RIGHT_HEIGHT, VERTICAL_RIGHT_WIDTH,
                VERTICAL_RIGHT_PATTERN_A, VERTICAL_RIGHT_PATTERN_B),
            VERTICAL_RIGHT_OVERLAP, MAZE_MAP_SCALE
        };
        return g;
    }

    // Grille 3×3 aléatoire : 12 adjacences, 4 jonctions. Comme sur les vraies données, les cartes
    // sont longues devant la profondeur des overlaps : les extrémités imposées restent atteignables par la DP.
    SeamGrid randomGrid() {
        SeamGrid g;
        g.rowCount = 3;
        g.columnCount = 3;
        cv::RNG rng(RANDOM_GRID_SEED);
        auto randCost = [&](int h, int w) {
            cv::Mat c(h, w, CV_32F);
            rng.fill(c, cv::RNG::UNIFORM, 0.0, RANDOM_COST_MAX);
            return c;
        };
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 2; ++c)
                g.edges[buildEdgeKey('H', r, c)] = {
                    randCost(RANDOM_HORIZONTAL_HEIGHT, RANDOM_HORIZONTAL_WIDTH), RANDOM_HORIZONTAL_OVERLAP, 1.0
                };
        for (int r = 0; r < 2; ++r)
            for (int c = 0; c < 3; ++c)
                g.edges[buildEdgeKey('V', r, c)] = {
                    randCost(RANDOM_VERTICAL_HEIGHT, RANDOM_VERTICAL_WIDTH), RANDOM_VERTICAL_OVERLAP, 1.0
                };
        return g;
    }

}  // namespace

TEST(Junctions, EdgeKeyAndCounts) {
    EXPECT_EQ(buildEdgeKey('H', 2, 0), "H_2_0");
    EXPECT_EQ(buildEdgeKey('V', 10, 1), "V_10_1");
    SeamGrid g;
    g.rowCount = EDGE_COUNT_TEST_ROWS;
    g.columnCount = 3;
    EXPECT_EQ(g.getEdgeCount(), 22);
    EXPECT_EQ(g.getJunctionCount(), 8);
}

TEST(Junctions, DirectionalDist) {
    const cv::Mat cost = testmaps::regular(14, 9, 7, 13);
    EXPECT_TRUE(cv::norm(computeDirectionalDistance(cost, "top", SolverMethod::DynamicProgramming), computeDynamicProgrammingDistanceFromTop(cost), cv::NORM_INF) == 0.0);
    EXPECT_TRUE(cv::norm(computeDirectionalDistance(cost, "top", SolverMethod::Dijkstra8), computeDijkstraDistanceMap(cost), cv::NORM_INF) == 0.0);
    // L'hybride utilise les cartes DP.
    EXPECT_TRUE(cv::norm(computeDirectionalDistance(cost, "top", SolverMethod::DynamicProgrammingDijkstraLocal), computeDynamicProgrammingDistanceFromTop(cost), cv::NORM_INF) == 0.0);

    // "bottom" : distance depuis le bord bas = distance depuis le haut de la carte retournée, retournée.
    for (SolverMethod m : getAllMethods()) {
        cv::Mat flipped, expected;
        cv::flip(cost, flipped, 0);
        cv::flip(computeDirectionalDistance(flipped, "top", m), expected, 0);
        EXPECT_TRUE(cv::norm(computeDirectionalDistance(cost, "bottom", m), expected, cv::NORM_INF) == 0.0) << getMethodName(m);
    }
    EXPECT_THROW(computeDirectionalDistance(cost, "left", SolverMethod::DynamicProgramming), std::invalid_argument);
}

TEST(Junctions, InputMapsAreNotModified) {
    const SeamGrid g = mazeGrid();
    const SeamGrid ref = mazeGrid();
    for (SolverMethod m : getAllMethods()) {
        const JunctionSet js = chooseAllJunctions(g, m);
        solveGlobalNetwork(g, m, js);
        for (const auto& [key, e] : ref.edges)
            EXPECT_TRUE(cv::norm(g.edges.at(key).cost, e.cost, cv::NORM_INF) == 0.0) << key << " " << getMethodName(m);
    }
}

TEST(Junctions, ParityWithNotebook) {
    const SeamGrid g = mazeGrid();
    const Junction dp = chooseJunctionPoint(g, 0, 0, SolverMethod::DynamicProgramming);
    EXPECT_DOUBLE_EQ(dp.normalizedRow, 3 * (1.0 / 40));
    EXPECT_DOUBLE_EQ(dp.normalizedColumn, 5 * (1.0 / 40));
    EXPECT_DOUBLE_EQ(dp.score, 77.91677984920742);
    EXPECT_EQ(dp.scoreMap.size(), cv::Size(41, 41));
    double mn = 0.0;
    cv::minMaxLoc(dp.scoreMap, &mn);
    EXPECT_DOUBLE_EQ(mn, dp.score);

    const Junction dij = chooseJunctionPoint(g, 0, 0, SolverMethod::Dijkstra8);
    EXPECT_DOUBLE_EQ(dij.normalizedRow, 3 * (1.0 / 40));
    EXPECT_DOUBLE_EQ(dij.normalizedColumn, 5 * (1.0 / 40));
    EXPECT_DOUBLE_EQ(dij.score, 10.331370849898478);

    const Junction coarse = chooseJunctionPoint(g, 0, 0, SolverMethod::Dijkstra8, 7);
    EXPECT_DOUBLE_EQ(coarse.normalizedRow, 1.0 / 6);
    EXPECT_DOUBLE_EQ(coarse.normalizedColumn, 1.0 / 6);
    EXPECT_DOUBLE_EQ(coarse.score, 13.486370849898478);

    // L'hybride réutilise les jonctions DP.
    const Junction hyb = chooseJunctionPoint(g, 0, 0, SolverMethod::DynamicProgrammingDijkstraLocal);
    EXPECT_EQ(hyb.normalizedRow, dp.normalizedRow);
    EXPECT_EQ(hyb.normalizedColumn, dp.normalizedColumn);
    EXPECT_EQ(hyb.score, dp.score);
}

TEST(Junctions, ChooseAllJunctions) {
    const SeamGrid g = randomGrid();
    for (SolverMethod m : getAllMethods()) {
        const JunctionSet js = chooseAllJunctions(g, m, 21);
        EXPECT_EQ(js.method, m);
        ASSERT_EQ(int(js.points.size()), g.getJunctionCount());
        for (const auto& [rc, J] : js.points) {
            const Junction alone = chooseJunctionPoint(g, rc.first, rc.second, m, 21);
            EXPECT_EQ(J.normalizedRow, alone.normalizedRow);
            EXPECT_EQ(J.normalizedColumn, alone.normalizedColumn);
            EXPECT_GE(J.normalizedRow, 0.0);
            EXPECT_LE(J.normalizedRow, 1.0);
        }
    }
}

TEST(Junctions, MissingEdgeThrows) {
    SeamGrid g = mazeGrid();
    g.edges.erase("V_0_1");
    EXPECT_THROW(chooseAllJunctions(g, SolverMethod::DynamicProgramming), std::invalid_argument);
}

TEST(Junctions, EdgeEndpointsMatchHandComputation) {
    // J_0_0 = (u, v) = (0,075 ; 0,125). Profondeurs : 24 px × 0,5 = 12 (H) ; 32 px × 0,5 = 16 (V).
    const SeamGrid g = mazeGrid();
    const JunctionSet js = chooseAllJunctions(g, SolverMethod::DynamicProgramming);

    const Endpoints h00 = computeEdgeEndpoints(g, "H_0_0", js);   // carte 20×8 : J en bas
    EXPECT_FALSE(h00.start);
    EXPECT_EQ(requireEndpoint(h00.goal), cv::Point(1, 9));    // x = round(0,125·7), y = round(8 + 0,075·11)

    const Endpoints h10 = computeEdgeEndpoints(g, "H_1_0", js);   // carte 18×7 : J en haut
    EXPECT_EQ(requireEndpoint(h10.start), cv::Point(1, 1));
    EXPECT_FALSE(h10.goal);
    EXPECT_EQ(h10.getGoalPointer(), nullptr);

    const Endpoints v00 = computeEdgeEndpoints(g, "V_0_0", js);   // carte transposée 16×9 : J à droite
    EXPECT_EQ(requireEndpoint(v00.goal), cv::Point(1, 2));
    const Endpoints v01 = computeEdgeEndpoints(g, "V_0_1", js);   // carte transposée 15×10 : J à gauche
    EXPECT_EQ(requireEndpoint(v01.start), cv::Point(1, 2));

    EXPECT_THROW(computeEdgeEndpoints(g, "X_0_0", js), std::invalid_argument);
    EXPECT_THROW(computeEdgeEndpoints(g, "H_0_0", JunctionSet()), std::invalid_argument);
}

TEST(Junctions, GlobalNetworkRespectsJunctions) {
    const SeamGrid g = randomGrid();
    for (SolverMethod m : getAllMethods()) {
        const JunctionSet js = chooseAllJunctions(g, m, 21);
        const auto seams = solveGlobalNetwork(g, m, js, 4);
        ASSERT_EQ(int(seams.size()), g.getEdgeCount());
        for (const auto& [key, res] : seams) {
            const Endpoints ep = computeEdgeEndpoints(g, key, js);
            ASSERT_FALSE(res.path.empty()) << key;
            EXPECT_EQ(res.method, m);
            if (ep.start) EXPECT_EQ(res.path.front(), *ep.start) << key;
            else EXPECT_EQ(res.path.front().y, 0) << key;
            if (ep.goal) EXPECT_EQ(res.path.back(), *ep.goal) << key;
            else EXPECT_EQ(res.path.back().y, g.edges.at(key).cost.rows - 1) << key;
        }
    }
}

TEST(Junctions, ScoresCandidatesAtTheirSharedMosaicCoordinates) {
    SeamGrid grid;
    grid.rowCount = 2;
    grid.columnCount = 2;
    const cv::Mat horizontalCost(9, 4, CV_32F, cv::Scalar(1));
    const cv::Mat verticalCost(8, 4, CV_32F, cv::Scalar(2));
    constexpr double OVERLAP_PIXELS = 4.0;
    constexpr int TOP_OVERLAP_LEFT = 6;
    constexpr int LEFT_OVERLAP_TOP = 6;
    constexpr int COMMON_LEFT = 8;
    constexpr int COMMON_TOP = 7;
    const cv::Point commonOrigin(COMMON_LEFT, COMMON_TOP);
    grid.edges["H_0_0"] = {horizontalCost, OVERLAP_PIXELS, 1.0, {TOP_OVERLAP_LEFT, 1}};
    grid.edges["H_1_0"] = {horizontalCost, OVERLAP_PIXELS, 1.0, commonOrigin};
    grid.edges["V_0_0"] = {verticalCost, OVERLAP_PIXELS, 1.0, {2, LEFT_OVERLAP_TOP}};
    grid.edges["V_0_1"] = {verticalCost, OVERLAP_PIXELS, 1.0, commonOrigin};
    const cv::Rect commonOverlap(commonOrigin, cv::Size(2, 3));

    const auto method = SolverMethod::DynamicProgramming;
    const auto junction = chooseJunctionPoint(grid, {0, 0}, method, {commonOverlap, 2});
    const cv::Mat horizontalTop = computeDirectionalDistance(horizontalCost, "top", method);
    const cv::Mat horizontalBottom = computeDirectionalDistance(horizontalCost, "bottom", method);
    const cv::Mat verticalTop = computeDirectionalDistance(verticalCost, "top", method);
    const cv::Mat verticalBottom = computeDirectionalDistance(verticalCost, "bottom", method);

    // Le premier candidat est (8, 7) dans la mosaïque. Les cartes des coutures verticales sont transposées.
    EXPECT_DOUBLE_EQ(junction.scoreMap.at<double>(0, 0),
        horizontalTop.at<double>(6, 2) + horizontalBottom.at<double>(0, 0) +
        verticalTop.at<double>(6, 1) + verticalBottom.at<double>(0, 0));
    // Le dernier candidat est (9, 9).
    EXPECT_DOUBLE_EQ(junction.scoreMap.at<double>(1, 1),
        horizontalTop.at<double>(8, 3) + horizontalBottom.at<double>(2, 1) +
        verticalTop.at<double>(7, 3) + verticalBottom.at<double>(1, 2));
}

TEST(Junctions, FourEdgesOfTwoByTwoGridMeetAtOnePoint) {
    SeamGrid grid;
    grid.rowCount = 2;
    grid.columnCount = 2;
    const cv::Mat horizontalCost(40, 20, CV_32F, cv::Scalar(1.0f));
    const cv::Mat verticalCost(40, 20, CV_32F, cv::Scalar(1.0f));
    grid.edges["H_0_0"] = {horizontalCost, TWO_BY_TWO_OVERLAP, 1.0};
    grid.edges["H_1_0"] = {horizontalCost, TWO_BY_TWO_OVERLAP, 1.0};
    grid.edges["V_0_0"] = {verticalCost, TWO_BY_TWO_OVERLAP, 1.0};
    grid.edges["V_0_1"] = {verticalCost, TWO_BY_TWO_OVERLAP, 1.0};

    for (SolverMethod method : {SolverMethod::DynamicProgramming, SolverMethod::Dijkstra8}) {
        const JunctionSet junctions = chooseAllJunctions(grid, method);
        const auto seams = solveGlobalNetwork(grid, method, junctions);
        const cv::Point horizontalTop = seams.at("H_0_0").path.back() + cv::Point(20, 0);
        const cv::Point horizontalBottom = seams.at("H_1_0").path.front() + cv::Point(20, 20);
        const cv::Point verticalLeft = cv::Point(seams.at("V_0_0").path.back().y,
                                                 seams.at("V_0_0").path.back().x) + cv::Point(0, 20);
        const cv::Point verticalRight = cv::Point(seams.at("V_0_1").path.front().y,
                                                  seams.at("V_0_1").path.front().x) + cv::Point(20, 20);
        EXPECT_EQ(horizontalTop, horizontalBottom) << getMethodName(method);
        EXPECT_EQ(horizontalTop, verticalLeft) << getMethodName(method);
        EXPECT_EQ(horizontalTop, verticalRight) << getMethodName(method);
    }
}

// --- Extrémités : grille 3×2 calculée à la main ---------------------------------------------------

namespace {

    // 3 lignes × 2 colonnes : H_0_0, H_1_0, H_2_0 (cartes 30×10, overlap 10 px, échelle 1)
    // et V_0_0, V_0_1 (overlap 6 px), V_1_0, V_1_1 (overlap 10 px), cartes 20×8 à l'échelle 0,5.
    // Profondeurs : H_*  → V_0_* : 6 px, V_1_* : 10 px ;  V_* → H_* : 10 px × 0,5 = 5.
    SeamGrid grid3x2() {
        SeamGrid g;
        g.rowCount = 3;
        g.columnCount = 2;
        for (int r = 0; r < 3; ++r)
            g.edges[buildEdgeKey('H', r, 0)] = {
                testmaps::regular(HORIZONTAL_MAP_HEIGHT, HORIZONTAL_MAP_WIDTH, 3, HORIZONTAL_MAP_VARIATION),
                HORIZONTAL_MAP_OVERLAP, 1.0
            };
        for (int c = 0; c < 2; ++c) {
            g.edges[buildEdgeKey('V', 0, c)] = {
                testmaps::regular(VERTICAL_MAP_HEIGHT, VERTICAL_MAP_WIDTH, 2, VERTICAL_MAP_VARIATION),
                SHORT_VERTICAL_OVERLAP, VERTICAL_MAP_SCALE
            };
            g.edges[buildEdgeKey('V', 1, c)] = {
                testmaps::regular(VERTICAL_MAP_HEIGHT, VERTICAL_MAP_WIDTH, 2, VERTICAL_MAP_VARIATION),
                LONG_VERTICAL_OVERLAP, VERTICAL_MAP_SCALE
            };
        }
        return g;
    }

    JunctionSet manualJunctions() {
        JunctionSet js;
        js.points[{ 0, 0 }].normalizedRow = UPPER_JUNCTION_ROW;
        js.points[{ 0, 0 }].normalizedColumn = UPPER_JUNCTION_COLUMN;
        js.points[{ 1, 0 }].normalizedRow = 1.0;
        js.points[{ 1, 0 }].normalizedColumn = 1.0;
        return js;
    }

}  // namespace

TEST(Junctions, EdgeEndpointsStartAndGoalHandComputed) {
    const SeamGrid g = grid3x2();
    const JunctionSet js = manualJunctions();

    // H_0_0 : arrivée J_0_0, d = 6 → (round(0,25·9), round(24 + 0,5·5)) = (round(2,25), round(26,5)) = (2, 26)
    // (arrondi Python : 26,5 → 26, au pair le plus proche)
    const Endpoints h00 = computeEdgeEndpoints(g, "H_0_0", js);
    EXPECT_FALSE(h00.start);
    EXPECT_EQ(requireEndpoint(h00.goal), cv::Point(2, 26));

    // H_1_0 : départ J_0_0 (d = 6) ET arrivée J_1_0 (d = 10)
    const Endpoints h10 = computeEdgeEndpoints(g, "H_1_0", js);
    EXPECT_EQ(requireEndpoint(h10.start), cv::Point(2, 2));          // round(2,5) = 2
    EXPECT_EQ(requireEndpoint(h10.goal), cv::Point(9, 29));          // (9, 20 + 9)
    EXPECT_NE(h10.getStartPointer(), nullptr);
    EXPECT_NE(h10.getGoalPointer(), nullptr);

    const Endpoints h20 = computeEdgeEndpoints(g, "H_2_0", js);
    EXPECT_EQ(requireEndpoint(h20.start), cv::Point(9, 9));
    EXPECT_FALSE(h20.goal);

    // Adjacences V (repère transposé), d = 5
    const Endpoints v00 = computeEdgeEndpoints(g, "V_0_0", js);
    EXPECT_EQ(requireEndpoint(v00.goal), cv::Point(4, 16));    // (round(3,5) = 4, round(15 + 1))
    EXPECT_FALSE(v00.start.has_value());
    const Endpoints v01 = computeEdgeEndpoints(g, "V_0_1", js);
    EXPECT_EQ(requireEndpoint(v01.start), cv::Point(4, 1));
    EXPECT_FALSE(v01.goal.has_value());
    const Endpoints v10 = computeEdgeEndpoints(g, "V_1_0", js);
    EXPECT_EQ(requireEndpoint(v10.goal), cv::Point(7, 19));
    const Endpoints v11 = computeEdgeEndpoints(g, "V_1_1", js);
    EXPECT_EQ(requireEndpoint(v11.start), cv::Point(7, 4));

    // Le réseau résolu passe bien par ces points.
    const auto seams = solveGlobalNetwork(g, SolverMethod::Dijkstra8, js);
    EXPECT_EQ(seams.at("H_1_0").path.front(), cv::Point(2, 2));
    EXPECT_EQ(seams.at("H_1_0").path.back(), cv::Point(9, 29));
}

TEST(Junctions, InvalidKeysAndMissingJunction) {
    const SeamGrid g = grid3x2();
    const JunctionSet js = manualJunctions();
    for (const std::string key : { "H_0", "H00_0", "h_0_0", "", "V_a_0", "H_0_x" })
        EXPECT_THROW(computeEdgeEndpoints(g, key, js), std::invalid_argument) << key;
    EXPECT_THROW(computeEdgeEndpoints(g, "H_5_0", js), std::invalid_argument);    // clé bien formée mais absente

    JunctionSet partial = js;
    partial.points.erase({ 1, 0 });
    EXPECT_THROW(computeEdgeEndpoints(g, "H_1_0", partial), std::invalid_argument);
    EXPECT_THROW(solveGlobalNetwork(g, SolverMethod::DynamicProgramming, partial), std::invalid_argument);
}

TEST(Junctions, EmptyCostMapAndGridResThrow) {
    SeamGrid g = mazeGrid();
    EXPECT_THROW(chooseJunctionPoint(g, 0, 0, SolverMethod::DynamicProgramming, 0), std::invalid_argument);
    g.edges["H_1_0"].cost = cv::Mat();
    EXPECT_THROW(chooseJunctionPoint(g, 0, 0, SolverMethod::DynamicProgramming), std::invalid_argument);
}

TEST(Junctions, GridResOneTestsOnlyTheCorner) {
    const Junction j = chooseJunctionPoint(mazeGrid(), 0, 0, SolverMethod::DynamicProgramming, 1);
    EXPECT_EQ(j.normalizedRow, 0.0);
    EXPECT_EQ(j.normalizedColumn, 0.0);
    EXPECT_EQ(j.scoreMap.size(), cv::Size(1, 1));
    EXPECT_EQ(j.scoreMap.at<double>(0, 0), j.score);
}

TEST(Junctions, TimingsAndEmptyGrid) {
    const JunctionSet js = chooseAllJunctions(mazeGrid(), SolverMethod::Dijkstra8);
    EXPECT_GE(js.totalTimeSeconds, 0.0);
    for (const auto& kv : js.points) EXPECT_GE(kv.second.timeSeconds, 0.0);

    SeamGrid empty;                                           // pas de bloc 2×2 : aucune jonction
    empty.rowCount = 1;
    empty.columnCount = 1;
    EXPECT_TRUE(chooseAllJunctions(empty, SolverMethod::DynamicProgramming).points.empty());
    EXPECT_TRUE(solveGlobalNetwork(empty, SolverMethod::DynamicProgramming, JunctionSet()).empty());
}

// --- De bout en bout : images → computeCost → jonctions → réseau ------------------------------------

TEST(Junctions, EndToEndFromImages) {
    // Grille 2×2 : pour chaque adjacence, deux overlaps RGB qui ne coïncident que dans une bande
    // centrale. Adjacences V : les overlaps haut/bas (18 × 60) sont transposés AVANT computeCost.
    cv::RNG rng(3);
    auto overlaps = [&](int h, int w, cv::Mat& a, cv::Mat& b) {
        a.create(h, w, CV_8UC3);
        rng.fill(a, cv::RNG::UNIFORM, RANDOM_PIXEL_MIN, RANDOM_PIXEL_MAX);
        b = a + cv::Scalar(COLOR_OFFSET, COLOR_OFFSET, COLOR_OFFSET);
        a.colRange(w / 3, 2 * w / 3).copyTo(b.colRange(w / 3, 2 * w / 3));
    };

    SeamGrid g;
    g.rowCount = 2;
    g.columnCount = 2;
    for (const std::string key : { "H_0_0", "H_1_0", "V_0_0", "V_0_1" }) {
        cv::Mat a, b;
        overlaps(IMAGE_OVERLAP_HEIGHT, IMAGE_OVERLAP_WIDTH, a, b);
        if (key[0] == 'V') {
            cv::Mat top, bottom;                  // overlaps haut/bas tels qu'on les lit dans les tuiles
            cv::transpose(a, top);
            cv::transpose(b, bottom);
            cv::transpose(top, a);                // repère solveur : transposition avant le coût
            cv::transpose(bottom, b);
        }
        g.edges[key] = { computeCost(a, b, CostFunction::ColorGradient).treated, IMAGE_OVERLAP_PIXELS, 1.0 };
    }

    for (SolverMethod m : getAllMethods()) {
        const JunctionSet js = chooseAllJunctions(g, m);
        const auto seams = solveGlobalNetwork(g, m, js);
        ASSERT_EQ(seams.size(), 4u) << getMethodName(m);
        for (const auto& [key, res] : seams) {
            const Endpoints ep = computeEdgeEndpoints(g, key, js);
            const SolveResult manual = solveEdge(g.edges.at(key).cost, m, ep.getStartPointer(), ep.getGoalPointer());
            EXPECT_EQ(res.path, manual.path) << key << " " << getMethodName(m);
            EXPECT_DOUBLE_EQ(res.objective, manual.objective) << key;
        }
    }
}
