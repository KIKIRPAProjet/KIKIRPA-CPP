// src/backend/algorithms/seamline/dynamic_programming_dijkstra/dynamic_programming.cpp
#include "algorithms/seamline/dynamic_programming_dijkstra/dynamic_programming.h"

#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace DynamicProgrammingDijkstraNs {

    namespace {

        const double INFINITE_DISTANCE = std::numeric_limits<double>::infinity();
        constexpr double EDGE_AVERAGE_WEIGHT = 0.5;
        constexpr std::int8_t NO_PARENT_OFFSET = 127;

        struct RowSweepBounds {
            int startRow = 0;
            int startColumn = -1;
            int goalRow = 0;
        };

        cv::Mat convertToDouble(const cv::Mat& cost) {
            CV_Assert(cost.channels() == 1 && !cost.empty());
            cv::Mat doubleCost;
            cost.convertTo(doubleCost, CV_64F);
            return doubleCost;
        }

        // Remplit les tables de distance (2 lignes ping-pong) et d'offsets parents int8 (-1, 0, +1) de startRow à goalRow.
        // startColumn < 0 signifie « départ libre sur toute la ligne startRow ».
        // NOLINTNEXTLINE(readability-function-size) -- Boucle de programmation dynamique à 3 prédécesseurs (col-1, col, col+1).
        void fillDynamicProgrammingTables(const cv::Mat& cost, const RowSweepBounds& bounds,
                                          std::vector<double>& goalRowDistances,
                                          cv::Mat& parentOffsets) {
            const int width = cost.cols;
            const int spanRows = bounds.goalRow - bounds.startRow + 1;
            std::vector<double> previousRow(static_cast<std::size_t>(width), INFINITE_DISTANCE);
            std::vector<double> currentRow(static_cast<std::size_t>(width), INFINITE_DISTANCE);
            parentOffsets = cv::Mat(spanRows, width, CV_8SC1, cv::Scalar(NO_PARENT_OFFSET));

            const double* firstCostRow = cost.ptr<double>(bounds.startRow);
            if (bounds.startColumn < 0) {
                std::copy(firstCostRow, firstCostRow + width, previousRow.begin());
            } else {
                previousRow[static_cast<std::size_t>(bounds.startColumn)] = firstCostRow[bounds.startColumn];
            }

            const double halfDiag = EDGE_AVERAGE_WEIGHT * SQRT2;
            for (int row = bounds.startRow + 1; row <= bounds.goalRow; ++row) {
                const double* prevCost = cost.ptr<double>(row - 1);
                const double* currCost = cost.ptr<double>(row);
                auto* parentRow = parentOffsets.ptr<std::int8_t>(row - bounds.startRow);

                for (int column = 0; column < width; ++column) {
                    double bestDistance = INFINITE_DISTANCE;
                    std::int8_t bestOffset = NO_PARENT_OFFSET;
                    const double currC = currCost[column];

                    // Ordre column−1, column, column+1 : premier minimum gardé (identique à la référence).
                    if (column > 0) {
                        const double prevD = previousRow[static_cast<std::size_t>(column - 1)];
                        if (std::isfinite(prevD)) {
                            const double dist = prevD + halfDiag * (prevCost[column - 1] + currC);
                            if (dist < bestDistance) {
                                bestDistance = dist;
                                bestOffset = -1;
                            }
                        }
                    }
                    {
                        const double prevD = previousRow[static_cast<std::size_t>(column)];
                        if (std::isfinite(prevD)) {
                            const double dist = prevD + EDGE_AVERAGE_WEIGHT * (prevCost[column] + currC);
                            if (dist < bestDistance) {
                                bestDistance = dist;
                                bestOffset = 0;
                            }
                        }
                    }
                    if (column + 1 < width) {
                        const double prevD = previousRow[static_cast<std::size_t>(column) + 1U];
                        if (std::isfinite(prevD)) {
                            const double dist = prevD + halfDiag * (prevCost[column + 1] + currC);
                            if (dist < bestDistance) {
                                bestDistance = dist;
                                bestOffset = 1;
                            }
                        }
                    }
                    currentRow[static_cast<std::size_t>(column)] = bestDistance;
                    parentRow[column] = bestOffset;
                }
                std::swap(previousRow, currentRow);
            }
            goalRowDistances = std::move(previousRow);
        }

    }

    // NOLINTNEXTLINE(readability-function-size) -- Signature publique d'interface (5 paramètres).
    double computeEdgeWeight(const cv::Mat& cost, int row, int column, int neighbourRow, int neighbourColumn) {
        const double stepLength = (neighbourRow != row && neighbourColumn != column) ? SQRT2 : 1.0;
        return EDGE_AVERAGE_WEIGHT * (cost.at<double>(row, column) + cost.at<double>(neighbourRow, neighbourColumn)) * stepLength;
    }

    // NOLINTNEXTLINE(readability-function-size) -- Validation des bornes, remplissage DP et reconstruction du chemin.
    PathResult findDynamicProgrammingPath(const cv::Mat& inputCost, const cv::Point* start, const cv::Point* goal) {
        const cv::Mat cost = convertToDouble(inputCost);
        const int height = cost.rows, width = cost.cols;
        const int startRow = start ? start->y : 0;
        const int startColumn = start ? start->x : -1;
        const int goalRow = goal ? goal->y : height - 1;
        if (start && (start->y < 0 || start->y >= height || start->x < 0 || start->x >= width))
            throw std::invalid_argument("dynamic programming start point is out of bounds");
        if (goal && (goal->y < 0 || goal->y >= height || goal->x < 0 || goal->x >= width))
            throw std::invalid_argument("dynamic programming goal point is out of bounds");
        if (startRow > goalRow) throw std::invalid_argument("dynamic programming requires start.y <= goal.y");

        std::vector<double> goalRowDistances;
        cv::Mat parentOffsets;
        fillDynamicProgrammingTables(cost, {startRow, startColumn, goalRow}, goalRowDistances, parentOffsets);

        int endColumn = 0;
        if (goal) {
            endColumn = goal->x;
        } else {   // np.argmin : premier minimum
            for (int column = 1; column < width; ++column)
                if (goalRowDistances[static_cast<std::size_t>(column)] <
                    goalRowDistances[static_cast<std::size_t>(endColumn)])
                    endColumn = column;
        }
        const double finalObjective = goalRowDistances[static_cast<std::size_t>(endColumn)];
        if (!std::isfinite(finalObjective))
            throw std::runtime_error("no constrained dynamic programming path");

        PathResult result;
        result.path.reserve(static_cast<std::size_t>(goalRow - startRow) + 1U);
        int column = endColumn;
        for (int row = goalRow; row >= startRow; --row) {
            result.path.push_back(cv::Point(column, row));
            if (row > startRow) {
                const std::int8_t offset = parentOffsets.at<std::int8_t>(row - startRow, column);
                column += static_cast<int>(offset);
            }
        }
        std::reverse(result.path.begin(), result.path.end());
        result.objective = finalObjective;
        result.expandedCount = static_cast<long long>(goalRow - startRow + 1) * width;
        return result;
    }

    // NOLINTNEXTLINE(readability-function-size) -- Calcul complet de la carte de distance DP depuis la ligne haute.
    cv::Mat computeDynamicProgrammingDistanceFromTop(const cv::Mat& inputCost) {
        const cv::Mat cost = convertToDouble(inputCost);
        const int height = cost.rows, width = cost.cols;
        cv::Mat distances(cost.size(), CV_64F, cv::Scalar(INFINITE_DISTANCE));
        cost.row(0).copyTo(distances.row(0));
        const double halfDiag = EDGE_AVERAGE_WEIGHT * SQRT2;
        for (int row = 1; row < height; ++row) {
            const double* prevDist = distances.ptr<double>(row - 1);
            double* currDist = distances.ptr<double>(row);
            const double* prevCost = cost.ptr<double>(row - 1);
            const double* currCost = cost.ptr<double>(row);
            for (int column = 0; column < width; ++column) {
                const double currC = currCost[column];
                double bestDistance = INFINITE_DISTANCE;
                const double verticalDist = prevDist[column] + EDGE_AVERAGE_WEIGHT * (prevCost[column] + currC);
                if (verticalDist < bestDistance) bestDistance = verticalDist;
                if (column > 0) {
                    const double leftDist = prevDist[column - 1] + halfDiag * (prevCost[column - 1] + currC);
                    if (leftDist < bestDistance) bestDistance = leftDist;
                }
                if (column + 1 < width) {
                    const double rightDist = prevDist[column + 1] + halfDiag * (prevCost[column + 1] + currC);
                    if (rightDist < bestDistance) bestDistance = rightDist;
                }
                currDist[column] = bestDistance;
            }
        }
        return distances;
    }

}
