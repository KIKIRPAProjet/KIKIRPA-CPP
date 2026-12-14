// src/backend/algorithms/stitching/match_refinement.cpp
#include "algorithms/stitching/match_refinement.h"

#include "core/data/algorithm_types.h"

#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/core/utility.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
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

        // Rejette un pic ambigu lorsqu'un autre sommet hors du voisinage immédiat atteint presque la même corrélation.
        bool hasDistinctPeak(const cv::Mat& correlation, cv::Point peakLocation, double peakValue) {
            cv::Mat mask(correlation.size(), CV_8UC1, cv::Scalar(MASK_ACTIVE));
            const int exclusionSide = 2 * PEAK_EXCLUSION_RADIUS + 1;
            const cv::Rect exclusion(peakLocation.x - PEAK_EXCLUSION_RADIUS,
                                     peakLocation.y - PEAK_EXCLUSION_RADIUS, exclusionSide, exclusionSide);
            const cv::Rect clamped = exclusion & cv::Rect(0, 0, correlation.cols, correlation.rows);
            if (!clamped.empty()) mask(clamped).setTo(0);
            if (cv::countNonZero(mask) == 0) return true;
            double secondPeak = -1.0;
            cv::minMaxLoc(correlation, nullptr, &secondPeak, nullptr, nullptr, mask);
            return !std::isfinite(secondPeak) || (peakValue - secondPeak) >= MIN_PEAK_SEPARATION;
        }

        bool measureLocalShift(const cv::Mat& templatePatch, const cv::Mat& searchPatch,
                               int searchRadius, cv::Point2d& shift) {
            if (!hasPatchContrast(templatePatch) || !hasPatchContrast(searchPatch)) return false;
            cv::Mat correlation;
            cv::matchTemplate(searchPatch, templatePatch, correlation, cv::TM_CCOEFF_NORMED);
            double maxCorrelation = 0.0;
            cv::Point maxLocation;
            cv::minMaxLoc(correlation, nullptr, &maxCorrelation, nullptr, &maxLocation);
            if (!std::isfinite(maxCorrelation) || maxCorrelation < MIN_REFINEMENT_NCC) return false;
            if (maxLocation.x <= 0 || maxLocation.x >= correlation.cols - 1 ||
                maxLocation.y <= 0 || maxLocation.y >= correlation.rows - 1) return false;
            if (!hasDistinctPeak(correlation, maxLocation, maxCorrelation)) return false;

            const double subX = parabolicPeakOffset(correlation.at<float>(maxLocation.y, maxLocation.x - 1),
                                                    correlation.at<float>(maxLocation.y, maxLocation.x),
                                                    correlation.at<float>(maxLocation.y, maxLocation.x + 1));
            const double subY = parabolicPeakOffset(correlation.at<float>(maxLocation.y - 1, maxLocation.x),
                                                    correlation.at<float>(maxLocation.y, maxLocation.x),
                                                    correlation.at<float>(maxLocation.y + 1, maxLocation.x));
            shift = {static_cast<double>(maxLocation.x - searchRadius) + subX,
                     static_cast<double>(maxLocation.y - searchRadius) + subY};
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

}
