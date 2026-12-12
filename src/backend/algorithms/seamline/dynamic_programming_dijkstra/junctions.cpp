// src/backend/algorithms/seamline/dynamic_programming_dijkstra/junctions.cpp
#include "algorithms/seamline/dynamic_programming_dijkstra/junctions.h"

#include "algorithms/seamline/dynamic_programming_dijkstra/dijkstra.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/dynamic_programming.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/solver.h"

#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>

namespace DynamicProgrammingDijkstraNs {

    namespace {

        double computeSecondsSince(std::chrono::steady_clock::time_point startTime) {
            return std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count();
        }

        // int(round(x)) Python : arrondi au pair le plus proche (mode d'arrondi par défaut).
        int roundLikePython(double value) {
            return static_cast<int>(std::nearbyint(value));
        }

        const EdgeCost& getEdge(const SeamGrid& grid, const std::string& key) {
            const auto edge = grid.edges.find(key);
            if (edge == grid.edges.end()) throw std::invalid_argument("Missing adjacency: " + key);
            if (edge->second.cost.empty()) throw std::invalid_argument("Empty cost map: " + key);
            return edge->second;
        }

        const Junction& getJunction(const JunctionSet& junctions, int row, int column) {
            const auto junction = junctions.points.find({row, column});
            if (junction == junctions.points.end())
                throw std::invalid_argument("Missing junction: J_" + std::to_string(row) + "_" + std::to_string(column));
            return junction->second;
        }

        // Équivalent de _sample_cost : arrondi puis écrêtage aux bords.
        double sampleValue(const cv::Mat& values, double row, double column) {
            const int roundedRow = std::clamp(roundLikePython(row), 0, values.rows - 1);
            const int roundedColumn = std::clamp(roundLikePython(column), 0, values.cols - 1);
            return values.at<double>(roundedRow, roundedColumn);
        }

        // Équivalent de _block_overlap_px : (hauteur, largeur) physiques du rectangle commun du bloc.
        std::pair<double, double> computeBlockOverlapPixels(const SeamGrid& grid, int row, int column) {
            const double horizontalOverlap = (getEdge(grid, buildEdgeKey('H', row, column)).overlapPixels +
                                              getEdge(grid, buildEdgeKey('H', row + 1, column)).overlapPixels) / 2.0;
            const double verticalOverlap = (getEdge(grid, buildEdgeKey('V', row, column)).overlapPixels +
                                            getEdge(grid, buildEdgeKey('V', row, column + 1)).overlapPixels) / 2.0;
            return {verticalOverlap, horizontalOverlap};
        }

        int computeDepthInSolver(const EdgeCost& edge, double depthPixels) {
            return std::max(2, std::min(edge.cost.rows, roundLikePython(depthPixels * edge.scale)));
        }

        struct JunctionSearch {
            cv::Point cell;
            SolverMethod method;
            int gridResolution;
            cv::Rect commonOverlap;
        };

