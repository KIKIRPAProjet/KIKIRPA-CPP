// src/backend/algorithms/seamline/graph_cut/graph_cut_seam_finder.cpp
#include "algorithms/seamline/graph_cut/graph_cut_seam_finder.h"

#include "algorithms/brightness_equalization/output.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/cost_map.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/dijkstra.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/dynamic_programming.h"
#include "algorithms/seamline/graph_cut/image_pretreatment.h"
#include "algorithms/seamline/sharpness.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/unicode_path.h"
#include "core/memory/import_memory.h"

#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/cvstd_wrapper.hpp>
#include <opencv2/core/fast_math.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/core/utility.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/stitching/detail/seam_finders.hpp>
#include <opencv2/stitching/detail/util.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GraphCutNs {

    namespace {

        constexpr uchar MASK_KEPT_THRESHOLD = 127;
        constexpr int MASK_FILLED = 255;
        constexpr int MASK_EMPTY = 0;
        constexpr int CONTOUR_THICKNESS = 1;
        constexpr float FAR_DISTANCE = 1e30F;
        constexpr float HALF = 0.5F;
        constexpr std::uint8_t LEGACY_NO_TILE_8U = 255;
        constexpr int UNCLAIMED_ROI_PAD = 8;
        constexpr double REFINEMENT_HALF_WIDTH_SMALL = 4.0;
        constexpr int REFINEMENT_SOBEL_MARGIN = 2;
        constexpr int MAX_REFINEMENT_PIXELS = 8000000;
        constexpr float SHARPNESS_LOCK_THRESHOLD = 0.25F;
        constexpr int MIN_SHARPNESS_OVERLAP_SIDE = 12;
        constexpr int MIN_SEAM_MARGIN = 2;
        constexpr int MAX_SEAM_MARGIN = 24;
        constexpr int SEAM_MARGIN_DIVISOR = 6;
        constexpr long long MAX_SMALL_MAP_PIXELS = 16000000;
        constexpr double SCALE_16S_TO_16U = 2.0;          // comme toUnsigned16Bit du prétraitement
        constexpr double MAX_16BIT_VALUE = 65535.0;       // flottants 0–1 → 16 bits non signés
        constexpr std::size_t NOT_USED = std::numeric_limits<std::size_t>::max();
        constexpr std::uint8_t SIDE_UNCHANGED = 0;
        constexpr std::uint8_t SIDE_A = 1;
        constexpr std::uint8_t SIDE_B = 2;
        constexpr std::uint8_t SIDE_UNDECIDED = 3;
        constexpr std::uint8_t SIDE_BARRIER_A = 4;

        struct ReducedTiles {
            const std::vector<std::string>& tilePaths;
            const TileSourceOptions& sourceOptions;
            double scale;
            const std::vector<cv::Point>& corners;
            std::vector<cv::UMat>& masks;
        };

        struct TileGeometry {
            std::vector<cv::Rect> rects;
            std::vector<cv::Point2f> centers;
        };

        struct EffectiveCorrection {
            double gain = 1.0;
            double fieldStrength = 0.0;
        };

        using BlockKey = std::pair<int, int>;
        using BlockTileIndexMap = std::map<BlockKey, std::vector<std::size_t>>;
        using BlockCutIndexMap = std::map<BlockKey, std::vector<std::size_t>>;

        // Retourne le gain et la force de champ applicables à `tileIndex` (neutres si la tuile est isolée).
        EffectiveCorrection getCorrection(const TileSourceOptions& options, std::size_t tileIndex) {
            if (tileIndex >= options.gains.size())
                return {};
            const auto& isolated = options.isolatedTileIndices;
            if (std::find(isolated.begin(), isolated.end(), static_cast<int>(tileIndex)) != isolated.end())
                return {};
            return {options.gains[tileIndex], options.fieldStrength};
        }

        // Charge une tuile réduite via readTileLevel + INTER_AREA + correction d'intensité.
        bool loadReducedTile(const ReducedTiles& reducedTiles,
                             std::size_t tileIndex,
                             cv::UMat& image,
                             std::string& errorMessage) {
            const EffectiveCorrection correction = getCorrection(reducedTiles.sourceOptions, tileIndex);
            const std::string pyramidPath = tileIndex < reducedTiles.sourceOptions.pyramidPaths.size()
                                                ? reducedTiles.sourceOptions.pyramidPaths[tileIndex]
                                                : std::string{};
            const SmallTileRequest request{
                reducedTiles.tilePaths[tileIndex],
                pyramidPath,
                reducedTiles.masks[tileIndex].size(),
                reducedTiles.scale,
                correction.gain,
                correction.fieldStrength};
            const cv::Mat smallImage = ImagePretreatmentClass::readSmallTile(request);
            if (smallImage.empty() || smallImage.size() != reducedTiles.masks[tileIndex].size()) {
                errorMessage = "Impossible to read tile: " + reducedTiles.tilePaths[tileIndex];
                return false;
            }
            smallImage.copyTo(image);
            return true;
        }

        bool reducedTilesOverlap(const ReducedTiles& reducedTiles, std::size_t firstIndex, std::size_t secondIndex) {
            cv::Rect overlap;
            return cv::detail::overlapRoi(reducedTiles.corners[firstIndex],
                                          reducedTiles.corners[secondIndex],
                                          reducedTiles.masks[firstIndex].size(),
                                          reducedTiles.masks[secondIndex].size(),
                                          overlap);
        }

        struct SeamCutMemoryPlan {
            std::size_t maxConcurrentPairs = 1;
            std::uint64_t imageCacheBudgetBytes = 0;
        };

        struct SeamCutWorkload {
            std::uint64_t largestTileBytes = 0;
            std::uint64_t maxOverlapPixels = 0;
        };

        // Dimensionne le nombre de paires exécutées en parallèle et le plafond du cache d'images réduites en fonction
        // de la RAM réellement disponible, de la taille des tuiles réduites (CV_32FC3) et du graphe OpenCV par paire.
        SeamCutMemoryPlan computeSeamCutMemoryPlan(const SeamCutWorkload& workload) {
            constexpr std::uint64_t MIB = 1024ULL * 1024ULL;
            constexpr std::uint64_t MIN_TOTAL_BUDGET = 256ULL * MIB;
            constexpr std::uint64_t DEFAULT_TOTAL_BUDGET = 1024ULL * MIB;
            constexpr std::uint64_t MAX_TOTAL_BUDGET = 4096ULL * MIB;
            constexpr std::uint64_t MIN_WORKER_GRAPH_BYTES = 16ULL * MIB;
            constexpr std::uint64_t BYTES_PER_OVERLAP_PIXEL = 160ULL; // GCGraph<float> + tampons temporaires

            const std::optional<std::uint64_t> available = MemoryNs::availableMemoryBytes();
            const std::uint64_t totalBudget = available
                ? std::clamp<std::uint64_t>(*available / std::uint64_t{4}, MIN_TOTAL_BUDGET, MAX_TOTAL_BUDGET)
                : DEFAULT_TOTAL_BUDGET;

            const std::uint64_t workerGraphBytes =
                std::max(MIN_WORKER_GRAPH_BYTES, workload.maxOverlapPixels * BYTES_PER_OVERLAP_PIXEL);
            const std::uint64_t bytesPerConcurrentPair = workerGraphBytes + 2ULL * workload.largestTileBytes;
            const std::size_t hwThreads = static_cast<std::size_t>(std::max(1, cv::getNumThreads()));
            const std::size_t budgetPairs = bytesPerConcurrentPair > 0
                ? static_cast<std::size_t>(totalBudget / bytesPerConcurrentPair)
                : hwThreads;
            const std::size_t maxConcurrentPairs = std::clamp<std::size_t>(budgetPairs, 1, hwThreads);

            const std::uint64_t reservedForWorkers =
                static_cast<std::uint64_t>(maxConcurrentPairs) * workerGraphBytes;
            const std::uint64_t remainingForCache =
                totalBudget > reservedForWorkers ? totalBudget - reservedForWorkers : 0ULL;
            const std::uint64_t minBatchCacheBytes =
                static_cast<std::uint64_t>(maxConcurrentPairs) * 2ULL * workload.largestTileBytes;
            return {maxConcurrentPairs, std::max(remainingForCache, minBatchCacheBytes)};
        }

        struct GraphCutTile {
            const cv::Mat& image;
            const cv::Point& corner;
            cv::Mat& mask;
        };

        // Exécute GraphCutSeamFinder sur la seule zone de recouvrement (+ bordure d'ancrage), puis recopie les
        // masques mis à jour. Pour les grands recouvrements (> 120 000 px), procède en deux passes grossier -> fin :
        // une coupe grossière sous-échantillonnée localise la couture, puis une coupe pleine échelle dans un ruban
        // autour de la frontière grossière (et des bords de recouvrement multi-tuiles) retrouve la coupe exacte.
        // NOLINTNEXTLINE(readability-function-size)
        void cutPairMasks(const GraphCutTile& a, const GraphCutTile& b) {
            const cv::Rect rectA(a.corner, a.mask.size());
            const cv::Rect rectB(b.corner, b.mask.size());
            const cv::Rect overlap = rectA & rectB;
            if (overlap.empty()) return;

            // OpenCV GraphCutSeamFinder lit une marge de 10 px autour du recouvrement (gap = 10 dans findInPair).
            constexpr int BORDER_PAD = 10;
            const cv::Rect paddedOverlap(overlap.x - BORDER_PAD, overlap.y - BORDER_PAD,
                                         overlap.width + 2 * BORDER_PAD, overlap.height + 2 * BORDER_PAD);
            const cv::Rect cropRectA = rectA & paddedOverlap;
            const cv::Rect cropRectB = rectB & paddedOverlap;
            if (cropRectA.empty() || cropRectB.empty()) return;

            const cv::Rect localA(cropRectA.tl() - rectA.tl(), cropRectA.size());
            const cv::Rect localB(cropRectB.tl() - rectB.tl(), cropRectB.size());

            cv::Mat subImgA = a.image(localA);
            cv::Mat subImgB = b.image(localB);
            cv::Mat subMaskA = a.mask(localA).clone();
            cv::Mat subMaskB = b.mask(localB).clone();

            const auto runDirectCut = [](const cv::Mat& aImg, cv::Point aCorner, cv::Mat& aMask,
                                         const cv::Mat& bImg, cv::Point bCorner, cv::Mat& bMask) {
                cv::Ptr<cv::detail::SeamFinder> finder =
                    cv::makePtr<cv::detail::GraphCutSeamFinder>(cv::detail::GraphCutSeamFinderBase::COST_COLOR);
                cv::UMat uImgA, uImgB, uMaskA, uMaskB;
                aImg.copyTo(uImgA);
                bImg.copyTo(uImgB);
                aMask.copyTo(uMaskA);
                bMask.copyTo(uMaskB);
                std::vector<cv::UMat> imgs{uImgA, uImgB};
                std::vector<cv::Point> corners{aCorner, bCorner};
                std::vector<cv::UMat> masks{uMaskA, uMaskB};
                finder->find(imgs, corners, masks);
                masks[0].copyTo(aMask);
                masks[1].copyTo(bMask);
            };

            const std::int64_t overlapPixels = static_cast<std::int64_t>(overlap.width) * overlap.height;
            constexpr std::int64_t COARSE_TO_FINE_THRESHOLD = 120000;
            constexpr int MIN_COARSE_OVERLAP_SIDE = 48;
            constexpr std::int64_t COARSE_SUB4_THRESHOLD = 800000;
            constexpr int COARSE_SUB4_MIN_SIDE = 160;
            const int minOverlapSide = std::min(overlap.width, overlap.height);

            if (overlapPixels <= COARSE_TO_FINE_THRESHOLD || minOverlapSide < MIN_COARSE_OVERLAP_SIDE) {
                runDirectCut(subImgA, cropRectA.tl(), subMaskA, subImgB, cropRectB.tl(), subMaskB);
                subMaskA.copyTo(a.mask(localA));
                subMaskB.copyTo(b.mask(localB));
                return;
            }

            // Passe 1 : coupe grossière sous-échantillonnée sur une grille commune dans l'espace mosaïque alignée sur
            // cropOrigin (chaque cellule couvre [cropOrigin + c * sub, cropOrigin + (c + 1) * sub)).
            const cv::Point cropOrigin(std::min(cropRectA.x, cropRectB.x), std::min(cropRectA.y, cropRectB.y));
            const int sub = (overlapPixels > COARSE_SUB4_THRESHOLD && minOverlapSide >= COARSE_SUB4_MIN_SIDE) ? 4 : 2;
            const auto downRect = [sub, cropOrigin](const cv::Rect& r) {
                const int x0 = (r.x - cropOrigin.x) / sub;
                const int y0 = (r.y - cropOrigin.y) / sub;
                const int x1 = std::max(x0 + 1, (r.br().x - cropOrigin.x + sub - 1) / sub);
                const int y1 = std::max(y0 + 1, (r.br().y - cropOrigin.y + sub - 1) / sub);
                return cv::Rect(x0, y0, x1 - x0, y1 - y0);
            };
            struct CoarseTileInput {
                const cv::Mat& img;
                const cv::Mat& mask;
                cv::Rect cropRect;
                cv::Rect coarseRect;
            };
            struct CoarseTileOutput {
                cv::Mat img;
                cv::Mat mask;
            };
            struct UpsampleInput {
                const cv::Mat& coarseMask;
                cv::Rect coarseRect;
                cv::Rect cropRect;
            };
            const auto downsampleOnSharedGrid = [sub, cropOrigin](const CoarseTileInput& in) -> CoarseTileOutput {
                CoarseTileOutput out;
                const cv::Rect gridRect(cropOrigin.x + in.coarseRect.x * sub, cropOrigin.y + in.coarseRect.y * sub,
                                        in.coarseRect.width * sub, in.coarseRect.height * sub);
                if (gridRect == in.cropRect) {
                    cv::resize(in.img, out.img, in.coarseRect.size(), 0.0, 0.0, cv::INTER_AREA);
                    cv::resize(in.mask, out.mask, in.coarseRect.size(), 0.0, 0.0, cv::INTER_NEAREST);
                    return out;
                }
                const int padLeft = in.cropRect.x - gridRect.x;
                const int padTop = in.cropRect.y - gridRect.y;
                const int padRight = gridRect.br().x - in.cropRect.br().x;
                const int padBottom = gridRect.br().y - in.cropRect.br().y;
                cv::Mat alignedImg;
                cv::Mat alignedMask;
                cv::copyMakeBorder(in.img, alignedImg, padTop, padBottom, padLeft, padRight, cv::BORDER_REPLICATE);
                cv::copyMakeBorder(in.mask, alignedMask, padTop, padBottom, padLeft, padRight, cv::BORDER_CONSTANT,
                                   cv::Scalar(0));
                cv::resize(alignedImg, out.img, in.coarseRect.size(), 0.0, 0.0, cv::INTER_AREA);
                cv::resize(alignedMask, out.mask, in.coarseRect.size(), 0.0, 0.0, cv::INTER_NEAREST);
                return out;
            };
            const auto upsampleFromSharedGrid = [sub, cropOrigin](const UpsampleInput& in) -> cv::Mat {
                const cv::Rect gridRect(cropOrigin.x + in.coarseRect.x * sub, cropOrigin.y + in.coarseRect.y * sub,
                                        in.coarseRect.width * sub, in.coarseRect.height * sub);
                if (gridRect == in.cropRect) {
                    cv::Mat upMask;
                    cv::resize(in.coarseMask, upMask, in.cropRect.size(), 0.0, 0.0, cv::INTER_NEAREST);
                    return upMask;
                }
                cv::Mat gridUpMask;
                cv::resize(in.coarseMask, gridUpMask, gridRect.size(), 0.0, 0.0, cv::INTER_NEAREST);
                const cv::Rect cropInGrid(in.cropRect.tl() - gridRect.tl(), in.cropRect.size());
                return gridUpMask(cropInGrid).clone();
            };

            const cv::Rect coarseRectA = downRect(cropRectA);
            const cv::Rect coarseRectB = downRect(cropRectB);
            CoarseTileOutput coarseA = downsampleOnSharedGrid({subImgA, subMaskA, cropRectA, coarseRectA});
            CoarseTileOutput coarseB = downsampleOnSharedGrid({subImgB, subMaskB, cropRectB, coarseRectB});

            runDirectCut(coarseA.img, coarseRectA.tl(), coarseA.mask, coarseB.img, coarseRectB.tl(), coarseB.mask);

            // Remonte les masques grossiers à l'échelle cible sur la même grille et restreint le second GraphCut au
            // ruban de couture (élargi pour sub=4 et calculé sur l'union A∪B afin de raffiner aussi près des bords).
            const cv::Mat upMaskA = upsampleFromSharedGrid({coarseA.mask, coarseRectA, cropRectA});
            const cv::Mat upMaskB = upsampleFromSharedGrid({coarseB.mask, coarseRectB, cropRectB});

            const cv::Rect ovInA(overlap.tl() - cropRectA.tl(), overlap.size());
            const cv::Rect ovInB(overlap.tl() - cropRectB.tl(), overlap.size());
            const cv::Mat ovUpA = upMaskA(ovInA);
            const cv::Mat ovUpB = upMaskB(ovInB);
            const cv::Mat bothOrigOv = (subMaskA(ovInA) > 0) & (subMaskB(ovInB) > 0);
            const cv::Mat coarseDecided = bothOrigOv & ((ovUpA > 0) | (ovUpB > 0));

            const cv::Rect unionRect = cropRectA | cropRectB;
            const cv::Rect rectAInUnion(cropRectA.tl() - unionRect.tl(), cropRectA.size());
            const cv::Rect rectBInUnion(cropRectB.tl() - unionRect.tl(), cropRectB.size());
            const cv::Rect ovInUnion(overlap.tl() - unionRect.tl(), overlap.size());
            cv::Mat unionMaskA = cv::Mat::zeros(unionRect.size(), CV_8U);
            cv::Mat unionMaskB = cv::Mat::zeros(unionRect.size(), CV_8U);
            subMaskA.copyTo(unionMaskA(rectAInUnion));
            subMaskB.copyTo(unionMaskB(rectBInUnion));
            cv::Mat ovUnionA = unionMaskA(ovInUnion);
            cv::Mat ovUnionB = unionMaskB(ovInUnion);
            ovUpA.copyTo(ovUnionA, coarseDecided);
            ovUpB.copyTo(ovUnionB, coarseDecided);

            constexpr int BAND_RADIUS_SUB2 = 16;
            constexpr int BAND_RADIUS_SUB4 = 24;
            const int bandRadius = (sub > 2) ? BAND_RADIUS_SUB4 : BAND_RADIUS_SUB2;
            const cv::Mat bandKernel = cv::getStructuringElement(
                cv::MORPH_RECT, cv::Size(2 * bandRadius + 1, 2 * bandRadius + 1));
            cv::Mat dilA, dilB, seamRibbon;
            cv::dilate(unionMaskA, dilA, bandKernel);
            cv::dilate(unionMaskB, dilB, bandKernel);
            cv::bitwise_and(dilA(ovInUnion), dilB(ovInUnion), seamRibbon);

            if (cv::countNonZero(seamRibbon) == 0) {
                // La couture grossière n'a aucune frontière interne : n'applique le vainqueur grossier que là où
                // les deux masques d'origine se recouvrent, en préservant intacts les pixels exclusifs à une tuile.
                cv::Mat ovA = subMaskA(ovInA);
                cv::Mat ovB = subMaskB(ovInB);
                ovUpA.copyTo(ovA, coarseDecided);
                ovUpB.copyTo(ovB, coarseDecided);
                subMaskA.copyTo(a.mask(localA));
                subMaskB.copyTo(b.mask(localB));
                return;
            }

            // Hors du ruban de couture, verrouille uniquement les pixels couverts par les deux masques d'origine sur
            // le vainqueur grossier ; dans le ruban et hors recouvrement mutuel, garde les masques d'origine.
            cv::Mat bandMaskA = subMaskA.clone();
            cv::Mat bandMaskB = subMaskB.clone();
            cv::Mat ovBandA = bandMaskA(ovInA);
            cv::Mat ovBandB = bandMaskB(ovInB);
            const cv::Mat lockRegion = (seamRibbon == 0) & coarseDecided;
            ovUpA.copyTo(ovBandA, lockRegion);
            ovUpB.copyTo(ovBandB, lockRegion);

            runDirectCut(subImgA, cropRectA.tl(), bandMaskA, subImgB, cropRectB.tl(), bandMaskB);
            bandMaskA.copyTo(a.mask(localA));
            bandMaskB.copyTo(b.mask(localB));
        }

        // Charge une tuile réduite en cv::Mat CPU (thread-safe).
        bool loadReducedTileCpu(const ReducedTiles& reducedTiles,
                                std::size_t tileIndex,
                                cv::Mat& image,
                                std::string& errorMessage) {
            const EffectiveCorrection correction = getCorrection(reducedTiles.sourceOptions, tileIndex);
            const std::string pyramidPath = tileIndex < reducedTiles.sourceOptions.pyramidPaths.size()
                                                ? reducedTiles.sourceOptions.pyramidPaths[tileIndex]
                                                : std::string{};
            const SmallTileRequest request{
                reducedTiles.tilePaths[tileIndex],
                pyramidPath,
                reducedTiles.masks[tileIndex].size(),
                reducedTiles.scale,
                correction.gain,
                correction.fieldStrength};
            image = ImagePretreatmentClass::readSmallTile(request);
            if (image.empty() || image.size() != reducedTiles.masks[tileIndex].size()) {
                errorMessage = "Impossible to read tile: " + reducedTiles.tilePaths[tileIndex];
                return false;
            }
            return true;
        }

        struct PairAnchorMasks {
            cv::Mat pureA;
            cv::Mat pureB;
        };

        void copyMaskIntoPadded(const cv::Mat& tileMask, const cv::Point& tileCorner, const cv::Rect& padded,
                                cv::Mat& paddedOut) {
            const cv::Rect rect(tileCorner, tileMask.size());
            const cv::Rect clipped = rect & padded;
            if (clipped.empty()) return;
            const cv::Rect srcRect(clipped.tl() - rect.tl(), clipped.size());
            const cv::Rect dstRect(clipped.tl() - padded.tl(), clipped.size());
            paddedOut(dstRect).setTo(MASK_FILLED, tileMask(srcRect) > MASK_EMPTY);
        }

        PairAnchorMasks buildPairAnchors(const GraphCutTile& a, const GraphCutTile& b, const cv::Rect& overlap) {
            const cv::Rect padded(overlap.x - 1, overlap.y - 1, overlap.width + 2, overlap.height + 2);
            cv::Mat inA = cv::Mat::zeros(padded.size(), CV_8U);
            cv::Mat inB = cv::Mat::zeros(padded.size(), CV_8U);
            copyMaskIntoPadded(a.mask, a.corner, padded, inA);
            copyMaskIntoPadded(b.mask, b.corner, padded, inB);
            return {inA & ~inB, inB & ~inA};
        }

        cv::Mat maskBeyondDistance(const cv::Mat& obstacle, float minDistance) {
            if (cv::countNonZero(obstacle) == 0) return {obstacle.size(), CV_8U, cv::Scalar(MASK_FILLED)};
            const cv::Mat freeSpace = (obstacle == MASK_EMPTY);
            cv::Mat distance;
            cv::distanceTransform(freeSpace, distance, cv::DIST_L2, cv::DIST_MASK_3);
            return distance > minDistance;
        }

        bool isAdjacentToAnchor(const cv::Mat& paddedAnchor, cv::Point position) {
            const int px = position.x + 1;
            const int py = position.y + 1;
            return paddedAnchor.at<uchar>(py - 1, px) != MASK_EMPTY ||
                   paddedAnchor.at<uchar>(py + 1, px) != MASK_EMPTY ||
                   paddedAnchor.at<uchar>(py, px - 1) != MASK_EMPTY ||
                   paddedAnchor.at<uchar>(py, px + 1) != MASK_EMPTY;
        }

        struct ConnectedRegionInput {
            const cv::Mat& candidate;
            const cv::Mat& paddedAnchor;
        };

        void seedAnchorNeighbors(const ConnectedRegionInput& input, cv::Mat& kept, std::queue<cv::Point>& queue) {
            for (int y = 0; y < input.candidate.rows; ++y) {
                const auto* candRow = input.candidate.ptr<uchar>(y);
                auto* keptRow = kept.ptr<uchar>(y);
                for (int x = 0; x < input.candidate.cols; ++x) {
                    if (candRow[x] == MASK_EMPTY || !isAdjacentToAnchor(input.paddedAnchor, {x, y})) continue;
                    keptRow[x] = MASK_FILLED;
                    queue.emplace(x, y);
                }
            }
        }

        void floodConnectedMask(const cv::Mat& candidate, cv::Mat& kept, std::queue<cv::Point>& queue) {
            constexpr std::array<std::array<int, 2>, 4> DIRS{{{1, 0}, {-1, 0}, {0, 1}, {0, -1}}};
            while (!queue.empty()) {
                const cv::Point cur = queue.front();
                queue.pop();
                for (const auto& dir : DIRS) {
                    const int nx = cur.x + dir[0];
                    const int ny = cur.y + dir[1];
                    if (nx < 0 || nx >= candidate.cols || ny < 0 || ny >= candidate.rows) continue;
                    if (candidate.at<uchar>(ny, nx) == MASK_EMPTY || kept.at<uchar>(ny, nx) != MASK_EMPTY) continue;
                    kept.at<uchar>(ny, nx) = MASK_FILLED;
                    queue.emplace(nx, ny);
                }
            }
        }

        cv::Mat keepComponentsTouchingAnchor(const ConnectedRegionInput& input) {
            cv::Mat kept = cv::Mat::zeros(input.candidate.size(), CV_8U);
            std::queue<cv::Point> queue;
            seedAnchorNeighbors(input, kept, queue);
            floodConnectedMask(input.candidate, kept, queue);
            return kept;
        }

        struct SharpnessLockRequest {
            const cv::Mat& rawFavor;
            const cv::Mat& rawOpposite;
            const cv::Mat& paddedSelfAnchor;
            const cv::Mat& paddedOtherAnchor;
            float seamMargin = 0.0F;
        };

        cv::Mat buildSharpnessLockMask(const SharpnessLockRequest& request) {
            if (cv::countNonZero(request.rawFavor) == 0) return {};
            const cv::Rect inner(1, 1, request.rawFavor.cols, request.rawFavor.rows);
            cv::Mat safe = request.rawFavor & maskBeyondDistance(request.paddedOtherAnchor, request.seamMargin)(inner);
            if (cv::countNonZero(request.rawOpposite) > 0)
                safe &= maskBeyondDistance(request.rawOpposite, request.seamMargin);
            return keepComponentsTouchingAnchor({safe, request.paddedSelfAnchor});
        }

        void applySharpnessPriorBeforeCut(const GraphCutTile& a, const GraphCutTile& b, const cv::Rect& overlap) {
            const int minSide = std::min(overlap.width, overlap.height);
            if (minSide < MIN_SHARPNESS_OVERLAP_SIDE) return;
            const cv::Rect areaA = overlap - a.corner;
            const cv::Rect areaB = overlap - b.corner;
            cv::Mat eligibleMask;
            cv::bitwise_and(a.mask(areaA) > MASK_EMPTY, b.mask(areaB) > MASK_EMPTY, eligibleMask);
            if (cv::countNonZero(eligibleMask) == 0) return;

            const cv::Mat advantage = SeamlineSharpnessNs::computeSharpnessAdvantage(a.image(areaA), b.image(areaB));
            const cv::Mat smoothed = SeamlineSharpnessNs::smoothSharpnessAdvantage(advantage, eligibleMask);
            const cv::Mat rawFavorA = (smoothed > SHARPNESS_LOCK_THRESHOLD) & eligibleMask;
            const cv::Mat rawFavorB = (smoothed < -SHARPNESS_LOCK_THRESHOLD) & eligibleMask;
            if (cv::countNonZero(rawFavorA) == 0 && cv::countNonZero(rawFavorB) == 0) return;

            const PairAnchorMasks anchors = buildPairAnchors(a, b, overlap);
            if (cv::countNonZero(anchors.pureA) == 0 || cv::countNonZero(anchors.pureB) == 0) return;
            const auto seamMargin = static_cast<float>(
                std::min(MAX_SEAM_MARGIN, std::max(MIN_SEAM_MARGIN, minSide / SEAM_MARGIN_DIVISOR)));
            const cv::Mat lockA = buildSharpnessLockMask({rawFavorA, rawFavorB, anchors.pureA, anchors.pureB, seamMargin});
            const cv::Mat lockB = buildSharpnessLockMask({rawFavorB, rawFavorA, anchors.pureB, anchors.pureA, seamMargin});
            if (!lockA.empty()) b.mask(areaB).setTo(MASK_EMPTY, lockA);
            if (!lockB.empty()) a.mask(areaA).setTo(MASK_EMPTY, lockB);
        }

        void runGraphCutOnPair(const GraphCutTile& a, const GraphCutTile& b) {
            const cv::Rect overlap = cv::Rect(a.corner, a.mask.size()) & cv::Rect(b.corner, b.mask.size());
            if (overlap.empty()) return;
            applySharpnessPriorBeforeCut(a, b, overlap);
            cutPairMasks(a, b);
        }

        // Exécute les coupes paire par paire par petits lots de paires mutuellement disjointes, avec parallélisme et
        // cache d'images réduites strictement bornés par le budget RAM : fonctionne en multi-cœurs aussi bien pour
        // 6 tuiles que pour 100+ tuiles, en libérant chaque tuile dès sa dernière utilisation (et éviction LRU si
        // nécessaire), sans jamais matérialiser les O(N²) paires en mémoire.
        // NOLINTNEXTLINE(readability-function-size)
        bool cutSeamsPairByPair(ReducedTiles& reducedTiles, std::string& errorMessage) {
            constexpr std::size_t MAX_PENDING_PAIRS = 4096;
            const std::size_t tileCount = reducedTiles.masks.size();
            std::vector<std::size_t> remainingPairs(tileCount, 0);
            std::vector<std::uint64_t> tileImageBytes(tileCount, 0);
            std::uint64_t largestTileBytes = 0;
            std::uint64_t maxOverlapPixels = 0;
            std::size_t remainingCount = 0;

            for (std::size_t i = 0; i < tileCount; ++i) {
                const cv::Size sz = reducedTiles.masks[i].size();
                tileImageBytes[i] = static_cast<std::uint64_t>(sz.width) * static_cast<std::uint64_t>(sz.height) *
                                    3ULL * sizeof(float);
            }

            for (std::size_t firstIndex = 0; firstIndex + 1 < tileCount; ++firstIndex) {
                const cv::Rect rectA(reducedTiles.corners[firstIndex], reducedTiles.masks[firstIndex].size());
                for (std::size_t secondIndex = firstIndex + 1; secondIndex < tileCount; ++secondIndex) {
                    const cv::Rect rectB(reducedTiles.corners[secondIndex], reducedTiles.masks[secondIndex].size());
                    const cv::Rect overlap = rectA & rectB;
                    if (overlap.empty()) continue;
                    ++remainingCount;
                    ++remainingPairs[firstIndex];
                    ++remainingPairs[secondIndex];
                    largestTileBytes = std::max({largestTileBytes, tileImageBytes[firstIndex], tileImageBytes[secondIndex]});
                    maxOverlapPixels = std::max(
                        maxOverlapPixels,
                        static_cast<std::uint64_t>(overlap.width) * static_cast<std::uint64_t>(overlap.height));
                }
            }
            if (remainingCount == 0) return true;

            const SeamCutMemoryPlan plan = computeSeamCutMemoryPlan({largestTileBytes, maxOverlapPixels});
            std::vector<cv::Mat> cpuMasks(tileCount);
            for (std::size_t i = 0; i < tileCount; ++i) {
                if (remainingPairs[i] > 0) cpuMasks[i] = reducedTiles.masks[i].getMat(cv::ACCESS_READ).clone();
            }

            std::vector<cv::Mat> loadedImages(tileCount);
            std::vector<std::uint64_t> lastUsedStep(tileCount, 0);
            std::uint64_t cachedBytes = 0;
            std::uint64_t stepCounter = 0;

            std::vector<std::pair<std::size_t, std::size_t>> pendingPairs;
            pendingPairs.reserve(std::min(remainingCount, MAX_PENDING_PAIRS));
            std::size_t nextFirst = 0;
            std::size_t nextSecond = 1;
            const auto refillPending = [&]() {
                while (pendingPairs.size() < MAX_PENDING_PAIRS && nextFirst + 1 < tileCount) {
                    const cv::Rect rectA(reducedTiles.corners[nextFirst], reducedTiles.masks[nextFirst].size());
                    while (pendingPairs.size() < MAX_PENDING_PAIRS && nextSecond < tileCount) {
                        const cv::Rect rectB(reducedTiles.corners[nextSecond], reducedTiles.masks[nextSecond].size());
                        if (!(rectA & rectB).empty()) pendingPairs.emplace_back(nextFirst, nextSecond);
                        ++nextSecond;
                    }
                    if (nextSecond >= tileCount) {
                        ++nextFirst;
                        nextSecond = nextFirst + 1;
                    }
                }
            };

            while (remainingCount > 0) {
                refillPending();

                // Sélection gloutonne dans l'ordre lexicographique strict : préserve la localité spatiale et garantit
                // qu'aucune paire ne double une paire antérieure partageant une tuile (déterminisme multi-cœurs).
                std::vector<bool> inBatch(tileCount, false);
                std::vector<bool> deferred(tileCount, false);
                std::vector<std::pair<std::size_t, std::size_t>> batch;
                batch.reserve(plan.maxConcurrentPairs);
                std::size_t keepPos = 0;
                for (std::size_t p = 0; p < pendingPairs.size(); ++p) {
                    const auto pair = pendingPairs[p];
                    const auto [a, b] = pair;
                    if (batch.size() < plan.maxConcurrentPairs && !inBatch[a] && !inBatch[b] && !deferred[a] &&
                        !deferred[b]) {
                        inBatch[a] = true;
                        inBatch[b] = true;
                        batch.push_back(pair);
                        --remainingCount;
                    } else {
                        deferred[a] = true;
                        deferred[b] = true;
                        pendingPairs[keepPos++] = pair;
                    }
                }
                pendingPairs.resize(keepPos);

                // Calcule les tuiles manquantes pour ce lot et évince en LRU si le budget cache serait dépassé.
                std::vector<std::size_t> tilesToLoad;
                std::uint64_t neededBytes = 0;
                for (const auto& [a, b] : batch) {
                    for (std::size_t idx : {a, b}) {
                        if (loadedImages[idx].empty()) {
                            tilesToLoad.push_back(idx);
                            neededBytes += tileImageBytes[idx];
                        }
                    }
                }
                while (cachedBytes + neededBytes > plan.imageCacheBudgetBytes) {
                    std::size_t victim = tileCount;
                    std::uint64_t oldestStep = std::numeric_limits<std::uint64_t>::max();
                    for (std::size_t i = 0; i < tileCount; ++i) {
                        if (loadedImages[i].empty() || inBatch[i]) continue;
                        if (lastUsedStep[i] < oldestStep) {
                            oldestStep = lastUsedStep[i];
                            victim = i;
                        }
                    }
                    if (victim == tileCount) break;
                    loadedImages[victim].release();
                    cachedBytes -= tileImageBytes[victim];
                }

                // Charge en parallèle les tuiles manquantes du lot courant.
                if (tilesToLoad.size() == 1) {
                    const std::size_t idx = tilesToLoad[0];
                    if (!loadReducedTileCpu(reducedTiles, idx, loadedImages[idx], errorMessage)) return false;
                    cachedBytes += tileImageBytes[idx];
                } else if (tilesToLoad.size() > 1) {
                    std::mutex errMutex;
                    std::string firstLoadError;
                    cv::parallel_for_(cv::Range(0, static_cast<int>(tilesToLoad.size())), [&](const cv::Range& range) {
                        for (int k = range.start; k < range.end; ++k) {
                            const std::size_t tileIdx = tilesToLoad[static_cast<std::size_t>(k)];
                            std::string localErr;
                            if (!loadReducedTileCpu(reducedTiles, tileIdx, loadedImages[tileIdx], localErr)) {
                                const std::lock_guard<std::mutex> lock(errMutex);
                                if (firstLoadError.empty()) firstLoadError = std::move(localErr);
                            }
                        }
                    });
                    if (!firstLoadError.empty()) {
                        errorMessage = std::move(firstLoadError);
                        return false;
                    }
                    cachedBytes += neededBytes;
                }

                ++stepCounter;
                for (const auto& [a, b] : batch) {
                    lastUsedStep[a] = stepCounter;
                    lastUsedStep[b] = stepCounter;
                }

                // Exécute les paires disjointes du lot en parallèle.
                if (batch.size() == 1) {
                    const auto [a, b] = batch[0];
                    runGraphCutOnPair({loadedImages[a], reducedTiles.corners[a], cpuMasks[a]},
                                      {loadedImages[b], reducedTiles.corners[b], cpuMasks[b]});
                } else {
                    cv::parallel_for_(cv::Range(0, static_cast<int>(batch.size())), [&](const cv::Range& range) {
                        for (int k = range.start; k < range.end; ++k) {
                            const auto [a, b] = batch[static_cast<std::size_t>(k)];
                            runGraphCutOnPair({loadedImages[a], reducedTiles.corners[a], cpuMasks[a]},
                                              {loadedImages[b], reducedTiles.corners[b], cpuMasks[b]});
                        }
                    });
                }

                // Libère immédiatement chaque tuile ayant terminé sa dernière paire.
                for (const auto& [a, b] : batch) {
                    for (std::size_t idx : {a, b}) {
                        if (remainingPairs[idx] > 0) {
                            --remainingPairs[idx];
                            if (remainingPairs[idx] == 0 && !loadedImages[idx].empty()) {
                                loadedImages[idx].release();
                                cachedBytes -= tileImageBytes[idx];
                            }
                        }
                    }
                }
            }

            for (std::size_t i = 0; i < tileCount; ++i) {
                if (!cpuMasks[i].empty()) cpuMasks[i].copyTo(reducedTiles.masks[i]);
            }
            return true;
        }

        TileGeometry buildTileGeometry(const std::vector<cv::Rect>& tileRects) {
            TileGeometry geometry;
            geometry.rects = tileRects;
            geometry.centers.reserve(tileRects.size());
            for (const cv::Rect& tileRect : tileRects) {
                geometry.centers.emplace_back(
                    static_cast<float>(tileRect.x) + static_cast<float>(tileRect.width) * HALF,
                    static_cast<float>(tileRect.y) + static_cast<float>(tileRect.height) * HALF);
            }
            return geometry;
        }

        std::vector<cv::Rect> buildTileRects(const std::vector<cv::Point>& corners, const std::vector<cv::Size>& sizes) {
            std::vector<cv::Rect> rects;
            rects.reserve(sizes.size());
            for (std::size_t i = 0; i < sizes.size(); ++i) rects.emplace_back(corners[i], sizes[i]);
            return rects;
        }

        cv::Size computeSmallGridSize(const ReducedTiles& reducedTiles) {
            int gridWidth = 1;
            int gridHeight = 1;
            for (std::size_t tileIndex = 0; tileIndex < reducedTiles.masks.size(); ++tileIndex) {
                const cv::Size maskSize = reducedTiles.masks[tileIndex].size();
                gridWidth = std::max(gridWidth, reducedTiles.corners[tileIndex].x + maskSize.width);
                gridHeight = std::max(gridHeight, reducedTiles.corners[tileIndex].y + maskSize.height);
            }
            return cv::Size(gridWidth, gridHeight);
        }

        // Écrit les étiquettes des masques réduits CPU dans une carte CV_16U couvrant `region` (origine `region.tl()`).
        // Thread-safe : ne lit que des cv::Mat en lecture seule sans verrouiller de cv::UMat.
        // NOLINTNEXTLINE(readability-function-size) -- Variante CPU thread-safe de paintSmallMasksInRegion.
        void paintSmallCpuMasksInRegion(const std::vector<cv::Point>& corners,
                                        const std::vector<cv::Mat>& masks,
                                        const cv::Rect& region,
                                        cv::Mat& labelMap,
                                        const std::vector<std::size_t>& subset) {
            for (std::size_t tileIndex : subset) {
                const cv::Rect maskRect(corners[tileIndex], masks[tileIndex].size());
                const cv::Rect overlap = maskRect & region;
                if (overlap.empty()) continue;
                const cv::Rect srcRect(overlap.tl() - maskRect.tl(), overlap.size());
                const cv::Rect dstRect(overlap.tl() - region.tl(), overlap.size());
                const cv::Mat mask = masks[tileIndex](srcRect);
                cv::Mat dst = labelMap(dstRect);
                for (int y = 0; y < overlap.height; ++y) {
                    const auto* maskRow = mask.ptr<uchar>(y);
                    auto* labelRow = dst.ptr<std::uint16_t>(y);
                    for (int x = 0; x < overlap.width; ++x) {
                        if (maskRow[x] > MASK_KEPT_THRESHOLD && labelRow[x] == NO_TILE)
                            labelRow[x] = static_cast<std::uint16_t>(tileIndex);
                    }
                }
            }
        }

        // Écrit les étiquettes des masques réduits dans une carte CV_16U couvrant `region` (origine `region.tl()`).
        // NOLINTNEXTLINE(readability-function-size)
        void paintSmallMasksInRegion(const ReducedTiles& reducedTiles,
                                     const cv::Rect& region,
                                     cv::Mat& labelMap,
                                     const std::vector<std::size_t>* subset = nullptr) {
            const auto paintTile = [&](std::size_t tileIndex) {
                const cv::Rect maskRect(reducedTiles.corners[tileIndex], reducedTiles.masks[tileIndex].size());
                const cv::Rect overlap = maskRect & region;
                if (overlap.empty()) return;
                const cv::Rect srcRect(overlap.tl() - maskRect.tl(), overlap.size());
                const cv::Rect dstRect(overlap.tl() - region.tl(), overlap.size());
                const cv::Mat mask = reducedTiles.masks[tileIndex].getMat(cv::ACCESS_READ)(srcRect);
                cv::Mat dst = labelMap(dstRect);
                for (int y = 0; y < overlap.height; ++y) {
                    const auto* maskRow = mask.ptr<uchar>(y);
                    auto* labelRow = dst.ptr<std::uint16_t>(y);
                    for (int x = 0; x < overlap.width; ++x) {
                        if (maskRow[x] > MASK_KEPT_THRESHOLD && labelRow[x] == NO_TILE)
                            labelRow[x] = static_cast<std::uint16_t>(tileIndex);
                    }
                }
            };
            if (subset != nullptr) {
                for (std::size_t tileIndex : *subset) paintTile(tileIndex);
                return;
            }
            for (std::size_t tileIndex = 0; tileIndex < reducedTiles.masks.size(); ++tileIndex)
                paintTile(tileIndex);
        }

        cv::Mat buildSmallLabelMap(const ReducedTiles& reducedTiles) {
            const cv::Size gridSize = computeSmallGridSize(reducedTiles);
            cv::Mat smallLabelMap(gridSize, CV_16U, cv::Scalar(NO_TILE));
            paintSmallMasksInRegion(reducedTiles, cv::Rect(0, 0, gridSize.width, gridSize.height), smallLabelMap);
            return smallLabelMap;
        }

        std::vector<cv::Rect> buildReducedRects(const ReducedTiles& reducedTiles) {
            std::vector<cv::Rect> rects;
            rects.reserve(reducedTiles.masks.size());
            for (std::size_t tileIndex = 0; tileIndex < reducedTiles.masks.size(); ++tileIndex)
                rects.emplace_back(reducedTiles.corners[tileIndex], reducedTiles.masks[tileIndex].size());
            return rects;
        }

        // Remplit uniquement les pixels libres situés dans le rectangle réduit d'une tuile, sur une petite ROI locale.
        // `reducedRects` donne le rectangle réduit de chaque tuile dans le repère global des tuiles et `mapOrigin` la
        // position du pixel (0, 0) de `labelMap` dans ce repère. Un pixel ne revient qu'à une tuile dont le rectangle le
        // contient ; à défaut, il reste à la tuile courante (`fallbackTileIndex`), dont il fait partie.
        // NOLINTNEXTLINE(readability-function-size)
        void fillUnclaimedInTileRoi(cv::Mat& labelMap,
                                    const cv::Rect& tileRect,
                                    std::size_t fallbackTileIndex,
                                    const std::vector<cv::Rect>& reducedRects,
                                    const cv::Point& mapOrigin) {
            const cv::Rect canvas(0, 0, labelMap.cols, labelMap.rows);
            const cv::Rect boundedTile = tileRect & canvas;
            if (boundedTile.empty()) return;
            if (cv::countNonZero(labelMap(boundedTile) == NO_TILE) == 0) return;

            const cv::Rect roi =
                cv::Rect(boundedTile.x - UNCLAIMED_ROI_PAD, boundedTile.y - UNCLAIMED_ROI_PAD,
                         boundedTile.width + 2 * UNCLAIMED_ROI_PAD, boundedTile.height + 2 * UNCLAIMED_ROI_PAD) &
                canvas;
            const cv::Mat unclaimed = (labelMap(roi) == NO_TILE);
            const int unclaimedCount = cv::countNonZero(unclaimed);
            if (unclaimedCount >= static_cast<int>(unclaimed.total())) {
                labelMap(boundedTile).setTo(static_cast<std::uint16_t>(fallbackTileIndex),
                                            labelMap(boundedTile) == NO_TILE);
                return;
            }
            cv::Mat distances;
            cv::Mat labels;
            cv::distanceTransform(unclaimed, distances, labels, cv::DIST_L2, cv::DIST_MASK_5, cv::DIST_LABEL_PIXEL);
            double maxLabel = 0.0;
            cv::minMaxLoc(labels, nullptr, &maxLabel);
            std::vector<std::uint16_t> tileByLabel(static_cast<std::size_t>(maxLabel) + 1, NO_TILE);
            const cv::Mat roiLabels = labelMap(roi);
            for (int y = 0; y < roi.height; ++y) {
                for (int x = 0; x < roi.width; ++x) {
                    if (unclaimed.at<uchar>(y, x) == 0)
                        tileByLabel[static_cast<std::size_t>(labels.at<int>(y, x))] = roiLabels.at<std::uint16_t>(y, x);
                }
            }
            for (int y = boundedTile.y; y < boundedTile.br().y; ++y) {
                auto* row = labelMap.ptr<std::uint16_t>(y);
                for (int x = boundedTile.x; x < boundedTile.br().x; ++x) {
                    if (row[x] != NO_TILE) continue;
                    const std::uint16_t nearest = tileByLabel[static_cast<std::size_t>(labels.at<int>(y - roi.y, x - roi.x))];
                    const bool isEligible =
                        nearest < reducedRects.size() && reducedRects[nearest].contains(cv::Point(x + mapOrigin.x, y + mapOrigin.y));
                    row[x] = isEligible ? nearest : static_cast<std::uint16_t>(fallbackTileIndex);
                }
            }
        }

        void assignUnclaimedPixelsToNearestTile(cv::Mat& smallLabelMap, const ReducedTiles& reducedTiles) {
            const std::vector<cv::Rect> reducedRects = buildReducedRects(reducedTiles);
            for (std::size_t tileIndex = 0; tileIndex < reducedRects.size(); ++tileIndex)
                fillUnclaimedInTileRoi(smallLabelMap, reducedRects[tileIndex], tileIndex, reducedRects, cv::Point(0, 0));
        }

        // Convertit une carte CV_8U éventuelle (255 = NO_TILE) en CV_16U sans toucher au reste.
        cv::Mat ensureLabelMap16U(const cv::Mat& labelMap) {
            if (labelMap.empty() || labelMap.type() == CV_16U)
                return labelMap;
            CV_Assert(labelMap.type() == CV_8U);
            cv::Mat map16;
            labelMap.convertTo(map16, CV_16U);
            map16.setTo(NO_TILE, labelMap == LEGACY_NO_TILE_8U);
            return map16;
        }

        std::optional<std::uint16_t> findNearestCoveringTile(const TileGeometry& geometry,
                                                             const std::vector<std::size_t>& activeTiles,
                                                             cv::Point fullPoint,
                                                             std::uint16_t wantedTile) {
            std::optional<std::uint16_t> nearestTile;
            float nearestDistance = FAR_DISTANCE;
            for (std::size_t tileIndex : activeTiles) {
                if (!geometry.rects[tileIndex].contains(fullPoint))
                    continue;
                const float distance = wantedTile >= geometry.rects.size()
                    ? 0.0F
                    : static_cast<float>(cv::norm(geometry.centers[tileIndex] - geometry.centers[wantedTile]));
                if (distance < nearestDistance) {
                    nearestDistance = distance;
                    nearestTile = static_cast<std::uint16_t>(tileIndex);
                }
            }
            return nearestTile;
        }

        // Carte réduite lue pour un bloc ou une paire : `origin` est la position de son pixel (0, 0) dans la grille
        // réduite. Un pixel mosaïque (x, y) se lit en (x * scale, y * scale) - origin : la conversion se fait dans la
        // grille réduite, jamais en ramenant l'origine en pleine résolution, ce qui décalerait la phase de la grille
        // quand 1 / scale n'est pas entier.
        struct SmallMapView {
            const cv::Mat& labels;
            cv::Point origin;
            double scale = 1.0;
        };

        // Pixel de `smallMap` qui porte le pixel mosaïque `fullPoint`, borné à la carte.
        cv::Point toSmallMapPixel(const SmallMapView& smallMap, cv::Point fullPoint) {
            return {std::clamp(static_cast<int>(fullPoint.x * smallMap.scale) - smallMap.origin.x, 0,
                               smallMap.labels.cols - 1),
                    std::clamp(static_cast<int>(fullPoint.y * smallMap.scale) - smallMap.origin.y, 0,
                               smallMap.labels.rows - 1)};
        }

        // Calcule l'étiquette brute d'un pixel mosaïque depuis la carte réduite + repli sur la tuile couvrante la plus proche.
        std::uint16_t resolveFullPixelOwner(const TileGeometry& geometry,
                                            const std::vector<std::size_t>& activeTiles,
                                            const SmallMapView& smallMap,
                                            cv::Point fullPoint) {
            const std::uint16_t wanted = smallMap.labels.at<std::uint16_t>(toSmallMapPixel(smallMap, fullPoint));
            if (wanted < geometry.rects.size() && geometry.rects[wanted].contains(fullPoint))
                return wanted;
            return findNearestCoveringTile(geometry, activeTiles, fullPoint, wanted).value_or(NO_TILE);
        }

        // Propriétaire de chaque pixel du bloc lu sur la carte réduite ; un pixel que la tuile lue ne couvre pas
        // revient à la tuile couvrante la plus proche, compté dans `fallbackCount`.
        // NOLINTNEXTLINE(readability-function-size)
        void fillBlockOwnersFromSmallMap(const TileGeometry& geometry,
                                         const std::vector<std::size_t>& activeTiles,
                                         const SmallMapView& smallMap,
                                         const cv::Rect& blockRect,
                                         cv::Mat& blockOwners,
                                         std::int64_t& fallbackCount) {
            const cv::Mat& smallLabelMap = smallMap.labels;
            blockOwners.create(blockRect.size(), CV_16U);
            std::vector<int> smallXs(static_cast<std::size_t>(blockRect.width));
            const int maxSmallX = smallLabelMap.cols - 1;
            const int maxSmallY = smallLabelMap.rows - 1;
            for (int x = 0; x < blockRect.width; ++x) {
                smallXs[static_cast<std::size_t>(x)] =
                    std::clamp(static_cast<int>((blockRect.x + x) * smallMap.scale) - smallMap.origin.x, 0, maxSmallX);
            }

            if (activeTiles.size() == 1) {
                const auto onlyTile = static_cast<std::uint16_t>(activeTiles.front());
                blockOwners.setTo(onlyTile);
                for (int y = 0; y < blockRect.height; ++y) {
                    const int smallY = std::clamp(
                        static_cast<int>((blockRect.y + y) * smallMap.scale) - smallMap.origin.y, 0, maxSmallY);
                    const auto* smallRow = smallLabelMap.ptr<std::uint16_t>(smallY);
                    for (int x = 0; x < blockRect.width; ++x) {
                        if (smallRow[smallXs[static_cast<std::size_t>(x)]] != onlyTile) ++fallbackCount;
                    }
                }
                return;
            }

            for (int y = 0; y < blockRect.height; ++y) {
                const int fullY = blockRect.y + y;
                const int smallY = std::clamp(static_cast<int>(fullY * smallMap.scale) - smallMap.origin.y, 0, maxSmallY);
                const auto* smallRow = smallLabelMap.ptr<std::uint16_t>(smallY);
                auto* ownerRow = blockOwners.ptr<std::uint16_t>(y);
                for (int x = 0; x < blockRect.width; ++x) {
                    const int fullX = blockRect.x + x;
                    const std::uint16_t wanted = smallRow[smallXs[static_cast<std::size_t>(x)]];
                    if (wanted < geometry.rects.size() && geometry.rects[wanted].contains(cv::Point(fullX, fullY))) {
                        ownerRow[x] = wanted;
                    } else {
                        const auto fallback = findNearestCoveringTile(geometry, activeTiles, {fullX, fullY}, wanted);
                        ownerRow[x] = fallback.value_or(NO_TILE);
                        if (fallback) ++fallbackCount;
                    }
                }
            }
        }

        // NOLINTNEXTLINE(readability-function-size)
        void applyRefinedCutsToBlock(const std::vector<RefinedPairCut>& refinedCuts,
                                     const std::vector<std::size_t>& cutIndices,
                                     const cv::Rect& blockRect,
                                     cv::Mat& blockOwners) {
            const int blockYEnd = blockRect.br().y;
            const int blockXEnd = blockRect.br().x;
            for (std::size_t cutIndex : cutIndices) {
                const RefinedPairCut& cut = refinedCuts[cutIndex];
                if ((cut.region & blockRect).empty() || cut.spans.empty()) continue;
                auto it = std::lower_bound(
                    cut.spans.begin(), cut.spans.end(), blockRect.y,
                    [](const RefinedRowSpan& span, int targetY) { return span.y < targetY; });
                for (; it != cut.spans.end(); ++it) {
                    const RefinedRowSpan& span = *it;
                    if (span.y >= blockYEnd) break;
                    const int x0 = std::max(span.xBegin, blockRect.x);
                    const int x1 = std::min(span.xEnd, blockXEnd);
                    if (x0 >= x1) continue;
                    auto* ownerRow = blockOwners.ptr<std::uint16_t>(span.y - blockRect.y);
                    for (int x = x0; x < x1; ++x) {
                        std::uint16_t& cell = ownerRow[x - blockRect.x];
                        if (cell == cut.tileIndexA || cell == cut.tileIndexB) cell = span.tileIndex;
                    }
                }
            }
        }

        void appendContoursToTerritory(const cv::Mat& tileMask,
                                       const cv::Point& origin,
                                       DataNs::TileTerritory& territory) {
            std::vector<std::vector<cv::Point>> contours;
            std::vector<cv::Vec4i> hierarchy;
            cv::findContours(tileMask, contours, hierarchy, cv::RETR_CCOMP, cv::CHAIN_APPROX_SIMPLE, origin);
            for (std::size_t contourIndex = 0; contourIndex < contours.size(); ++contourIndex) {
                if (hierarchy[contourIndex][3] >= 0) continue;
                std::vector<std::vector<cv::Point>> holes;
                for (int holeIndex = hierarchy[contourIndex][2]; holeIndex >= 0; holeIndex = hierarchy[holeIndex][0])
                    holes.push_back(contours[holeIndex]);
                territory.polygons.push_back(contours[contourIndex]);
                territory.holes.push_back(std::move(holes));
            }
        }

        // Division entière arrondie vers le bas : un rectangle à coordonnées négatives tombe dans la bonne cellule.
        int floorDivide(int value, int divisor) {
            int quotient = value / divisor;
            if (value % divisor != 0 && (value < 0) != (divisor < 0)) --quotient;
            return quotient;
        }

        // Indexe chaque rectangle dans les cellules de taille BLOCK_SIZE qu'il chevauche.
        template <typename MapType>
        void indexRectIntoBlocks(const cv::Rect& rect, std::size_t itemIndex, MapType& blockMap) {
            if (rect.width <= 0 || rect.height <= 0) return;
            const int bx0 = floorDivide(rect.x, DataNs::BLOCK_SIZE);
            const int bx1 = floorDivide(rect.x + rect.width - 1, DataNs::BLOCK_SIZE);
            const int by0 = floorDivide(rect.y, DataNs::BLOCK_SIZE);
            const int by1 = floorDivide(rect.y + rect.height - 1, DataNs::BLOCK_SIZE);
            for (int by = by0; by <= by1; ++by)
                for (int bx = bx0; bx <= bx1; ++bx) blockMap[{by, bx}].push_back(itemIndex);
        }

        cv::Rect computeBlockBounds(const BlockKey& key,
                                    const std::vector<std::size_t>& activeTiles,
                                    const std::vector<cv::Rect>& tileRects) {
            const cv::Rect gridCell(key.second * DataNs::BLOCK_SIZE, key.first * DataNs::BLOCK_SIZE,
                                    DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE);
            cv::Rect unionRect;
            for (std::size_t tileIndex : activeTiles) {
                const cv::Rect part = tileRects[tileIndex] & gridCell;
                if (!part.empty()) unionRect = unionRect.empty() ? part : (unionRect | part);
            }
            return unionRect;
        }

        // Convertit une image RGB/Gris/RGBA en 3 canaux RGB pour cost_map.
        cv::Mat toThreeChannelsRgb(const cv::Mat& image) {
            if (image.channels() == 3) return image;
            cv::Mat rgb;
            if (image.channels() == 4) {
                cv::cvtColor(image, rgb, cv::COLOR_RGBA2RGB);
                return rgb;
            }
            if (image.channels() == 2) {
                std::vector<cv::Mat> channels;
                cv::split(image, channels);
                cv::cvtColor(channels[0], rgb, cv::COLOR_GRAY2RGB);
                return rgb;
            }
            cv::cvtColor(image, rgb, cv::COLOR_GRAY2RGB);
            return rgb;
        }

        // Même mise à l'échelle que le chargement réduit (toUnsigned16Bit) : flottants 0–1 et 16 bits signés passent
        // en 16 bits non signés, pour être comparables aux tuiles entières et recevoir la même correction.
        cv::Mat toCorrectableDepth(const cv::Mat& rgb) {
            if (rgb.depth() == CV_8U || rgb.depth() == CV_16U) return rgb;
            cv::Mat unsigned16;
            rgb.convertTo(unsigned16, CV_16UC3, rgb.depth() == CV_16S ? SCALE_16S_TO_16U : MAX_16BIT_VALUE);
            return unsigned16;
        }

        struct TileRegionReadRequest {
            std::string sourcePath;
            std::string pyramidPath;
            cv::Rect regionInTile;
            cv::Size fullTileSize;
            EffectiveCorrection correction;
        };

        cv::Mat readCorrectedFullResRegion(const TileRegionReadRequest& request) {
            cv::Mat raw;
            std::string error;
            const std::filesystem::path sourcePath = IONs::pathFromUtf8(request.sourcePath);
            const std::filesystem::path pyramidPath = IONs::pathFromUtf8(request.pyramidPath);
            // Sans cache, le niveau 0 est la source. Avec un cache, c'est le lecteur qui constate la mise en page :
            // niveau 0 dans la source pour un cache réduit seul, dans le cache pour un cache complet. Supposer
            // « niveau 0 dans le cache » ferait lire un cache réduit seul à la mauvaise échelle, sans erreur.
            const IONs::TilePixelReaderClass reader = request.pyramidPath.empty()
                                                          ? IONs::TilePixelReaderClass(sourcePath, pyramidPath, true)
                                                          : IONs::TilePixelReaderClass(sourcePath, pyramidPath);
            if (!reader.readRegion(0, request.regionInTile, raw, error)) {
                const cv::Mat full = IONs::readImage(IONs::pathFromUtf8(request.sourcePath), cv::IMREAD_UNCHANGED);
                // Une source remplacée depuis la coupe peut être plus petite : la couture garde alors son tracé réduit.
                if (full.empty() || (cv::Rect(0, 0, full.cols, full.rows) & request.regionInTile) != request.regionInTile)
                    return {};
                raw = full(request.regionInTile).clone();
                if (raw.channels() == 3) cv::cvtColor(raw, raw, cv::COLOR_BGR2RGB);
                if (raw.channels() == 4) cv::cvtColor(raw, raw, cv::COLOR_BGRA2RGB);
            }
            if (raw.empty()) return {};
            cv::Mat rgb = toCorrectableDepth(toThreeChannelsRgb(raw));
            if (request.correction.gain == 1.0 && request.correction.fieldStrength == 0.0 && rgb.depth() == CV_16U)
                return rgb;
            const BrightnessEqualizationNs::RegionInTile placement{request.regionInTile.tl(), request.fullTileSize};
            return BrightnessEqualizationNs::OutputClass::correctRegion(rgb, placement, request.correction.gain,
                                                                        request.correction.fieldStrength);
        }

        struct SeamBoundaryInfo {
            bool found = false;
            int minX = 0;
            int maxX = 0;
            int minY = 0;
            int maxY = 0;
        };

        // Repère la boîte des transitions (A, B) dans la grille réduite, en coordonnées solveur de `overlap`.
        // NOLINTNEXTLINE(readability-function-size)
        SeamBoundaryInfo findCoarseBoundarySmall(const SmallMapView& smallMap,
                                                 const cv::Rect& overlap,
                                                 std::uint16_t tileA,
                                                 std::uint16_t tileB, // NOLINT(bugprone-easily-swappable-parameters)
                                                 bool transpose) {
            const cv::Mat& smallLabelMap = smallMap.labels;
            const cv::Point first = toSmallMapPixel(smallMap, overlap.tl());
            const cv::Point last = toSmallMapPixel(smallMap, overlap.br() - cv::Point(1, 1));
            const int sx0 = first.x;
            const int sx1 = last.x;
            const int sy0 = first.y;
            const int sy1 = last.y;
            SeamBoundaryInfo info;
            info.minX = std::numeric_limits<int>::max();
            info.minY = std::numeric_limits<int>::max();
            for (int sy = sy0; sy <= sy1; ++sy) {
                const auto* row = smallLabelMap.ptr<std::uint16_t>(sy);
                for (int sx = sx0; sx <= sx1; ++sx) {
                    const std::uint16_t label = row[sx];
                    if (label != tileA && label != tileB) continue;
                    const std::uint16_t other = (label == tileA) ? tileB : tileA;
                    const bool touchesOther =
                        (sx + 1 <= sx1 && row[sx + 1] == other) ||
                        (sy + 1 <= sy1 && smallLabelMap.at<std::uint16_t>(sy + 1, sx) == other);
                    if (!touchesOther) continue;
                    // Coordonnées dans la grille réduite entière (origine rajoutée), comme le reste du raffinement.
                    const int gx = sx + smallMap.origin.x;
                    const int gy = sy + smallMap.origin.y;
                    const int cx = transpose ? gy : gx;
                    const int cy = transpose ? gx : gy;
                    info.found = true;
                    info.minX = std::min(info.minX, cx);
                    info.maxX = std::max(info.maxX, cx);
                    info.minY = std::min(info.minY, cy);
                    info.maxY = std::max(info.maxY, cy);
                }
            }
            return info;
        }

        cv::Point solverToMosaic(const cv::Rect& overlap, int sx, int sy, bool transpose) {
            return transpose ? cv::Point(overlap.x + sy, overlap.y + sx)
                             : cv::Point(overlap.x + sx, overlap.y + sy);
        }

        // NOLINTNEXTLINE(readability-function-size)
        cv::Rect buildSeamBoxInSolverCoords(const SeamBoundaryInfo& smallInfo,
                                            const cv::Rect& overlap,
                                            double gridScale, // NOLINT(bugprone-easily-swappable-parameters)
                                            int corridorRadius,
                                            bool transpose) {
            const int solverW = transpose ? overlap.height : overlap.width;
            const int solverH = transpose ? overlap.width : overlap.height;
            const int originSmallX = static_cast<int>((transpose ? overlap.y : overlap.x) * gridScale);
            const int originSmallY = static_cast<int>((transpose ? overlap.x : overlap.y) * gridScale);
            const int pad = corridorRadius + REFINEMENT_SOBEL_MARGIN;
            const int fullX0 = static_cast<int>(std::floor((smallInfo.minX - originSmallX) / gridScale)) - pad;
            const int fullX1 = static_cast<int>(std::ceil((smallInfo.maxX - originSmallX + 2) / gridScale)) + pad;
            const int fullY0 = static_cast<int>(std::floor((smallInfo.minY - originSmallY) / gridScale)) - pad;
            const int fullY1 = static_cast<int>(std::ceil((smallInfo.maxY - originSmallY + 2) / gridScale)) + pad;
            const cv::Rect box(fullX0, fullY0, fullX1 - fullX0, fullY1 - fullY0);
            return box & cv::Rect(0, 0, solverW, solverH);
        }

        // NOLINTNEXTLINE(readability-function-size)
        cv::Mat buildCoarseOwnersInBox(const TileGeometry& geometry,
                                       const std::vector<std::size_t>& coveringTiles,
                                       const SmallMapView& smallMap,
                                       const cv::Rect& overlap,
                                       const cv::Rect& seamBox,
                                       bool transpose) {
            cv::Mat coarse(seamBox.size(), CV_16U, cv::Scalar(NO_TILE));
            for (int y = 0; y < seamBox.height; ++y) {
                auto* row = coarse.ptr<std::uint16_t>(y);
                for (int x = 0; x < seamBox.width; ++x) {
                    const cv::Point mosaicPt = solverToMosaic(overlap, seamBox.x + x, seamBox.y + y, transpose);
                    row[x] = resolveFullPixelOwner(geometry, coveringTiles, smallMap, mosaicPt);
                }
            }
            return coarse;
        }

        struct BoundarySpan {
            bool valid = false;
            int yStart = 0;
            int yEnd = 0;
            int xStart = 0;
            int xEnd = 0;
            std::vector<cv::Point> boundaryPoints;
        };

        // NOLINTNEXTLINE(readability-function-size)
        BoundarySpan extractCoarseBoundaryPoints(const cv::Mat& coarse, std::uint16_t tileA, std::uint16_t tileB) {
            BoundarySpan span;
            span.yStart = coarse.rows;
            span.yEnd = -1;
            for (int y = 0; y < coarse.rows; ++y) {
                const auto* row = coarse.ptr<std::uint16_t>(y);
                for (int x = 0; x < coarse.cols; ++x) {
                    const std::uint16_t cur = row[x];
                    if (cur != tileA && cur != tileB) continue;
                    const std::uint16_t other = (cur == tileA) ? tileB : tileA;
                    const bool isEdge = (x + 1 < coarse.cols && row[x + 1] == other) ||
                                        (x > 0 && row[x - 1] == other) ||
                                        (y + 1 < coarse.rows && coarse.at<std::uint16_t>(y + 1, x) == other) ||
                                        (y > 0 && coarse.at<std::uint16_t>(y - 1, x) == other);
                    if (!isEdge) continue;
                    span.boundaryPoints.emplace_back(x, y);
                    if (y < span.yStart) { span.yStart = y; span.xStart = x; }
                    if (y > span.yEnd) { span.yEnd = y; span.xEnd = x; }
                }
            }
            span.valid = span.yEnd > span.yStart && !span.boundaryPoints.empty();
            return span;
        }

        // NOLINTNEXTLINE(readability-function-size)
        cv::Mat buildRefinementCorridor(const BoundarySpan& span,
                                        const cv::Mat& coarse,
                                        std::uint16_t tileA,
                                        std::uint16_t tileB, // NOLINT(bugprone-easily-swappable-parameters)
                                        int corridorRadius) {
            const int rows = span.yEnd - span.yStart + 1;
            std::vector<cv::Point> shifted;
            shifted.reserve(span.boundaryPoints.size());
            for (const cv::Point& pt : span.boundaryPoints)
                shifted.emplace_back(pt.x, pt.y - span.yStart);
            // Même dilatation carrée que DynamicProgrammingDijkstraNs::buildCorridorMask, mais chaque rayon est borné par
            // la dimension du couloir : au-delà, le noyau ne change rien, et à très petite échelle (rayon de 4 / échelle)
            // il pèserait plusieurs gigaoctets.
            cv::Mat seeds = cv::Mat::zeros(rows, coarse.cols, CV_8U);
            for (const cv::Point& pt : shifted) seeds.at<uchar>(pt) = 1;
            const int radiusX = std::min(corridorRadius, coarse.cols);
            const int radiusY = std::min(corridorRadius, rows);
            cv::Mat mask;
            cv::dilate(seeds, mask, cv::Mat::ones(2 * radiusY + 1, 2 * radiusX + 1, CV_8U));
            for (int y = 0; y < rows; ++y) {
                const auto* coarseRow = coarse.ptr<std::uint16_t>(span.yStart + y);
                auto* maskRow = mask.ptr<uchar>(y);
                for (int x = 0; x < coarse.cols; ++x) {
                    if (coarseRow[x] != tileA && coarseRow[x] != tileB) maskRow[x] = 0;
                }
            }
            for (const cv::Point& pt : shifted) mask.at<uchar>(pt) = 1;
            return mask;
        }

        cv::Rect solverBoxToMosaicRect(const cv::Rect& overlap, const cv::Rect& solverBox, bool transpose) {
            if (!transpose)
                return cv::Rect(overlap.x + solverBox.x, overlap.y + solverBox.y, solverBox.width, solverBox.height);
            return cv::Rect(overlap.x + solverBox.y, overlap.y + solverBox.x, solverBox.height, solverBox.width);
        }

        // Classe chaque pixel du couloir en SIDE_A ou SIDE_B par propagation 4-connexe depuis l'extérieur,
        // bloquée par le chemin 8-connexe `refinedPath`.
        // NOLINTNEXTLINE(readability-function-size,bugprone-easily-swappable-parameters)
        cv::Mat partitionCorridorWithPath(const cv::Mat& coarseSlice,
                                          const cv::Mat& corridorMask,
                                          const std::vector<cv::Point>& refinedPath,
                                          const cv::Rect& overlap,
                                          const cv::Rect& solveSolverRect,
                                          const TileGeometry& geometry,
                                          std::uint16_t tileA,
                                          std::uint16_t tileB,
                                          bool transpose) {
            cv::Mat sideMap(coarseSlice.size(), CV_8U, cv::Scalar(SIDE_UNCHANGED));
            std::queue<cv::Point> queue;
            for (int y = 0; y < coarseSlice.rows; ++y) {
                const auto* coarseRow = coarseSlice.ptr<std::uint16_t>(y);
                const auto* maskRow = corridorMask.ptr<uchar>(y);
                auto* sideRow = sideMap.ptr<uchar>(y);
                for (int x = 0; x < coarseSlice.cols; ++x) {
                    if (coarseRow[x] != tileA && coarseRow[x] != tileB) continue;
                    if (maskRow[x] == 0) {
                        sideRow[x] = (coarseRow[x] == tileA) ? SIDE_A : SIDE_B;
                        queue.emplace(x, y);
                    } else {
                        sideRow[x] = SIDE_UNDECIDED;
                    }
                }
            }
            for (const cv::Point& pt : refinedPath) sideMap.at<uchar>(pt) = SIDE_BARRIER_A;

            const auto seedEdgeIfOutsideOverlap = [&](int x, int y, int dx, int dy) {
                if (sideMap.at<uchar>(y, x) != SIDE_UNDECIDED) return;
                const cv::Point outsideMosaic =
                    solverToMosaic(overlap, solveSolverRect.x + x + dx, solveSolverRect.y + y + dy, transpose);
                const bool inA = geometry.rects[tileA].contains(outsideMosaic);
                const bool inB = geometry.rects[tileB].contains(outsideMosaic);
                if (inA && !inB) { sideMap.at<uchar>(y, x) = SIDE_A; queue.emplace(x, y); }
                else if (inB && !inA) { sideMap.at<uchar>(y, x) = SIDE_B; queue.emplace(x, y); }
            };
            for (int y = 0; y < sideMap.rows; ++y) {
                seedEdgeIfOutsideOverlap(0, y, -1, 0);
                seedEdgeIfOutsideOverlap(sideMap.cols - 1, y, 1, 0);
            }
            for (int x = 0; x < sideMap.cols; ++x) {
                seedEdgeIfOutsideOverlap(x, 0, 0, -1);
                seedEdgeIfOutsideOverlap(x, sideMap.rows - 1, 0, 1);
            }

            constexpr std::array<std::array<int, 2>, 4> DIRS{{{1, 0}, {-1, 0}, {0, 1}, {0, -1}}};
            while (!queue.empty()) {
                const cv::Point cur = queue.front();
                queue.pop();
                const std::uint8_t label = sideMap.at<uchar>(cur);
                for (const auto& dir : DIRS) {
                    const int nx = cur.x + dir[0];
                    const int ny = cur.y + dir[1];
                    if (nx < 0 || nx >= sideMap.cols || ny < 0 || ny >= sideMap.rows) continue;
                    if (sideMap.at<uchar>(ny, nx) == SIDE_UNDECIDED) {
                        sideMap.at<uchar>(ny, nx) = label;
                        queue.emplace(nx, ny);
                    }
                }
            }
            for (int y = 0; y < sideMap.rows; ++y) {
                const auto* coarseRow = coarseSlice.ptr<std::uint16_t>(y);
                auto* sideRow = sideMap.ptr<uchar>(y);
                for (int x = 0; x < sideMap.cols; ++x) {
                    if (sideRow[x] == SIDE_BARRIER_A) sideRow[x] = SIDE_A;
                    else if (sideRow[x] == SIDE_UNDECIDED) sideRow[x] = (coarseRow[x] == tileA) ? SIDE_A : SIDE_B;
                }
            }
            return sideMap;
        }

        // NOLINTNEXTLINE(readability-function-size)
        RefinedPairCut encodeSideMapAsSpans(const cv::Mat& sideMapSolver,
                                           const cv::Rect& solveMosaicRect,
                                           std::uint16_t tileA,
                                           std::uint16_t tileB,
                                           bool transpose) {
            RefinedPairCut cut;
            cut.tileIndexA = tileA;
            cut.tileIndexB = tileB;
            cut.region = solveMosaicRect;
            cv::Mat sideMosaic = sideMapSolver;
            if (transpose) cv::transpose(sideMapSolver, sideMosaic);
            for (int y = 0; y < sideMosaic.rows; ++y) {
                const auto* row = sideMosaic.ptr<uchar>(y);
                int x = 0;
                while (x < sideMosaic.cols) {
                    if (row[x] != SIDE_A && row[x] != SIDE_B) { ++x; continue; }
                    const std::uint8_t val = row[x];
                    const int xBegin = x;
                    while (x < sideMosaic.cols && row[x] == val) ++x;
                    cut.spans.push_back({solveMosaicRect.y + y, solveMosaicRect.x + xBegin,
                                         solveMosaicRect.x + x, (val == SIDE_A) ? tileA : tileB});
                }
            }
            return cut;
        }

        // Issue du raffinement d'une paire. Ni coupe ni cause : les deux tuiles n'ont pas de couture commune sur la
        // grille réduite, rien à affiner. Une cause sans coupe : la couture existe mais garde son tracé réduit.
        struct PairRefinement {
            std::optional<RefinedPairCut> cut;
            std::string skipReason;
        };

        PairRefinement skipPair(std::string reason) {
            return {std::nullopt, std::move(reason)};
        }

        // NOLINTNEXTLINE(readability-function-size)
        PairRefinement refineOnePair(const SeamRefineRequest& request,
                                     const TileGeometry& geometry,
                                     const TileSourceOptions& sourceOptions,
                                     std::size_t indexA,
                                     std::size_t indexB) {
            const cv::Rect overlap = geometry.rects[indexA] & geometry.rects[indexB];
            if (overlap.empty()) return {};

            const cv::Point2f delta = geometry.centers[indexB] - geometry.centers[indexA];
            const bool transpose = std::abs(delta.y) > std::abs(delta.x);
            const auto tileA = static_cast<std::uint16_t>(indexA);
            const auto tileB = static_cast<std::uint16_t>(indexB);
            const SmallMapView smallMap{request.smallLabelMap, request.smallOrigin, request.gridScale};
            const SeamBoundaryInfo smallInfo = findCoarseBoundarySmall(smallMap, overlap, tileA, tileB, transpose);
            if (!smallInfo.found) return {};

            const int corridorRadius = std::max(4, cvRound(REFINEMENT_HALF_WIDTH_SMALL / request.gridScale));
            const cv::Rect seamBox = buildSeamBoxInSolverCoords(smallInfo, overlap, request.gridScale, corridorRadius, transpose);
            if (seamBox.empty()) return {};
            // Aire en 64 bits : cv::Rect::area() déborde au-delà de 2^31 pixels.
            const std::int64_t seamBoxArea = static_cast<std::int64_t>(seamBox.width) * seamBox.height;
            if (seamBoxArea > MAX_REFINEMENT_PIXELS)
                return skipPair("seam box of " + std::to_string(seamBoxArea) + " pixels exceeds the limit of " +
                                std::to_string(MAX_REFINEMENT_PIXELS));

            const cv::Rect seamMosaicRect = solverBoxToMosaicRect(overlap, seamBox, transpose);
            std::vector<std::size_t> coveringTiles;
            for (std::size_t i = 0; i < geometry.rects.size(); ++i)
                if (!(geometry.rects[i] & seamMosaicRect).empty()) coveringTiles.push_back(i);

            const cv::Mat coarse = buildCoarseOwnersInBox(geometry, coveringTiles, smallMap, overlap, seamBox, transpose);
            const BoundarySpan span = extractCoarseBoundaryPoints(coarse, tileA, tileB);
            if (!span.valid) return {};   // couture d'une seule ligne : pas d'escalier à lisser

            const cv::Rect solveSolverRect(seamBox.x, seamBox.y + span.yStart, seamBox.width, span.yEnd - span.yStart + 1);
            const cv::Rect solveMosaicRect = solverBoxToMosaicRect(overlap, solveSolverRect, transpose);
            const cv::Mat corridorMask = buildRefinementCorridor(span, coarse, tileA, tileB, corridorRadius);

            const std::string pyrA = indexA < sourceOptions.pyramidPaths.size() ? sourceOptions.pyramidPaths[indexA] : std::string{};
            const std::string pyrB = indexB < sourceOptions.pyramidPaths.size() ? sourceOptions.pyramidPaths[indexB] : std::string{};
            cv::Mat imgA = readCorrectedFullResRegion({request.tilePaths[indexA], pyrA,
                                                       cv::Rect(solveMosaicRect.tl() - geometry.rects[indexA].tl(), solveMosaicRect.size()),
                                                       geometry.rects[indexA].size(), getCorrection(sourceOptions, indexA)});
            cv::Mat imgB = readCorrectedFullResRegion({request.tilePaths[indexB], pyrB,
                                                       cv::Rect(solveMosaicRect.tl() - geometry.rects[indexB].tl(), solveMosaicRect.size()),
                                                       geometry.rects[indexB].size(), getCorrection(sourceOptions, indexB)});
            if (imgA.empty() || imgB.empty() || imgA.size() != imgB.size())
                return skipPair("cannot read the full-resolution overlap of both tiles");
            if (transpose) { cv::transpose(imgA, imgA); cv::transpose(imgB, imgB); }

            DynamicProgrammingDijkstraNs::CostMapParameters parameters;
            parameters.firstImageOnLowSide = transpose ? delta.y >= 0.0F : delta.x >= 0.0F;
            const auto costMaps = DynamicProgrammingDijkstraNs::computeCostMaps(imgA, imgB, parameters);
            imgA.release();
            imgB.release();

            const cv::Point startPt(span.xStart, 0);
            const cv::Point goalPt(span.xEnd, solveSolverRect.height - 1);
            const cv::Point* startPtr = (span.yStart > 0) ? &startPt : nullptr;
            const cv::Point* goalPtr = (span.yEnd < seamBox.height - 1) ? &goalPt : nullptr;
            try {
                const DynamicProgrammingDijkstraNs::PathResult pathRes =
                    DynamicProgrammingDijkstraNs::findDijkstraPath(costMaps.treated, startPtr, goalPtr, corridorMask);
                if (pathRes.path.empty()) return skipPair("no path found in the refinement corridor");
                const cv::Mat coarseSlice = coarse(cv::Rect(0, span.yStart, seamBox.width, solveSolverRect.height));
                const cv::Mat sideMap = partitionCorridorWithPath(coarseSlice, corridorMask, pathRes.path, overlap,
                                                                  solveSolverRect, geometry, tileA, tileB, transpose);
                return {encodeSideMapAsSpans(sideMap, solveMosaicRect, tileA, tileB, transpose), {}};
            } catch (const std::exception& exception) {
                return skipPair(std::string("refinement failed: ") + exception.what());
            }
        }

        // Destination des issues de raffinement : les coupes retenues et le bilan.
        struct RefinementSink {
            std::vector<RefinedPairCut>& cuts;
            SeamRefinementReport& report;
        };

        // Range l'issue d'une paire dans `sink` ; `tileIndices` sont les indices publiés des deux tuiles.
        void recordPairRefinement(PairRefinement&& refinement, std::pair<int, int> tileIndices, const RefinementSink& sink) {
            if (refinement.cut) {
                sink.cuts.push_back(std::move(*refinement.cut));
                ++sink.report.refinedSeamCount;
            } else if (!refinement.skipReason.empty()) {
                sink.report.skippedSeams.push_back(
                    {tileIndices.first, tileIndices.second, std::move(refinement.skipReason)});
            }
        }

        // Index spatial en grille uniforme : chaque rectangle est inscrit dans les cases qu'il touche, de sorte
        // qu'un voisin possible se trouve en lisant ces seules cases au lieu de tester toutes les tuiles.
        constexpr int CELL_KEY_SHIFT_BITS = 32;   // ligne de case dans les 32 bits hauts de la clé, colonne dans les bas

        class RectGridIndexClass {
            public:
                explicit RectGridIndexClass(const std::vector<cv::Rect>& rects) : rects(rects) {
                    int maxSide = 1;
                    for (const cv::Rect& r : rects) maxSide = std::max({maxSide, r.width, r.height});
                    cellSize = maxSide;
                    for (std::size_t i = 0; i < rects.size(); ++i) {
                        if (rects[i].empty()) continue;
                        forEachCell(rects[i], [&](long long key) { cells[key].push_back(i); });
                    }
                }

                // Appelle `visit(j)` pour chaque rectangle non vide qui coupe `rects[index]`.
                template <typename Visitor>
                void forEachIntersecting(std::size_t index, Visitor visit) const {
                    if (rects[index].empty()) return;
                    forEachCell(rects[index], [&](long long key) {
                        const auto found = cells.find(key);
                        if (found == cells.end()) return;
                        for (std::size_t other : found->second)
                            if (other != index && !(rects[index] & rects[other]).empty()) visit(other);
                    });
                }

            private:
                template <typename Action>
                void forEachCell(const cv::Rect& r, Action action) const {
                    const int x0 = floorDiv(r.x), x1 = floorDiv(r.x + r.width - 1);
                    const int y0 = floorDiv(r.y), y1 = floorDiv(r.y + r.height - 1);
                    for (int cy = y0; cy <= y1; ++cy)
                        for (int cx = x0; cx <= x1; ++cx)
                            action((static_cast<long long>(cy) << CELL_KEY_SHIFT_BITS) ^ static_cast<unsigned int>(cx));
                }
                int floorDiv(int value) const {
                    return value >= 0 ? value / cellSize : -((-value + cellSize - 1) / cellSize);
                }

                const std::vector<cv::Rect>& rects;
                int cellSize = 1;
                std::unordered_map<long long, std::vector<std::size_t>> cells;
        };

        // Groupe les tuiles en composantes connexes d'après leurs rectangles pleine résolution et réduits.
        // Deux tuiles sont voisines si l'un des deux jeux de rectangles se coupe ; les composantes sortent dans
        // l'ordre de leur plus petit indice, chacune triée.
        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
        std::vector<std::vector<std::size_t>> findConnectedComponents(const std::vector<cv::Rect>& fullRects,
                                                                      const std::vector<cv::Rect>& smallRects) {
            const std::size_t count = fullRects.size();
            const RectGridIndexClass fullIndex(fullRects);
            const RectGridIndexClass smallIndex(smallRects);
            std::vector<bool> visited(count, false);
            std::vector<std::vector<std::size_t>> components;
            for (std::size_t start = 0; start < count; ++start) {
                if (visited[start]) continue;
                std::vector<std::size_t> component;
                std::queue<std::size_t> q;
                visited[start] = true;
                q.push(start);
                const auto enqueue = [&](std::size_t next) {
                    if (visited[next]) return;
                    visited[next] = true;
                    q.push(next);
                };
                while (!q.empty()) {
                    const std::size_t cur = q.front();
                    q.pop();
                    component.push_back(cur);
                    fullIndex.forEachIntersecting(cur, enqueue);
                    smallIndex.forEachIntersecting(cur, enqueue);
                }
                std::sort(component.begin(), component.end());
                components.push_back(std::move(component));
            }
            return components;
        }

        void shiftTerritory(DataNs::TileTerritory& territory, const cv::Point& offset) {
            if (offset.x == 0 && offset.y == 0) return;
            for (std::size_t p = 0; p < territory.polygons.size(); ++p) {
                for (cv::Point& pt : territory.polygons[p]) pt += offset;
                for (auto& hole : territory.holes[p])
                    for (cv::Point& pt : hole) pt += offset;
            }
        }

        cv::Mat drawTerritoryMask(const DataNs::TileTerritory& territory, const cv::Rect& box) {
            cv::Mat mask = cv::Mat::zeros(box.size(), CV_8U);
            const cv::Point offset(-box.x, -box.y);
            for (std::size_t polygonIndex = 0; polygonIndex < territory.polygons.size(); ++polygonIndex) {
                const std::vector<cv::Point>& polygon = territory.polygons[polygonIndex];
                cv::drawContours(mask, std::vector<std::vector<cv::Point>>{polygon}, -1, cv::Scalar(MASK_FILLED),
                                 cv::FILLED, cv::LINE_8, cv::noArray(), INT_MAX, offset);
                for (const std::vector<cv::Point>& hole : territory.holes[polygonIndex]) {
                    const std::vector<std::vector<cv::Point>> holeContours{hole};
                    cv::drawContours(mask, holeContours, -1, cv::Scalar(MASK_EMPTY), cv::FILLED, cv::LINE_8,
                                     cv::noArray(), INT_MAX, offset);
                    cv::drawContours(mask, holeContours, -1, cv::Scalar(MASK_FILLED), CONTOUR_THICKNESS, cv::LINE_8,
                                     cv::noArray(), INT_MAX, offset);
                }
            }
            return mask;
        }

        // Propriétaires d'une cellule de la grille DataNs::BLOCK_SIZE : remplit `owners` sur le rectangle renvoyé (la
        // cellule restreinte aux tuiles qui la touchent) et ajoute ses pixels de repli à `fallbackCount`.
        using CellOwnerFunction =
            std::function<cv::Rect(const BlockKey&, const std::vector<std::size_t>&, cv::Mat&, std::int64_t&)>;

        // Ce qu'il faut pour vectoriser les territoires tuile par tuile.
        struct TerritoryExtraction {
            const std::vector<cv::Rect>& tileRects;   // rectangles des tuiles, dans le repère des cellules
            const BlockTileIndexMap& blockTiles;      // tuiles de chaque cellule, en ordre croissant
            CellOwnerFunction computeCellOwners;
            cv::Point origin;                         // ajouté aux contours pour revenir au repère de la mosaïque
            std::function<DataNs::TileTerritory&(std::size_t)> territoryOf;
        };

        // Recopie dans `tileMask` (repère de la tuile) les pixels de chaque cellule que possède la tuile.
        // Renvoie les pixels de repli des cellules dont la tuile est la première : chaque cellule compte une fois.
        std::int64_t fillTileMaskFromCells(const TerritoryExtraction& extraction, std::size_t tileIndex,
                                           cv::Mat& tileMask) {
            const cv::Rect& tileRect = extraction.tileRects[tileIndex];
            std::int64_t fallback = 0;
            cv::Mat cellOwners;
            const int bx0 = floorDivide(tileRect.x, DataNs::BLOCK_SIZE);
            const int bx1 = floorDivide(tileRect.x + tileRect.width - 1, DataNs::BLOCK_SIZE);
            const int by0 = floorDivide(tileRect.y, DataNs::BLOCK_SIZE);
            const int by1 = floorDivide(tileRect.y + tileRect.height - 1, DataNs::BLOCK_SIZE);
            for (int by = by0; by <= by1; ++by) {
                for (int bx = bx0; bx <= bx1; ++bx) {
                    const auto cell = extraction.blockTiles.find({by, bx});
                    if (cell == extraction.blockTiles.end()) continue;
                    std::int64_t cellFallback = 0;
                    const cv::Rect cellRect = extraction.computeCellOwners(cell->first, cell->second, cellOwners, cellFallback);
                    if (cell->second.front() == tileIndex) fallback += cellFallback;
                    const cv::Rect part = cellRect & tileRect;
                    if (part.empty()) continue;
                    const cv::Mat owned = (cellOwners(part - cellRect.tl()) == static_cast<int>(tileIndex));
                    owned.copyTo(tileMask(part - tileRect.tl()));
                }
            }
            return fallback;
        }

        bool areSpansSortedByRow(const std::vector<RefinedRowSpan>& spans) {
            return std::is_sorted(spans.begin(), spans.end(),
                                  [](const RefinedRowSpan& left, const RefinedRowSpan& right) {
                                      return left.y < right.y;
                                  });
        }

        // Dimensionne le nombre de masques de territoire pleine résolution alloués simultanément selon la RAM libre.
        std::size_t chooseTerritoryExtractionWorkers(const std::vector<cv::Rect>& tileRects) {
            const std::size_t tileCount = tileRects.size();
            if (tileCount <= 1) return tileCount;
            std::uint64_t largestMaskBytes = 0;
            for (const cv::Rect& rect : tileRects) {
                if (rect.empty()) continue;
                const std::uint64_t pixels =
                    static_cast<std::uint64_t>(rect.width) * static_cast<std::uint64_t>(rect.height);
                largestMaskBytes = std::max(largestMaskBytes, pixels);
            }
            if (largestMaskBytes == 0) return 1;
            constexpr std::uint64_t MIB = std::uint64_t{1024} * std::uint64_t{1024};
            constexpr std::uint64_t DEFAULT_BUDGET = std::uint64_t{1024} * MIB;
            constexpr std::uint64_t CONTOUR_MEMORY_MULTIPLIER = std::uint64_t{2};
            const std::optional<std::uint64_t> available = MemoryNs::availableMemoryBytes();
            const std::uint64_t budget = available ? (*available / std::uint64_t{4}) : DEFAULT_BUDGET;
            const std::uint64_t bytesPerWorker = largestMaskBytes * CONTOUR_MEMORY_MULTIPLIER;
            const std::size_t hwThreads = static_cast<std::size_t>(std::max(1, cv::getNumThreads()));
            const std::size_t budgetWorkers =
                bytesPerWorker > 0 ? static_cast<std::size_t>(budget / bytesPerWorker) : hwThreads;
            return std::clamp<std::size_t>(budgetWorkers, 1, std::min(hwThreads, tileCount));
        }

        // Vectorise chaque territoire d'un seul tenant : un masque de la taille de la tuile est rempli cellule par
        // cellule, puis ses contours sont extraits. Un territoire a donc un polygone par région connexe, et non un par
        // cellule de 512 px. Les propriétaires d'une cellule ne dépendent que de la cellule : deux tuiles qui la
        // partagent la voient identique, et le pavage reste exact. Le parallélisme est borné par le budget RAM afin
        // que les masques pleine résolution simultanés restent dans la mémoire disponible.
        // NOLINTNEXTLINE(readability-function-size) -- Vectorisation parallèle bornée par tuile.
        std::int64_t extractTerritoriesByTile(const TerritoryExtraction& extraction) {
            const std::size_t tileCount = extraction.tileRects.size();
            const std::size_t workerCount = chooseTerritoryExtractionWorkers(extraction.tileRects);
            if (workerCount <= 1) {
                std::int64_t totalFallback = 0;
                for (std::size_t tileIndex = 0; tileIndex < tileCount; ++tileIndex) {
                    const cv::Rect& tileRect = extraction.tileRects[tileIndex];
                    if (tileRect.empty()) continue;
                    cv::Mat tileMask = cv::Mat::zeros(tileRect.size(), CV_8U);
                    totalFallback += fillTileMaskFromCells(extraction, tileIndex, tileMask);
                    appendContoursToTerritory(tileMask, tileRect.tl() + extraction.origin,
                                              extraction.territoryOf(tileIndex));
                }
                return totalFallback;
            }

            std::vector<std::int64_t> tileFallbacks(tileCount, 0);
            std::atomic<std::size_t> nextTile{0};
            cv::parallel_for_(
                cv::Range(0, static_cast<int>(workerCount)),
                [&](const cv::Range&) {
                    while (true) {
                        const std::size_t tileIndex = nextTile.fetch_add(1, std::memory_order_relaxed);
                        if (tileIndex >= tileCount) break;
                        const cv::Rect& tileRect = extraction.tileRects[tileIndex];
                        if (tileRect.empty()) continue;
                        cv::Mat tileMask = cv::Mat::zeros(tileRect.size(), CV_8U);
                        tileFallbacks[tileIndex] = fillTileMaskFromCells(extraction, tileIndex, tileMask);
                        appendContoursToTerritory(tileMask, tileRect.tl() + extraction.origin,
                                                  extraction.territoryOf(tileIndex));
                    }
                },
                static_cast<double>(workerCount));

            std::int64_t totalFallback = 0;
            for (std::int64_t value : tileFallbacks) totalFallback += value;
            return totalFallback;
        }

    }

    void GraphCutSeamFinderClass::setTileSourceOptions(TileSourceOptions options) {
        sourceOptions = std::move(options);
    }

    bool GraphCutSeamFinderClass::computeSeamline(const std::vector<std::string>& tilePaths,
                                                  const FullResolutionGeometry& fullResolution,
                                                  ReducedGrid& reducedGrid,
                                                  cv::Mat& smallLabelMap) {
        const std::vector<cv::Size>& tileSizes = fullResolution.tileSizes;
        const std::vector<cv::Point>& originalCorners = fullResolution.originalCorners;
        const double scale = reducedGrid.scale;
        const std::vector<cv::Point>& cornersSmall = reducedGrid.cornersSmall;
        std::vector<cv::UMat>& masksUmatSmall = reducedGrid.masksUmatSmall;

        errorMessage.clear();
        const std::size_t tileCount = tileSizes.size();
        if (tileCount == 0 || tileCount >= static_cast<std::size_t>(NO_TILE)) {
            errorMessage = "Tile count must be between 1 and " + std::to_string(NO_TILE - 1) +
                           ", got " + std::to_string(tileCount);
            return false;
        }
        if (tilePaths.size() != tileCount || masksUmatSmall.size() != tileCount ||
            originalCorners.size() != tileCount || cornersSmall.size() != tileCount) {
            errorMessage = "Tile paths, corners and masks must have one entry per tile size";
            return false;
        }

        ReducedTiles reducedTiles{tilePaths, sourceOptions, scale, cornersSmall, masksUmatSmall};
        if (!cutSeamsPairByPair(reducedTiles, errorMessage))
            return false;

        smallLabelMap = buildSmallLabelMap(reducedTiles);
        assignUnclaimedPixelsToNearestTile(smallLabelMap, reducedTiles);
        return true;
    }

    // NOLINTNEXTLINE(readability-function-size) -- Recense les paires qui se chevauchent et les raffine en parallèle.
    std::vector<RefinedPairCut> GraphCutSeamFinderClass::refineSeams(const SeamRefineRequest& request) {
        std::vector<RefinedPairCut> cuts;
        refinementReport = {};
        if (request.gridScale >= 1.0 || request.smallLabelMap.empty())
            return cuts;
        const cv::Mat map16 = ensureLabelMap16U(request.smallLabelMap);
        const std::vector<cv::Rect> tileRects =
            buildTileRects(request.fullResolution.originalCorners, request.fullResolution.tileSizes);
        const TileGeometry geometry = buildTileGeometry(tileRects);
        const SeamRefineRequest req16{request.tilePaths, request.fullResolution, map16, request.gridScale,
                                      request.smallOrigin};

        constexpr std::size_t PAIR_REFINEMENT_CHUNK_SIZE = 256;
        std::vector<std::pair<std::size_t, std::size_t>> pairChunk;
        pairChunk.reserve(PAIR_REFINEMENT_CHUNK_SIZE);
        const auto flushChunk = [&]() {
            if (pairChunk.empty()) return;
            std::vector<PairRefinement> chunkResults(pairChunk.size());
            if (pairChunk.size() == 1) {
                chunkResults[0] = refineOnePair(req16, geometry, sourceOptions, pairChunk[0].first, pairChunk[0].second);
            } else {
                cv::parallel_for_(cv::Range(0, static_cast<int>(pairChunk.size())), [&](const cv::Range& range) {
                    for (int i = range.start; i < range.end; ++i) {
                        const auto pairIndex = static_cast<std::size_t>(i);
                        chunkResults[pairIndex] = refineOnePair(req16, geometry, sourceOptions,
                                                                pairChunk[pairIndex].first, pairChunk[pairIndex].second);
                    }
                });
            }
            for (std::size_t i = 0; i < pairChunk.size(); ++i) {
                recordPairRefinement(std::move(chunkResults[i]),
                                     {static_cast<int>(pairChunk[i].first), static_cast<int>(pairChunk[i].second)},
                                     {cuts, refinementReport});
            }
            pairChunk.clear();
        };
        for (std::size_t indexA = 0; indexA + 1 < tileRects.size(); ++indexA) {
            for (std::size_t indexB = indexA + 1; indexB < tileRects.size(); ++indexB) {
                if ((tileRects[indexA] & tileRects[indexB]).empty()) continue;
                pairChunk.emplace_back(indexA, indexB);
                if (pairChunk.size() == PAIR_REFINEMENT_CHUNK_SIZE) flushChunk();
            }
        }
        flushChunk();
        return cuts;
    }

    // NOLINTNEXTLINE(readability-function-size)
    bool GraphCutSeamFinderClass::computeTerritories(const std::vector<std::string>& tilePaths,
                                                     const FullResolutionGeometry& fullResolution,
                                                     ReducedGrid& reducedGrid,
                                                     std::vector<DataNs::TileTerritory>& territories) {
        errorMessage.clear();
        territories.clear();
        fallbackPixelCount = 0;
        refinementReport = {};
        const std::size_t tileCount = fullResolution.tileSizes.size();
        if (tileCount == 0 || tileCount >= static_cast<std::size_t>(NO_TILE)) {
            errorMessage = "Tile count must be between 1 and " + std::to_string(NO_TILE - 1) +
                           ", got " + std::to_string(tileCount);
            return false;
        }
        if (tilePaths.size() != tileCount || reducedGrid.masksUmatSmall.size() != tileCount ||
            fullResolution.originalCorners.size() != tileCount || reducedGrid.cornersSmall.size() != tileCount) {
            errorMessage = "Tile paths, corners and masks must have one entry per tile size";
            return false;
        }

        // Tout se passe sur de l'état local (territoires, masques copiés) : l'état de l'appelant n'est modifié qu'à la
        // toute fin, une fois toutes les composantes réussies. Un échec laisse `territories` vide et les masques
        // de `reducedGrid` intacts, de sorte qu'un nouvel essai repart du même état.
        std::vector<DataNs::TileTerritory> computed(tileCount);
        for (std::size_t i = 0; i < tileCount; ++i)
            computed[i].tileIndex = static_cast<int>(i);
        std::vector<cv::UMat> stagedMasks(tileCount);
        std::int64_t totalFallback = 0;
        SeamRefinementReport report;

        const std::vector<cv::Rect> fullRects =
            buildTileRects(fullResolution.originalCorners, fullResolution.tileSizes);
        std::vector<cv::Rect> smallRects;
        smallRects.reserve(tileCount);
        for (std::size_t i = 0; i < tileCount; ++i)
            smallRects.emplace_back(reducedGrid.cornersSmall[i], reducedGrid.masksUmatSmall[i].size());

        const auto components = findConnectedComponents(fullRects, smallRects);
        for (const auto& comp : components) {
            cv::Point fullOrigin(std::numeric_limits<int>::max(), std::numeric_limits<int>::max());
            for (std::size_t idx : comp) {
                fullOrigin.x = std::min(fullOrigin.x, fullRects[idx].x);
                fullOrigin.y = std::min(fullOrigin.y, fullRects[idx].y);
            }

            std::vector<std::string> compPaths;
            std::vector<cv::Size> compSizes;
            std::vector<cv::Point> compFullCorners;
            std::vector<cv::Point> compSmallCorners;
            std::vector<cv::UMat> compMasks;
            TileSourceOptions compOpts;
            compOpts.fieldStrength = sourceOptions.fieldStrength;
            for (std::size_t localIdx = 0; localIdx < comp.size(); ++localIdx) {
                const std::size_t globalIdx = comp[localIdx];
                compPaths.push_back(tilePaths[globalIdx]);
                compSizes.push_back(fullResolution.tileSizes[globalIdx]);
                compFullCorners.push_back(fullResolution.originalCorners[globalIdx] - fullOrigin);
                // Les coins réduits sont recalculés dans le repère de la composante, par la même formule que le
                // prétraitement (plancher de coin * échelle) : soustraire l'origine réduite globale décalerait la phase
                // de la grille réduite quand fullOrigin * scale n'est pas entier, et l'extraction (x * échelle depuis
                // le coin pleine résolution rebasé) échantillonnerait d'autres colonnes que celles de la coupe.
                const cv::Point rebasedFull = compFullCorners.back();
                compSmallCorners.emplace_back(static_cast<int>(std::floor(rebasedFull.x * reducedGrid.scale)),
                                              static_cast<int>(std::floor(rebasedFull.y * reducedGrid.scale)));
                // Copie profonde : la coupe modifie les masques sur place, et l'appelant ne doit les voir changer
                // qu'au succès de toutes les composantes.
                compMasks.push_back(reducedGrid.masksUmatSmall[globalIdx].clone());
                if (globalIdx < sourceOptions.pyramidPaths.size())
                    compOpts.pyramidPaths.push_back(sourceOptions.pyramidPaths[globalIdx]);
                if (globalIdx < sourceOptions.gains.size())
                    compOpts.gains.push_back(sourceOptions.gains[globalIdx]);
                if (std::find(sourceOptions.isolatedTileIndices.begin(), sourceOptions.isolatedTileIndices.end(),
                              static_cast<int>(globalIdx)) != sourceOptions.isolatedTileIndices.end()) {
                    compOpts.isolatedTileIndices.push_back(static_cast<int>(localIdx));
                }
            }

            std::vector<cv::Rect> compSmallRects;
            compSmallRects.reserve(comp.size());
            cv::Point compSmallEnd(0, 0);
            for (std::size_t localIdx = 0; localIdx < comp.size(); ++localIdx) {
                compSmallRects.emplace_back(compSmallCorners[localIdx], compMasks[localIdx].size());
                compSmallEnd.x = std::max(compSmallEnd.x, compSmallRects.back().br().x);
                compSmallEnd.y = std::max(compSmallEnd.y, compSmallRects.back().br().y);
            }
            // Le plus petit coin réduit de la composante vaut (0, 0) : l'origine est le coin du repère rebasé.
            const long long compSmallArea =
                static_cast<long long>(compSmallEnd.x) * static_cast<long long>(compSmallEnd.y);
            GraphCutSeamFinderClass subFinder;
            subFinder.setTileSourceOptions(std::move(compOpts));

            const FullResolutionGeometry compFull{compSizes, compFullCorners};
            if (compSmallArea <= MAX_SMALL_MAP_PIXELS) {
                cv::Mat compSmallMap;
                ReducedGrid compReduced{reducedGrid.scale, compSmallCorners, compMasks};
                if (!subFinder.computeSeamline(compPaths, compFull, compReduced, compSmallMap)) {
                    errorMessage = subFinder.getErrorMessage();
                    return false;
                }
                for (std::size_t localIdx = 0; localIdx < comp.size(); ++localIdx)
                    stagedMasks[comp[localIdx]] = compMasks[localIdx];
                const double gridScale = reducedGrid.scale;
                const std::vector<RefinedPairCut> cuts =
                    subFinder.refineSeams({compPaths, compFull, compSmallMap, gridScale});
                const SeamRefinementReport& compReport = subFinder.getRefinementReport();
                report.refinedSeamCount += compReport.refinedSeamCount;
                for (const SkippedSeam& skipped : compReport.skippedSeams)
                    report.skippedSeams.push_back({static_cast<int>(comp[static_cast<std::size_t>(skipped.tileIndexA)]),
                                                   static_cast<int>(comp[static_cast<std::size_t>(skipped.tileIndexB)]),
                                                   skipped.reason});
                const std::vector<cv::Rect> localRects = buildTileRects(compFullCorners, compSizes);
                std::vector<DataNs::TileTerritory> compTerritories =
                    subFinder.extractPolygons(compSmallMap, localRects, gridScale, cuts);
                totalFallback += subFinder.getFallbackPixelCount();
                for (std::size_t localIdx = 0; localIdx < comp.size(); ++localIdx) {
                    compTerritories[localIdx].tileIndex = static_cast<int>(comp[localIdx]);
                    shiftTerritory(compTerritories[localIdx], fullOrigin);
                    computed[comp[localIdx]] = std::move(compTerritories[localIdx]);
                }
            } else {
                // Très grande composante connexe : coupe paire par paire sans carte réduite globale,
                // raffinement local par paire et vectorisation par blocs.
                ReducedTiles compReducedTiles{compPaths, subFinder.sourceOptions, reducedGrid.scale,
                                              compSmallCorners, compMasks};
                if (!cutSeamsPairByPair(compReducedTiles, errorMessage))
                    return false;
                for (std::size_t localIdx = 0; localIdx < comp.size(); ++localIdx)
                    stagedMasks[comp[localIdx]] = compMasks[localIdx];
                const double gridScale = reducedGrid.scale;
                const std::vector<cv::Rect> localRects = buildTileRects(compFullCorners, compSizes);
                const TileGeometry geometry = buildTileGeometry(localRects);

                std::vector<cv::Mat> compMasksCpu;
                compMasksCpu.reserve(compMasks.size());
                for (const cv::UMat& mask : compMasks)
                    compMasksCpu.push_back(mask.getMat(cv::ACCESS_READ).clone());

                std::vector<RefinedPairCut> cuts;
                if (gridScale < 1.0) {
                    constexpr std::size_t PAIR_REFINEMENT_CHUNK_SIZE = 256;
                    std::vector<std::pair<std::size_t, std::size_t>> pairChunk;
                    pairChunk.reserve(PAIR_REFINEMENT_CHUNK_SIZE);
                    const auto refineLargePair = [&](const std::pair<std::size_t, std::size_t>& pair) -> PairRefinement {
                        const std::size_t indexA = pair.first;
                        const std::size_t indexB = pair.second;
                        const cv::Rect overlap = localRects[indexA] & localRects[indexB];
                        const int osx0 = std::max(0, static_cast<int>(overlap.x * gridScale) - 1);
                        const int osy0 = std::max(0, static_cast<int>(overlap.y * gridScale) - 1);
                        const int osx1 = std::max(osx0 + 1, static_cast<int>(overlap.br().x * gridScale) + 2);
                        const int osy1 = std::max(osy0 + 1, static_cast<int>(overlap.br().y * gridScale) + 2);
                        const cv::Rect smallOverlapRegion(osx0, osy0, osx1 - osx0, osy1 - osy0);
                        std::vector<std::size_t> overlapTiles;
                        for (std::size_t k = 0; k < localRects.size(); ++k)
                            if (!(localRects[k] & overlap).empty()) overlapTiles.push_back(k);
                        // La carte de la paire suit la taille du recouvrement, que la limite de la composante ne
                        // borne pas : au-delà du budget d'une carte réduite, la couture garde son tracé réduit.
                        const std::int64_t pairMapArea = static_cast<std::int64_t>(smallOverlapRegion.width) *
                                                         smallOverlapRegion.height;
                        if (pairMapArea > MAX_SMALL_MAP_PIXELS) {
                            return skipPair("reduced overlap map of " + std::to_string(pairMapArea) +
                                            " pixels exceeds the limit of " + std::to_string(MAX_SMALL_MAP_PIXELS));
                        }
                        cv::Mat smallOverlapMap(smallOverlapRegion.size(), CV_16U, cv::Scalar(NO_TILE));
                        paintSmallCpuMasksInRegion(compSmallCorners, compMasksCpu, smallOverlapRegion, smallOverlapMap,
                                                   overlapTiles);
                        for (std::size_t k : overlapTiles) {
                            const cv::Rect tileSmall(compSmallCorners[k] - smallOverlapRegion.tl(), compMasksCpu[k].size());
                            fillUnclaimedInTileRoi(smallOverlapMap, tileSmall, k, compSmallRects, smallOverlapRegion.tl());
                        }
                        // La carte de la paire commence en smallOverlapRegion.tl() de la grille réduite : la
                        // géométrie reste celle de la composante, sans décalage pleine résolution.
                        const SeamRefineRequest pairReq{compPaths, compFull, smallOverlapMap, gridScale,
                                                        smallOverlapRegion.tl()};
                        return refineOnePair(pairReq, geometry, subFinder.sourceOptions, indexA, indexB);
                    };
                    const auto flushChunk = [&]() {
                        if (pairChunk.empty()) return;
                        std::vector<PairRefinement> chunkResults(pairChunk.size());
                        if (pairChunk.size() == 1) {
                            chunkResults[0] = refineLargePair(pairChunk[0]);
                        } else {
                            cv::parallel_for_(cv::Range(0, static_cast<int>(pairChunk.size())),
                                              [&](const cv::Range& range) {
                                                  for (int i = range.start; i < range.end; ++i) {
                                                      const auto idx = static_cast<std::size_t>(i);
                                                      chunkResults[idx] = refineLargePair(pairChunk[idx]);
                                                  }
                                              });
                        }
                        for (std::size_t i = 0; i < pairChunk.size(); ++i) {
                            recordPairRefinement(std::move(chunkResults[i]),
                                                 {static_cast<int>(comp[pairChunk[i].first]),
                                                  static_cast<int>(comp[pairChunk[i].second])},
                                                 {cuts, report});
                        }
                        pairChunk.clear();
                    };
                    for (std::size_t indexA = 0; indexA + 1 < localRects.size(); ++indexA) {
                        for (std::size_t indexB = indexA + 1; indexB < localRects.size(); ++indexB) {
                            if ((localRects[indexA] & localRects[indexB]).empty()) continue;
                            pairChunk.emplace_back(indexA, indexB);
                            if (pairChunk.size() == PAIR_REFINEMENT_CHUNK_SIZE) flushChunk();
                        }
                    }
                    flushChunk();
                }

                BlockTileIndexMap blockTiles;
                for (std::size_t localIdx = 0; localIdx < localRects.size(); ++localIdx)
                    indexRectIntoBlocks(localRects[localIdx], localIdx, blockTiles);
                BlockCutIndexMap blockCuts;
                for (std::size_t cutIdx = 0; cutIdx < cuts.size(); ++cutIdx)
                    indexRectIntoBlocks(cuts[cutIdx].region, cutIdx, blockCuts);

                const auto computeCellOwners = [&](const BlockKey& key, const std::vector<std::size_t>& activeTiles,
                                                   cv::Mat& blockOwners, std::int64_t& fallbackCount) {
                    const cv::Rect blockRect = computeBlockBounds(key, activeTiles, localRects);
                    if (blockRect.empty()) return blockRect;
                    const int sx0 = std::max(0, static_cast<int>(blockRect.x * gridScale) - 1);
                    const int sy0 = std::max(0, static_cast<int>(blockRect.y * gridScale) - 1);
                    const int sx1 = std::max(sx0 + 1, static_cast<int>(blockRect.br().x * gridScale) + 2);
                    const int sy1 = std::max(sy0 + 1, static_cast<int>(blockRect.br().y * gridScale) + 2);
                    const cv::Rect smallRegion(sx0, sy0, sx1 - sx0, sy1 - sy0);
                    cv::Mat localSmallMap(smallRegion.size(), CV_16U, cv::Scalar(NO_TILE));
                    paintSmallCpuMasksInRegion(compSmallCorners, compMasksCpu, smallRegion, localSmallMap, activeTiles);
                    for (std::size_t localIdx : activeTiles) {
                        const cv::Rect tileSmall(compSmallCorners[localIdx] - smallRegion.tl(),
                                                 compMasksCpu[localIdx].size());
                        fillUnclaimedInTileRoi(localSmallMap, tileSmall, localIdx, compSmallRects, smallRegion.tl());
                    }
                    fillBlockOwnersFromSmallMap(geometry, activeTiles, {localSmallMap, smallRegion.tl(), gridScale},
                                                blockRect, blockOwners, fallbackCount);
                    const auto cutIt = blockCuts.find(key);
                    if (cutIt != blockCuts.end())
                        applyRefinedCutsToBlock(cuts, cutIt->second, blockRect, blockOwners);
                    return blockRect;
                };
                totalFallback += extractTerritoriesByTile(
                    {localRects, blockTiles, computeCellOwners, fullOrigin,
                     [&](std::size_t localIdx) -> DataNs::TileTerritory& { return computed[comp[localIdx]]; }});
            }
        }

        // Succès de toutes les composantes : seulement maintenant l'état de l'appelant change.
        for (std::size_t i = 0; i < tileCount; ++i)
            if (!stagedMasks[i].empty()) reducedGrid.masksUmatSmall[i] = std::move(stagedMasks[i]);
        territories = std::move(computed);
        fallbackPixelCount = totalFallback;
        refinementReport = std::move(report);
        return true;
    }

    // NOLINTNEXTLINE(readability-function-size)
    std::vector<DataNs::TileTerritory> GraphCutSeamFinderClass::extractPolygons(
        const cv::Mat& smallLabelMap,
        const std::vector<cv::Rect>& tileRects,
        double scale,
        const std::vector<RefinedPairCut>& refinedCuts) {
        fallbackPixelCount = 0;
        std::vector<DataNs::TileTerritory> territories(tileRects.size());
        for (std::size_t tileIndex = 0; tileIndex < tileRects.size(); ++tileIndex)
            territories[tileIndex].tileIndex = static_cast<int>(tileIndex);

        if (tileRects.empty() || smallLabelMap.empty() || scale <= 0.0)
            return territories;

        const cv::Mat map16 = ensureLabelMap16U(smallLabelMap);
        const TileGeometry geometry = buildTileGeometry(tileRects);

        BlockTileIndexMap blockTiles;
        for (std::size_t tileIndex = 0; tileIndex < tileRects.size(); ++tileIndex)
            indexRectIntoBlocks(tileRects[tileIndex], tileIndex, blockTiles);

        // Normalise une seule fois d'éventuels spans non triés par ligne (tri stable pour préserver l'ordre intra-ligne),
        // sans aucune copie lorsque les spans sont déjà triés (cas nominal de refineSeams).
        const bool needsNormalization = std::any_of(
            refinedCuts.begin(), refinedCuts.end(),
            [](const RefinedPairCut& cut) { return !areSpansSortedByRow(cut.spans); });
        std::vector<RefinedPairCut> normalizedCuts;
        if (needsNormalization) {
            normalizedCuts = refinedCuts;
            for (RefinedPairCut& cut : normalizedCuts) {
                if (!areSpansSortedByRow(cut.spans)) {
                    std::stable_sort(cut.spans.begin(), cut.spans.end(),
                                     [](const RefinedRowSpan& left, const RefinedRowSpan& right) {
                                         return left.y < right.y;
                                     });
                }
            }
        }
        const std::vector<RefinedPairCut>& activeCuts = needsNormalization ? normalizedCuts : refinedCuts;

        BlockCutIndexMap blockCuts;
        for (std::size_t cutIndex = 0; cutIndex < activeCuts.size(); ++cutIndex)
            indexRectIntoBlocks(activeCuts[cutIndex].region, cutIndex, blockCuts);

        const SmallMapView smallMap{map16, cv::Point(0, 0), scale};
        const auto computeCellOwners = [&](const BlockKey& key, const std::vector<std::size_t>& activeTiles,
                                           cv::Mat& blockOwners, std::int64_t& fallbackCount) {
            const cv::Rect blockRect = computeBlockBounds(key, activeTiles, tileRects);
            if (blockRect.empty()) return blockRect;
            fillBlockOwnersFromSmallMap(geometry, activeTiles, smallMap, blockRect, blockOwners, fallbackCount);
            const auto cutEntry = blockCuts.find(key);
            if (cutEntry != blockCuts.end())
                applyRefinedCutsToBlock(activeCuts, cutEntry->second, blockRect, blockOwners);
            return blockRect;
        };
        fallbackPixelCount = extractTerritoriesByTile(
            {tileRects, blockTiles, computeCellOwners, cv::Point(0, 0),
             [&](std::size_t tileIndex) -> DataNs::TileTerritory& { return territories[tileIndex]; }});
        return territories;
    }

    // NOLINTNEXTLINE(readability-function-size)
    SeamCheck GraphCutSeamFinderClass::verifyTiling(const std::vector<DataNs::TileTerritory>& territories,
                                                    const std::vector<cv::Rect>& tileRects) const {
        SeamCheck check;
        check.fallbackPixelCount = fallbackPixelCount;
        if (territories.size() != tileRects.size()) return check;

        // L'identité d'une tuile est l'identifiant qu'elle publie (tileIndex), pas sa position dans le vecteur : un
        // identifiant hors plage ou en double ne peut pas former un pavage valide. Le rectangle autorisé d'un
        // territoire est celui de son identifiant publié, de sorte que deux identifiants échangés ne passent pas.
        std::vector<bool> isIdSeen(tileRects.size(), false);
        for (const DataNs::TileTerritory& territory : territories) {
            const int tileId = territory.tileIndex;
            if (tileId < 0 || static_cast<std::size_t>(tileId) >= tileRects.size() ||
                static_cast<std::size_t>(tileId) >= static_cast<std::size_t>(NO_TILE) ||
                isIdSeen[static_cast<std::size_t>(tileId)])
                return check;
            isIdSeen[static_cast<std::size_t>(tileId)] = true;
        }

        struct PolygonEntry {
            std::size_t slot = 0;      // position du territoire dans le vecteur
            std::size_t tileId = 0;    // identifiant publié par ce territoire
            std::size_t polygonIndex = 0;
            cv::Rect boundingBox;
        };
        std::vector<PolygonEntry> entries;
        BlockTileIndexMap blockTiles;
        BlockCutIndexMap blockPolygons;
        for (std::size_t i = 0; i < tileRects.size(); ++i)
            indexRectIntoBlocks(tileRects[i], i, blockTiles);

        // Chaque polygone doit avoir sa liste de trous (éventuellement vide) : une liste manquante ou en trop
        // rendrait le dessin ambigu, donc le pavage n'est pas vérifiable.
        for (const DataNs::TileTerritory& territory : territories)
            if (territory.holes.size() != territory.polygons.size()) return check;

        for (std::size_t i = 0; i < territories.size(); ++i) {
            check.polygonCount += static_cast<int>(territories[i].polygons.size());
            for (std::size_t p = 0; p < territories[i].polygons.size(); ++p) {
                // Géométrie comptée ici, une seule fois : un polygone à cheval sur plusieurs blocs est redessiné dans
                // chacun d'eux.
                check.vertexCount += static_cast<std::int64_t>(territories[i].polygons[p].size());
                for (const std::vector<cv::Point>& hole : territories[i].holes[p]) {
                    ++check.holeCount;
                    check.vertexCount += static_cast<std::int64_t>(hole.size());
                }
                const cv::Rect bbox = cv::boundingRect(territories[i].polygons[p]);
                const std::size_t entryIdx = entries.size();
                entries.push_back({i, static_cast<std::size_t>(territories[i].tileIndex), p, bbox});
                indexRectIntoBlocks(bbox, entryIdx, blockPolygons);
            }
        }

        // Blocs portant des tuiles OU des polygones : un polygone hors de toute tuile (bloc sans tuile, ou partie
        // d'un bloc non couverte) doit être vu, sans quoi ses pixels échapperaient à la vérification.
        std::set<BlockKey> blockKeys;
        for (const auto& entry : blockTiles) blockKeys.insert(entry.first);
        for (const auto& entry : blockPolygons) blockKeys.insert(entry.first);

        const std::vector<std::size_t> noTiles;
        for (const BlockKey& key : blockKeys) {
            const auto tilesIt = blockTiles.find(key);
            const std::vector<std::size_t>& activeTiles = tilesIt != blockTiles.end() ? tilesIt->second : noTiles;
            const auto polyIt = blockPolygons.find(key);
            const cv::Rect gridCell(key.second * DataNs::BLOCK_SIZE, key.first * DataNs::BLOCK_SIZE,
                                    DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE);

            cv::Rect blockRect = computeBlockBounds(key, activeTiles, tileRects);
            if (polyIt != blockPolygons.end()) {
                for (std::size_t entryIdx : polyIt->second) {
                    const cv::Rect part = entries[entryIdx].boundingBox & gridCell;
                    if (!part.empty()) blockRect = blockRect.empty() ? part : (blockRect | part);
                }
            }
            if (blockRect.empty()) continue;

            cv::Mat covered = cv::Mat::zeros(blockRect.size(), CV_8U);
            for (std::size_t tileIndex : activeTiles) {
                const cv::Rect r = (tileRects[tileIndex] & blockRect) - blockRect.tl();
                if (!r.empty()) covered(r).setTo(MASK_FILLED);
            }
            cv::Mat recomposed(blockRect.size(), CV_16U, cv::Scalar(NO_TILE));
            cv::Mat overlapping = cv::Mat::zeros(blockRect.size(), CV_8U);
            if (polyIt != blockPolygons.end()) {
                for (std::size_t entryIdx : polyIt->second) {
                    const PolygonEntry& entry = entries[entryIdx];
                    if ((entry.boundingBox & blockRect).empty()) continue;
                    const DataNs::TileTerritory& territory = territories[entry.slot];
                    DataNs::TileTerritory single;
                    single.tileIndex = territory.tileIndex;
                    single.polygons.push_back(territory.polygons[entry.polygonIndex]);
                    single.holes.push_back(territory.holes[entry.polygonIndex]);
                    const cv::Mat polyMask = drawTerritoryMask(single, blockRect);
                    const cv::Rect allowed = (tileRects[entry.tileId] & blockRect) - blockRect.tl();
                    cv::Mat allowedMask = cv::Mat::zeros(blockRect.size(), CV_8U);
                    if (!allowed.empty()) allowedMask(allowed).setTo(MASK_FILLED);
                    check.differentPixelCount += cv::countNonZero(polyMask & ~allowedMask);
                    // Deux contours d'une même tuile peuvent se recouvrir : l'assemblage les réunit. Seul un pixel
                    // déjà pris par une autre tuile est un chevauchement, compté une fois quel que soit le nombre
                    // de tuiles qui le revendiquent.
                    overlapping |= (recomposed != NO_TILE) & (recomposed != static_cast<int>(entry.tileId)) & polyMask;
                    recomposed.setTo(static_cast<std::uint16_t>(entry.tileId), polyMask);
                }
            }
            check.overlapPixelCount += cv::countNonZero(overlapping);
            check.gapPixelCount += cv::countNonZero((recomposed == NO_TILE) & covered);
            check.differentPixelCount += cv::countNonZero((recomposed != NO_TILE) & ~covered);
        }
        check.isExactTiling =
            (check.overlapPixelCount == 0 && check.gapPixelCount == 0 && check.differentPixelCount == 0);
        return check;
    }

}
