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
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <exception>
#include <map>
#include <memory>
#include <set>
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
            std::string error;
            std::string edgeKey;
        };

        struct PairReadContext {
            IONs::TilePixelReaderClass& readerA;
            IONs::TilePixelReaderClass& readerB;
            cv::Rect rectangleA;
            cv::Rect rectangleB;
            cv::Rect areaA;
            cv::Rect areaB;
            cv::Mat regionA;
            cv::Mat regionB;
        };

        struct NeighbourRequest {
            const DataNs::TileClass& tileA;
            const DataNs::TileClass& tileB;
            std::size_t indexA;
            DataNs::Direction direction;
        };

        struct SeamlineWork {
            std::vector<cv::Rect> tileRects;
            std::vector<std::unique_ptr<IONs::TilePixelReaderClass>> readers;
            DP::SeamGrid grid;
            std::vector<PairWork> pairs;
            std::unordered_map<std::string, std::size_t> pairIndexByEdgeKey;
            DP::JunctionSet junctions;
            std::map<std::pair<int, int>, cv::Rect> junctionOverlaps;
            std::map<std::string, std::string> junctionErrors;
            // Cache borné (512 Mio) des cartes de coût par arête entre les jonctions et resolveAllPairs.
            std::unordered_map<std::string, cv::Mat> cachedPairCosts;
            std::size_t cachedPairCostBytes = 0;
        };

        struct SeamlineOutput {
            DataNs::Seamlines& seamlines;
            std::vector<std::pair<int, int>>& fallbackPairs;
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

        bool readOverlapRegions(PairWork& work, PairReadContext& context) {
            work.overlap = context.rectangleA & context.rectangleB;
            if (work.overlap.empty()) {
                work.error = "neighbouring tiles do not overlap";
                return false;
            }
            context.areaA = work.overlap - context.rectangleA.tl();
            context.areaB = work.overlap - context.rectangleB.tl();
            std::string readError;
            if (!context.readerA.readRegion(0, context.areaA, context.regionA, readError)) {
                work.error = "cannot read tile " + std::to_string(work.pair.tileA.getId()) + ": " + readError;
                return false;
            }
            if (!context.readerB.readRegion(0, context.areaB, context.regionB, readError)) {
                work.error = "cannot read tile " + std::to_string(work.pair.tileB.getId()) + ": " + readError;
                return false;
            }
            return true;
        }

        bool validateOverlapRegions(PairWork& work, const PairReadContext& context) {
            const int depth = context.regionA.depth();
            if (context.regionA.type() != context.regionB.type() ||
                (context.regionA.channels() != 1 && context.regionA.channels() != 3 && context.regionA.channels() != 4) ||
                (depth != CV_8U && depth != CV_16U && depth != CV_32F)) {
                work.error = "neighbouring tiles must have matching grayscale, RGB, or RGBA image types";
                return false;
            }
            return true;
        }

        cv::Mat stripAlphaIfNeeded(const cv::Mat& region) {
            if (region.channels() != 4) return region;
            cv::Mat rgb;
            cv::cvtColor(region, rgb, cv::COLOR_RGBA2RGB);
            return rgb;
        }

        // NOLINTNEXTLINE(readability-function-size) -- Correction d'intensité et calcul de carte de coût avec gestion d'erreur.
        bool computeCorrectedCost(const DynamicProgrammingDijkstraData& inputs,
                                  PairWork& work, const PairReadContext& context, cv::Mat& cost) {
            try {
                const BrightnessEqualizationNs::RegionInTile placementA{
                    context.areaA.tl(),
                    cv::Size(work.pair.tileA.getLevel(0).width, work.pair.tileA.getLevel(0).height)
                };
                const BrightnessEqualizationNs::RegionInTile placementB{
                    context.areaB.tl(),
                    cv::Size(work.pair.tileB.getLevel(0).width, work.pair.tileB.getLevel(0).height)
                };
                const cv::Mat inputA = stripAlphaIfNeeded(context.regionA);
                const cv::Mat inputB = stripAlphaIfNeeded(context.regionB);
                cv::Mat correctedA = BrightnessEqualizationNs::OutputClass::correctRegion(
                    inputA, placementA, inputs.correction.tileGains[work.pair.indexA],
                    inputs.correction.fieldStrength);
                cv::Mat correctedB = BrightnessEqualizationNs::OutputClass::correctRegion(
                    inputB, placementB, inputs.correction.tileGains[work.pair.indexB],
                    inputs.correction.fieldStrength);
                cv::Mat solverA, solverB;
                if (work.pair.direction == DataNs::Direction::Bottom) {
                    cv::transpose(correctedA, solverA);
                    cv::transpose(correctedB, solverB);
                } else {
                    solverA = std::move(correctedA);
                    solverB = std::move(correctedB);
                }
                cost = DP::computeCost(solverA, solverB, inputs.costFunction, DP::CostMapParameters()).treated;
            } catch (const std::exception& exception) {
                work.error = std::string("overlap processing failed: ") + exception.what();
                return false;
            }
            return true;
        }

        bool computePairCost(const DynamicProgrammingDijkstraData& inputs, SeamlineWork& seamlineWork,
                             PairWork& work, cv::Mat& cost) {
            PairReadContext context{
                *seamlineWork.readers[work.pair.indexA],
                *seamlineWork.readers[work.pair.indexB],
                seamlineWork.tileRects[work.pair.indexA],
                seamlineWork.tileRects[work.pair.indexB]
            };
            if (!readOverlapRegions(work, context) || !validateOverlapRegions(work, context) ||
                !computeCorrectedCost(inputs, work, context, cost)) return false;
            if (cost.empty()) {
                work.error = "overlap processing returned an empty cost map";
                return false;
            }
            return true;
        }

        PairWork* findPairByEdgeKey(SeamlineWork& work, const std::string& key) {
            const auto index = work.pairIndexByEdgeKey.find(key);
            return index == work.pairIndexByEdgeKey.end() ? nullptr : &work.pairs[index->second];
        }

        const PairWork* findPairByEdgeKey(const SeamlineWork& work, const std::string& key) {
            const auto index = work.pairIndexByEdgeKey.find(key);
            return index == work.pairIndexByEdgeKey.end() ? nullptr : &work.pairs[index->second];
        }

        std::array<std::string, 4> junctionEdgeKeys(int row, int column) {
            return {
                DP::buildEdgeKey('H', row, column), DP::buildEdgeKey('H', row + 1, column),
                DP::buildEdgeKey('V', row, column), DP::buildEdgeKey('V', row, column + 1)
            };
        }

        bool commonJunctionOverlap(const SeamlineWork& work, int row, int column, cv::Rect& overlap) {
            const std::array<std::string, 4> keys = junctionEdgeKeys(row, column);
            bool isFirst = true;
            for (const std::string& key : keys) {
                const PairWork* pair = findPairByEdgeKey(work, key);
                if (pair == nullptr || pair->overlap.empty()) return false;
                overlap = isFirst ? pair->overlap : overlap & pair->overlap;
                isFirst = false;
                if (overlap.empty()) return false;
            }
            return true;
        }

        struct EndpointContext {
            const SeamlineWork& work;
            const PairWork& pair;
            cv::Size costSize;
            bool horizontal;
            DP::Endpoints endpoints;
        };

        void addAvailableEndpoint(EndpointContext& context, int junctionRow,
                                  int junctionColumn, bool isStart) {
            const auto junction = context.work.junctions.points.find({junctionRow, junctionColumn});
            const auto overlap = context.work.junctionOverlaps.find({junctionRow, junctionColumn});
            if (junction == context.work.junctions.points.end() ||
                overlap == context.work.junctionOverlaps.end()) return;

            const cv::Point point = DP::junctionPointInMosaic(
                overlap->second, {junction->second.normalizedColumn, junction->second.normalizedRow});
            const cv::Point solverPoint = DP::junctionPointInSolver(
                point, context.pair.overlap.tl(), context.horizontal);
            const cv::Point boundedPoint(
                std::clamp(solverPoint.x, 0, context.costSize.width - 1),
                std::clamp(solverPoint.y, 0, context.costSize.height - 1));
            (isStart ? context.endpoints.start : context.endpoints.goal) = boundedPoint;
        }

        DP::Endpoints endpointsAtAvailableJunctions(const SeamlineWork& work, const PairWork& pair,
                                                   const cv::Size& costSize) {
            if (work.grid.edges.find(pair.edgeKey) == work.grid.edges.end()) return {};
            const bool horizontal = pair.pair.direction == DataNs::Direction::Right;
            const int row = pair.pair.tileA.getGridRow();
            const int column = pair.pair.tileA.getGridColumn();
            EndpointContext context{work, pair, costSize, horizontal, {}};
            if (horizontal) {
                if (row > 0) addAvailableEndpoint(context, row - 1, column, true);
                if (row < work.grid.rowCount - 1) addAvailableEndpoint(context, row, column, false);
            } else {
                if (column > 0) addAvailableEndpoint(context, row, column - 1, true);
                if (column < work.grid.columnCount - 1) addAvailableEndpoint(context, row, column, false);
            }
            return context.endpoints;
        }

        std::vector<cv::Point> fallbackPath(const cv::Size& size, const DP::Endpoints& endpoints) {
            if (size.empty()) return {};
            const int firstY = endpoints.start ? endpoints.start->y : 0;
            const int lastY = endpoints.goal ? endpoints.goal->y : size.height - 1;
            if (firstY < 0 || lastY >= size.height || firstY > lastY) return {};
            const double centerX = (size.width - 1) / 2.0;
            const double firstX = endpoints.start ? endpoints.start->x : centerX;
            const double lastX = endpoints.goal ? endpoints.goal->x : centerX;
            std::vector<cv::Point> path;
            const std::size_t pathLength =
                static_cast<std::size_t>(lastY) - static_cast<std::size_t>(firstY) + std::size_t{1};
            path.reserve(pathLength);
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

        void initializeSeamlineWork(const DynamicProgrammingDijkstraData& inputs,
                                    const std::vector<cv::Point>& corners, SeamlineWork& work) {
            work.tileRects.reserve(inputs.tiles.size());
            for (std::size_t i = 0; i < inputs.tiles.size(); ++i) {
                const DataNs::Level& level = inputs.tiles[i]->getLevel(0);
                work.tileRects.emplace_back(corners[i], cv::Size(level.width, level.height));
                work.grid.rowCount = std::max(work.grid.rowCount, inputs.tiles[i]->getGridRow() + 1);
                work.grid.columnCount = std::max(work.grid.columnCount, inputs.tiles[i]->getGridColumn() + 1);
            }
            work.readers.reserve(inputs.tiles.size());
            for (const auto& tile : inputs.tiles)
                work.readers.push_back(
                    std::make_unique<IONs::TilePixelReaderClass>(tile->getSource(), tile->getTiff()));
        }

        std::string validateNeighbourGridPositions(const NeighbourRequest& request) {
            const int row = request.tileA.getGridRow();
            const int column = request.tileA.getGridColumn();
            const bool horizontal = request.direction == DataNs::Direction::Right;
            const bool expectedNeighbour = horizontal
                ? request.tileB.getGridRow() == row && request.tileB.getGridColumn() == column + 1
                : request.tileB.getGridRow() == row + 1 && request.tileB.getGridColumn() == column;
            return expectedNeighbour ? std::string{} : "tile neighbours do not match their grid positions";
        }

        std::string appendNeighbourWork(const DynamicProgrammingDijkstraData& inputs,
                                        const TileIndexById& tileIndexById, SeamlineWork& work,
                                        const NeighbourRequest& request) {
            const auto entryB = tileIndexById.find(request.tileB.getId());
            if (entryB == tileIndexById.end()) return "a tile neighbour is missing from the tile list";
            std::string validationError = validateNeighbourGridPositions(request);
            if (!validationError.empty()) return validationError;

            const int row = request.tileA.getGridRow();
            const int column = request.tileA.getGridColumn();
            const bool horizontal = request.direction == DataNs::Direction::Right;
            PairWork pairWork(NeighbourPair{request.tileA, request.indexA, request.tileB, entryB->second,
                                            request.direction});
            pairWork.edgeKey = DP::buildEdgeKey(horizontal ? 'H' : 'V', row, column);
            pairWork.overlap = work.tileRects[request.indexA] & work.tileRects[entryB->second];
            if (pairWork.overlap.empty()) {
                pairWork.error = "neighbouring tiles do not overlap";
            } else {
                const double overlapPixels = horizontal ? pairWork.overlap.width : pairWork.overlap.height;
                work.grid.edges[pairWork.edgeKey] = {cv::Mat(), overlapPixels, 1.0};
            }
            work.pairIndexByEdgeKey.emplace(pairWork.edgeKey, work.pairs.size());
            work.pairs.push_back(std::move(pairWork));
            return {};
        }

        std::string collectNeighbourWork(const DynamicProgrammingDijkstraData& inputs,
                                         const TileIndexById& tileIndexById, SeamlineWork& work) {
            for (std::size_t indexA = 0; indexA < inputs.tiles.size(); ++indexA) {
                const DataNs::TileClass& tileA = *inputs.tiles[indexA];
                const std::pair<const DataNs::TileClass*, DataNs::Direction> neighbours[] = {
                    {tileA.getRight(), DataNs::Direction::Right}, {tileA.getBottom(), DataNs::Direction::Bottom}};
                for (const auto& [tileB, direction] : neighbours) {
                    if (!tileB) continue;
                    const NeighbourRequest request{tileA, *tileB, indexA, direction};
                    std::string error = appendNeighbourWork(inputs, tileIndexById, work, request);
                    if (!error.empty()) return error;
                }
            }
            return {};
        }

        void markJunctionError(SeamlineWork& work, const std::array<std::string, 4>& keys,
                               const std::string& error) {
            for (const std::string& key : keys) work.junctionErrors[key] = error;
        }

        cv::Mat fallbackCost(const PairWork& pair) {
            if (pair.overlap.empty()) return {};
            const cv::Size overlapSize = pair.overlap.size();
            const cv::Size solverSize = pair.pair.direction == DataNs::Direction::Right
                ? overlapSize : cv::Size(overlapSize.height, overlapSize.width);
            return cv::Mat(solverSize, CV_32F, cv::Scalar(0));
        }

        // NOLINTNEXTLINE(readability-function-size) -- Charge ou calcule les 4 cartes de coût d'une jonction avec cache borné.
        bool populateJunctionCosts(const DynamicProgrammingDijkstraData& inputs, SeamlineWork& work,
                                   const std::array<std::string, 4>& keys, DP::SeamGrid& junctionGrid) {
            constexpr std::size_t MAX_PAIR_COST_CACHE_BYTES = 512ULL * 1024ULL * 1024ULL;
            for (const std::string& key : keys) {
                PairWork* pair = findPairByEdgeKey(work, key);
                if (pair == nullptr) return false;
                cv::Mat cost;
                const auto cached = work.cachedPairCosts.find(key);
                if (cached != work.cachedPairCosts.end()) {
                    cost = cached->second;
                } else {
                    if (pair->error.empty()) computePairCost(inputs, work, *pair, cost);
                    if (!cost.empty()) {
                        const std::size_t costBytes = cost.total() * cost.elemSize();
                        if (costBytes <= MAX_PAIR_COST_CACHE_BYTES &&
                            work.cachedPairCostBytes + costBytes <= MAX_PAIR_COST_CACHE_BYTES) {
                            work.cachedPairCosts[key] = cost;
                            work.cachedPairCostBytes += costBytes;
                        }
                    }
                }
                if (cost.empty()) cost = fallbackCost(*pair);
                const DP::EdgeCost& metadata = work.grid.edges.at(key);
                junctionGrid.edges[key] = {
                    std::move(cost), metadata.overlapPixels, metadata.scale, pair->overlap.tl()
                };
            }
            return true;
        }

        void chooseJunctionAt(const DynamicProgrammingDijkstraData& inputs, SeamlineWork& work,
                              int row, int column) {
            const std::array<std::string, 4> keys = junctionEdgeKeys(row, column);
            bool complete = true;
            for (const std::string& key : keys) complete = complete && work.grid.edges.count(key) != 0;
            if (!complete) return;

            cv::Rect commonOverlap;
            // Sans pixel commun aux quatre recouvrements, les coutures restent résolubles sans cette extrémité.
            if (!commonJunctionOverlap(work, row, column, commonOverlap)) return;

            DP::SeamGrid junctionGrid;
            junctionGrid.rowCount = work.grid.rowCount;
            junctionGrid.columnCount = work.grid.columnCount;
            try {
                if (!populateJunctionCosts(inputs, work, keys, junctionGrid)) {
                    markJunctionError(work, keys, "junction cost computation failed: junction edge is missing");
                    return;
                }
                work.junctions.points[{row, column}] =
                    DP::chooseJunctionPoint(junctionGrid, {column, row}, work.junctions.method, {commonOverlap});
                work.junctionOverlaps[{row, column}] = commonOverlap;
            } catch (const std::exception& exception) {
                const std::string error = std::string("junction computation failed: ") + exception.what();
                markJunctionError(work, keys, error);
            }
        }

        void chooseAvailableJunctions(const DynamicProgrammingDijkstraData& inputs, SeamlineWork& work,
                                      DP::SolverMethod method) {
            work.junctions.method = method;
            std::set<std::pair<int, int>> candidates;
            for (const PairWork& pair : work.pairs) {
                if (pair.overlap.empty()) continue;
                const int row = pair.pair.tileA.getGridRow();
                const int column = pair.pair.tileA.getGridColumn();
                if (pair.pair.direction == DataNs::Direction::Right) {
                    if (row > 0) candidates.emplace(row - 1, column);
                    if (row < work.grid.rowCount - 1) candidates.emplace(row, column);
                } else {
                    if (column > 0) candidates.emplace(row, column - 1);
                    if (column < work.grid.columnCount - 1) candidates.emplace(row, column);
                }
            }
            for (const auto& [row, column] : candidates)
                chooseJunctionAt(inputs, work, row, column);
            // Libère les cartes de coût en cache des paires en échec avant le passage sur le chemin de repli.
            for (const auto& [edgeKey, ignoredError] : work.junctionErrors) {
                const auto cached = work.cachedPairCosts.find(edgeKey);
                if (cached == work.cachedPairCosts.end()) continue;
                const std::size_t costBytes = cached->second.total() * cached->second.elemSize();
                work.cachedPairCostBytes =
                    work.cachedPairCostBytes > costBytes ? work.cachedPairCostBytes - costBytes : 0;
                work.cachedPairCosts.erase(cached);
            }
        }

        // NOLINTNEXTLINE(readability-function-size) -- Résolution de couture avec réutilisation du cache de coût de jonction.
        std::vector<cv::Point> resolvePairPath(const DynamicProgrammingDijkstraData& inputs,
                                               SeamlineWork& seamlineWork, PairWork& pairWork) {
            if (pairWork.error.empty()) {
                const auto junctionError = seamlineWork.junctionErrors.find(pairWork.edgeKey);
                if (junctionError != seamlineWork.junctionErrors.end())
                    pairWork.error = junctionError->second;
            }

            cv::Mat cost;
            if (pairWork.error.empty()) {
                const auto cached = seamlineWork.cachedPairCosts.find(pairWork.edgeKey);
                if (cached != seamlineWork.cachedPairCosts.end()) {
                    cost = std::move(cached->second);
                    const std::size_t costBytes = cost.total() * cost.elemSize();
                    seamlineWork.cachedPairCostBytes =
                        seamlineWork.cachedPairCostBytes > costBytes ? seamlineWork.cachedPairCostBytes - costBytes : 0;
                    seamlineWork.cachedPairCosts.erase(cached);
                } else {
                    computePairCost(inputs, seamlineWork, pairWork, cost);
                }
            }
            if (cost.empty()) cost = fallbackCost(pairWork);

            DP::Endpoints endpoints;
            if (!pairWork.overlap.empty())
                endpoints = endpointsAtAvailableJunctions(seamlineWork, pairWork, cost.size());
            std::vector<cv::Point> path;
            if (pairWork.error.empty()) {
                try {
                    path = DP::solveEdge(cost, inputs.method, endpoints.getStartPointer(),
                                         endpoints.getGoalPointer(), inputs.corridorRadius).path;
                    if (path.empty()) pairWork.error = "seamline computation returned an empty path";
                } catch (const std::exception& exception) {
                    pairWork.error = std::string("seamline computation failed: ") + exception.what();
                }
            }
            if (!pairWork.error.empty() && !pairWork.overlap.empty())
                path = fallbackPath(cost.size(), endpoints);
            return path;
        }

        void appendResolvedSeamline(const DynamicProgrammingDijkstraData& inputs,
                                    SeamlineWork& work, PairWork& pairWork,
                                    SeamlineOutput& output) {
            const std::vector<cv::Point> path = resolvePairPath(inputs, work, pairWork);
            if (!pairWork.error.empty())
                output.fallbackPairs.emplace_back(pairWork.pair.tileA.getId(), pairWork.pair.tileB.getId());
            if (path.empty()) return;
            const cv::Point2d originInMosaic(pairWork.overlap.tl());
            output.seamlines.push_back(toSeamline(pairWork.pair, path, originInMosaic));
        }

        void resolveAllPairs(const DynamicProgrammingDijkstraData& inputs, SeamlineWork& work,
                             SeamlineOutput& output) {
            for (PairWork& pairWork : work.pairs)
                appendResolvedSeamline(inputs, work, pairWork, output);
        }

        // Seules les voisines de droite et du dessous sont parcourues pour calculer chaque paire une seule fois.
        std::string computeSeamlines(const DynamicProgrammingDijkstraData& inputs,
                                     const TileIndexById& tileIndexById, SeamlineOutput& output) {
            std::vector<cv::Point2d> positions;
            positions.reserve(inputs.positions.size());
            for (const auto& position : inputs.positions) positions.push_back(position.position);
            const std::vector<cv::Point> corners = DataNs::computeMosaicCorners(positions);
            SeamlineWork work;
            initializeSeamlineWork(inputs, corners, work);
            std::string pairError = collectNeighbourWork(inputs, tileIndexById, work);
            if (!pairError.empty()) return pairError;
            chooseAvailableJunctions(inputs, work, inputs.method);
            resolveAllPairs(inputs, work, output);
            return {};
        }

        // Conserve les coutures originales ; les territoires sont une seconde
        // représentation destinée à la fusion. Une erreur empêche leur publication.
        std::string computeOutputs(const DynamicProgrammingDijkstraData& inputs,
            DynamicProgrammingDijkstraOutput& output) {
            TileIndexById tileIndexById;
            std::string error = validateInputs(inputs);
            if (error.empty()) error = indexTiles(inputs, tileIndexById);
            if (error.empty()) {
                SeamlineOutput seamlineOutput{output.seamlines, output.fallbackPairs};
                error = computeSeamlines(inputs, tileIndexById, seamlineOutput);
            }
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