        // Les quatre distances et leurs deux projections sont conservées ensemble pour la comparaison des candidats.
        // NOLINTNEXTLINE(readability-function-size)
        Junction chooseJunction(const SeamGrid& grid, const JunctionSearch& search) {
            const int row = search.cell.y;
            const int column = search.cell.x;
            const int gridResolution = search.gridResolution;
            const cv::Rect& commonOverlap = search.commonOverlap;
            if (gridResolution < 1) throw std::invalid_argument("gridResolution must be >= 1");
            const auto startTime = std::chrono::steady_clock::now();

            const std::string keyAB = buildEdgeKey('H', row, column), keyCD = buildEdgeKey('H', row + 1, column);
            const std::string keyAC = buildEdgeKey('V', row, column), keyBD = buildEdgeKey('V', row, column + 1);
            const EdgeCost &edgeAB = getEdge(grid, keyAB), &edgeCD = getEdge(grid, keyCD);
            const EdgeCost &edgeAC = getEdge(grid, keyAC), &edgeBD = getEdge(grid, keyBD);
            const cv::Mat distanceAB = computeDirectionalDistance(edgeAB.cost, "top", search.method);
            const cv::Mat distanceCD = computeDirectionalDistance(edgeCD.cost, "bottom", search.method);
            const cv::Mat distanceAC = computeDirectionalDistance(edgeAC.cost, "top", search.method);
            const cv::Mat distanceBD = computeDirectionalDistance(edgeBD.cost, "bottom", search.method);

            // Une carte de distances par seamline, depuis son bord ÉLOIGNÉ de J : AB et AC partent du
            // haut de leur carte (J est en bas / à droite), CD et BD du bas (J est en haut / à gauche).
            // Profondeur du rectangle commun exprimée dans chaque solveur.
            const auto [verticalOverlapPixels, horizontalOverlapPixels] = computeBlockOverlapPixels(grid, row, column);
            const int depthAB = computeDepthInSolver(edgeAB, verticalOverlapPixels);
            const int depthCD = computeDepthInSolver(edgeCD, verticalOverlapPixels);
            const int depthAC = computeDepthInSolver(edgeAC, horizontalOverlapPixels);
            const int depthBD = computeDepthInSolver(edgeBD, horizontalOverlapPixels);

            Junction junction;
            junction.scoreMap = cv::Mat(gridResolution, gridResolution, CV_64F, cv::Scalar(std::numeric_limits<double>::infinity()));
            const double gridStep = (gridResolution > 1) ? 1.0 / double(gridResolution - 1) : 0.0;   // np.linspace(0, 1, res)
            auto gridPosition = [&](int gridIndex) {
                return (gridResolution > 1 && gridIndex == gridResolution - 1) ? 1.0 : double(gridIndex) * gridStep;
            };

            const auto distanceAt = [](const cv::Mat& distance, cv::Point point) {
                return distance.at<double>(point);
            };
            const auto mosaicScore = [&](double column, double rowPosition) {
                const cv::Point point = junctionPointInMosaic(commonOverlap, {column, rowPosition});
                return distanceAt(distanceAB, junctionPointInSolver(point, edgeAB.mosaicOrigin, true)) +
                       distanceAt(distanceCD, junctionPointInSolver(point, edgeCD.mosaicOrigin, true)) +
                       distanceAt(distanceAC, junctionPointInSolver(point, edgeAC.mosaicOrigin, false)) +
                       distanceAt(distanceBD, junctionPointInSolver(point, edgeBD.mosaicOrigin, false));
            };

            // Recherche exhaustive sur la grille (u, v) : J = position où la somme des 4 distances
            // est minimale, c.-à-d. le point par lequel les 4 seamlines passent au moindre coût.
            for (int rowIndex = 0; rowIndex < gridResolution; ++rowIndex) {
                const double normalizedRow = gridPosition(rowIndex);
                const double columnAC = normalizedRow * (edgeAC.cost.cols - 1);   // x solveur des V = y original
                const double columnBD = normalizedRow * (edgeBD.cost.cols - 1);
                // AB proche du bas ; CD proche du haut
                const double rowAB = double(edgeAB.cost.rows - depthAB) + normalizedRow * (depthAB - 1);
                const double rowCD = normalizedRow * (depthCD - 1);
                for (int columnIndex = 0; columnIndex < gridResolution; ++columnIndex) {
                    const double normalizedColumn = gridPosition(columnIndex);
                    const double columnAB = normalizedColumn * (edgeAB.cost.cols - 1);
                    const double columnCD = normalizedColumn * (edgeCD.cost.cols - 1);
                    // AC proche de la droite ; BD de la gauche
                    const double rowAC = double(edgeAC.cost.rows - depthAC) + normalizedColumn * (depthAC - 1);
                    const double rowBD = normalizedColumn * (depthBD - 1);
                    const double score = commonOverlap.empty()
                        ? sampleValue(distanceAB, rowAB, columnAB) + sampleValue(distanceCD, rowCD, columnCD) +
                          sampleValue(distanceAC, rowAC, columnAC) + sampleValue(distanceBD, rowBD, columnBD)
                        : mosaicScore(normalizedColumn, normalizedRow);
                    junction.scoreMap.at<double>(rowIndex, columnIndex) = score;
                    if (score < junction.score) {
                        junction.score = score;
                        junction.normalizedRow = normalizedRow;
                        junction.normalizedColumn = normalizedColumn;
                    }
                }
            }
            junction.timeSeconds = computeSecondsSince(startTime);
            return junction;
        }

        struct EdgeLocation {
            char direction;
            int row;
            int column;
        };

        // "H_2_0" → ('H', 2, 0).
        EdgeLocation parseEdgeKey(const std::string& key) {
            constexpr std::size_t MINIMUM_EDGE_KEY_LENGTH = 5;
            const auto firstSeparator = key.find('_');
            const auto secondSeparator = key.find('_', firstSeparator + 1);
            if (key.size() < MINIMUM_EDGE_KEY_LENGTH || (key[0] != 'H' && key[0] != 'V') ||
                firstSeparator != 1 || secondSeparator == std::string::npos)
                throw std::invalid_argument("Invalid adjacency key: " + key);
            return {key[0], std::stoi(key.substr(firstSeparator + 1, secondSeparator - firstSeparator - 1)),
                    std::stoi(key.substr(secondSeparator + 1))};
        }

        // Équivalent de _edge_depth_px : profondeur (px d'origine) de l'overlap perpendiculaire à l'adjacence.
        double computeEdgeDepthPixels(const SeamGrid& grid, const EdgeLocation& edge, bool isStartSide) {
            constexpr double ADJACENT_OVERLAP_COUNT = 2.0;
            if (edge.direction == 'H') {
                const int neighbourRow = isStartSide ? edge.row - 1 : edge.row;
                return (getEdge(grid, buildEdgeKey('V', neighbourRow, edge.column)).overlapPixels +
                        getEdge(grid, buildEdgeKey('V', neighbourRow, edge.column + 1)).overlapPixels) /
                       ADJACENT_OVERLAP_COUNT;
            }
            const int neighbourColumn = isStartSide ? edge.column - 1 : edge.column;
            return (getEdge(grid, buildEdgeKey('H', edge.row, neighbourColumn)).overlapPixels +
                    getEdge(grid, buildEdgeKey('H', edge.row + 1, neighbourColumn)).overlapPixels) /
                   ADJACENT_OVERLAP_COUNT;
        }

    }

