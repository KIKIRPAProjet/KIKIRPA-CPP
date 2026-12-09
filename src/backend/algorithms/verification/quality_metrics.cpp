// src/backend/algorithms/verification/quality_metrics.cpp
#include "algorithms/verification/quality_metrics.h"

#include "core/data/algorithm_types.h"
#include "core/data/pair_residual.h"
#include "core/data/tile.h"
#include "core/io/tile_pixel_reader.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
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
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace VerificationNs {

    namespace {

        constexpr int SEAM_BAND_RADIUS_PX = 3;
        constexpr int THUMBNAIL_MAX_DIM = 1024;
        constexpr int SOBEL_KSIZE = 3;
        constexpr double SOBEL_NORMALIZE_SCALE = 1.0 / 8.0;
        constexpr double MAX_8U = 255.0;
        constexpr double MAX_16U = 65535.0;
        constexpr std::uint8_t MAX_8U_INT = 255;
        constexpr std::uint16_t MAX_16U_INT = 65535;
        constexpr double PERCENT_FACTOR = 100.0;
        constexpr double HALF_FACTOR = 0.5;
        constexpr std::uint8_t VALID_MASK_VALUE = 255;
        constexpr std::uint64_t MIN_SEAM_BORDER_PIXELS = 20;
        constexpr double OUTER_BORDER_IGNORE_FRACTION = 0.02;
        constexpr int CONNECTED_COMPONENTS_8 = 8;
        constexpr int HOLE_MIN_BOX_PX = 4;
        constexpr int SEAM_MARKER_RADIUS_PX = 8;
        constexpr int ORANGE_GREEN_CHANNEL = 165;
        constexpr int BOX_COORDS_COUNT = 4;

        struct SeamKey {
            int blockX = 0;
            int blockY = 0;
            int minId = 0;
            int maxId = 0;
            bool operator<(const SeamKey& other) const {
                if (blockX != other.blockX) return blockX < other.blockX;
                if (blockY != other.blockY) return blockY < other.blockY;
                if (minId != other.minId) return minId < other.minId;
                return maxId < other.maxId;
            }
        };

        struct SeamAccumulator {
            double sumIntensityA = 0.0;
            double sumIntensityB = 0.0;
            double sumGradientA = 0.0;
            double sumGradientB = 0.0;
            std::uint64_t countA = 0;
            std::uint64_t countB = 0;
            double sumX = 0.0;
            double sumY = 0.0;
            std::uint64_t borderCount = 0;
        };

        struct SeamMeasurementContext {
            cv::Mat paddedProv;
            cv::Mat paddedMask;
            cv::Mat paddedLum;
            cv::Mat paddedGrad;
            cv::Rect innerInPadded;
            cv::Point paddedOrigin;
            cv::Size canvasSize;
            int blockX = 0;
            int blockY = 0;
        };

        struct BlockAccumulatorState {
            cv::Mat thumbnail;
            cv::Mat maskThumb;
            double thumbScale = 1.0;
            std::uint64_t validPixels = 0;
            std::uint64_t totalPixels = 0;
            std::uint64_t clippedPixels = 0;
            bool hasMask = false;
            bool hasProvenance = false;
            std::vector<SeamIssue> problematicSeams;
        };

        struct BlockReaders {
            const IONs::TilePixelReaderClass& imageReader;
            const IONs::TilePixelReaderClass* provReader = nullptr;
            const IONs::TilePixelReaderClass* maskReader = nullptr;
            cv::Size canvasSize;
            QualityThresholds thresholds;
        };

        struct HoleSearchContext {
            cv::Mat stats;
            cv::Mat centroids;
            double invScale = 1.0;
            cv::Size thumbSize;
            cv::Size canvasSize;
            int minHolePixels = DEFAULT_MIN_HOLE_PIXELS;
        };

        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) : opération symétrique
        QualityVerdict worstVerdict(QualityVerdict a, QualityVerdict b) {
            return static_cast<std::uint8_t>(a) >= static_cast<std::uint8_t>(b) ? a : b;
        }

        cv::Mat toNormalizedLuminance(const cv::Mat& image) {
            const double maxVal = (image.depth() == CV_16U) ? MAX_16U : MAX_8U;
            cv::Mat floatImg;
            image.convertTo(floatImg, CV_32F, 1.0 / maxVal);
            if (floatImg.channels() == 1) return floatImg;
            cv::Mat gray;
            cv::cvtColor(floatImg, gray, cv::COLOR_RGB2GRAY);
            return gray;
        }

        cv::Mat toBgr8U(const cv::Mat& image) {
            cv::Mat img8U = image;
            if (image.depth() == CV_16U) {
                image.convertTo(img8U, CV_8U, MAX_8U / MAX_16U);
            }
            cv::Mat bgr;
            cv::cvtColor(img8U, bgr, img8U.channels() == 1 ? cv::COLOR_GRAY2BGR : cv::COLOR_RGB2BGR);
            return bgr;
        }

        template <typename SampleT>
        bool isPixelClipped(const SampleT* row, int x, int channels, SampleT maxVal) {
            for (int c = 0; c < channels; ++c) {
                const SampleT val = row[x * channels + c];
                if (val == 0 || val == maxVal) return true;
            }
            return false;
        }

        template <typename SampleT>
        std::uint64_t countClippedTyped(const cv::Mat& image, const cv::Mat* mask, SampleT maxVal) {
            std::uint64_t clipped = 0;
            const int channels = image.channels();
            for (int y = 0; y < image.rows; ++y) {
                const std::uint8_t* maskRow = (mask && !mask->empty()) ? mask->ptr<std::uint8_t>(y) : nullptr;
                const auto* row = image.ptr<SampleT>(y);
                for (int x = 0; x < image.cols; ++x) {
                    if (maskRow && maskRow[x] == 0) continue;
                    if (isPixelClipped(row, x, channels, maxVal)) ++clipped;
                }
            }
            return clipped;
        }

        std::uint64_t countClippedPixels(const cv::Mat& image, const cv::Mat* mask) {
            if (image.depth() == CV_16U) return countClippedTyped<std::uint16_t>(image, mask, MAX_16U_INT);
            return countClippedTyped<std::uint8_t>(image, mask, MAX_8U_INT);
        }

        bool isPixelValidForSeam(const SeamMeasurementContext& ctx, const cv::Point& pos, std::uint16_t provId) {
            if (!ctx.paddedMask.empty()) return ctx.paddedMask.at<std::uint8_t>(pos.y, pos.x) != 0;
            return provId != 0;
        }

        void accumulateSamplePixel(const SeamMeasurementContext& ctx, const cv::Point& samplePos,
                                   const std::pair<int, int>& ids, SeamAccumulator& acc) {
            const std::uint16_t pid = ctx.paddedProv.at<std::uint16_t>(samplePos.y, samplePos.x);
            if (!isPixelValidForSeam(ctx, samplePos, pid)) return;
            const float lum = ctx.paddedLum.at<float>(samplePos.y, samplePos.x);
            const float grad = ctx.paddedGrad.at<float>(samplePos.y, samplePos.x);
            if (pid == ids.first) {
                acc.sumIntensityA += lum;
                acc.sumGradientA += grad;
                ++acc.countA;
            } else if (pid == ids.second) {
                acc.sumIntensityB += lum;
                acc.sumGradientB += grad;
                ++acc.countB;
            }
        }

        struct SeamBorderSample {
            cv::Point centerPx;
            cv::Point step;
            std::pair<int, int> ids;
        };

        void accumulateBandSamples(const SeamMeasurementContext& ctx, const SeamBorderSample& border,
                                   SeamAccumulator& acc) {
            const int leftSpan = (border.step.x > 0) ? (SEAM_BAND_RADIUS_PX - 1) : SEAM_BAND_RADIUS_PX;
            const int topSpan = (border.step.y > 0) ? (SEAM_BAND_RADIUS_PX - 1) : SEAM_BAND_RADIUS_PX;
            const int y0 = std::max(0, border.centerPx.y - topSpan);
            const int y1 = std::min(ctx.paddedProv.rows - 1, border.centerPx.y + SEAM_BAND_RADIUS_PX);
            const int x0 = std::max(0, border.centerPx.x - leftSpan);
            const int x1 = std::min(ctx.paddedProv.cols - 1, border.centerPx.x + SEAM_BAND_RADIUS_PX);

            for (int wy = y0; wy <= y1; ++wy) {
                for (int wx = x0; wx <= x1; ++wx) {
                    accumulateSamplePixel(ctx, {wx, wy}, border.ids, acc);
                }
            }
        }

        void recordSeamBorder(const SeamMeasurementContext& ctx, const SeamBorderSample& rawBorder,
                              std::map<SeamKey, SeamAccumulator>& seams) {
            if (rawBorder.ids.first == rawBorder.ids.second) return;
            const std::pair<int, int> ids{std::min(rawBorder.ids.first, rawBorder.ids.second),
                                          std::max(rawBorder.ids.first, rawBorder.ids.second)};
            auto& acc = seams[{ctx.blockX, ctx.blockY, ids.first, ids.second}];
            acc.sumX += static_cast<double>(ctx.paddedOrigin.x + rawBorder.centerPx.x);
            acc.sumY += static_cast<double>(ctx.paddedOrigin.y + rawBorder.centerPx.y);
            ++acc.borderCount;
            accumulateBandSamples(ctx, {rawBorder.centerPx, rawBorder.step, ids}, acc);
        }

        bool isInsideSeamMargin(const SeamMeasurementContext& ctx, const cv::Point& pos) {
            const double gx = static_cast<double>(ctx.paddedOrigin.x + pos.x);
            const double gy = static_cast<double>(ctx.paddedOrigin.y + pos.y);
            const double marginX = static_cast<double>(ctx.canvasSize.width) * OUTER_BORDER_IGNORE_FRACTION;
            const double marginY = static_cast<double>(ctx.canvasSize.height) * OUTER_BORDER_IGNORE_FRACTION;
            return gx >= marginX && gx <= static_cast<double>(ctx.canvasSize.width) - marginX &&
                   gy >= marginY && gy <= static_cast<double>(ctx.canvasSize.height) - marginY;
        }

        void scanSeamPixel(const SeamMeasurementContext& ctx, const cv::Point& pos,
                           std::map<SeamKey, SeamAccumulator>& seams) {
            if (!isInsideSeamMargin(ctx, pos)) return;
            const std::uint16_t current = ctx.paddedProv.at<std::uint16_t>(pos.y, pos.x);
            if (!isPixelValidForSeam(ctx, pos, current)) return;

            if (pos.x + 1 < ctx.paddedProv.cols) {
                const std::uint16_t rightId = ctx.paddedProv.at<std::uint16_t>(pos.y, pos.x + 1);
                if (rightId != current && isPixelValidForSeam(ctx, {pos.x + 1, pos.y}, rightId)) {
                    recordSeamBorder(ctx, {pos, {1, 0}, {current, rightId}}, seams);
                }
            }
            if (pos.y + 1 < ctx.paddedProv.rows) {
                const std::uint16_t bottomId = ctx.paddedProv.at<std::uint16_t>(pos.y + 1, pos.x);
                if (bottomId != current && isPixelValidForSeam(ctx, {pos.x, pos.y + 1}, bottomId)) {
                    recordSeamBorder(ctx, {pos, {0, 1}, {current, bottomId}}, seams);
                }
            }
        }

        void accumulateSeamMetrics(const SeamMeasurementContext& ctx,
                                   std::map<SeamKey, SeamAccumulator>& seams) {
            const int yEnd = ctx.innerInPadded.y + ctx.innerInPadded.height;
            const int xEnd = ctx.innerInPadded.x + ctx.innerInPadded.width;
            for (int py = ctx.innerInPadded.y; py < yEnd; ++py) {
                for (int px = ctx.innerInPadded.x; px < xEnd; ++px) {
                    scanSeamPixel(ctx, {px, py}, seams);
                }
            }
        }

        void computeResidualStats(const std::vector<DataNs::PairResidual>& residuals, QualityReport& report) {
            if (residuals.empty()) return;
            std::vector<double> norms;
            norms.reserve(residuals.size());
            for (const auto& res : residuals) {
                norms.push_back(res.residualNorm);
                report.maxResidualPx = std::max(report.maxResidualPx, res.residualNorm);
            }
            std::sort(norms.begin(), norms.end());
            const std::size_t mid = norms.size() / 2;
            report.medianResidualPx = (norms.size() % 2 == 1)
                ? norms[mid]
                : HALF_FACTOR * (norms[mid - 1] + norms[mid]);
        }

        void collectConnectedPairs(const QualityInputs& inputs, std::set<std::pair<int, int>>& matchedPairs,
                                   std::set<int>& connectedTileIds) {
            if (inputs.pairResiduals && !inputs.pairResiduals->empty()) {
                for (const auto& res : *inputs.pairResiduals) {
                    const int a = std::min(res.tileIdA, res.tileIdB);
                    const int b = std::max(res.tileIdA, res.tileIdB);
                    matchedPairs.insert({a, b});
                    connectedTileIds.insert(a);
                    connectedTileIds.insert(b);
                }
                return;
            }
            if (!inputs.matches) return;
            for (const auto& m : *inputs.matches) {
                if (!std::isfinite(m.featureMatches.translationX) ||
                    !std::isfinite(m.featureMatches.translationY)) {
                    continue;
                }
                const int a = std::min(m.tileIdA, m.tileIdB);
                const int b = std::max(m.tileIdA, m.tileIdB);
                matchedPairs.insert({a, b});
                connectedTileIds.insert(a);
                connectedTileIds.insert(b);
            }
        }

        void collectRejectedPairs(const DataNs::TileList& tiles, const std::set<std::pair<int, int>>& matchedPairs,
                                  QualityReport& report) {
            auto checkNeighbor = [&](int id, const DataNs::TileClass* neighbor) {
                if (!neighbor) return;
                const std::pair<int, int> key{std::min(id, neighbor->getId()), std::max(id, neighbor->getId())};
                if (matchedPairs.find(key) == matchedPairs.end()) {
                    report.rejectedPairs.push_back(key);
                }
            };
            for (const auto& tile : tiles) {
                if (!tile) continue;
                checkNeighbor(tile->getId(), tile->getRight());
                checkNeighbor(tile->getId(), tile->getBottom());
            }
        }

        void collectIsolatedTiles(const QualityInputs& inputs, const std::set<int>& connectedTileIds,
                                  QualityReport& report) {
            if (!inputs.tiles || inputs.tiles->size() <= 1) return;
            const bool hasGraph = (inputs.pairResiduals && !inputs.pairResiduals->empty()) ||
                                  (inputs.matches && !inputs.matches->empty());
            if (!hasGraph) return;
            for (const auto& tile : *inputs.tiles) {
                if (!tile) continue;
                if (connectedTileIds.find(tile->getId()) == connectedTileIds.end()) {
                    report.isolatedTileIds.push_back(tile->getId());
                }
            }
        }

        void evaluatePositioning(const QualityInputs& inputs, const QualityThresholds& thresholds,
                                 QualityReport& report) {
            if (inputs.pairResiduals) computeResidualStats(*inputs.pairResiduals, report);

            std::set<std::pair<int, int>> matchedPairs;
            std::set<int> connectedTileIds;
            collectConnectedPairs(inputs, matchedPairs, connectedTileIds);

            if (inputs.tiles && inputs.tiles->size() > 1) {
                collectRejectedPairs(*inputs.tiles, matchedPairs, report);
            }
            collectIsolatedTiles(inputs, connectedTileIds, report);

            if (report.maxResidualPx > thresholds.maxResidualFailedPx || !report.isolatedTileIds.empty()) {
                report.positioningVerdict = QualityVerdict::Failed;
            } else if (report.maxResidualPx > thresholds.maxResidualToCheckPx || !report.rejectedPairs.empty()) {
                report.positioningVerdict = QualityVerdict::ToCheck;
            }
        }

        void tryAddHoleIssue(const HoleSearchContext& ctx, int label, QualityReport& report) {
            const int left = ctx.stats.at<int>(label, cv::CC_STAT_LEFT);
            const int top = ctx.stats.at<int>(label, cv::CC_STAT_TOP);
            const int width = ctx.stats.at<int>(label, cv::CC_STAT_WIDTH);
            const int height = ctx.stats.at<int>(label, cv::CC_STAT_HEIGHT);
            if (left <= 0 || top <= 0 || left + width >= ctx.thumbSize.width || top + height >= ctx.thumbSize.height) {
                return;
            }
            const int fullArea = static_cast<int>(std::llround(
                static_cast<double>(ctx.stats.at<int>(label, cv::CC_STAT_AREA)) * ctx.invScale * ctx.invScale));
            if (fullArea < ctx.minHolePixels) return;

            const cv::Rect box(
                static_cast<int>(std::floor(left * ctx.invScale)),
                static_cast<int>(std::floor(top * ctx.invScale)),
                std::max(1, static_cast<int>(std::ceil(width * ctx.invScale))),
                std::max(1, static_cast<int>(std::ceil(height * ctx.invScale))));
            report.holes.push_back({{ctx.centroids.at<double>(label, 0) * ctx.invScale,
                                     ctx.centroids.at<double>(label, 1) * ctx.invScale},
                                    box & cv::Rect(0, 0, ctx.canvasSize.width, ctx.canvasSize.height), fullArea});
        }

        void detectHolesFromMaskThumbnail(const BlockAccumulatorState& state, const cv::Size& canvasSize,
                                          const QualityThresholds& thresholds, QualityReport& report) {
            if (state.maskThumb.empty() || state.thumbScale <= 0.0) return;

            cv::Mat holeMask;
            cv::compare(state.maskThumb, VALID_MASK_VALUE, holeMask, cv::CMP_NE);
            cv::Mat labels;
            HoleSearchContext ctx;
            const int count = cv::connectedComponentsWithStats(holeMask, labels, ctx.stats, ctx.centroids,
                                                               CONNECTED_COMPONENTS_8, CV_32S);
            ctx.invScale = 1.0 / state.thumbScale;
            ctx.thumbSize = state.maskThumb.size();
            ctx.canvasSize = canvasSize;
            ctx.minHolePixels = thresholds.minHolePixels;
            for (int label = 1; label < count; ++label) {
                tryAddHoleIssue(ctx, label, report);
            }
        }

        void annotateThumbnail(cv::Mat& thumbnail, double thumbScale, const QualityReport& report) {
            if (thumbnail.empty() || thumbScale <= 0.0) return;
            const cv::Scalar holeColor(0, 0, static_cast<int>(MAX_8U_INT));
            const cv::Scalar seamColor(0, ORANGE_GREEN_CHANNEL, static_cast<int>(MAX_8U_INT));

            for (const auto& hole : report.holes) {
                const cv::Rect scaledBox(
                    static_cast<int>(std::floor(hole.boundingBox.x * thumbScale)),
                    static_cast<int>(std::floor(hole.boundingBox.y * thumbScale)),
                    std::max(HOLE_MIN_BOX_PX, static_cast<int>(std::ceil(hole.boundingBox.width * thumbScale))),
                    std::max(HOLE_MIN_BOX_PX, static_cast<int>(std::ceil(hole.boundingBox.height * thumbScale))));
                cv::rectangle(thumbnail, scaledBox, holeColor, 2);
            }
            for (const auto& seam : report.problematicSeams) {
                const cv::Point center(static_cast<int>(std::llround(seam.center.x * thumbScale)),
                                       static_cast<int>(std::llround(seam.center.y * thumbScale)));
                cv::circle(thumbnail, center, SEAM_MARKER_RADIUS_PX, seamColor, 2);
            }
        }

        cv::Rect computeThumbRect(const cv::Rect& blockRect, const cv::Size& thumbSize, double thumbScale) {
            const int tx0 = std::min(thumbSize.width - 1, static_cast<int>(std::floor(blockRect.x * thumbScale)));
            const int ty0 = std::min(thumbSize.height - 1, static_cast<int>(std::floor(blockRect.y * thumbScale)));
            const int tx1 = std::min(thumbSize.width,
                std::max(tx0 + 1, static_cast<int>(std::ceil((blockRect.x + blockRect.width) * thumbScale))));
            const int ty1 = std::min(thumbSize.height,
                std::max(ty0 + 1, static_cast<int>(std::ceil((blockRect.y + blockRect.height) * thumbScale))));
            return {tx0, ty0, tx1 - tx0, ty1 - ty0};
        }

        void updateThumbnailsForBlock(const cv::Rect& blockRect, const cv::Mat& imageBlock,
                                      const cv::Mat* maskBlock, BlockAccumulatorState& state) {
            const cv::Rect thumbRect = computeThumbRect(blockRect, state.thumbnail.size(), state.thumbScale);
            cv::Mat resizedRgb;
            cv::resize(toBgr8U(imageBlock), resizedRgb, thumbRect.size(), 0.0, 0.0, cv::INTER_AREA);
            resizedRgb.copyTo(state.thumbnail(thumbRect));

            if (maskBlock && !maskBlock->empty()) {
                cv::Mat resizedMask;
                cv::resize(*maskBlock, resizedMask, thumbRect.size(), 0.0, 0.0, cv::INTER_NEAREST);
                resizedMask.copyTo(state.maskThumb(thumbRect));
            }
        }

        void finalizeSeamIssues(const std::map<SeamKey, SeamAccumulator>& seamAccumulators,
                                const cv::Size& canvasSize, const QualityThresholds& thresholds,
                                std::vector<SeamIssue>& problematicSeams) {
            const double edgeMarginX = static_cast<double>(canvasSize.width) * OUTER_BORDER_IGNORE_FRACTION;
            const double edgeMarginY = static_cast<double>(canvasSize.height) * OUTER_BORDER_IGNORE_FRACTION;

            for (const auto& [seamKey, acc] : seamAccumulators) {
                if (acc.countA == 0 || acc.countB == 0 || acc.borderCount < MIN_SEAM_BORDER_PIXELS) continue;
                const double cx = acc.sumX / static_cast<double>(acc.borderCount);
                const double cy = acc.sumY / static_cast<double>(acc.borderCount);
                if (cx < edgeMarginX || cx > static_cast<double>(canvasSize.width) - edgeMarginX ||
                    cy < edgeMarginY || cy > static_cast<double>(canvasSize.height) - edgeMarginY) {
                    continue;
                }
                const double intDiff = std::abs((acc.sumIntensityA / static_cast<double>(acc.countA)) -
                                                (acc.sumIntensityB / static_cast<double>(acc.countB)));
                const double gradDiff = std::abs((acc.sumGradientA / static_cast<double>(acc.countA)) -
                                                 (acc.sumGradientB / static_cast<double>(acc.countB)));
                if (intDiff > thresholds.maxSeamIntensityDiff || gradDiff > thresholds.maxSeamGradientDiff) {
                    problematicSeams.push_back({seamKey.minId, seamKey.maxId, {cx, cy}, intDiff, gradDiff});
                }
            }
        }

        void processSeamBlock(const cv::Mat& paddedImage, const BlockReaders& readers,
                              SeamMeasurementContext& ctx, BlockAccumulatorState& state) {
            ctx.paddedLum = toNormalizedLuminance(paddedImage);
            cv::Mat gradX;
            cv::Mat gradY;
            cv::Sobel(ctx.paddedLum, gradX, CV_32F, 1, 0, SOBEL_KSIZE, SOBEL_NORMALIZE_SCALE);
            cv::Sobel(ctx.paddedLum, gradY, CV_32F, 0, 1, SOBEL_KSIZE, SOBEL_NORMALIZE_SCALE);
            cv::magnitude(gradX, gradY, ctx.paddedGrad);

            std::map<SeamKey, SeamAccumulator> blockSeams;
            accumulateSeamMetrics(ctx, blockSeams);
            finalizeSeamIssues(blockSeams, readers.canvasSize, readers.thresholds, state.problematicSeams);
        }

        void updateBlockStats(const cv::Rect& blockRect, const cv::Mat& imageBlock,
                              const cv::Mat* maskBlock, BlockAccumulatorState& state) {
            const std::uint64_t blockPixels = static_cast<std::uint64_t>(blockRect.width) *
                                              static_cast<std::uint64_t>(blockRect.height);
            state.totalPixels += blockPixels;
            state.validPixels += (!maskBlock || maskBlock->empty())
                ? blockPixels
                : static_cast<std::uint64_t>(cv::countNonZero(*maskBlock));
            state.clippedPixels += countClippedPixels(imageBlock, maskBlock);
            updateThumbnailsForBlock(blockRect, imageBlock, maskBlock, state);
        }

        cv::Rect computePaddedRect(const cv::Rect& blockRect, const cv::Size& canvasSize) {
            return cv::Rect(blockRect.x - SEAM_BAND_RADIUS_PX, blockRect.y - SEAM_BAND_RADIUS_PX,
                            blockRect.width + 2 * SEAM_BAND_RADIUS_PX,
                            blockRect.height + 2 * SEAM_BAND_RADIUS_PX) &
                   cv::Rect(0, 0, canvasSize.width, canvasSize.height);
        }

        void processMosaicBlock(const cv::Rect& blockRect, const BlockReaders& readers,
                                BlockAccumulatorState& state) {
            const cv::Rect paddedRect = computePaddedRect(blockRect, readers.canvasSize);
            cv::Mat paddedImage;
            std::string readError;
            if (!readers.imageReader.readRegion(0, paddedRect, paddedImage, readError)) {
                throw std::runtime_error("quality_metrics: failed reading mosaic block: " + readError);
            }
            cv::Mat paddedMask;
            if (readers.maskReader && !readers.maskReader->readRegion(0, paddedRect, paddedMask, readError)) {
                throw std::runtime_error("quality_metrics: failed reading mask block: " + readError);
            }
            const cv::Rect innerInPadded(blockRect.x - paddedRect.x, blockRect.y - paddedRect.y,
                                         blockRect.width, blockRect.height);
            const cv::Mat maskBlock = paddedMask.empty() ? cv::Mat() : paddedMask(innerInPadded);
            updateBlockStats(blockRect, paddedImage(innerInPadded),
                             maskBlock.empty() ? nullptr : &maskBlock, state);
            if (!readers.provReader) return;

            SeamMeasurementContext ctx;
            if (!readers.provReader->readRegion(0, paddedRect, ctx.paddedProv, readError)) {
                throw std::runtime_error("quality_metrics: failed reading provenance block: " + readError);
            }
            ctx.paddedMask = paddedMask;
            ctx.innerInPadded = innerInPadded;
            ctx.paddedOrigin = paddedRect.tl();
            ctx.canvasSize = readers.canvasSize;
            ctx.blockX = blockRect.x / DataNs::BLOCK_SIZE;
            ctx.blockY = blockRect.y / DataNs::BLOCK_SIZE;
            processSeamBlock(paddedImage, readers, ctx, state);
        }

        void finalizeVerdicts(const QualityThresholds& thresholds, const BlockAccumulatorState& state,
                              QualityReport& report) {
            if (!state.hasMask) {
                report.coverageVerdict = QualityVerdict::ToCheck;
            } else if (!report.holes.empty() || report.validCoveragePercent < thresholds.minCoveragePercent) {
                report.coverageVerdict = report.holes.empty() ? QualityVerdict::ToCheck : QualityVerdict::Failed;
            }
            if (!state.hasMask || !state.hasProvenance || !report.problematicSeams.empty()) {
                report.seamVerdict = QualityVerdict::ToCheck;
            }
            if (report.clippedPixelRate > thresholds.maxClippedRate) report.saturationVerdict = QualityVerdict::ToCheck;

            report.overallVerdict = worstVerdict(
                worstVerdict(report.coverageVerdict, report.positioningVerdict),
                worstVerdict(report.seamVerdict, report.saturationVerdict));
        }

        cv::Size resolveCanvasSize(const DataNs::Mosaic& mosaic, const IONs::TilePixelReaderClass& imageReader) {
            if (mosaic.canvasSize.width > 0 && mosaic.canvasSize.height > 0) return mosaic.canvasSize;
            cv::Size size;
            std::string dimError;
            if (!imageReader.getLevelDimensions(0, size.width, size.height, dimError)) {
                throw std::runtime_error("quality_metrics: cannot read mosaic dimensions: " + dimError);
            }
            return size;
        }

        void parseCoverageFromJson(const nlohmann::json& json, QualityReport& report) {
            if (!json.contains("coverage") || !json["coverage"].is_object()) return;
            const auto& cov = json["coverage"];
            report.coverageVerdict = verdictFromString(cov.value("verdict", std::string("ok")));
            report.validCoveragePercent = cov.value("validPercent", 0.0);
            if (!cov.contains("holes") || !cov["holes"].is_array()) return;
            for (const auto& h : cov["holes"]) {
                HoleIssue issue;
                issue.center = {h.value("x", 0.0), h.value("y", 0.0)};
                issue.pixelCount = h.value("pixels", 0);
                if (h.contains("box") && h["box"].is_array() && h["box"].size() == BOX_COORDS_COUNT) {
                    issue.boundingBox = cv::Rect(h["box"][0].get<int>(), h["box"][1].get<int>(),
                                                 h["box"][2].get<int>(), h["box"][3].get<int>());
                }
                report.holes.push_back(issue);
            }
        }

        void parsePositioningFromJson(const nlohmann::json& json, QualityReport& report) {
            if (!json.contains("positioning") || !json["positioning"].is_object()) return;
            const auto& pos = json["positioning"];
            report.positioningVerdict = verdictFromString(pos.value("verdict", std::string("ok")));
            report.medianResidualPx = pos.value("medianResidualPx", 0.0);
            report.maxResidualPx = pos.value("maxResidualPx", 0.0);
            if (pos.contains("rejectedPairs") && pos["rejectedPairs"].is_array()) {
                for (const auto& p : pos["rejectedPairs"]) {
                    if (p.is_array() && p.size() == 2) report.rejectedPairs.emplace_back(p[0].get<int>(), p[1].get<int>());
                }
            }
            if (pos.contains("isolatedTileIds") && pos["isolatedTileIds"].is_array()) {
                for (const auto& id : pos["isolatedTileIds"]) report.isolatedTileIds.push_back(id.get<int>());
            }
        }

        void parseSeamsFromJson(const nlohmann::json& json, QualityReport& report) {
            if (!json.contains("seams") || !json["seams"].is_object()) return;
            const auto& seams = json["seams"];
            report.seamVerdict = verdictFromString(seams.value("verdict", std::string("ok")));
            if (!seams.contains("problematicSeams") || !seams["problematicSeams"].is_array()) return;
            for (const auto& s : seams["problematicSeams"]) {
                report.problematicSeams.push_back({s.value("tileIdA", 0), s.value("tileIdB", 0),
                                                   {s.value("x", 0.0), s.value("y", 0.0)},
                                                   s.value("meanIntensityDiff", 0.0), s.value("gradientDiff", 0.0)});
            }
        }

        nlohmann::json holesToJson(const std::vector<HoleIssue>& holes) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& h : holes) {
                arr.push_back({{"x", h.center.x}, {"y", h.center.y},
                               {"box", {h.boundingBox.x, h.boundingBox.y, h.boundingBox.width, h.boundingBox.height}},
                               {"pixels", h.pixelCount}});
            }
            return arr;
        }

        nlohmann::json seamsToJson(const std::vector<SeamIssue>& seams) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& s : seams) {
                arr.push_back({{"tileIdA", s.tileIdA}, {"tileIdB", s.tileIdB}, {"x", s.center.x}, {"y", s.center.y},
                               {"meanIntensityDiff", s.meanIntensityDiff}, {"gradientDiff", s.gradientDiff}});
            }
            return arr;
        }

        std::string statusToString(QualityStatus status) {
            switch (status) {
                case QualityStatus::Completed: return "completed";
                case QualityStatus::Failed: return "failed";
                case QualityStatus::NotComputed: return "not_computed";
            }
            return "not_computed";
        }

        BlockAccumulatorState initBlockState(const cv::Size& canvasSize) {
            BlockAccumulatorState state;
            state.thumbScale = std::min(1.0, static_cast<double>(THUMBNAIL_MAX_DIM) /
                                             static_cast<double>(std::max(canvasSize.width, canvasSize.height)));
            const cv::Size thumbSize(std::max(1, static_cast<int>(std::llround(canvasSize.width * state.thumbScale))),
                                     std::max(1, static_cast<int>(std::llround(canvasSize.height * state.thumbScale))));
            state.thumbnail = cv::Mat::zeros(thumbSize, CV_8UC3);
            state.maskThumb = cv::Mat(thumbSize, CV_8UC1, cv::Scalar(VALID_MASK_VALUE));
            return state;
        }

        QualityReport buildQualityReport(const QualityInputs& inputs, const QualityThresholds& thresholds,
                                         const cv::Size& canvasSize, BlockAccumulatorState& state) {
            QualityReport report;
            report.status = QualityStatus::Completed;
            report.validCoveragePercent = state.totalPixels > 0
                ? (PERCENT_FACTOR * static_cast<double>(state.validPixels) / static_cast<double>(state.totalPixels))
                : 0.0;
            report.clippedPixelRate = state.validPixels > 0
                ? (static_cast<double>(state.clippedPixels) / static_cast<double>(state.validPixels))
                : 0.0;
            report.problematicSeams = std::move(state.problematicSeams);
            detectHolesFromMaskThumbnail(state, canvasSize, thresholds, report);
            evaluatePositioning(inputs, thresholds, report);
            finalizeVerdicts(thresholds, state, report);
            annotateThumbnail(state.thumbnail, state.thumbScale, report);
            report.annotatedThumbnail = std::move(state.thumbnail);
            return report;
        }

    } // namespace

    QualityReport computeQualityMetrics(const QualityInputs& inputs, const QualityThresholds& thresholds) {
        if (inputs.mosaic.imagePath.empty()) throw std::runtime_error("quality_metrics: mosaic image path is empty");

        const IONs::TilePixelReaderClass imageReader(inputs.mosaic.imagePath, {});
        const cv::Size canvasSize = resolveCanvasSize(inputs.mosaic, imageReader);
        const bool hasProv = !inputs.mosaic.provenancePath.empty() &&
                             std::filesystem::exists(inputs.mosaic.provenancePath);
        const bool hasMask = !inputs.mosaic.maskPath.empty() && std::filesystem::exists(inputs.mosaic.maskPath);
        const IONs::TilePixelReaderClass provReader(hasProv ? inputs.mosaic.provenancePath : std::filesystem::path{}, {});
        const IONs::TilePixelReaderClass maskReader(hasMask ? inputs.mosaic.maskPath : std::filesystem::path{}, {});

        BlockAccumulatorState state = initBlockState(canvasSize);
        state.hasMask = hasMask;
        state.hasProvenance = hasProv;
        const BlockReaders readers{imageReader, hasProv ? &provReader : nullptr,
                                   hasMask ? &maskReader : nullptr, canvasSize, thresholds};
        for (int y = 0; y < canvasSize.height; y += DataNs::BLOCK_SIZE) {
            const int blockH = std::min(DataNs::BLOCK_SIZE, canvasSize.height - y);
            for (int x = 0; x < canvasSize.width; x += DataNs::BLOCK_SIZE) {
                processMosaicBlock({x, y, std::min(DataNs::BLOCK_SIZE, canvasSize.width - x), blockH}, readers, state);
            }
        }
        return buildQualityReport(inputs, thresholds, canvasSize, state);
    }

    std::string verdictToString(QualityVerdict verdict) {
        switch (verdict) {
            case QualityVerdict::Ok: return "ok";
            case QualityVerdict::ToCheck: return "a_verifier";
            case QualityVerdict::Failed: return "echec";
        }
        return "ok";
    }

    QualityVerdict verdictFromString(const std::string& text) {
        if (text == "echec") return QualityVerdict::Failed;
        if (text == "a_verifier") return QualityVerdict::ToCheck;
        return QualityVerdict::Ok;
    }

    nlohmann::json qualityReportToJson(const QualityReport& report) {
        nlohmann::json rejectedJson = nlohmann::json::array();
        for (const auto& p : report.rejectedPairs) rejectedJson.push_back({p.first, p.second});

        return {{"status", statusToString(report.status)},
                {"overallVerdict", verdictToString(report.overallVerdict)},
                {"coverage", {{"verdict", verdictToString(report.coverageVerdict)},
                              {"validPercent", report.validCoveragePercent},
                              {"holes", holesToJson(report.holes)}}},
                {"positioning", {{"verdict", verdictToString(report.positioningVerdict)},
                                 {"medianResidualPx", report.medianResidualPx}, {"maxResidualPx", report.maxResidualPx},
                                 {"rejectedPairs", rejectedJson}, {"isolatedTileIds", report.isolatedTileIds}}},
                {"seams", {{"verdict", verdictToString(report.seamVerdict)},
                           {"problematicSeams", seamsToJson(report.problematicSeams)}}},
                {"saturation", {{"verdict", verdictToString(report.saturationVerdict)},
                                {"clippedRate", report.clippedPixelRate}}}};
    }

    QualityReport qualityReportFromJson(const nlohmann::json& json) {
        QualityReport report;
        if (!json.is_object()) return report;
        const std::string statusStr = json.value("status", std::string("not_computed"));
        if (statusStr == "completed") report.status = QualityStatus::Completed;
        else if (statusStr == "failed") report.status = QualityStatus::Failed;
        report.overallVerdict = verdictFromString(json.value("overallVerdict", std::string("ok")));
        parseCoverageFromJson(json, report);
        parsePositioningFromJson(json, report);
        parseSeamsFromJson(json, report);
        if (json.contains("saturation") && json["saturation"].is_object()) {
            report.saturationVerdict = verdictFromString(json["saturation"].value("verdict", std::string("ok")));
            report.clippedPixelRate = json["saturation"].value("clippedRate", 0.0);
        }
        return report;
    }

} // namespace VerificationNs
