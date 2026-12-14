// src/backend/algorithms/verification/quality_metrics.cpp
#include "algorithms/verification/quality_metrics.h"

#include "core/data/algorithm_types.h"
#include "core/data/mosaic_corners.h"
#include "core/data/pair_residual.h"
#include "core/data/quality_report.h"
#include "core/data/tile.h"
#include "core/io/cached_tiff_reader.h"
#include "core/io/unicode_path.h"

#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/cvdef.h>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace VerificationNs {

    namespace {

        using DataNs::QualityReport;
        using DataNs::QualityVerdict;

        constexpr int SEAM_SIDE_PX = 3;                                  // bande mesurée de chaque côté d'une couture
        constexpr int SOBEL_MARGIN_PX = 1;                               // voisin dont le Sobel 3x3 a besoin
        constexpr int BLOCK_PADDING_PX = SEAM_SIDE_PX + SOBEL_MARGIN_PX;  // lecture autour de chaque bloc
        constexpr int SOBEL_KSIZE = 3;
        constexpr double SOBEL_NORMALIZE_SCALE = 1.0 / 8.0;               // gradient d'une marche unité : 1
        constexpr double MAX_8U = 255.0;
        constexpr double MAX_16U = 65535.0;
        constexpr std::uint8_t MAX_8U_INT = 255;
        constexpr double PERCENT_FACTOR = 100.0;
        constexpr double HALF = 0.5;
        constexpr std::uint64_t MIN_SEAM_BORDER_PIXELS = 20;   // tronçon plus court (après recollage) : ignoré
        constexpr double OUTER_BORDER_IGNORE_FRACTION = 0.02;
        constexpr int CONNECTIVITY_8 = 8;
        constexpr int THUMBNAIL_MAX_DIM = 1024;
        constexpr int HOLE_MIN_BOX_PX = 4;
        constexpr int SEAM_MARKER_RADIUS_PX = 8;
        constexpr int MARK_THICKNESS_PX = 2;
        constexpr int ORANGE_GREEN_CHANNEL = 165;
        // Deux blocs RGB 16 bits : les lectures sont calées sur la grille des blocs, comme l'export Photoshop.
        constexpr std::size_t READER_CACHE_BYTES = 2ULL * DataNs::BLOCK_SIZE * DataNs::BLOCK_SIZE * 3 * 2;
        // Position d'une paire ou d'une tuile que les positions d'absolute-pos ne situent pas.
        cv::Point2d unknownPosition() {
            return {-1.0, -1.0};
        }

        // ---- Positionnement ----

        // Centre de chaque tuile dans le repère de la mosaïque (celui de fusion : DataNs::computeMosaicCorners).
        std::map<int, cv::Point2d> tileCenters(const QualityInputs& inputs) {
            std::map<int, cv::Point2d> centers;
            if (inputs.tiles == nullptr || inputs.positions == nullptr) return centers;
            std::map<int, const DataNs::TileClass*> tileById;
            for (const auto& tile : *inputs.tiles)
                if (tile) tileById[tile->getId()] = tile.get();
            std::vector<cv::Point2d> rawPositions;
            std::vector<const DataNs::TileClass*> placedTiles;
            for (const DataNs::TilePositionData& entry : *inputs.positions) {
                const auto found = tileById.find(entry.tileId);
                if (found == tileById.end()) continue;
                rawPositions.push_back(entry.position);
                placedTiles.push_back(found->second);
            }
            const std::vector<cv::Point> corners = DataNs::computeMosaicCorners(rawPositions);
            for (std::size_t index = 0; index < corners.size(); ++index) {
                const DataNs::Level& level = placedTiles[index]->getLevel(0);
                centers[placedTiles[index]->getId()] = {corners[index].x + HALF * level.width,
                                                        corners[index].y + HALF * level.height};
            }
            return centers;
        }

        cv::Point2d centerOf(const std::map<int, cv::Point2d>& centers, int tileId) {
            const auto found = centers.find(tileId);
            return found == centers.end() ? unknownPosition() : found->second;
        }

        void computeResidualStats(const std::vector<DataNs::PairResidual>& residuals, QualityReport& report) {
            if (residuals.empty()) return;
            std::vector<double> norms;
            norms.reserve(residuals.size());
            for (const DataNs::PairResidual& residual : residuals) norms.push_back(residual.residualNorm);
            std::sort(norms.begin(), norms.end());
            const std::size_t middle = norms.size() / 2;
            report.maxResidualPx = norms.back();
            report.medianResidualPx = norms.size() % 2 == 1 ? norms[middle] : HALF * (norms[middle - 1] + norms[middle]);
        }

        std::pair<int, int> orderedPair(int first, int second) {
            return {std::min(first, second), std::max(first, second)};
        }

        // Paires reliées : celles d'absolute-pos (pairResiduals) ou, à défaut, les appariements valides.
        std::set<std::pair<int, int>> connectedPairs(const QualityInputs& inputs) {
            std::set<std::pair<int, int>> pairs;
            if (inputs.pairResiduals != nullptr) {
                for (const DataNs::PairResidual& residual : *inputs.pairResiduals)
                    pairs.insert(orderedPair(residual.tileIdA, residual.tileIdB));
                return pairs;
            }
            if (inputs.matches == nullptr) return pairs;
            for (const DataNs::PairMatches& match : *inputs.matches) {
                if (std::isfinite(match.featureMatches.translationX) && std::isfinite(match.featureMatches.translationY))
                    pairs.insert(orderedPair(match.tileIdA, match.tileIdB));
            }
            return pairs;
        }

        void collectRejectedPairs(const DataNs::TileList& tiles, const std::set<std::pair<int, int>>& pairs,
                                  const std::map<int, cv::Point2d>& centers, QualityReport& report) {
            const auto checkNeighbour = [&](int tileId, const DataNs::TileClass* neighbour) {
                if (neighbour == nullptr) return;
                const std::pair<int, int> key = orderedPair(tileId, neighbour->getId());
                if (pairs.count(key) != 0) return;
                const cv::Point2d first = centerOf(centers, key.first);
                const cv::Point2d second = centerOf(centers, key.second);
                const bool isKnown = first != unknownPosition() && second != unknownPosition();
                report.rejectedPairs.push_back(
                    {key.first, key.second, isKnown ? (first + second) * HALF : unknownPosition()});
            };
            for (const auto& tile : tiles) {
                if (!tile) continue;
                checkNeighbour(tile->getId(), tile->getRight());
                checkNeighbour(tile->getId(), tile->getBottom());
            }
        }

        void collectIsolatedTiles(const DataNs::TileList& tiles, const std::set<std::pair<int, int>>& pairs,
                                  const std::map<int, cv::Point2d>& centers, QualityReport& report) {
            std::set<int> connected;
            for (const auto& [first, second] : pairs) {
                connected.insert(first);
                connected.insert(second);
            }
            for (const auto& tile : tiles) {
                if (tile && connected.count(tile->getId()) == 0)
                    report.isolatedTiles.push_back({tile->getId(), centerOf(centers, tile->getId())});
            }
        }

        // Le positionnement se mesure avec les résidus d'absolute-pos ; une seule tuile, connue comme telle, n'a rien à
        // positionner. Sans liste de tuiles ni résidus, il n'est pas mesuré.
        void evaluatePositioning(const QualityInputs& inputs, const QualityThresholds& thresholds,
                                 QualityReport& report) {
            const bool hasSeveralTiles = inputs.tiles != nullptr && inputs.tiles->size() > 1;
            const bool hasSingleTile = inputs.tiles != nullptr && !hasSeveralTiles;
            report.positioningMeasured = inputs.pairResiduals != nullptr || hasSingleTile;
            if (inputs.pairResiduals != nullptr) computeResidualStats(*inputs.pairResiduals, report);
            if (hasSeveralTiles && (inputs.pairResiduals != nullptr || inputs.matches != nullptr)) {
                const std::set<std::pair<int, int>> pairs = connectedPairs(inputs);
                const std::map<int, cv::Point2d> centers = tileCenters(inputs);
                collectRejectedPairs(*inputs.tiles, pairs, centers, report);
                collectIsolatedTiles(*inputs.tiles, pairs, centers, report);
            }
            if (report.maxResidualPx > thresholds.maxResidualFailedPx || !report.isolatedTiles.empty())
                report.positioningVerdict = QualityVerdict::Failed;
            else if (!report.positioningMeasured || report.maxResidualPx > thresholds.maxResidualToCheckPx ||
                     !report.rejectedPairs.empty())
                report.positioningVerdict = QualityVerdict::ToCheck;
            else
                report.positioningVerdict = QualityVerdict::Ok;
        }

        // ---- Zones invalides : composantes connexes de mask.tif reliées d'un bloc à l'autre ----

        struct InvalidRegion {
            std::int64_t area = 0;
            cv::Point minCorner{0, 0};
            cv::Point maxCorner{0, 0};
            double sumX = 0.0;
            double sumY = 0.0;
            bool touchesCanvasBorder = false;
        };

        // Union-find sur les composantes de chaque bloc ; la racine porte l'agrégat de sa composante. Pour relier un
        // bloc à ses voisins, on garde seulement la dernière ligne de la rangée de blocs précédente (largeur du
        // canevas) et la dernière colonne du bloc de gauche. -1 : pixel valide. À la fin de chaque rangée, les
        // composantes absentes de sa dernière ligne sont terminées : seuls leur bilan et les trous à lister restent.
        struct InvalidRegionTracker {
            cv::Size canvasSize;
            std::int64_t minHolePixels = 0;
            std::vector<int> parent;
            std::vector<InvalidRegion> regions;
            std::vector<int> previousRowBottom;
            std::vector<int> currentRowBottom;
            std::vector<int> leftColumn;
            std::int64_t holePixels = 0;            // pixels des trous terminés, listés ou non
            std::vector<InvalidRegion> holes;       // trous terminés d'au moins minHolePixels
        };

        void mergeRegionInto(InvalidRegion& target, const InvalidRegion& source) {
            target.area += source.area;
            target.minCorner = {std::min(target.minCorner.x, source.minCorner.x),
                                std::min(target.minCorner.y, source.minCorner.y)};
            target.maxCorner = {std::max(target.maxCorner.x, source.maxCorner.x),
                                std::max(target.maxCorner.y, source.maxCorner.y)};
            target.sumX += source.sumX;
            target.sumY += source.sumY;
            target.touchesCanvasBorder = target.touchesCanvasBorder || source.touchesCanvasBorder;
        }

        int findRoot(InvalidRegionTracker& tracker, int regionId) {
            while (tracker.parent[regionId] != regionId) {
                tracker.parent[regionId] = tracker.parent[tracker.parent[regionId]];
                regionId = tracker.parent[regionId];
            }
            return regionId;
        }

        void unite(InvalidRegionTracker& tracker, int first, int second) {
            const int firstRoot = findRoot(tracker, first);
            const int secondRoot = findRoot(tracker, second);
            if (firstRoot == secondRoot) return;
            tracker.parent[secondRoot] = firstRoot;
            mergeRegionInto(tracker.regions[firstRoot], tracker.regions[secondRoot]);
        }

        // Composante terminée : un vide relié au bord du canevas est hors de l'œuvre, les autres sont des trous.
        void finishRegion(InvalidRegionTracker& tracker, const InvalidRegion& region) {
            if (region.touchesCanvasBorder) return;
            tracker.holePixels += region.area;
            if (region.area >= tracker.minHolePixels) tracker.holes.push_back(region);
        }

        // Fin d'une rangée de blocs : seule sa dernière ligne touche encore la rangée suivante. Les composantes qui
        // n'y figurent pas sont terminées ; les autres sont renumérotées et seules gardées.
        void closeBlockRow(InvalidRegionTracker& tracker) {
            std::vector<int> newIndex(tracker.regions.size(), -1);
            for (int& regionId : tracker.currentRowBottom) {
                if (regionId < 0) continue;
                regionId = findRoot(tracker, regionId);
                newIndex[static_cast<std::size_t>(regionId)] = 0;
            }
            std::vector<InvalidRegion> live;
            for (std::size_t regionId = 0; regionId < tracker.regions.size(); ++regionId) {
                if (tracker.parent[regionId] != static_cast<int>(regionId)) continue;
                if (newIndex[regionId] < 0) {
                    finishRegion(tracker, tracker.regions[regionId]);
                    continue;
                }
                newIndex[regionId] = static_cast<int>(live.size());
                live.push_back(tracker.regions[regionId]);
            }
            for (int& regionId : tracker.currentRowBottom)
                if (regionId >= 0) regionId = newIndex[static_cast<std::size_t>(regionId)];
            tracker.regions = std::move(live);
            tracker.parent.resize(tracker.regions.size());
            std::iota(tracker.parent.begin(), tracker.parent.end(), 0);
        }

        // Fin du canevas : tout ce qui reste est terminé.
        void closeTracker(InvalidRegionTracker& tracker) {
            std::fill(tracker.currentRowBottom.begin(), tracker.currentRowBottom.end(), -1);
            closeBlockRow(tracker);
        }

        void initTracker(InvalidRegionTracker& tracker, cv::Size canvasSize) {
            tracker.canvasSize = canvasSize;
            tracker.previousRowBottom.assign(static_cast<std::size_t>(canvasSize.width), -1);
            tracker.currentRowBottom.assign(static_cast<std::size_t>(canvasSize.width), -1);
        }

        void startBlockRow(InvalidRegionTracker& tracker) {
            std::swap(tracker.previousRowBottom, tracker.currentRowBottom);
            std::fill(tracker.currentRowBottom.begin(), tracker.currentRowBottom.end(), -1);
            tracker.leftColumn.assign(DataNs::BLOCK_SIZE, -1);
        }

        // Composantes invalides d'un bloc ; l'étiquette 1 porte l'identifiant global firstId.
        struct BlockComponents {
            cv::Mat labels;
            cv::Mat stats;
            cv::Mat centroids;
            int firstId = 0;
        };

        // Ajoute une région par composante du bloc et fixe components.firstId.
        void registerBlockRegions(InvalidRegionTracker& tracker, BlockComponents& components,
                                  const cv::Rect& blockRect) {
            components.firstId = static_cast<int>(tracker.regions.size());
            const cv::Mat& stats = components.stats;
            const cv::Mat& centroids = components.centroids;
            for (int label = 1; label < stats.rows; ++label) {
                InvalidRegion region;
                region.area = stats.at<int>(label, cv::CC_STAT_AREA);
                region.minCorner = {blockRect.x + stats.at<int>(label, cv::CC_STAT_LEFT),
                                    blockRect.y + stats.at<int>(label, cv::CC_STAT_TOP)};
                region.maxCorner = region.minCorner + cv::Point(stats.at<int>(label, cv::CC_STAT_WIDTH) - 1,
                                                                stats.at<int>(label, cv::CC_STAT_HEIGHT) - 1);
                region.sumX = (blockRect.x + centroids.at<double>(label, 0)) * static_cast<double>(region.area);
                region.sumY = (blockRect.y + centroids.at<double>(label, 1)) * static_cast<double>(region.area);
                region.touchesCanvasBorder = region.minCorner.x == 0 || region.minCorner.y == 0 ||
                                             region.maxCorner.x == tracker.canvasSize.width - 1 ||
                                             region.maxCorner.y == tracker.canvasSize.height - 1;
                tracker.parent.push_back(static_cast<int>(tracker.regions.size()));
                tracker.regions.push_back(region);
            }
        }

        // Relie la première colonne du bloc à la dernière du bloc de gauche (8-connexité).
        void linkLeft(InvalidRegionTracker& tracker, const BlockComponents& components) {
            const cv::Mat& labels = components.labels;
            const int firstId = components.firstId;
            for (int row = 0; row < labels.rows; ++row) {
                const int label = labels.at<int>(row, 0);
                if (label == 0) continue;
                for (int neighbourRow = std::max(0, row - 1); neighbourRow <= std::min(labels.rows - 1, row + 1);
                     ++neighbourRow) {
                    const int neighbour = tracker.leftColumn[static_cast<std::size_t>(neighbourRow)];
                    if (neighbour >= 0) unite(tracker, firstId + label - 1, neighbour);
                }
            }
        }

        // Relie la première ligne du bloc à la dernière ligne de la rangée de blocs du dessus (8-connexité).
        void linkTop(InvalidRegionTracker& tracker, const BlockComponents& components, int blockX) {
            const cv::Mat& labels = components.labels;
            const int firstId = components.firstId;
            for (int column = 0; column < labels.cols; ++column) {
                const int label = labels.at<int>(0, column);
                if (label == 0) continue;
                const int first = std::max(0, blockX + column - 1);
                const int last = std::min(tracker.canvasSize.width - 1, blockX + column + 1);
                for (int canvasX = first; canvasX <= last; ++canvasX) {
                    const int neighbour = tracker.previousRowBottom[static_cast<std::size_t>(canvasX)];
                    if (neighbour >= 0) unite(tracker, firstId + label - 1, neighbour);
                }
            }
        }

        void rememberBlockEdges(InvalidRegionTracker& tracker, const BlockComponents& components, int blockX) {
            const cv::Mat& labels = components.labels;
            const int firstId = components.firstId;
            const auto globalId = [firstId](int label) { return label == 0 ? -1 : firstId + label - 1; };
            for (int row = 0; row < labels.rows; ++row)
                tracker.leftColumn[static_cast<std::size_t>(row)] = globalId(labels.at<int>(row, labels.cols - 1));
            for (int column = 0; column < labels.cols; ++column)
                tracker.currentRowBottom[static_cast<std::size_t>(blockX) + static_cast<std::size_t>(column)] =
                    globalId(labels.at<int>(labels.rows - 1, column));
        }

        void addMaskBlock(InvalidRegionTracker& tracker, const cv::Mat& maskBlock, const cv::Rect& blockRect) {
            cv::Mat invalid;
            cv::compare(maskBlock, cv::Scalar(0), invalid, cv::CMP_EQ);
            BlockComponents components;
            cv::connectedComponentsWithStats(invalid, components.labels, components.stats, components.centroids,
                                             CONNECTIVITY_8, CV_32S);
            registerBlockRegions(tracker, components, blockRect);
            if (blockRect.x > 0) linkLeft(tracker, components);
            if (blockRect.y > 0) linkTop(tracker, components, blockRect.x);
            rememberBlockEdges(tracker, components, blockRect.x);
        }

        // ---- Coutures ----

        // Tronçon de couture : une paire de tuiles dans une case de la grille des blocs.
        struct SeamKey {
            int minId = 0;
            int maxId = 0;
            int cellX = 0;
            int cellY = 0;
            bool operator<(const SeamKey& other) const {
                return std::tie(minId, maxId, cellX, cellY) < std::tie(other.minId, other.maxId, other.cellX, other.cellY);
            }
        };

        struct SeamSide {
            double sumIntensity = 0.0;
            double sumGradient = 0.0;
            std::uint64_t count = 0;
        };

        struct SeamAccumulator {
            SeamSide minSide;   // côté de la tuile minId
            SeamSide maxSide;
            double sumX = 0.0;
            double sumY = 0.0;
            std::uint64_t borderCount = 0;
            std::vector<cv::Point> edgePoints;   // frontières posées sur le bord de la case : de quoi la raccorder
        };

        using SeamMap = std::map<SeamKey, SeamAccumulator>;

        // Bloc lu avec BLOCK_PADDING_PX de marge : les bandes et le Sobel ne dépendent pas de la grille des blocs.
        struct SeamBlock {
            cv::Mat provenance;   // CV_16UC1
            cv::Mat mask;         // CV_8UC1
            cv::Mat luminance;    // CV_32F, 0..1
            cv::Mat gradient;     // CV_32F, module normalisé
            cv::Rect inner;       // bloc dans le repère du bloc lu
            cv::Point origin;     // coin du bloc lu dans le canevas
            cv::Size canvasSize;
        };

        bool isInsideSeamMargin(const SeamBlock& block, const cv::Point& local) {
            const double canvasX = block.origin.x + local.x;
            const double canvasY = block.origin.y + local.y;
            const double marginX = block.canvasSize.width * OUTER_BORDER_IGNORE_FRACTION;
            const double marginY = block.canvasSize.height * OUTER_BORDER_IGNORE_FRACTION;
            return canvasX >= marginX && canvasX < block.canvasSize.width - marginX && canvasY >= marginY &&
                   canvasY < block.canvasSize.height - marginY;
        }

        bool isValidPixel(const SeamBlock& block, const cv::Point& local) {
            return local.x >= 0 && local.y >= 0 && local.x < block.mask.cols && local.y < block.mask.rows &&
                   block.mask.at<std::uint8_t>(local) != 0;
        }

        // Ajoute un échantillon s'il est valide, dans la marge utile et pris dans la tuile attendue.
        void addSample(const SeamBlock& block, const cv::Point& local, int expectedId, SeamSide& side) {
            if (!isValidPixel(block, local) || !isInsideSeamMargin(block, local)) return;
            if (block.provenance.at<std::uint16_t>(local) != expectedId) return;
            side.sumIntensity += block.luminance.at<float>(local);
            side.sumGradient += block.gradient.at<float>(local);
            ++side.count;
        }

        bool isOnCellEdge(const cv::Point& canvasPoint) {
            const int cellX = canvasPoint.x % DataNs::BLOCK_SIZE;
            const int cellY = canvasPoint.y % DataNs::BLOCK_SIZE;
            return cellX == 0 || cellY == 0 || cellX == DataNs::BLOCK_SIZE - 1 || cellY == DataNs::BLOCK_SIZE - 1;
        }

        // Frontière entre `local` (tuile currentId) et `local + step` (tuile neighbourId) : SEAM_SIDE_PX pixels de
        // chaque côté, perpendiculairement à la frontière, donc autant de pixels pour les deux tuiles.
        void recordBorder(const SeamBlock& block, const cv::Point& local, const cv::Point& step, SeamMap& seams) {
            const int currentId = block.provenance.at<std::uint16_t>(local);
            const int neighbourId = block.provenance.at<std::uint16_t>(local + step);
            const cv::Point canvasPoint = block.origin + local;
            const auto [minId, maxId] = orderedPair(currentId, neighbourId);
            SeamAccumulator& seam = seams[{minId, maxId, canvasPoint.x / DataNs::BLOCK_SIZE,
                                           canvasPoint.y / DataNs::BLOCK_SIZE}];
            seam.sumX += canvasPoint.x + HALF * step.x;
            seam.sumY += canvasPoint.y + HALF * step.y;
            ++seam.borderCount;
            if (isOnCellEdge(canvasPoint)) seam.edgePoints.push_back(canvasPoint);
            SeamSide& currentSide = currentId == minId ? seam.minSide : seam.maxSide;
            SeamSide& neighbourSide = currentId == minId ? seam.maxSide : seam.minSide;
            for (int offset = 0; offset < SEAM_SIDE_PX; ++offset) {
                addSample(block, local - step * offset, currentId, currentSide);
                addSample(block, local + step * (offset + 1), neighbourId, neighbourSide);
            }
        }

        void scanBorderPixel(const SeamBlock& block, const cv::Point& local, SeamMap& seams) {
            if (!isValidPixel(block, local) || !isInsideSeamMargin(block, local)) return;
            const std::uint16_t currentId = block.provenance.at<std::uint16_t>(local);
            for (const cv::Point step : {cv::Point(1, 0), cv::Point(0, 1)}) {
                const cv::Point neighbour = local + step;
                if (isValidPixel(block, neighbour) && block.provenance.at<std::uint16_t>(neighbour) != currentId)
                    recordBorder(block, local, step, seams);
            }
        }

        void accumulateSeams(const SeamBlock& block, SeamMap& seams) {
            for (int row = block.inner.y; row < block.inner.y + block.inner.height; ++row)
                for (int column = block.inner.x; column < block.inner.x + block.inner.width; ++column)
                    scanBorderPixel(block, {column, row}, seams);
        }

        void addSeamInto(SeamAccumulator& target, const SeamAccumulator& source) {
            for (auto [targetSide, sourceSide] : {std::pair{&target.minSide, &source.minSide},
                                                  std::pair{&target.maxSide, &source.maxSide}}) {
                targetSide->sumIntensity += sourceSide->sumIntensity;
                targetSide->sumGradient += sourceSide->sumGradient;
                targetSide->count += sourceSide->count;
            }
            target.sumX += source.sumX;
            target.sumY += source.sumY;
            target.borderCount += source.borderCount;
            target.edgePoints.insert(target.edgePoints.end(), source.edgePoints.begin(), source.edgePoints.end());
        }

        // Deux tronçons de cases voisines se prolongent si une de leurs frontières de bord se touche (8-connexité).
        bool seamsConnect(const SeamAccumulator& first, const SeamAccumulator& second) {
            return std::any_of(first.edgePoints.begin(), first.edgePoints.end(), [&second](const cv::Point& point) {
                return std::any_of(second.edgePoints.begin(), second.edgePoints.end(), [&point](const cv::Point& other) {
                    return std::abs(point.x - other.x) <= 1 && std::abs(point.y - other.y) <= 1;
                });
            });
        }

        // Le plus long tronçon de la même paire, dans une case voisine, qui prolonge celui-ci ; end() s'il n'y en a pas.
        SeamMap::iterator largestNeighbour(SeamMap& seams, const SeamKey& key) {
            const SeamAccumulator& current = seams.at(key);
            auto best = seams.end();
            for (int deltaY = -1; deltaY <= 1; ++deltaY) {
                for (int deltaX = -1; deltaX <= 1; ++deltaX) {
                    const auto found = seams.find({key.minId, key.maxId, key.cellX + deltaX, key.cellY + deltaY});
                    if (found == seams.end() || (deltaX == 0 && deltaY == 0)) continue;
                    if (!seamsConnect(current, found->second)) continue;
                    if (best == seams.end() || found->second.borderCount > best->second.borderCount) best = found;
                }
            }
            return best;
        }

        // Un tronçon trop court pour être mesuré seul (couture coupée par la grille des blocs) rejoint le plus long
        // tronçon voisin de la même paire qui le prolonge ; un tronçon isolé trop court reste ignoré.
        void mergeShortSeams(SeamMap& seams) {
            std::vector<SeamKey> keys;
            for (const auto& [key, seam] : seams) keys.push_back(key);
            std::stable_sort(keys.begin(), keys.end(), [&seams](const SeamKey& first, const SeamKey& second) {
                return seams.at(first).borderCount < seams.at(second).borderCount;
            });
            for (const SeamKey& key : keys) {
                const auto current = seams.find(key);
                if (current->second.borderCount >= MIN_SEAM_BORDER_PIXELS) continue;
                const auto target = largestNeighbour(seams, key);
                if (target == seams.end()) continue;
                addSeamInto(target->second, current->second);
                seams.erase(current);
            }
        }

        double sideMean(double sum, std::uint64_t count) {
            return sum / static_cast<double>(count);
        }

        std::vector<DataNs::SeamIssue> findProblematicSeams(SeamMap& seams, const QualityThresholds& thresholds) {
            mergeShortSeams(seams);
            std::vector<DataNs::SeamIssue> issues;
            for (const auto& [key, seam] : seams) {
                if (seam.borderCount < MIN_SEAM_BORDER_PIXELS || seam.minSide.count == 0 || seam.maxSide.count == 0)
                    continue;
                const double intensityDiff = std::abs(sideMean(seam.minSide.sumIntensity, seam.minSide.count) -
                                                      sideMean(seam.maxSide.sumIntensity, seam.maxSide.count));
                const double gradientDiff = std::abs(sideMean(seam.minSide.sumGradient, seam.minSide.count) -
                                                     sideMean(seam.maxSide.sumGradient, seam.maxSide.count));
                if (intensityDiff <= thresholds.maxSeamIntensityDiff && gradientDiff <= thresholds.maxSeamGradientDiff)
                    continue;
                const double borders = static_cast<double>(seam.borderCount);
                issues.push_back({key.minId, key.maxId, {seam.sumX / borders, seam.sumY / borders}, intensityDiff,
                                  gradientDiff});
            }
            return issues;
        }

        // ---- Lecture par blocs ----

        cv::Mat toNormalizedLuminance(const cv::Mat& image) {
            cv::Mat normalized;
            image.convertTo(normalized, CV_32F, 1.0 / (image.depth() == CV_16U ? MAX_16U : MAX_8U));
            if (normalized.channels() == 1) return normalized;
            cv::Mat gray;
            cv::cvtColor(normalized, gray, normalized.channels() == 4 ? cv::COLOR_RGBA2GRAY : cv::COLOR_RGB2GRAY);
            return gray;
        }

        cv::Mat toBgr8U(const cv::Mat& image) {
            cv::Mat eightBit = image;
            if (image.depth() == CV_16U) image.convertTo(eightBit, CV_8U, MAX_8U / MAX_16U);
            cv::Mat bgr;
            const int channels = eightBit.channels();
            cv::cvtColor(eightBit, bgr, channels == 1 ? cv::COLOR_GRAY2BGR
                                                      : (channels == 4 ? cv::COLOR_RGBA2BGR : cv::COLOR_RGB2BGR));
            return bgr;
        }

        // 255 là où un canal vaut 0 ou le maximum du type.
        cv::Mat clippedMap(const cv::Mat& image) {
            const double maxValue = image.depth() == CV_16U ? MAX_16U : MAX_8U;
            std::vector<cv::Mat> channels;
            cv::split(image, channels);
            cv::Mat clipped(image.size(), CV_8UC1, cv::Scalar(0));
            for (const cv::Mat& channel : channels) {
                clipped |= channel == 0.0;
                clipped |= channel == maxValue;
            }
            return clipped;
        }

        struct MosaicReaders {
            std::unique_ptr<IONs::CachedTiffReaderClass> image;
            std::unique_ptr<IONs::CachedTiffReaderClass> mask;         // nul si mask.tif manque
            std::unique_ptr<IONs::CachedTiffReaderClass> provenance;   // nul si provenance.tif manque
            cv::Size canvasSize;
        };

        struct AuditState {
            cv::Mat thumbnail;
            double thumbScale = 1.0;
            std::uint64_t validPixels = 0;
            std::uint64_t clippedPixels = 0;
            InvalidRegionTracker invalidRegions;
            SeamMap seams;
        };

        bool isRegularFile(const std::filesystem::path& path) {
            std::error_code errorCode;
            return !path.empty() && std::filesystem::is_regular_file(path, errorCode) && !errorCode;
        }

        // Ouvre un TIFF de la mosaïque ; nul s'il manque. Un fichier présent mais illisible ou d'une autre taille que
        // l'image est une erreur : ce n'est plus la mosaïque que fusion a écrite.
        std::unique_ptr<IONs::CachedTiffReaderClass> openMosaicFile(const std::filesystem::path& path,
                                                                    const cv::Size& expectedSize) {
            if (!isRegularFile(path)) return nullptr;
            auto reader = std::make_unique<IONs::CachedTiffReaderClass>(path, READER_CACHE_BYTES);
            std::string errorMessage;
            if (!reader->open(errorMessage))
                throw std::runtime_error("quality_metrics: cannot open " + IONs::pathToUtf8(path) + ": " + errorMessage);
            reader->reserveForRows(DataNs::BLOCK_SIZE + 2 * BLOCK_PADDING_PX);
            if (!expectedSize.empty() && reader->getSize() != expectedSize)
                throw std::runtime_error("quality_metrics: unexpected dimensions for " + IONs::pathToUtf8(path));
            return reader;
        }

        bool isImageType(int type) {
            const int depth = CV_MAT_DEPTH(type);
            const int channels = CV_MAT_CN(type);
            return (depth == CV_8U || depth == CV_16U) && (channels == 1 || channels == 3 || channels == 4);
        }

        // Le contrat de fusion : image 8 ou 16 bits, masque CV_8UC1, provenance CV_16UC1 (identifiant de tuile).
        void requireType(const IONs::CachedTiffReaderClass* reader, const std::filesystem::path& path, bool accepted) {
            if (reader && !accepted)
                throw std::runtime_error("quality_metrics: unexpected pixel type " + std::to_string(reader->getType()) +
                                         " in " + IONs::pathToUtf8(path));
        }

        // La provenance ne sert qu'aux coutures, qui demandent aussi le masque : sans masque, elle n'est pas ouverte.
        MosaicReaders openMosaicReaders(const DataNs::Mosaic& mosaic) {
            MosaicReaders readers;
            readers.image = openMosaicFile(mosaic.imagePath, {});
            if (!readers.image) return readers;
            requireType(readers.image.get(), mosaic.imagePath, isImageType(readers.image->getType()));
            readers.canvasSize = readers.image->getSize();
            readers.mask = openMosaicFile(mosaic.maskPath, readers.canvasSize);
            if (!readers.mask) return readers;
            requireType(readers.mask.get(), mosaic.maskPath, readers.mask->getType() == CV_8UC1);
            readers.provenance = openMosaicFile(mosaic.provenancePath, readers.canvasSize);
            requireType(readers.provenance.get(), mosaic.provenancePath,
                        readers.provenance && readers.provenance->getType() == CV_16UC1);
            return readers;
        }

        cv::Mat readRegion(IONs::CachedTiffReaderClass& reader, const cv::Rect& region) {
            cv::Mat pixels;
            std::string errorMessage;
            if (!reader.readRegion(region, pixels, errorMessage))
                throw std::runtime_error("quality_metrics: cannot read mosaic region: " + errorMessage);
            return pixels;
        }

        void initThumbnail(AuditState& state, const cv::Size& canvasSize) {
            state.thumbScale = std::min(1.0, static_cast<double>(THUMBNAIL_MAX_DIM) /
                                                 static_cast<double>(std::max(canvasSize.width, canvasSize.height)));
            const cv::Size thumbSize(std::max(1, static_cast<int>(std::lround(canvasSize.width * state.thumbScale))),
                                     std::max(1, static_cast<int>(std::lround(canvasSize.height * state.thumbScale))));
            state.thumbnail = cv::Mat::zeros(thumbSize, CV_8UC3);
        }

        void addToThumbnail(AuditState& state, const cv::Rect& blockRect, const cv::Mat& imageBlock) {
            const cv::Size thumbSize = state.thumbnail.size();
            const int left = std::min(thumbSize.width - 1, static_cast<int>(std::floor(blockRect.x * state.thumbScale)));
            const int top = std::min(thumbSize.height - 1, static_cast<int>(std::floor(blockRect.y * state.thumbScale)));
            const int right = std::min(thumbSize.width, std::max(left + 1, static_cast<int>(std::ceil(
                                                                                blockRect.br().x * state.thumbScale))));
            const int bottom = std::min(thumbSize.height, std::max(top + 1, static_cast<int>(std::ceil(
                                                                                  blockRect.br().y * state.thumbScale))));
            const cv::Rect target(left, top, right - left, bottom - top);
            cv::Mat resized;
            cv::resize(toBgr8U(imageBlock), resized, target.size(), 0.0, 0.0, cv::INTER_AREA);
            resized.copyTo(state.thumbnail(target));
        }

        // Luminance et norme du gradient du bloc élargi.
        void computeSeamSignals(SeamBlock& block, const cv::Mat& paddedImage) {
            block.luminance = toNormalizedLuminance(paddedImage);
            cv::Mat gradientX;
            cv::Mat gradientY;
            cv::Sobel(block.luminance, gradientX, CV_32F, 1, 0, SOBEL_KSIZE, SOBEL_NORMALIZE_SCALE);
            cv::Sobel(block.luminance, gradientY, CV_32F, 0, 1, SOBEL_KSIZE, SOBEL_NORMALIZE_SCALE);
            cv::magnitude(gradientX, gradientY, block.gradient);
        }

        void processBlock(MosaicReaders& readers, const cv::Rect& blockRect, AuditState& state) {
            const cv::Rect canvasRect({0, 0}, readers.canvasSize);
            const cv::Rect paddedRect = (blockRect + cv::Point(-BLOCK_PADDING_PX, -BLOCK_PADDING_PX) +
                                         cv::Size(2 * BLOCK_PADDING_PX, 2 * BLOCK_PADDING_PX)) & canvasRect;
            const cv::Rect inner(blockRect.tl() - paddedRect.tl(), blockRect.size());
            const cv::Mat paddedImage = readRegion(*readers.image, paddedRect);
            addToThumbnail(state, blockRect, paddedImage(inner));
            if (!readers.mask) return;
            const cv::Mat paddedMask = readRegion(*readers.mask, paddedRect);
            state.validPixels += static_cast<std::uint64_t>(cv::countNonZero(paddedMask(inner)));
            cv::Mat validClipped;
            cv::bitwise_and(clippedMap(paddedImage(inner)), paddedMask(inner), validClipped);
            state.clippedPixels += static_cast<std::uint64_t>(cv::countNonZero(validClipped));
            addMaskBlock(state.invalidRegions, paddedMask(inner), blockRect);
            if (!readers.provenance) return;
            SeamBlock block;
            block.provenance = readRegion(*readers.provenance, paddedRect);
            block.mask = paddedMask;
            block.inner = inner;
            computeSeamSignals(block, paddedImage);
            block.origin = paddedRect.tl();
            block.canvasSize = readers.canvasSize;
            accumulateSeams(block, state.seams);
        }

        void scanMosaic(MosaicReaders& readers, AuditState& state) {
            const cv::Size canvasSize = readers.canvasSize;
            initThumbnail(state, canvasSize);
            initTracker(state.invalidRegions, canvasSize);
            for (int blockY = 0; blockY < canvasSize.height; blockY += DataNs::BLOCK_SIZE) {
                startBlockRow(state.invalidRegions);
                const int height = std::min(DataNs::BLOCK_SIZE, canvasSize.height - blockY);
                for (int blockX = 0; blockX < canvasSize.width; blockX += DataNs::BLOCK_SIZE)
                    processBlock(readers, {blockX, blockY, std::min(DataNs::BLOCK_SIZE, canvasSize.width - blockX),
                                           height}, state);
                closeBlockRow(state.invalidRegions);
            }
            closeTracker(state.invalidRegions);
        }

        // ---- Résultat ----

        void reportCoverage(AuditState& state, const QualityThresholds& thresholds, QualityReport& report) {
            const std::int64_t holePixels = state.invalidRegions.holePixels;
            for (const InvalidRegion& region : state.invalidRegions.holes) {
                const double area = static_cast<double>(region.area);
                report.holes.push_back({{region.sumX / area, region.sumY / area},
                                        cv::Rect(region.minCorner, region.maxCorner + cv::Point(1, 1)), region.area});
            }
            const double valid = static_cast<double>(state.validPixels);
            const double envelope = valid + static_cast<double>(holePixels);
            report.validCoveragePercent = envelope > 0.0 ? PERCENT_FACTOR * valid / envelope : 0.0;
            report.coverageMeasured = true;
            if (!report.holes.empty())
                report.coverageVerdict = QualityVerdict::Failed;
            else if (report.validCoveragePercent < thresholds.minCoveragePercent)
                report.coverageVerdict = QualityVerdict::ToCheck;
            else
                report.coverageVerdict = QualityVerdict::Ok;
        }

        void reportSaturation(const AuditState& state, const QualityThresholds& thresholds, QualityReport& report) {
            report.clippedPixelRate = state.validPixels > 0
                ? static_cast<double>(state.clippedPixels) / static_cast<double>(state.validPixels) : 0.0;
            report.saturationMeasured = true;
            report.saturationVerdict = report.clippedPixelRate > thresholds.maxClippedRate ? QualityVerdict::ToCheck
                                                                                            : QualityVerdict::Ok;
        }

        void reportSeams(AuditState& state, const QualityThresholds& thresholds, QualityReport& report) {
            report.problematicSeams = findProblematicSeams(state.seams, thresholds);
            report.seamsMeasured = true;
            report.seamVerdict = report.problematicSeams.empty() ? QualityVerdict::Ok : QualityVerdict::ToCheck;
        }

        void annotateThumbnail(cv::Mat& thumbnail, double scale, const QualityReport& report) {
            const cv::Scalar holeColor(0, 0, MAX_8U_INT);
            const cv::Scalar seamColor(0, ORANGE_GREEN_CHANNEL, MAX_8U_INT);
            for (const DataNs::HoleIssue& hole : report.holes) {
                const cv::Rect box(static_cast<int>(std::floor(hole.boundingBox.x * scale)),
                                   static_cast<int>(std::floor(hole.boundingBox.y * scale)),
                                   std::max(HOLE_MIN_BOX_PX, static_cast<int>(std::ceil(hole.boundingBox.width * scale))),
                                   std::max(HOLE_MIN_BOX_PX, static_cast<int>(std::ceil(hole.boundingBox.height * scale))));
                cv::rectangle(thumbnail, box, holeColor, MARK_THICKNESS_PX);
            }
            for (const DataNs::SeamIssue& seam : report.problematicSeams) {
                const cv::Point center(static_cast<int>(std::lround(seam.center.x * scale)),
                                       static_cast<int>(std::lround(seam.center.y * scale)));
                cv::circle(thumbnail, center, SEAM_MARKER_RADIUS_PX, seamColor, MARK_THICKNESS_PX);
            }
        }

        void finalizeVerdict(QualityReport& report) {
            report.overallVerdict = DataNs::worstVerdict(
                DataNs::worstVerdict(report.coverageVerdict, report.positioningVerdict),
                DataNs::worstVerdict(report.seamVerdict, report.saturationVerdict));
        }

    }

    DataNs::QualityReport computeQualityMetrics(const QualityInputs& inputs, const QualityThresholds& thresholds) {
        QualityReport report;
        report.status = DataNs::QualityStatus::Completed;
        evaluatePositioning(inputs, thresholds, report);
        MosaicReaders readers = openMosaicReaders(inputs.mosaic);
        if (readers.image && !readers.canvasSize.empty()) {
            AuditState state;
            state.invalidRegions.minHolePixels = thresholds.minHolePixels;
            scanMosaic(readers, state);
            if (readers.mask) {
                reportCoverage(state, thresholds, report);
                reportSaturation(state, thresholds, report);
                if (readers.provenance) reportSeams(state, thresholds, report);
            }
            annotateThumbnail(state.thumbnail, state.thumbScale, report);
            report.annotatedThumbnail = std::move(state.thumbnail);
        }
        finalizeVerdict(report);
        return report;
    }

}