    std::string buildEdgeKey(char direction, int row, int column) {
        return std::string(1, direction) + "_" + std::to_string(row) + "_" + std::to_string(column);
    }

    cv::Mat computeDirectionalDistance(const cv::Mat& cost, const std::string& side, SolverMethod method) {
        if (side != "top" && side != "bottom") throw std::invalid_argument("side must be 'top' or 'bottom'");
        cv::Mat orientedCost;   // pas « orientedCost = cost » : flip écrirait alors dans la carte de l'appelant
        if (side == "bottom")
            cv::flip(cost, orientedCost, 0);
        else
            orientedCost = cost;
        cv::Mat distances = (method == SolverMethod::Dijkstra8) ? computeDijkstraDistanceMap(orientedCost)
                                                                : computeDynamicProgrammingDistanceFromTop(orientedCost);
        if (side == "bottom") cv::flip(distances, distances, 0);
        return distances;
    }

    // Conserve la signature publique utilisée par les appels sans géométrie de mosaïque.
    // NOLINTNEXTLINE(readability-function-size)
    Junction chooseJunctionPoint(const SeamGrid& grid, int row, int column, SolverMethod method, int gridResolution) {
        return chooseJunction(grid, {{column, row}, method, gridResolution, {}});
    }

    Junction chooseJunctionPoint(const SeamGrid& grid, cv::Point cell, SolverMethod method,
                                 const MosaicJunctionSearch& search) {
        return chooseJunction(grid, {cell, method, search.gridResolution, search.commonOverlap});
    }

    cv::Point junctionPointInMosaic(const cv::Rect& commonOverlap, cv::Point2d normalized) {
        return commonOverlap.tl() + cv::Point(
            roundLikePython(normalized.x * (commonOverlap.width - 1)),
            roundLikePython(normalized.y * (commonOverlap.height - 1)));
    }

    cv::Point junctionPointInSolver(cv::Point mosaicPoint, cv::Point mosaicOrigin, bool horizontal) {
        const cv::Point local = mosaicPoint - mosaicOrigin;
        return horizontal ? local : cv::Point(local.y, local.x);
    }

    JunctionSet chooseAllJunctions(const SeamGrid& grid, SolverMethod method, int gridResolution) {
        const auto startTime = std::chrono::steady_clock::now();
        JunctionSet junctions;
        junctions.method = method;
        // Les quatre cartes de distances sont libérées à la fin de chaque bloc.
        for (int row = 0; row < grid.rowCount - 1; ++row)
            for (int column = 0; column < grid.columnCount - 1; ++column)
                junctions.points[{row, column}] = chooseJunctionPoint(grid, row, column, method, gridResolution);
        junctions.totalTimeSeconds = computeSecondsSince(startTime);
        return junctions;
    }

    Endpoints computeEdgeEndpoints(const SeamGrid& grid, const std::string& key, const JunctionSet& junctions) {
        const EdgeLocation location = parseEdgeKey(key);
        const EdgeCost& edge = getEdge(grid, key);
        const bool horizontal = location.direction == 'H';
        const auto endpointAt = [&](const Junction& junction, bool isStart) {
            const int depth = computeDepthInSolver(edge, computeEdgeDepthPixels(grid, location, isStart));
            const double across = horizontal ? junction.normalizedColumn : junction.normalizedRow;
            const double along = horizontal ? junction.normalizedRow : junction.normalizedColumn;
            const int rowOffset = isStart ? 0 : edge.cost.rows - depth;
            return cv::Point(roundLikePython(across * (edge.cost.cols - 1)),
                             roundLikePython(rowOffset + along * (depth - 1)));
        };

        Endpoints endpoints;
        const int index = horizontal ? location.row : location.column;
        const int count = horizontal ? grid.rowCount : grid.columnCount;
        if (index > 0) {
            const int startRow = horizontal ? location.row - 1 : location.row;
            const int startColumn = horizontal ? location.column : location.column - 1;
            endpoints.start = endpointAt(getJunction(junctions, startRow, startColumn), true);
        }
        if (index < count - 1)
            endpoints.goal = endpointAt(getJunction(junctions, location.row, location.column), false);
        return endpoints;
    }

    std::map<std::string, SolveResult> solveGlobalNetwork(const SeamGrid& grid, SolverMethod method,
                                                          const JunctionSet& junctions, int corridorRadius) {
        std::map<std::string, SolveResult> seams;
        // Chaque seamline est indépendante une fois ses extrémités fixées par les jonctions.
        for (const auto& [key, edge] : grid.edges) {
            const Endpoints endpoints = computeEdgeEndpoints(grid, key, junctions);
            seams[key] = solveEdge(edge.cost, method, endpoints.getStartPointer(), endpoints.getGoalPointer(), corridorRadius);
        }
        return seams;
    }

}
