// src/backend/steps/dynamic_programming_dijkstra_step.cpp
#include "steps/dynamic_programming_dijkstra_step.h"

#include "algorithms/brightness_equalization/output.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/cost_catalog.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/cost_map.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/junctions.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/solver.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/territory_builder.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/mosaic_corners.h"
#include "core/data/tile.h"
#include "core/io/tile_pixel_reader.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace StepsNs {

    using Json = nlohmann::json;
    namespace DP = DynamicProgrammingDijkstraNs;

    struct DynamicProgrammingDijkstraData {
        DataNs::TileList tiles;
        std::vector<DataNs::TilePositionData> positions;   // dans l'ordre de tiles
        DataNs::IntensityCorrection correction;            // un gain par tuile
        DP::SolverMethod method = DP::SolverMethod::DynamicProgramming;
        DP::CostFunction costFunction = DP::CostFunction::ColorGradient;
        int corridorRadius = 0;
    };

    namespace {

        using TileIndexById = std::unordered_map<int, std::size_t>;

        // Les indices permettent de retrouver positions et gains indépendamment
        // des identifiants des tuiles.
        struct NeighbourPair {
            const DataNs::TileClass& tileA;
            std::size_t indexA;
            const DataNs::TileClass& tileB;
            std::size_t indexB;
            DataNs::Direction direction;
        };

        struct PairWork {
            explicit PairWork(NeighbourPair initialPair) : pair(initialPair) {}

            NeighbourPair pair;
            cv::Rect overlap;
            cv::Rect areaA;
            cv::Mat cost;
            std::string error;
            std::string edgeKey;
        };

        // Renvoie la cause d'un échec, vide si les dimensions sont cohérentes.
        std::string validateInputs(const DynamicProgrammingDijkstraData& inputs) {
            if (inputs.tiles.empty()) return "no tiles were provided";
            if (inputs.positions.size() != inputs.tiles.size())
                return "positions do not match the tile list";
            if (inputs.correction.tileGains.size() != inputs.tiles.size())
                return "intensityCorrection does not match the tile list";
            if (inputs.corridorRadius < 0)
                return "corridorRadius must be non-negative";
            if (!std::isfinite(inputs.correction.fieldStrength))
                return "intensityCorrection fieldStrength must be finite";
            return {};
        }

        // Les identifiants doivent être uniques. Les positions et gains sont
        // contrôlés avant toute lecture d'image ou tout calcul de couture.
        std::string indexTiles(const DynamicProgrammingDijkstraData& inputs,
            TileIndexById& tileIndexById) {
            for (std::size_t tileIndex = 0; tileIndex < inputs.tiles.size(); ++tileIndex) {
                if (!inputs.tiles[tileIndex] ||
                    !tileIndexById.emplace(inputs.tiles[tileIndex]->getId(), tileIndex).second)
                    return "tile list contains a null tile or duplicate tile id";
                if (inputs.tiles[tileIndex]->getGridRow() < 0 ||
                    inputs.tiles[tileIndex]->getGridColumn() < 0)
                    return "tile grid positions must be non-negative";
                const cv::Point2d position = inputs.positions[tileIndex].position;
                if (!std::isfinite(position.x) || !std::isfinite(position.y))
                    return "tile positions must be finite";
                const double gain = inputs.correction.tileGains[tileIndex];
                if (!std::isfinite(gain) || gain <= 0.0)
                    return "tile gains must be finite and greater than zero";
            }
            std::map<std::pair<int, int>, int> tileAtGridPosition;
            for (const auto& tile : inputs.tiles)
                if (!tileAtGridPosition.emplace(
                        std::make_pair(tile->getGridRow(), tile->getGridColumn()), tile->getId()).second)
                    return "tile list contains duplicate grid positions";
            return {};
        }

        // Annule la transposition éventuelle, puis replace le chemin dans le
        // repère absolu. Les coordonnées originales restent disponibles en sortie.
        DataNs::Seamline toSeamline(const NeighbourPair& pair,
            const std::vector<cv::Point>& path,
            const cv::Point2d& originInMosaic) {
            DataNs::Seamline seamline;
            seamline.tileIdA = pair.tileA.getId();
            seamline.tileIdB = pair.tileB.getId();
            seamline.direction = pair.direction;
            seamline.points.reserve(path.size());
            for (const cv::Point& pathPoint : path) {
                const cv::Point2d localPoint =
                    pair.direction == DataNs::Direction::Bottom ?
                    cv::Point2d(pathPoint.y, pathPoint.x) :
                    cv::Point2d(pathPoint.x, pathPoint.y);
                seamline.points.push_back(originInMosaic + localPoint);
            }
            return seamline;
        }

        bool readCorrectedOverlap(const DynamicProgrammingDijkstraData& inputs, const NeighbourPair& pair,
            IONs::TilePixelReaderClass& readerA, IONs::TilePixelReaderClass& readerB,
            const cv::Rect& rectangleA, const cv::Rect& rectangleB, PairWork& work) {
            work.overlap = rectangleA & rectangleB;
            if (work.overlap.empty()) {
                work.error = "neighbouring tiles do not overlap";
                return false;
            }
            work.areaA = work.overlap - rectangleA.tl();
            const cv::Rect areaB = work.overlap - rectangleB.tl();
            cv::Mat regionA, regionB;
            std::string readError;
            if (!readerA.readRegion(0, work.areaA, regionA, readError)) {
                work.error = "cannot read tile " + std::to_string(pair.tileA.getId()) + ": " + readError;
                return false;
            }
            if (!readerB.readRegion(0, areaB, regionB, readError)) {
                work.error = "cannot read tile " + std::to_string(pair.tileB.getId()) + ": " + readError;
                return false;
            }
            const int depth = regionA.depth();
            if (regionA.type() != regionB.type() ||
                (regionA.channels() != 1 && regionA.channels() != 3) ||
                (depth != CV_8U && depth != CV_16U && depth != CV_32F)) {
                work.error = "neighbouring tiles must have matching grayscale or three-channel image types";
                return false;
            }

            try {
                const BrightnessEqualizationNs::RegionInTile placementA{ work.areaA.tl(),
                    cv::Size(pair.tileA.getLevel(0).width, pair.tileA.getLevel(0).height) };
                const BrightnessEqualizationNs::RegionInTile placementB{ areaB.tl(),
                    cv::Size(pair.tileB.getLevel(0).width, pair.tileB.getLevel(0).height) };
                cv::Mat correctedA = BrightnessEqualizationNs::OutputClass::correctRegion(
                    regionA, placementA, inputs.correction.tileGains[pair.indexA], inputs.correction.fieldStrength);
                cv::Mat correctedB = BrightnessEqualizationNs::OutputClass::correctRegion(
                    regionB, placementB, inputs.correction.tileGains[pair.indexB], inputs.correction.fieldStrength);
                cv::Mat solverA, solverB;
                if (pair.direction == DataNs::Direction::Bottom) {
                    cv::transpose(correctedA, solverA);
                    cv::transpose(correctedB, solverB);
                } else {
                    solverA = std::move(correctedA);
                    solverB = std::move(correctedB);
                }
                work.cost = DP::computeCost(solverA, solverB, inputs.costFunction, DP::CostMapParameters()).treated;
            } catch (const std::exception& exception) {
                work.error = std::string("overlap processing failed: ") + exception.what();
                return false;
            }
            return true;
        }

        int junctionDepth(const DP::SeamGrid& grid, const std::string& firstKey, const std::string& secondKey,
            int rows) {
            const auto first = grid.edges.find(firstKey);
            const auto second = grid.edges.find(secondKey);
            if (first == grid.edges.end() || second == grid.edges.end()) return 0;
            const int depth = static_cast<int>(std::nearbyint(
                (first->second.overlapPixels + second->second.overlapPixels) / 2.0));
            return std::max(2, std::min(rows, depth));
        }

        DP::Endpoints endpointsAtAvailableJunctions(const DP::SeamGrid& grid, const std::string& key,
            const DP::JunctionSet& junctions, const cv::Mat& cost) {
            DP::Endpoints endpoints;
            const auto edge = grid.edges.find(key);
            if (edge == grid.edges.end()) return endpoints;
            const bool horizontal = key[0] == 'H';
            const std::size_t separator = key.find('_', 2);
            const int row = std::stoi(key.substr(2, separator - 2));
            const int column = std::stoi(key.substr(separator + 1));
            auto addEndpoint = [&](int junctionRow, int junctionColumn, bool isStart,
                                   const std::string& depthKeyA, const std::string& depthKeyB) {
                const auto junction = junctions.points.find({junctionRow, junctionColumn});
                if (junction == junctions.points.end()) return;
                const DP::Junction& point = junction->second;
                const int depth = junctionDepth(grid, depthKeyA, depthKeyB, cost.rows);
                if (depth == 0) return;
                if (horizontal) {
                    const int x = static_cast<int>(std::nearbyint(point.normalizedColumn * (cost.cols - 1)));
                    const int y = isStart
                        ? static_cast<int>(std::nearbyint(point.normalizedRow * (depth - 1)))
                        : static_cast<int>(std::nearbyint(cost.rows - depth + point.normalizedRow * (depth - 1)));
                    (isStart ? endpoints.start : endpoints.goal) = cv::Point(x, y);
                } else {
                    const int x = static_cast<int>(std::nearbyint(point.normalizedRow * (cost.cols - 1)));
                    const int y = isStart
                        ? static_cast<int>(std::nearbyint(point.normalizedColumn * (depth - 1)))
                        : static_cast<int>(std::nearbyint(cost.rows - depth + point.normalizedColumn * (depth - 1)));
                    (isStart ? endpoints.start : endpoints.goal) = cv::Point(x, y);
                }
            };
            if (horizontal) {
                if (row > 0) addEndpoint(row - 1, column, true,
                    DP::buildEdgeKey('V', row - 1, column), DP::buildEdgeKey('V', row - 1, column + 1));
                if (row < grid.rowCount - 1) addEndpoint(row, column, false,
                    DP::buildEdgeKey('V', row, column), DP::buildEdgeKey('V', row, column + 1));
            } else {
                if (column > 0) addEndpoint(row, column - 1, true,
                    DP::buildEdgeKey('H', row, column - 1), DP::buildEdgeKey('H', row + 1, column - 1));
                if (column < grid.columnCount - 1) addEndpoint(row, column, false,
                    DP::buildEdgeKey('H', row, column), DP::buildEdgeKey('H', row + 1, column));
            }
            return endpoints;
        }

        std::vector<cv::Point> fallbackPath(const cv::Size& size, const DP::Endpoints& endpoints) {
            if (size.empty()) return {};
            const int firstY = endpoints.start ? endpoints.start->y : 0;
            const int lastY = endpoints.goal ? endpoints.goal->y : size.height - 1;
            if (firstY > lastY) return {};
            const double centerX = (size.width - 1) / 2.0;
            const double firstX = endpoints.start ? endpoints.start->x : centerX;
            const double lastX = endpoints.goal ? endpoints.goal->x : centerX;
            std::vector<cv::Point> path;
            path.reserve(static_cast<std::size_t>(lastY - firstY + 1));
            for (int y = firstY; y <= lastY; ++y) {
                const double fraction = lastY == firstY ? 0.0 : double(y - firstY) / (lastY - firstY);
                const int x = std::clamp(static_cast<int>(std::nearbyint(firstX + fraction * (lastX - firstX))),
                                         0, size.width - 1);
                path.emplace_back(x, y);
            }
            if (endpoints.start) path.front() = *endpoints.start;
            if (endpoints.goal) path.back() = *endpoints.goal;
            return path;
        }

        // Seules les voisines de droite et du dessous sont parcourues pour calculer chaque paire une seule fois.
        std::string computeSeamlines(const DynamicProgrammingDijkstraData& inputs,
            const TileIndexById& tileIndexById, DataNs::Seamlines& seamlines,
            std::vector<std::pair<int, int>>& fallbackPairs) {
            std::vector<cv::Point2d> positions;
            positions.reserve(inputs.positions.size());
            for (const auto& position : inputs.positions) positions.push_back(position.position);
            const std::vector<cv::Point> corners = DataNs::computeMosaicCorners(positions);
            std::vector<cv::Rect> tileRects;
            tileRects.reserve(inputs.tiles.size());
            DP::SeamGrid grid;
            for (std::size_t i = 0; i < inputs.tiles.size(); ++i) {
                const DataNs::Level& level = inputs.tiles[i]->getLevel(0);
                tileRects.emplace_back(corners[i], cv::Size(level.width, level.height));
                grid.rowCount = std::max(grid.rowCount, inputs.tiles[i]->getGridRow() + 1);
                grid.columnCount = std::max(grid.columnCount, inputs.tiles[i]->getGridColumn() + 1);
            }

            std::vector<std::unique_ptr<IONs::TilePixelReaderClass>> readers;
            readers.reserve(inputs.tiles.size());
            for (const auto& tile : inputs.tiles)
                readers.push_back(std::make_unique<IONs::TilePixelReaderClass>(tile->getSource(), tile->getTiff()));

            std::vector<PairWork> workItems;
            for (std::size_t indexA = 0; indexA < inputs.tiles.size(); ++indexA) {
                const DataNs::TileClass& tileA = *inputs.tiles[indexA];
                const std::pair<const DataNs::TileClass*, DataNs::Direction> neighbours[] = {
                    {tileA.getRight(), DataNs::Direction::Right}, {tileA.getBottom(), DataNs::Direction::Bottom}};
                for (const auto& [tileB, direction] : neighbours) {
                    if (!tileB) continue;
                    const auto entryB = tileIndexById.find(tileB->getId());
                    if (entryB == tileIndexById.end()) return "a tile neighbour is missing from the tile list";
                    const int row = tileA.getGridRow(), column = tileA.getGridColumn();
                    const bool horizontal = direction == DataNs::Direction::Right;
                    if ((horizontal && (tileB->getGridRow() != row || tileB->getGridColumn() != column + 1)) ||
                        (!horizontal && (tileB->getGridRow() != row + 1 || tileB->getGridColumn() != column)))
                        return "tile neighbours do not match their grid positions";
                    PairWork work(NeighbourPair{tileA, indexA, *tileB, entryB->second, direction});
                    work.edgeKey = DP::buildEdgeKey(horizontal ? 'H' : 'V', row, column);
                    work.overlap = tileRects[indexA] & tileRects[entryB->second];
                    if (!work.overlap.empty())
                        readCorrectedOverlap(inputs, work.pair, *readers[indexA], *readers[entryB->second],
                                             tileRects[indexA], tileRects[entryB->second], work);
                    else
                        work.error = "neighbouring tiles do not overlap";

                    if (!work.overlap.empty()) {
                        if (work.cost.empty()) {
                            const cv::Size overlapSize = work.overlap.size();
                    const cv::Size solverSize = horizontal ? overlapSize :
                        cv::Size(overlapSize.height, overlapSize.width);
                            work.cost = cv::Mat(solverSize, CV_32F, cv::Scalar(0));
                        }
                        const double overlapPixels = horizontal ? work.overlap.width : work.overlap.height;
                        grid.edges[work.edgeKey] = {work.cost, overlapPixels, 1.0};
                    }
                    workItems.push_back(std::move(work));
                }
            }

            DP::JunctionSet junctions;
            junctions.method = inputs.method;
            std::map<std::string, std::string> junctionErrors;
            for (int row = 0; row + 1 < grid.rowCount; ++row)
                for (int column = 0; column + 1 < grid.columnCount; ++column) {
                    const std::string keys[] = {
                        DP::buildEdgeKey('H', row, column), DP::buildEdgeKey('H', row + 1, column),
                        DP::buildEdgeKey('V', row, column), DP::buildEdgeKey('V', row, column + 1)};
                    bool complete = true;
                    for (const std::string& key : keys) complete = complete && grid.edges.count(key) != 0;
                    if (!complete) continue;
                    try {
                        junctions.points[{row, column}] = DP::chooseJunctionPoint(grid, row, column, inputs.method);
                    } catch (const std::exception& exception) {
                        const std::string error = std::string("junction computation failed: ") + exception.what();
                        for (const std::string& key : keys) junctionErrors[key] = error;
                    }
                }

            for (auto& edge : grid.edges) edge.second.cost.release();

            for (PairWork& work : workItems) {
                if (work.error.empty()) {
                    const auto junctionError = junctionErrors.find(work.edgeKey);
                    if (junctionError != junctionErrors.end()) work.error = junctionError->second;
                }
                DP::Endpoints endpoints;
                if (!work.overlap.empty())
                    endpoints = endpointsAtAvailableJunctions(grid, work.edgeKey, junctions, work.cost);
                std::vector<cv::Point> path;
                if (work.error.empty()) {
                    try {
                        path = DP::solveEdge(work.cost, inputs.method, endpoints.getStartPointer(),
                                             endpoints.getGoalPointer(), inputs.corridorRadius).path;
                        if (path.empty()) work.error = "seamline computation returned an empty path";
                    } catch (const std::exception& exception) {
                        work.error = std::string("seamline computation failed: ") + exception.what();
                    }
                }
                if (!work.error.empty()) {
                    fallbackPairs.emplace_back(work.pair.tileA.getId(), work.pair.tileB.getId());
                    if (!work.overlap.empty()) path = fallbackPath(work.cost.size(), endpoints);
                }
                if (path.empty()) continue;
                const cv::Point2d originInMosaic =
                    inputs.positions[work.pair.indexA].position +
                    cv::Point2d(work.overlap.x - tileRects[work.pair.indexA].x,
                                work.overlap.y - tileRects[work.pair.indexA].y);
                seamlines.push_back(toSeamline(work.pair, path, originInMosaic));
                work.cost.release();
            }
            return {};
        }

        // Conserve les coutures originales ; les territoires sont une seconde
        // représentation destinée à la fusion. Une erreur empêche leur publication.
        std::string computeOutputs(const DynamicProgrammingDijkstraData& inputs,
            DynamicProgrammingDijkstraOutput& output) {
            TileIndexById tileIndexById;
            std::string error = validateInputs(inputs);
            if (error.empty()) error = indexTiles(inputs, tileIndexById);
            if (error.empty()) error = computeSeamlines(inputs, tileIndexById, output.seamlines, output.fallbackPairs);
            if (error.empty()) {
                const DP::TerritoryInput territoryInput{ inputs.tiles, inputs.positions, output.seamlines };
                DP::buildTerritories(territoryInput, output.territories, error);
            }
            return error;
        }

    }

    DynamicProgrammingDijkstraStepClass::DynamicProgrammingDijkstraStepClass(
        const DynamicProgrammingDijkstraInput& initialInput) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "dynamic-programming-dijkstra";
        stepConfig.parameters = {
            {"string", "method", initialInput.method},
            {"string", "costFunction", initialInput.costFunction},
            {"int", "corridorRadius", initialInput.corridorRadius}
        };
        stepConfig.inputs = {
            {"Tiles", "tiles"},
            {"Positions", "positions"},
            {"IntensityCorrection", "intensityCorrection"}
        };
        stepConfig.outputs = {
            {"Seamlines", "seamlines"},
            {"Territories", "territories"}
        };
        configJson = stepConfig;
    }

    std::string DynamicProgrammingDijkstraStepClass::readInputs(
        DynamicProgrammingDijkstraData& inputs) const {
        if (!dataStore) return "no data store is attached";
        try {
            inputs.tiles = dataStore->get<DataNs::TileList>("tiles");
            inputs.positions =
                dataStore->get<std::vector<DataNs::TilePositionData>>("positions");
            inputs.correction =
                dataStore->get<DataNs::IntensityCorrection>("intensityCorrection");
            inputs.method = DP::parseMethodName(getParameter("method").get<std::string>());
            inputs.costFunction =
                DP::parseCostFunctionName(getParameter("costFunction").get<std::string>());
            inputs.corridorRadius = getParameter("corridorRadius").get<int>();
        }
        catch (const std::exception& exception) {
            return std::string("cannot read inputs or parameters: ") + exception.what();
        }

        std::string error;
        DP::orderTilePositions(inputs.tiles, inputs.positions, error);
        return error;
    }

    // Publie les coutures et leurs territoires après réussite des deux calculs.
    bool DynamicProgrammingDijkstraStepClass::execute() {
        output = {};
        result = Json::object();

        DynamicProgrammingDijkstraData inputs;
        std::string error = readInputs(inputs);
        if (error.empty()) error = computeOutputs(inputs, output);

        if (!error.empty()) {
            result["error"] = error;
            return false;
        }

        result["seamlines"] = output.seamlines.size();
        result["territories"] = output.territories.size();
        result["method"] = DP::getMethodName(inputs.method);
        result["costFunction"] = DP::getCostFunctionName(inputs.costFunction);
        result["fallbackPairs"] = Json::array();
        for (const auto& pair : output.fallbackPairs)
            result["fallbackPairs"].push_back({pair.first, pair.second});

        dataStore->replace("seamlines", output.seamlines);
        dataStore->replace("territories", output.territories);
        return true;
    }

}