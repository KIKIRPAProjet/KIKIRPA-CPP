// src/backend/algorithms/verification/quality_metrics.cpp
#include "algorithms/verification/quality_metrics.h"

#include "core/io/tile_pixel_reader.h"

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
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
        constexpr double MAX_8U = 255.0;
        constexpr double MAX_16U = 65535.0;
        constexpr double PERCENT_FACTOR = 100.0;
        constexpr std::uint8_t VALID_MASK_VALUE = 255;
        constexpr std::uint64_t MIN_SEAM_BORDER_PIXELS = 20;
        constexpr double OUTER_BORDER_IGNORE_FRACTION = 0.02;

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

        QualityVerdict worstVerdict(QualityVerdict a, QualityVerdict b) {
            return static_cast<std::uint8_t>(a) >= static_cast<std::uint8_t>(b) ? a : b;
        }

        // Convertit un bloc image (8U ou 16U, 1 ou 3 canaux) en luminance normalisée [0..1] (CV_32FC1).
        cv::Mat toNormalizedLuminance(const cv::Mat& image) {
            const int depth = image.depth();
            const double maxVal = (depth == CV_16U) ? MAX_16U : MAX_8U;

            cv::Mat floatImg;
            image.convertTo(floatImg, CV_32F, 1.0 / maxVal);
            if (floatImg.channels() == 1) {
                return floatImg;
            }
            cv::Mat gray;
            cv::cvtColor(floatImg, gray, cv::COLOR_RGB2GRAY);
            return gray;
        }

        // Convertit un bloc image (8U ou 16U, 1 ou 3 canaux) en BGR 8 bits pour la vignette.
        cv::Mat toBgr8U(const cv::Mat& image) {
            cv::Mat img8U;
            if (image.depth() == CV_16U) {
                image.convertTo(img8U, CV_8U, MAX_8U / MAX_16U);
            } else {
                img8U = image;
            }
            cv::Mat bgr;
            if (img8U.channels() == 1) {
                cv::cvtColor(img8U, bgr, cv::COLOR_GRAY2BGR);
            } else {
                cv::cvtColor(img8U, bgr, cv::COLOR_RGB2BGR);
            }
            return bgr;
        }

        // Compte les pixels écrêtés (0 ou valeur max sur au moins un canal) dans la zone valide du bloc.
        std::uint64_t countClippedPixels(const cv::Mat& image, const cv::Mat& mask) {
            std::uint64_t clipped = 0;
            const bool is16U = (image.depth() == CV_16U);
            const int channels = image.channels();

            for (int y = 0; y < image.rows; ++y) {
                const std::uint8_t* maskRow = mask.empty() ? nullptr : mask.ptr<std::uint8_t>(y);
                if (is16U) {
                    const auto* row = image.ptr<std::uint16_t>(y);
                    for (int x = 0; x < image.cols; ++x) {
                        if (maskRow && maskRow[x] == 0) continue;
                        bool isClipped = false;
                        for (int c = 0; c < channels; ++c) {
                            const std::uint16_t v = row[x * channels + c];
                            if (v == 0 || v == 65535) {
                                isClipped = true;
                                break;
                            }
                        }
                        if (isClipped) ++clipped;
                    }
                } else {
                    const auto* row = image.ptr<std::uint8_t>(y);
                    for (int x = 0; x < image.cols; ++x) {
                        if (maskRow && maskRow[x] == 0) continue;
                        bool isClipped = false;
                        for (int c = 0; c < channels; ++c) {
                            const std::uint8_t v = row[x * channels + c];
                            if (v == 0 || v == 255) {
                                isClipped = true;
                                break;
                            }
                        }
                        if (isClipped) ++clipped;
                    }
                }
            }
            return clipped;
        }

        // Accumule les mesures d'intensité et de gradient de part et d'autre des frontières dans provenance.
        void accumulateSeamMetrics(const cv::Mat& paddedProv, const cv::Mat& paddedLum,
                                   const cv::Mat& paddedGrad, const cv::Rect& innerInPadded,
                                   const cv::Point& paddedOrigin, int blockX, int blockY,
                                   std::map<SeamKey, SeamAccumulator>& seams) {
            auto recordBorder = [&](int py, int px, std::uint16_t id1, std::uint16_t id2) {
                if (id1 == 0 || id2 == 0 || id1 == id2) return;
                const int minId = std::min(id1, id2);
                const int maxId = std::max(id1, id2);
                auto& acc = seams[{blockX, blockY, minId, maxId}];

                acc.sumX += static_cast<double>(paddedOrigin.x + px);
                acc.sumY += static_cast<double>(paddedOrigin.y + py);
                ++acc.borderCount;

                const int y0 = std::max(0, py - SEAM_BAND_RADIUS_PX);
                const int y1 = std::min(paddedProv.rows - 1, py + SEAM_BAND_RADIUS_PX);
                const int x0 = std::max(0, px - SEAM_BAND_RADIUS_PX);
                const int x1 = std::min(paddedProv.cols - 1, px + SEAM_BAND_RADIUS_PX);

                for (int wy = y0; wy <= y1; ++wy) {
                    const auto* provRow = paddedProv.ptr<std::uint16_t>(wy);
                    const auto* lumRow = paddedLum.ptr<float>(wy);
                    const auto* gradRow = paddedGrad.ptr<float>(wy);
                    for (int wx = x0; wx <= x1; ++wx) {
                        const int pid = provRow[wx];
                        if (pid == minId) {
                            acc.sumIntensityA += lumRow[wx];
                            acc.sumGradientA += gradRow[wx];
                            ++acc.countA;
                        } else if (pid == maxId) {
                            acc.sumIntensityB += lumRow[wx];
                            acc.sumGradientB += gradRow[wx];
                            ++acc.countB;
                        }
                    }
                }
            };

            const int yStart = innerInPadded.y;
            const int yEnd = innerInPadded.y + innerInPadded.height;
            const int xStart = innerInPadded.x;
            const int xEnd = innerInPadded.x + innerInPadded.width;

            for (int py = yStart; py < yEnd; ++py) {
                const auto* row = paddedProv.ptr<std::uint16_t>(py);
                const auto* nextRow = (py + 1 < paddedProv.rows) ? paddedProv.ptr<std::uint16_t>(py + 1) : nullptr;
                for (int px = xStart; px < xEnd; ++px) {
                    const std::uint16_t current = row[px];
                    if (current == 0) continue;
                    if (px + 1 < paddedProv.cols && row[px + 1] != current) {
                        recordBorder(py, px, current, row[px + 1]);
                    }
                    if (nextRow && nextRow[px] != current) {
                        recordBorder(py, px, current, nextRow[px]);
                    }
                }
            }
        }

        void evaluatePositioning(const QualityInputs& inputs, const QualityThresholds& thresholds,
                                 QualityReport& report) {
            if (inputs.pairResiduals && !inputs.pairResiduals->empty()) {
                std::vector<double> norms;
                norms.reserve(inputs.pairResiduals->size());
                for (const auto& res : *inputs.pairResiduals) {
                    norms.push_back(res.residualNorm);
                    report.maxResidualPx = std::max(report.maxResidualPx, res.residualNorm);
                }
                std::sort(norms.begin(), norms.end());
                const std::size_t mid = norms.size() / 2;
                report.medianResidualPx = (norms.size() % 2 == 1)
                    ? norms[mid]
                    : 0.5 * (norms[mid - 1] + norms[mid]);
            }

            // Repère les paires voisines attendues qui n'ont pas été retenues dans le positionnement.
            std::set<std::pair<int, int>> matchedPairs;
            std::set<int> connectedTileIds;
            if (inputs.pairResiduals && !inputs.pairResiduals->empty()) {
                for (const auto& res : *inputs.pairResiduals) {
                    const int a = std::min(res.tileIdA, res.tileIdB);
                    const int b = std::max(res.tileIdA, res.tileIdB);
                    matchedPairs.insert({a, b});
                    connectedTileIds.insert(a);
                    connectedTileIds.insert(b);
                }
            } else if (inputs.matches) {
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

            if (inputs.tiles && inputs.tiles->size() > 1) {
                for (const auto& tile : *inputs.tiles) {
                    if (!tile) continue;
                    const int id = tile->getId();
                    if (const auto* right = tile->getRight()) {
                        const std::pair<int, int> key{std::min(id, right->getId()), std::max(id, right->getId())};
                        if (matchedPairs.find(key) == matchedPairs.end()) {
                            report.rejectedPairs.push_back(key);
                        }
                    }
                    if (const auto* bottom = tile->getBottom()) {
                        const std::pair<int, int> key{std::min(id, bottom->getId()), std::max(id, bottom->getId())};
                        if (matchedPairs.find(key) == matchedPairs.end()) {
                            report.rejectedPairs.push_back(key);
                        }
                    }
                }
            }

            if (inputs.intensityCorrection && inputs.tiles) {
                for (int idx : inputs.intensityCorrection->isolatedTileIndices) {
                    if (idx >= 0 && static_cast<std::size_t>(idx) < inputs.tiles->size()) {
                        const auto& tile = (*inputs.tiles)[static_cast<std::size_t>(idx)];
                        if (tile) report.isolatedTileIds.push_back(tile->getId());
                    }
                }
            } else if (inputs.tiles && inputs.tiles->size() > 1 && inputs.matches) {
                for (const auto& tile : *inputs.tiles) {
                    if (tile && connectedTileIds.find(tile->getId()) == connectedTileIds.end()) {
                        report.isolatedTileIds.push_back(tile->getId());
                    }
                }
            }

            if (report.maxResidualPx > thresholds.maxResidualFailedPx || !report.isolatedTileIds.empty()) {
                report.positioningVerdict = QualityVerdict::Failed;
            } else if (report.maxResidualPx > thresholds.maxResidualToCheckPx || !report.rejectedPairs.empty()) {
                report.positioningVerdict = QualityVerdict::ToCheck;
            }
        }

        void detectHolesFromMaskThumbnail(const cv::Mat& maskThumb, double thumbScale,
                                          const cv::Size& canvasSize, const QualityThresholds& thresholds,
                                          QualityReport& report) {
            if (maskThumb.empty() || thumbScale <= 0.0) return;

            cv::Mat holeMask;
            cv::compare(maskThumb, VALID_MASK_VALUE, holeMask, cv::CMP_NE);

            cv::Mat labels;
            cv::Mat stats;
            cv::Mat centroids;
            const int count = cv::connectedComponentsWithStats(holeMask, labels, stats, centroids, 8, CV_32S);
            const double invScale = 1.0 / thumbScale;
            const double areaScale = invScale * invScale;

            for (int label = 1; label < count; ++label) {
                const int left = stats.at<int>(label, cv::CC_STAT_LEFT);
                const int top = stats.at<int>(label, cv::CC_STAT_TOP);
                const int width = stats.at<int>(label, cv::CC_STAT_WIDTH);
                const int height = stats.at<int>(label, cv::CC_STAT_HEIGHT);
                // Ignore les marges extérieures qui touchent le bord du canevas (décalages normaux des tuiles).
                if (left <= 0 || top <= 0 ||
                    left + width >= maskThumb.cols || top + height >= maskThumb.rows) {
                    continue;
                }

                const int thumbArea = stats.at<int>(label, cv::CC_STAT_AREA);
                const int fullArea = static_cast<int>(std::llround(static_cast<double>(thumbArea) * areaScale));
                if (fullArea < thresholds.minHolePixels) continue;

                const int bx = static_cast<int>(std::floor(left * invScale));
                const int by = static_cast<int>(std::floor(top * invScale));
                const int bw = std::max(1, static_cast<int>(std::ceil(width * invScale)));
                const int bh = std::max(1, static_cast<int>(std::ceil(height * invScale)));

                HoleIssue hole;
                hole.center = {centroids.at<double>(label, 0) * invScale,
                               centroids.at<double>(label, 1) * invScale};
                hole.boundingBox = cv::Rect(bx, by, bw, bh) & cv::Rect(0, 0, canvasSize.width, canvasSize.height);
                hole.pixelCount = fullArea;
                report.holes.push_back(hole);
            }
        }

        void annotateThumbnail(cv::Mat& thumbnail, double thumbScale, const QualityReport& report) {
            if (thumbnail.empty() || thumbScale <= 0.0) return;
            const cv::Scalar holeColor(0, 0, 255);      // Rouge (BGR) pour les trous
            const cv::Scalar seamColor(0, 165, 255);    // Orange (BGR) pour les coutures

            for (const auto& hole : report.holes) {
                const cv::Rect scaledBox(
                    static_cast<int>(std::floor(hole.boundingBox.x * thumbScale)),
                    static_cast<int>(std::floor(hole.boundingBox.y * thumbScale)),
                    std::max(4, static_cast<int>(std::ceil(hole.boundingBox.width * thumbScale))),
                    std::max(4, static_cast<int>(std::ceil(hole.boundingBox.height * thumbScale))));
                cv::rectangle(thumbnail, scaledBox, holeColor, 2);
            }
            for (const auto& seam : report.problematicSeams) {
                const cv::Point center(
                    static_cast<int>(std::llround(seam.center.x * thumbScale)),
                    static_cast<int>(std::llround(seam.center.y * thumbScale)));
                cv::circle(thumbnail, center, 8, seamColor, 2);
            }
        }

    } // namespace

    QualityReport computeQualityMetrics(const QualityInputs& inputs, const QualityThresholds& thresholds) {
        if (inputs.mosaic.imagePath.empty()) {
            throw std::runtime_error("quality_metrics: mosaic image path is empty");
        }

        const IONs::TilePixelReaderClass imageReader(inputs.mosaic.imagePath, {});
        const bool hasProvenance = !inputs.mosaic.provenancePath.empty() &&
                                   std::filesystem::exists(inputs.mosaic.provenancePath);
        const bool hasMask = !inputs.mosaic.maskPath.empty() &&
                             std::filesystem::exists(inputs.mosaic.maskPath);

        cv::Size canvasSize = inputs.mosaic.canvasSize;
        if (canvasSize.width <= 0 || canvasSize.height <= 0) {
            std::string dimError;
            if (!imageReader.getLevelDimensions(0, canvasSize.width, canvasSize.height, dimError)) {
                throw std::runtime_error("quality_metrics: cannot read mosaic dimensions: " + dimError);
            }
        }

        const double thumbScale = std::min(
            1.0, static_cast<double>(THUMBNAIL_MAX_DIM) / static_cast<double>(std::max(canvasSize.width, canvasSize.height)));
        const cv::Size thumbSize(std::max(1, static_cast<int>(std::llround(canvasSize.width * thumbScale))),
                                 std::max(1, static_cast<int>(std::llround(canvasSize.height * thumbScale))));

        cv::Mat thumbnail = cv::Mat::zeros(thumbSize, CV_8UC3);
        cv::Mat maskThumb = cv::Mat(thumbSize, CV_8UC1, cv::Scalar(VALID_MASK_VALUE));

        std::uint64_t validPixels = 0;
        std::uint64_t totalPixels = 0;
        std::uint64_t clippedPixels = 0;
        std::map<SeamKey, SeamAccumulator> seamAccumulators;

        const IONs::TilePixelReaderClass provReader(hasProvenance ? inputs.mosaic.provenancePath : std::filesystem::path{}, {});
        const IONs::TilePixelReaderClass maskReader(hasMask ? inputs.mosaic.maskPath : std::filesystem::path{}, {});

        const cv::Rect canvasRect(0, 0, canvasSize.width, canvasSize.height);

        for (int y = 0; y < canvasSize.height; y += DataNs::BLOCK_SIZE) {
            const int blockH = std::min(DataNs::BLOCK_SIZE, canvasSize.height - y);
            for (int x = 0; x < canvasSize.width; x += DataNs::BLOCK_SIZE) {
                const int blockW = std::min(DataNs::BLOCK_SIZE, canvasSize.width - x);
                const cv::Rect blockRect(x, y, blockW, blockH);
                const cv::Rect paddedRect = cv::Rect(
                    x - SEAM_BAND_RADIUS_PX, y - SEAM_BAND_RADIUS_PX,
                    blockW + 2 * SEAM_BAND_RADIUS_PX, blockH + 2 * SEAM_BAND_RADIUS_PX) & canvasRect;

                cv::Mat paddedImage;
                std::string readError;
                if (!imageReader.readRegion(0, paddedRect, paddedImage, readError)) {
                    throw std::runtime_error("quality_metrics: failed reading mosaic block: " + readError);
                }

                const cv::Rect innerInPadded(
                    blockRect.x - paddedRect.x, blockRect.y - paddedRect.y,
                    blockRect.width, blockRect.height);
                const cv::Mat imageBlock = paddedImage(innerInPadded);

                cv::Mat maskBlock;
                if (hasMask) {
                    if (!maskReader.readRegion(0, blockRect, maskBlock, readError)) {
                        throw std::runtime_error("quality_metrics: failed reading mask block: " + readError);
                    }
                }

                const std::uint64_t blockPixels = static_cast<std::uint64_t>(blockW) * static_cast<std::uint64_t>(blockH);
                totalPixels += blockPixels;
                if (maskBlock.empty()) {
                    validPixels += blockPixels;
                } else {
                    validPixels += static_cast<std::uint64_t>(cv::countNonZero(maskBlock));
                }

                clippedPixels += countClippedPixels(imageBlock, maskBlock);

                // Remplit la vignette et le masque réduit sans réouvrir les fichiers.
                const int tx0 = std::min(thumbSize.width - 1, static_cast<int>(std::floor(blockRect.x * thumbScale)));
                const int ty0 = std::min(thumbSize.height - 1, static_cast<int>(std::floor(blockRect.y * thumbScale)));
                const int tx1 = std::min(thumbSize.width, std::max(tx0 + 1, static_cast<int>(std::ceil((blockRect.x + blockRect.width) * thumbScale))));
                const int ty1 = std::min(thumbSize.height, std::max(ty0 + 1, static_cast<int>(std::ceil((blockRect.y + blockRect.height) * thumbScale))));
                const cv::Rect thumbRect(tx0, ty0, tx1 - tx0, ty1 - ty0);

                cv::Mat resizedRgb;
                cv::resize(toBgr8U(imageBlock), resizedRgb, thumbRect.size(), 0.0, 0.0, cv::INTER_AREA);
                resizedRgb.copyTo(thumbnail(thumbRect));

                if (!maskBlock.empty()) {
                    cv::Mat resizedMask;
                    cv::resize(maskBlock, resizedMask, thumbRect.size(), 0.0, 0.0, cv::INTER_NEAREST);
                    resizedMask.copyTo(maskThumb(thumbRect));
                }

                if (hasProvenance) {
                    cv::Mat paddedProv;
                    if (!provReader.readRegion(0, paddedRect, paddedProv, readError)) {
                        throw std::runtime_error("quality_metrics: failed reading provenance block: " + readError);
                    }
                    const cv::Mat paddedLum = toNormalizedLuminance(paddedImage);
                    cv::Mat gradX;
                    cv::Mat gradY;
                    cv::Sobel(paddedLum, gradX, CV_32F, 1, 0, 3, 1.0 / 8.0);
                    cv::Sobel(paddedLum, gradY, CV_32F, 0, 1, 3, 1.0 / 8.0);
                    cv::Mat paddedGrad;
                    cv::magnitude(gradX, gradY, paddedGrad);

                    accumulateSeamMetrics(paddedProv, paddedLum, paddedGrad, innerInPadded,
                                          paddedRect.tl(), x / DataNs::BLOCK_SIZE, y / DataNs::BLOCK_SIZE,
                                          seamAccumulators);
                }
            }
        }

        QualityReport report;
        report.validCoveragePercent = totalPixels > 0
            ? (PERCENT_FACTOR * static_cast<double>(validPixels) / static_cast<double>(totalPixels))
            : 0.0;
        report.clippedPixelRate = validPixels > 0
            ? (static_cast<double>(clippedPixels) / static_cast<double>(validPixels))
            : 0.0;

        detectHolesFromMaskThumbnail(maskThumb, thumbScale, canvasSize, thresholds, report);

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
            const double meanIntA = acc.sumIntensityA / static_cast<double>(acc.countA);
            const double meanIntB = acc.sumIntensityB / static_cast<double>(acc.countB);
            const double meanGradA = acc.sumGradientA / static_cast<double>(acc.countA);
            const double meanGradB = acc.sumGradientB / static_cast<double>(acc.countB);

            const double intDiff = std::abs(meanIntA - meanIntB);
            const double gradDiff = std::abs(meanGradA - meanGradB);

            if (intDiff > thresholds.maxSeamIntensityDiff || gradDiff > thresholds.maxSeamGradientDiff) {
                SeamIssue issue;
                issue.tileIdA = seamKey.minId;
                issue.tileIdB = seamKey.maxId;
                issue.center = {cx, cy};
                issue.meanIntensityDiff = intDiff;
                issue.gradientDiff = gradDiff;
                report.problematicSeams.push_back(issue);
            }
        }

        evaluatePositioning(inputs, thresholds, report);

        // Verdicts par critère
        if (!report.holes.empty() || report.validCoveragePercent < thresholds.minCoveragePercent) {
            report.coverageVerdict = report.holes.empty() ? QualityVerdict::ToCheck : QualityVerdict::Failed;
        }
        if (!report.problematicSeams.empty()) {
            report.seamVerdict = QualityVerdict::ToCheck;
        }
        if (report.clippedPixelRate > thresholds.maxClippedRate) {
            report.saturationVerdict = QualityVerdict::ToCheck;
        }

        report.overallVerdict = worstVerdict(
            worstVerdict(report.coverageVerdict, report.positioningVerdict),
            worstVerdict(report.seamVerdict, report.saturationVerdict));

        annotateThumbnail(thumbnail, thumbScale, report);
        report.annotatedThumbnail = std::move(thumbnail);
        return report;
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
        nlohmann::json holesJson = nlohmann::json::array();
        for (const auto& h : report.holes) {
            holesJson.push_back({
                {"x", h.center.x},
                {"y", h.center.y},
                {"box", {h.boundingBox.x, h.boundingBox.y, h.boundingBox.width, h.boundingBox.height}},
                {"pixels", h.pixelCount}
            });
        }

        nlohmann::json seamsJson = nlohmann::json::array();
        for (const auto& s : report.problematicSeams) {
            seamsJson.push_back({
                {"tileIdA", s.tileIdA},
                {"tileIdB", s.tileIdB},
                {"x", s.center.x},
                {"y", s.center.y},
                {"meanIntensityDiff", s.meanIntensityDiff},
                {"gradientDiff", s.gradientDiff}
            });
        }

        nlohmann::json rejectedJson = nlohmann::json::array();
        for (const auto& p : report.rejectedPairs) {
            rejectedJson.push_back({p.first, p.second});
        }

        return {
            {"overallVerdict", verdictToString(report.overallVerdict)},
            {"coverage", {
                {"verdict", verdictToString(report.coverageVerdict)},
                {"validPercent", report.validCoveragePercent},
                {"holes", holesJson}
            }},
            {"positioning", {
                {"verdict", verdictToString(report.positioningVerdict)},
                {"medianResidualPx", report.medianResidualPx},
                {"maxResidualPx", report.maxResidualPx},
                {"rejectedPairs", rejectedJson},
                {"isolatedTileIds", report.isolatedTileIds}
            }},
            {"seams", {
                {"verdict", verdictToString(report.seamVerdict)},
                {"problematicSeams", seamsJson}
            }},
            {"saturation", {
                {"verdict", verdictToString(report.saturationVerdict)},
                {"clippedRate", report.clippedPixelRate}
            }}
        };
    }

    QualityReport qualityReportFromJson(const nlohmann::json& json) {
        QualityReport report;
        if (!json.is_object()) return report;

        report.overallVerdict = verdictFromString(json.value("overallVerdict", std::string("ok")));

        if (json.contains("coverage") && json["coverage"].is_object()) {
            const auto& cov = json["coverage"];
            report.coverageVerdict = verdictFromString(cov.value("verdict", std::string("ok")));
            report.validCoveragePercent = cov.value("validPercent", 0.0);
            if (cov.contains("holes") && cov["holes"].is_array()) {
                for (const auto& h : cov["holes"]) {
                    HoleIssue issue;
                    issue.center = {h.value("x", 0.0), h.value("y", 0.0)};
                    issue.pixelCount = h.value("pixels", 0);
                    if (h.contains("box") && h["box"].is_array() && h["box"].size() == 4) {
                        issue.boundingBox = cv::Rect(h["box"][0].get<int>(), h["box"][1].get<int>(),
                                                     h["box"][2].get<int>(), h["box"][3].get<int>());
                    }
                    report.holes.push_back(issue);
                }
            }
        }

        if (json.contains("positioning") && json["positioning"].is_object()) {
            const auto& pos = json["positioning"];
            report.positioningVerdict = verdictFromString(pos.value("verdict", std::string("ok")));
            report.medianResidualPx = pos.value("medianResidualPx", 0.0);
            report.maxResidualPx = pos.value("maxResidualPx", 0.0);
            if (pos.contains("rejectedPairs") && pos["rejectedPairs"].is_array()) {
                for (const auto& p : pos["rejectedPairs"]) {
                    if (p.is_array() && p.size() == 2) {
                        report.rejectedPairs.emplace_back(p[0].get<int>(), p[1].get<int>());
                    }
                }
            }
            if (pos.contains("isolatedTileIds") && pos["isolatedTileIds"].is_array()) {
                for (const auto& id : pos["isolatedTileIds"]) {
                    report.isolatedTileIds.push_back(id.get<int>());
                }
            }
        }

        if (json.contains("seams") && json["seams"].is_object()) {
            const auto& seams = json["seams"];
            report.seamVerdict = verdictFromString(seams.value("verdict", std::string("ok")));
            if (seams.contains("problematicSeams") && seams["problematicSeams"].is_array()) {
                for (const auto& s : seams["problematicSeams"]) {
                    SeamIssue issue;
                    issue.tileIdA = s.value("tileIdA", 0);
                    issue.tileIdB = s.value("tileIdB", 0);
                    issue.center = {s.value("x", 0.0), s.value("y", 0.0)};
                    issue.meanIntensityDiff = s.value("meanIntensityDiff", 0.0);
                    issue.gradientDiff = s.value("gradientDiff", 0.0);
                    report.problematicSeams.push_back(issue);
                }
            }
        }

        if (json.contains("saturation") && json["saturation"].is_object()) {
            const auto& sat = json["saturation"];
            report.saturationVerdict = verdictFromString(sat.value("verdict", std::string("ok")));
            report.clippedPixelRate = sat.value("clippedRate", 0.0);
        }

        return report;
    }

} // namespace VerificationNs
