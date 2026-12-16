// src/backend/algorithms/stitching/match_refinement.cpp
#include "algorithms/stitching/match_refinement.h"

#include "core/data/algorithm_types.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tile_pixel_reader.h"

#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/core/utility.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace StitchingNs {

    namespace {

        constexpr int REFINEMENT_HALF_WINDOW = REFINEMENT_WINDOW_SIZE / 2;
        constexpr int MIN_SEARCH_RADIUS = 4;
        constexpr double SEARCH_RADIUS_PER_SCALE = 2.0;
        constexpr double MIN_PATCH_STDDEV = 1e-3;
        constexpr double MIN_REFINEMENT_NCC = 0.5;
        constexpr int PEAK_EXCLUSION_RADIUS = 2;
        constexpr double MIN_PEAK_SEPARATION = 0.02;
        constexpr uchar MASK_ACTIVE = 255;
        constexpr double MIN_PARABOLA_CURVATURE = 1e-9;
        constexpr double HALF_PIXEL = 0.5;

        constexpr int MANUAL_FINE_WINDOW_SIZE = 48;
        constexpr int MANUAL_FINE_MIN_WINDOW_SIZE = 24;
        constexpr int MANUAL_FINE_SEARCH_RADIUS_PX = 16;
        constexpr double MANUAL_FINE_MIN_NCC = 0.65;
        constexpr int MANUAL_FINE_PEAK_EXCLUSION = 3;
        constexpr double MANUAL_FINE_MIN_SEPARATION = 0.03;

        constexpr int MANUAL_COARSE_TARGET_SCALE = 4;
        constexpr int MANUAL_COARSE_WINDOW_SCALED = 64;
        constexpr int MANUAL_COARSE_MIN_WINDOW_SCALED = 16;
        constexpr int MANUAL_COARSE_MIN_LEVEL_SIZE = 64;
        constexpr double MANUAL_COARSE_MIN_NCC = 0.55;
        constexpr int MANUAL_COARSE_PEAK_EXCLUSION = 4;
        constexpr double MANUAL_COARSE_MIN_SEPARATION = 0.03;
        constexpr int MIN_CORRELATION_EXTENT = 3;

        struct LocalRefinementImages {
            const cv::Mat& imageA;
            const cv::Mat& imageB;
            cv::Point originA;
            cv::Point originB;
        };

        void validateRefinementImage(const cv::Mat& image) {
            if (image.depth() != CV_8U && image.depth() != CV_16U) {
                throw std::invalid_argument("match refinement expects 8- or 16-bit integer images");
            }
            if (image.channels() != 1 && image.channels() != 3 && image.channels() != 4) {
                throw std::invalid_argument("match refinement expects 1-, 3-, or 4-channel images");
            }
        }

        cv::Mat convertToFloatGrey(const cv::Mat& image) {
            validateRefinementImage(image);
            cv::Mat grey;
            switch (image.channels()) {
                case 1:
                    grey = image;
                    break;
                case 3:
                    cv::cvtColor(image, grey, cv::COLOR_RGB2GRAY);
                    break;
                case 4:
                    cv::cvtColor(image, grey, cv::COLOR_RGBA2GRAY);
                    break;
                default:
                    throw std::invalid_argument("match refinement expects 1-, 3-, or 4-channel images");
            }
            cv::Mat floatGrey;
            grey.convertTo(floatGrey, CV_32F);
            return floatGrey;
        }

        bool hasPatchContrast(const cv::Mat& patch) {
            cv::Scalar mean;
            cv::Scalar stddev;
            cv::meanStdDev(patch, mean, stddev);
            return stddev[0] >= MIN_PATCH_STDDEV;
        }

        double parabolicPeakOffset(double left, double center, double right) {
            const double denominator = left - 2.0 * center + right;
            if (denominator >= -MIN_PARABOLA_CURVATURE) return 0.0;
            return std::clamp(HALF_PIXEL * (left - right) / denominator, -HALF_PIXEL, HALF_PIXEL);
        }

        struct TemplateMatchCriteria {
            double minNcc;
            int exclusionRadius;
            double minSeparation;
        };

        struct CorrelationPeak {
            cv::Point location;
            double value;
        };

        struct TemplateMatchResult {
            cv::Point2d peakTopLeft;
            double nccScore = 0.0;
        };

        // Rejette un pic ambigu lorsqu'un autre sommet hors du voisinage immédiat atteint presque la même corrélation.
        bool hasDistinctPeakWithParams(const cv::Mat& correlation, CorrelationPeak peak,
                                       const TemplateMatchCriteria& criteria) {
            cv::Mat mask(correlation.size(), CV_8UC1, cv::Scalar(MASK_ACTIVE));
            const int exclusionSide = 2 * criteria.exclusionRadius + 1;
            const cv::Rect exclusion(peak.location.x - criteria.exclusionRadius,
                                     peak.location.y - criteria.exclusionRadius, exclusionSide, exclusionSide);
            const cv::Rect clamped = exclusion & cv::Rect(0, 0, correlation.cols, correlation.rows);
            if (!clamped.empty()) mask(clamped).setTo(0);
            if (cv::countNonZero(mask) == 0) return true;
            double secondPeak = -1.0;
            cv::minMaxLoc(correlation, nullptr, &secondPeak, nullptr, nullptr, mask);
            return !std::isfinite(secondPeak) || (peak.value - secondPeak) >= criteria.minSeparation;
        }

        cv::Point2d interpolateSubpixelPeak(const cv::Mat& correlation, cv::Point peakLocation) {
            const double subX = parabolicPeakOffset(correlation.at<float>(peakLocation.y, peakLocation.x - 1),
                                                    correlation.at<float>(peakLocation.y, peakLocation.x),
                                                    correlation.at<float>(peakLocation.y, peakLocation.x + 1));
            const double subY = parabolicPeakOffset(correlation.at<float>(peakLocation.y - 1, peakLocation.x),
                                                    correlation.at<float>(peakLocation.y, peakLocation.x),
                                                    correlation.at<float>(peakLocation.y + 1, peakLocation.x));
            return {static_cast<double>(peakLocation.x) + subX, static_cast<double>(peakLocation.y) + subY};
        }

        bool matchTemplateSubpixel(const cv::Mat& templatePatch, const cv::Mat& searchPatch,
                                   const TemplateMatchCriteria& criteria, TemplateMatchResult& out) {
            if (templatePatch.empty() || searchPatch.empty() ||
                searchPatch.cols < templatePatch.cols + MIN_CORRELATION_EXTENT - 1 ||
                searchPatch.rows < templatePatch.rows + MIN_CORRELATION_EXTENT - 1) {
                return false;
            }
            if (!hasPatchContrast(templatePatch) || !hasPatchContrast(searchPatch)) return false;
            cv::Mat correlation;
            cv::matchTemplate(searchPatch, templatePatch, correlation, cv::TM_CCOEFF_NORMED);
            double maxCorrelation = 0.0;
            cv::Point maxLocation;
            cv::minMaxLoc(correlation, nullptr, &maxCorrelation, nullptr, &maxLocation);
            if (!std::isfinite(maxCorrelation) || maxCorrelation < criteria.minNcc) return false;
            if (maxLocation.x <= 0 || maxLocation.x >= correlation.cols - 1 ||
                maxLocation.y <= 0 || maxLocation.y >= correlation.rows - 1) {
                return false;
            }
            if (!hasDistinctPeakWithParams(correlation, {maxLocation, maxCorrelation}, criteria)) {
                return false;
            }
            out.peakTopLeft = interpolateSubpixelPeak(correlation, maxLocation);
            out.nccScore = maxCorrelation;
            return true;
        }

        bool measureLocalShift(const cv::Mat& templatePatch, const cv::Mat& searchPatch,
                               int searchRadius, cv::Point2d& shift) {
            const TemplateMatchCriteria criteria{MIN_REFINEMENT_NCC, PEAK_EXCLUSION_RADIUS, MIN_PEAK_SEPARATION};
            TemplateMatchResult match;
            if (!matchTemplateSubpixel(templatePatch, searchPatch, criteria, match)) {
                return false;
            }
            shift = {match.peakTopLeft.x - static_cast<double>(searchRadius),
                     match.peakTopLeft.y - static_cast<double>(searchRadius)};
            return true;
        }

        void refineSinglePoint(const LocalRefinementImages& images, int searchRadius,
                               cv::Point2f& pointA, cv::Point2f& pointB) {
            if (!std::isfinite(pointA.x) || !std::isfinite(pointA.y) ||
                !std::isfinite(pointB.x) || !std::isfinite(pointB.y)) return;

            const int localXA = static_cast<int>(std::lround(pointA.x)) - images.originA.x;
            const int localYA = static_cast<int>(std::lround(pointA.y)) - images.originA.y;
            const int localXB = static_cast<int>(std::lround(pointB.x)) - images.originB.x;
            const int localYB = static_cast<int>(std::lround(pointB.y)) - images.originB.y;

            const cv::Rect templateRect(localXA - REFINEMENT_HALF_WINDOW, localYA - REFINEMENT_HALF_WINDOW,
                                        REFINEMENT_WINDOW_SIZE, REFINEMENT_WINDOW_SIZE);
            const int searchSize = REFINEMENT_WINDOW_SIZE + 2 * searchRadius;
            const cv::Rect searchRect(localXB - REFINEMENT_HALF_WINDOW - searchRadius,
                                      localYB - REFINEMENT_HALF_WINDOW - searchRadius, searchSize, searchSize);
            const cv::Rect boundsA(0, 0, images.imageA.cols, images.imageA.rows);
            const cv::Rect boundsB(0, 0, images.imageB.cols, images.imageB.rows);
            if ((templateRect & boundsA) != templateRect || (searchRect & boundsB) != searchRect) return;

            cv::Point2d shift;
            if (!measureLocalShift(convertToFloatGrey(images.imageA(templateRect)),
                                   convertToFloatGrey(images.imageB(searchRect)), searchRadius, shift)) {
                return;
            }
            pointA = {static_cast<float>(localXA + images.originA.x), static_cast<float>(localYA + images.originA.y)};
            pointB = {static_cast<float>(localXB + images.originB.x + shift.x),
                      static_cast<float>(localYB + images.originB.y + shift.y)};
        }

        float computeMedian(std::vector<float>& values) {
            const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
            std::nth_element(values.begin(), middle, values.end());
            if (values.size() % 2 == 0) {
                const float upper = *middle;
                const float lower = *std::max_element(values.begin(), middle);
                return static_cast<float>(HALF_PIXEL) * (lower + upper);
            }
            return *middle;
        }

        void updateMedianTranslation(DataNs::Matches& matches) {
            if (matches.pointsInA.empty()) {
                matches.translationX = 0.f;
                matches.translationY = 0.f;
                return;
            }
            std::vector<float> translationsX;
            std::vector<float> translationsY;
            translationsX.reserve(matches.pointsInA.size());
            translationsY.reserve(matches.pointsInA.size());
            for (std::size_t index = 0; index < matches.pointsInA.size(); ++index) {
                const float deltaX = matches.pointsInA[index].x - matches.pointsInB[index].x;
                const float deltaY = matches.pointsInA[index].y - matches.pointsInB[index].y;
                if (std::isfinite(deltaX) && std::isfinite(deltaY)) {
                    translationsX.push_back(deltaX);
                    translationsY.push_back(deltaY);
                }
            }
            if (translationsX.empty()) return;
            matches.translationX = computeMedian(translationsX);
            matches.translationY = computeMedian(translationsY);
        }

        struct ManualSource {
            cv::Size fullSize;
            const cv::Mat* image = nullptr;
            const IONs::TilePixelReaderClass* reader = nullptr;
            int levelCount = 1;

            bool readLevelZeroPatch(const cv::Rect& region, cv::Mat& out) const {
                const cv::Rect bounds(0, 0, fullSize.width, fullSize.height);
                if (region.empty() || (region & bounds) != region) return false;
                if (image != nullptr) {
                    out = (*image)(region);
                    return !out.empty();
                }
                if (reader != nullptr) {
                    std::string error;
                    return reader->readRegion(0, region, out, error) && !out.empty();
                }
                return false;
            }
        };

        struct CoarsePatch {
            cv::Mat patch;
            cv::Rect rectInScaled;
            cv::Point2d scaledCenter;
            cv::Point2d fullOrigin;
            double scaleX = 1.0;
            double scaleY = 1.0;
        };

        bool isPointInside(cv::Point2f point, cv::Size size) {
            return std::isfinite(point.x) && std::isfinite(point.y) && point.x >= 0.f && point.y >= 0.f &&
                   point.x <= static_cast<float>(size.width) && point.y <= static_cast<float>(size.height);
        }

        struct ManualSourcePair {
            const ManualSource& sourceA;
            const ManualSource& sourceB;
        };

        struct CoarsePatchRequest {
            cv::Point2f fullPoint;
            int desiredHalfScaled = 0;
            int searchRadiusFull = 0;
            bool isSearch = false;
        };

        cv::Rect buildSymmetricPatchRect(cv::Point center, int desiredHalf, cv::Size bounds) {
            const int halfW = std::min({desiredHalf, center.x, bounds.width - center.x});
            const int halfH = std::min({desiredHalf, center.y, bounds.height - center.y});
            if (halfW <= 0 || halfH <= 0) return {};
            return {center.x - halfW, center.y - halfH, 2 * halfW, 2 * halfH};
        }

        int chooseCoarsePyramidLevel(const ManualSource& sourceA, const ManualSource& sourceB) {
            if (sourceA.reader == nullptr || sourceB.reader == nullptr) return 0;
            const int commonLevels = std::min(sourceA.levelCount, sourceB.levelCount);
            for (const int level : {2, 1}) {
                if (commonLevels <= level) continue;
                int widthA = 0;
                int heightA = 0;
                int widthB = 0;
                int heightB = 0;
                std::string error;
                if (sourceA.reader->getLevelDimensions(level, widthA, heightA, error) &&
                    sourceB.reader->getLevelDimensions(level, widthB, heightB, error) &&
                    std::min({widthA, heightA, widthB, heightB}) >= MANUAL_COARSE_MIN_LEVEL_SIZE) {
                    return level;
                }
            }
            return 0;
        }

        cv::Rect buildClampedSearchRect(cv::Point center, std::int64_t halfX, std::int64_t halfY, cv::Size bounds) {
            const auto maxW = static_cast<std::int64_t>(bounds.width);
            const auto maxH = static_cast<std::int64_t>(bounds.height);
            const std::int64_t x0 = std::clamp(static_cast<std::int64_t>(center.x) - halfX, std::int64_t{0}, maxW);
            const std::int64_t y0 = std::clamp(static_cast<std::int64_t>(center.y) - halfY, std::int64_t{0}, maxH);
            const std::int64_t x1 = std::clamp(static_cast<std::int64_t>(center.x) + halfX, x0, maxW);
            const std::int64_t y1 = std::clamp(static_cast<std::int64_t>(center.y) + halfY, y0, maxH);
            return {static_cast<int>(x0), static_cast<int>(y0), static_cast<int>(x1 - x0), static_cast<int>(y1 - y0)};
        }

        bool loadCoarseFromPyramid(const ManualSource& source, int level,
                                   const CoarsePatchRequest& request, CoarsePatch& out) {
            int levelWidth = 0;
            int levelHeight = 0;
            std::string error;
            if (!source.reader->getLevelDimensions(level, levelWidth, levelHeight, error) ||
                levelWidth <= 0 || levelHeight <= 0) {
                return false;
            }
            out.fullOrigin = {0.0, 0.0};
            out.scaleX = static_cast<double>(source.fullSize.width) / static_cast<double>(levelWidth);
            out.scaleY = static_cast<double>(source.fullSize.height) / static_cast<double>(levelHeight);
            out.scaledCenter = {static_cast<double>(request.fullPoint.x) / out.scaleX,
                                static_cast<double>(request.fullPoint.y) / out.scaleY};
            const cv::Point center(static_cast<int>(std::lround(out.scaledCenter.x)),
                                   static_cast<int>(std::lround(out.scaledCenter.y)));
            if (!request.isSearch) {
                out.rectInScaled = buildSymmetricPatchRect(center, request.desiredHalfScaled, {levelWidth, levelHeight});
            } else {
                const auto radX = static_cast<std::int64_t>(
                    std::ceil(static_cast<double>(request.searchRadiusFull) / out.scaleX));
                const auto radY = static_cast<std::int64_t>(
                    std::ceil(static_cast<double>(request.searchRadiusFull) / out.scaleY));
                out.rectInScaled = buildClampedSearchRect(
                    center, static_cast<std::int64_t>(request.desiredHalfScaled) + radX,
                    static_cast<std::int64_t>(request.desiredHalfScaled) + radY, {levelWidth, levelHeight});
            }
            if (out.rectInScaled.empty()) return false;
            return source.reader->readRegion(level, out.rectInScaled, out.patch, error) && !out.patch.empty();
        }

        cv::Rect computeDownscaleCrop(cv::Size fullSize, const CoarsePatchRequest& request) {
            const cv::Point center(static_cast<int>(std::lround(request.fullPoint.x)),
                                   static_cast<int>(std::lround(request.fullPoint.y)));
            const std::int64_t baseHalfFull =
                static_cast<std::int64_t>(request.desiredHalfScaled) * MANUAL_COARSE_TARGET_SCALE;
            if (!request.isSearch) return buildSymmetricPatchRect(center, static_cast<int>(baseHalfFull), fullSize);
            const std::int64_t desiredHalfFull = baseHalfFull + static_cast<std::int64_t>(request.searchRadiusFull);
            return buildClampedSearchRect(center, desiredHalfFull, desiredHalfFull, fullSize);
        }

        bool loadCoarseByDownscaling(const ManualSource& source, const CoarsePatchRequest& request, CoarsePatch& out) {
            const cv::Rect crop = computeDownscaleCrop(source.fullSize, request);
            cv::Mat fullPatch;
            if (crop.width < MANUAL_COARSE_MIN_WINDOW_SCALED * 2 ||
                crop.height < MANUAL_COARSE_MIN_WINDOW_SCALED * 2 ||
                !source.readLevelZeroPatch(crop, fullPatch)) {
                return false;
            }
            const cv::Size scaledSize(std::max(1, crop.width / MANUAL_COARSE_TARGET_SCALE),
                                      std::max(1, crop.height / MANUAL_COARSE_TARGET_SCALE));
            if (scaledSize.width < MANUAL_COARSE_MIN_WINDOW_SCALED ||
                scaledSize.height < MANUAL_COARSE_MIN_WINDOW_SCALED) {
                return false;
            }
            cv::resize(fullPatch, out.patch, scaledSize, 0.0, 0.0, cv::INTER_AREA);
            out.fullOrigin = {static_cast<double>(crop.x), static_cast<double>(crop.y)};
            out.scaleX = static_cast<double>(crop.width) / static_cast<double>(scaledSize.width);
            out.scaleY = static_cast<double>(crop.height) / static_cast<double>(scaledSize.height);
            out.scaledCenter = {(static_cast<double>(request.fullPoint.x) - out.fullOrigin.x) / out.scaleX,
                                (static_cast<double>(request.fullPoint.y) - out.fullOrigin.y) / out.scaleY};
            out.rectInScaled = {0, 0, scaledSize.width, scaledSize.height};
            return true;
        }

        bool loadCoarsePatch(const ManualSource& source, int coarseLevel,
                             const CoarsePatchRequest& request, CoarsePatch& out) {
            return coarseLevel > 0 ? loadCoarseFromPyramid(source, coarseLevel, request, out)
                                   : loadCoarseByDownscaling(source, request, out);
        }

        cv::Point2f runCoarsePass(const ManualSourcePair& sources, ManualPointPair points, int maxSearchRadiusPx) {
            constexpr int HALF_COARSE_WINDOW = MANUAL_COARSE_WINDOW_SCALED / 2;
            const int coarseLevel = chooseCoarsePyramidLevel(sources.sourceA, sources.sourceB);
            CoarsePatch patchA;
            CoarsePatch patchB;
            const CoarsePatchRequest requestA{points.pointA, HALF_COARSE_WINDOW, 0, false};
            const CoarsePatchRequest requestB{points.pointB, HALF_COARSE_WINDOW, maxSearchRadiusPx, true};
            if (!loadCoarsePatch(sources.sourceA, coarseLevel, requestA, patchA) ||
                patchA.patch.cols < MANUAL_COARSE_MIN_WINDOW_SCALED ||
                patchA.patch.rows < MANUAL_COARSE_MIN_WINDOW_SCALED ||
                !loadCoarsePatch(sources.sourceB, coarseLevel, requestB, patchB)) {
                return points.pointB;
            }
            const TemplateMatchCriteria criteria{
                MANUAL_COARSE_MIN_NCC, MANUAL_COARSE_PEAK_EXCLUSION, MANUAL_COARSE_MIN_SEPARATION};
            TemplateMatchResult match;
            if (!matchTemplateSubpixel(convertToFloatGrey(patchA.patch), convertToFloatGrey(patchB.patch),
                                       criteria, match)) {
                return points.pointB;
            }
            const cv::Point2d posInSearch = match.peakTopLeft +
                (patchA.scaledCenter - cv::Point2d(patchA.rectInScaled.x, patchA.rectInScaled.y));
            const cv::Point2d matchedScaledB =
                cv::Point2d(patchB.rectInScaled.x, patchB.rectInScaled.y) + posInSearch;
            const cv::Point2f candidateB(
                static_cast<float>(patchB.fullOrigin.x + matchedScaledB.x * patchB.scaleX),
                static_cast<float>(patchB.fullOrigin.y + matchedScaledB.y * patchB.scaleY));
            return isPointInside(candidateB, sources.sourceB.fullSize) ? candidateB : points.pointB;
        }

        cv::Rect buildFineSearchRect(cv::Point2f candidateB, cv::Size templateSize,
                                     int fineRadius, cv::Size boundsB) {
            const cv::Point centerB(static_cast<int>(std::lround(candidateB.x)),
                                    static_cast<int>(std::lround(candidateB.y)));
            return cv::Rect(centerB.x - templateSize.width / 2 - fineRadius,
                            centerB.y - templateSize.height / 2 - fineRadius,
                            templateSize.width + 2 * fineRadius, templateSize.height + 2 * fineRadius) &
                   cv::Rect(0, 0, boundsB.width, boundsB.height);
        }

        ManualPointRefinementResult finalizeFineMatch(ManualPointPair points, cv::Point2f refinedB,
                                                      const TemplateMatchResult& match, int maxSearchRadiusPx) {
            const double shiftX = static_cast<double>(refinedB.x) - static_cast<double>(points.pointB.x);
            const double shiftY = static_cast<double>(refinedB.y) - static_cast<double>(points.pointB.y);
            const double maxAllowedDistance =
                static_cast<double>(maxSearchRadiusPx) + static_cast<double>(MANUAL_FINE_SEARCH_RADIUS_PX);
            if (std::hypot(shiftX, shiftY) > maxAllowedDistance) {
                return {false, points.pointA, points.pointB, 0.0, 0.0, 0.0};
            }
            return {true, points.pointA, refinedB, shiftX, shiftY, match.nccScore};
        }

        cv::Point2f computeFineRefinedPoint(cv::Point2f pointA, const cv::Rect& templateRectA,
                                            cv::Point searchOriginB, cv::Point2d peakTopLeft) {
            return {static_cast<float>(static_cast<double>(searchOriginB.x) + peakTopLeft.x +
                                       static_cast<double>(pointA.x) - static_cast<double>(templateRectA.x)),
                    static_cast<float>(static_cast<double>(searchOriginB.y) + peakTopLeft.y +
                                       static_cast<double>(pointA.y) - static_cast<double>(templateRectA.y))};
        }

        ManualPointRefinementResult runFinePass(const ManualSourcePair& sources, ManualPointPair points,
                                                cv::Point2f candidateB, int maxSearchRadiusPx) {
            const ManualPointRefinementResult fallback{false, points.pointA, points.pointB, 0.0, 0.0, 0.0};
            const int fineRadius = std::min(MANUAL_FINE_SEARCH_RADIUS_PX, maxSearchRadiusPx);
            const cv::Point centerA(static_cast<int>(std::lround(points.pointA.x)),
                                    static_cast<int>(std::lround(points.pointA.y)));
            const cv::Rect templateRectA = buildSymmetricPatchRect(
                centerA, MANUAL_FINE_WINDOW_SIZE / 2, sources.sourceA.fullSize);
            if (templateRectA.width < MANUAL_FINE_MIN_WINDOW_SIZE ||
                templateRectA.height < MANUAL_FINE_MIN_WINDOW_SIZE) {
                return fallback;
            }
            const cv::Rect searchRectB = buildFineSearchRect(
                candidateB, templateRectA.size(), fineRadius, sources.sourceB.fullSize);
            cv::Mat patchA;
            cv::Mat patchB;
            const TemplateMatchCriteria criteria{
                MANUAL_FINE_MIN_NCC, MANUAL_FINE_PEAK_EXCLUSION, MANUAL_FINE_MIN_SEPARATION};
            TemplateMatchResult match;
            if (!sources.sourceA.readLevelZeroPatch(templateRectA, patchA) ||
                !sources.sourceB.readLevelZeroPatch(searchRectB, patchB) ||
                !matchTemplateSubpixel(convertToFloatGrey(patchA), convertToFloatGrey(patchB), criteria, match)) {
                return fallback;
            }
            const cv::Point2f refinedB = computeFineRefinedPoint(
                points.pointA, templateRectA, searchRectB.tl(), match.peakTopLeft);
            if (!isPointInside(refinedB, sources.sourceB.fullSize)) return fallback;
            return finalizeFineMatch(points, refinedB, match, maxSearchRadiusPx);
        }

        ManualPointRefinementResult refineManualPointCore(const ManualSourcePair& sources, ManualPointPair points,
                                                          int maxSearchRadiusPx) {
            if (maxSearchRadiusPx <= 0 || !isPointInside(points.pointA, sources.sourceA.fullSize) ||
                !isPointInside(points.pointB, sources.sourceB.fullSize)) {
                return {false, points.pointA, points.pointB, 0.0, 0.0, 0.0};
            }
            const int effectiveRadius = std::min(maxSearchRadiusPx, MANUAL_MAX_SEARCH_RADIUS_PX);
            cv::Point2f candidateB = points.pointB;
            if (effectiveRadius > MANUAL_FINE_SEARCH_RADIUS_PX) {
                candidateB = runCoarsePass(sources, points, effectiveRadius);
            }
            return runFinePass(sources, points, candidateB, effectiveRadius);
        }

        bool isRegularFileQuiet(const std::filesystem::path& filePath) {
            if (filePath.empty()) return false;
            std::error_code error;
            return std::filesystem::is_regular_file(filePath, error);
        }

        ManualTileSource resolveExistingTileSource(const ManualTileSource& tile) {
            return {isRegularFileQuiet(tile.source) ? tile.source : std::filesystem::path{},
                    isRegularFileQuiet(tile.pyramid) ? tile.pyramid : std::filesystem::path{}};
        }

        bool servesRegionsCheaply(const ManualTileSource& tile) {
            return !tile.pyramid.empty() ||
                   (!tile.source.empty() && IONs::probeSource(tile.source).servesRegionsCheaply);
        }

        bool supportsInteractiveRead(const ManualTileSource& tile) {
            constexpr std::uint64_t MAX_BLOCK_BYTES = 16ULL * 1024ULL * 1024ULL;
            if (!tile.pyramid.empty()) {
                const IONs::PyramidalTiffReaderClass cache(tile.pyramid);
                if (!cache.regionBlocksFit(MAX_BLOCK_BYTES, true)) return false;
                // Un cache complet remplace la source. Un cache partiel garde le niveau 0 dans la source.
                if (!IONs::TilePixelReaderClass(tile.source, tile.pyramid).readsLevelZeroFromSource())
                    return true;
            }
            return IONs::probeSource(tile.source).servesRegionsCheaply &&
                   IONs::PyramidalTiffReaderClass(tile.source).regionBlocksFit(MAX_BLOCK_BYTES, false);
        }

        ManualPointRefinementResult refineManualPointViaReaders(const ManualTileSource& tileA,
                                                                const ManualTileSource& tileB,
                                                                ManualPointPair points, int maxSearchRadiusPx) {
            const ManualPointRefinementResult fallback{false, points.pointA, points.pointB, 0.0, 0.0, 0.0};
            const bool hasPyramidA = !tileA.pyramid.empty();
            const bool hasPyramidB = !tileB.pyramid.empty();
            const IONs::TilePixelReaderClass readerA =
                hasPyramidA ? IONs::TilePixelReaderClass(tileA.source, tileA.pyramid)
                            : IONs::TilePixelReaderClass(tileA.source, tileA.pyramid, true);
            const IONs::TilePixelReaderClass readerB =
                hasPyramidB ? IONs::TilePixelReaderClass(tileB.source, tileB.pyramid)
                            : IONs::TilePixelReaderClass(tileB.source, tileB.pyramid, true);
            int widthA = 0;
            int heightA = 0;
            int widthB = 0;
            int heightB = 0;
            std::string error;
            if (!readerA.getLevelDimensions(0, widthA, heightA, error) ||
                !readerB.getLevelDimensions(0, widthB, heightB, error) ||
                widthA <= 0 || heightA <= 0 || widthB <= 0 || heightB <= 0) {
                return fallback;
            }
            const ManualSource tileSourceA{
                {widthA, heightA}, nullptr, &readerA, hasPyramidA ? std::max(1, readerA.getLevelCount()) : 1};
            const ManualSource tileSourceB{
                {widthB, heightB}, nullptr, &readerB, hasPyramidB ? std::max(1, readerB.getLevelCount()) : 1};
            return refineManualPointCore({tileSourceA, tileSourceB}, points, maxSearchRadiusPx);
        }

    }

    // NOLINTNEXTLINE(readability-function-size) -- Validation puis raffinement parallèle des correspondances par patch.
    void refineMatchesInRegions(const RefinementRegion& regionA, const RefinementRegion& regionB,
                                int searchRadius, DataNs::Matches& matches) {
        if (regionA.image.empty() || regionB.image.empty() || searchRadius <= 0 ||
            matches.pointsInA.empty() || matches.pointsInA.size() != matches.pointsInB.size()) {
            return;
        }
        validateRefinementImage(regionA.image);
        validateRefinementImage(regionB.image);
        const LocalRefinementImages images{regionA.image, regionB.image, regionA.origin, regionB.origin};
        const auto pointCount = static_cast<int>(matches.pointsInA.size());
        if (pointCount <= 1) {
            refineSinglePoint(images, searchRadius, matches.pointsInA[0], matches.pointsInB[0]);
        } else {
            cv::parallel_for_(cv::Range(0, pointCount), [&](const cv::Range& range) {
                for (int index = range.start; index < range.end; ++index) {
                    const auto pointIndex = static_cast<std::size_t>(index);
                    refineSinglePoint(images, searchRadius, matches.pointsInA[pointIndex],
                                      matches.pointsInB[pointIndex]);
                }
            });
        }
        updateMedianTranslation(matches);
    }

    void refineMatchesAtFullResolution(const cv::Mat& imageA, const cv::Mat& imageB,
                                       DataNs::Matches& matches, double scale) {
        const double effectiveScale = std::isfinite(scale) ? std::max(1.0, scale) : 1.0;
        const int searchRadius = std::max(
            MIN_SEARCH_RADIUS, static_cast<int>(std::ceil(SEARCH_RADIUS_PER_SCALE * effectiveScale)));
        refineMatchesInRegions({imageA, {0, 0}}, {imageB, {0, 0}}, searchRadius, matches);
    }

    ManualPointRefinementResult refineManualPointFromImages(const cv::Mat& imageA, const cv::Mat& imageB,
                                                            ManualPointPair points, int maxSearchRadiusPx) {
        const ManualPointRefinementResult fallback{false, points.pointA, points.pointB, 0.0, 0.0, 0.0};
        if (imageA.empty() || imageB.empty()) return fallback;
        try {
            validateRefinementImage(imageA);
            validateRefinementImage(imageB);
            const ManualSource sourceA{imageA.size(), &imageA, nullptr, 1};
            const ManualSource sourceB{imageB.size(), &imageB, nullptr, 1};
            return refineManualPointCore({sourceA, sourceB}, points, maxSearchRadiusPx);
        } catch (...) {
            return fallback;
        }
    }

    bool canRefineManualPointCheaply(const ManualTileSource& tileA, const ManualTileSource& tileB) {
        const ManualTileSource resolvedA = resolveExistingTileSource(tileA);
        const ManualTileSource resolvedB = resolveExistingTileSource(tileB);
        if ((resolvedA.source.empty() && resolvedA.pyramid.empty()) ||
            (resolvedB.source.empty() && resolvedB.pyramid.empty())) {
            return false;
        }
        return supportsInteractiveRead(resolvedA) && supportsInteractiveRead(resolvedB);
    }

    ManualPointRefinementResult refineInteractivePoint(const ManualTileSource& tileA,
                                                       const ManualTileSource& tileB, ManualPointPair points) {
        const ManualPointRefinementResult skipped{false, points.pointA, points.pointB, 0.0, 0.0, -1.0};
        try {
            const auto a = resolveExistingTileSource(tileA);
            const auto b = resolveExistingTileSource(tileB);
            if (!supportsInteractiveRead(a) || !supportsInteractiveRead(b)) return skipped;
            // Aucun repli sur le décodage intégral dans le gestionnaire de clic.
            return refineManualPointViaReaders(a, b, points, MANUAL_DEFAULT_SEARCH_RADIUS_PX);
        } catch (const std::exception&) {
            return skipped;
        }
    }

    ManualPointRefinementResult refineManualPointFromTiles(const ManualTileSource& tileA,
                                                           const ManualTileSource& tileB,
                                                           ManualPointPair points, int maxSearchRadiusPx) {
        const ManualPointRefinementResult fallback{false, points.pointA, points.pointB, 0.0, 0.0, 0.0};
        if (maxSearchRadiusPx <= 0 || !std::isfinite(points.pointA.x) || !std::isfinite(points.pointA.y) ||
            !std::isfinite(points.pointB.x) || !std::isfinite(points.pointB.y)) {
            return fallback;
        }
        try {
            const ManualTileSource resolvedA = resolveExistingTileSource(tileA);
            const ManualTileSource resolvedB = resolveExistingTileSource(tileB);
            if ((resolvedA.source.empty() && resolvedA.pyramid.empty()) ||
                (resolvedB.source.empty() && resolvedB.pyramid.empty())) {
                return fallback;
            }
            if (!servesRegionsCheaply(resolvedA) || !servesRegionsCheaply(resolvedB)) {
                const cv::Mat fullA = IONs::readTileLevel(resolvedA.source, resolvedA.pyramid, 0);
                const cv::Mat fullB = IONs::readTileLevel(resolvedB.source, resolvedB.pyramid, 0);
                return refineManualPointFromImages(fullA, fullB, points, maxSearchRadiusPx);
            }
            return refineManualPointViaReaders(resolvedA, resolvedB, points, maxSearchRadiusPx);
        } catch (...) {
            return fallback;
        }
    }

}
