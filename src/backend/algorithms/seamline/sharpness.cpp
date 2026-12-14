#include "algorithms/seamline/sharpness.h"

#include <opencv2/core/base.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>

namespace SeamlineSharpnessNs {

    namespace {
        constexpr int SHARPNESS_WINDOW = 9;
        constexpr double SHARPNESS_PREFILTER_SIGMA = 0.8;
        constexpr float SHARPNESS_EPSILON = 1.0e-6F;
        constexpr float PRIORITY_THRESHOLD = 0.2F;
        constexpr unsigned char MASK_BACKGROUND = 0;
        constexpr unsigned char MASK_FOREGROUND = 255;

        cv::Mat computeLocalSharpness(const cv::Mat& image) {
            CV_Assert(!image.empty() && (image.channels() == 1 || image.channels() == 3));

            cv::Mat floatImage;
            // Normalize 16-bit samples before converting to float. At large
            // raw intensities float32 rounding can create false Laplacian
            // energy (and an artificial sharpness preference) on flat tiles.
            const double scale = image.depth() == CV_16U ? 1.0 / 65535.0 : 1.0;
            image.convertTo(floatImage, CV_MAKETYPE(CV_32F, image.channels()), scale);
            cv::GaussianBlur(floatImage, floatImage, cv::Size(0, 0), SHARPNESS_PREFILTER_SIGMA);
            cv::Mat localEnergy = cv::Mat::zeros(image.size(), CV_32F);
            for (int channel = 0; channel < image.channels(); ++channel) {
                cv::Mat sourceChannel;
                cv::extractChannel(floatImage, sourceChannel, channel);
                cv::Mat laplacian;
                cv::Laplacian(sourceChannel, laplacian, CV_32F, 3);
                localEnergy += laplacian.mul(laplacian);
            }
            localEnergy /= static_cast<float>(image.channels());

            cv::Mat smoothedEnergy;
            cv::boxFilter(localEnergy, smoothedEnergy, CV_32F,
                cv::Size(SHARPNESS_WINDOW, SHARPNESS_WINDOW), cv::Point(-1, -1), true,
                cv::BORDER_REFLECT101);
            cv::sqrt(smoothedEnergy, smoothedEnergy);
            return smoothedEnergy;
        }
    }

    cv::Mat computeSharpnessAdvantage(const cv::Mat& imageA, const cv::Mat& imageB) {
        CV_Assert(!imageA.empty() && !imageB.empty() && imageA.size() == imageB.size() &&
                  imageA.channels() == imageB.channels() &&
                  (imageA.channels() == 1 || imageA.channels() == 3));

        const cv::Mat sharpnessA = computeLocalSharpness(imageA);
        const cv::Mat sharpnessB = computeLocalSharpness(imageB);
        double maximumA = 0.0;
        double maximumB = 0.0;
        cv::minMaxLoc(sharpnessA, nullptr, &maximumA);
        cv::minMaxLoc(sharpnessB, nullptr, &maximumB);
        const double intensityScale = std::max(
            cv::norm(imageA, cv::NORM_INF), cv::norm(imageB, cv::NORM_INF)) /
            (imageA.depth() == CV_16U ? 65535.0 : 1.0);
        const double intensityNoiseFloor = intensityScale * intensityScale * 1.0e-10;
        const float epsilon = static_cast<float>(std::max({
            std::max(maximumA, maximumB) * 0.01, intensityNoiseFloor,
            static_cast<double>(SHARPNESS_EPSILON)}));

        cv::Mat denominator = sharpnessA + sharpnessB + epsilon;
        cv::Mat advantage;
        cv::divide(sharpnessA - sharpnessB, denominator, advantage);
        return advantage;
    }

    cv::Mat buildTerritoryBias(const cv::Mat& sharpnessAdvantage, bool aOwnsLowCoordinate) {
        CV_Assert(!sharpnessAdvantage.empty() && sharpnessAdvantage.type() == CV_32F);
        cv::Mat bias(sharpnessAdvantage.size(), CV_32F);
        const int width = sharpnessAdvantage.cols;
        for (int y = 0; y < sharpnessAdvantage.rows; ++y) {
            const float* advantageRow = sharpnessAdvantage.ptr<float>(y);
            float* biasRow = bias.ptr<float>(y);
            for (int x = 0; x < width; ++x) {
                const float position = width > 1 ? static_cast<float>(x) / static_cast<float>(width - 1) : 0.5F;
                const float advantage = std::clamp(advantageRow[x], -1.0F, 1.0F);
                // A owns the left/top side of the seam. Penalize the path on
                // the side of the source that is locally less sharp.
                const float aSidePosition = aOwnsLowCoordinate ? position : 1.0F - position;
                biasRow[x] = advantage >= 0.0F
                    ? advantage * (1.0F - aSidePosition)
                    : -advantage * aSidePosition;
            }
        }
        return bias;
    }

    void applySharpnessPriority(const cv::Mat& sharpnessAdvantage,
                                cv::Mat& maskA, cv::Mat& maskB,
                                const cv::Mat& eligibleMask) {
        CV_Assert(!sharpnessAdvantage.empty() && sharpnessAdvantage.type() == CV_32F &&
                  sharpnessAdvantage.size() == maskA.size() && maskA.size() == maskB.size() &&
                  maskA.type() == CV_8U && maskB.type() == CV_8U &&
                  eligibleMask.type() == CV_8U && eligibleMask.size() == maskA.size());

        for (int y = 0; y < sharpnessAdvantage.rows; ++y) {
            const float* advantageRow = sharpnessAdvantage.ptr<float>(y);
            unsigned char* maskRowA = maskA.ptr<unsigned char>(y);
            unsigned char* maskRowB = maskB.ptr<unsigned char>(y);
            const unsigned char* eligibleRow = eligibleMask.ptr<unsigned char>(y);
            for (int x = 0; x < sharpnessAdvantage.cols; ++x) {
                if (eligibleRow[x] == MASK_BACKGROUND) continue;
                const float advantage = advantageRow[x];
                if (std::abs(advantage) <= PRIORITY_THRESHOLD) continue;
                const bool favorA = advantage > 0.0F;
                maskRowA[x] = favorA ? MASK_FOREGROUND : MASK_BACKGROUND;
                maskRowB[x] = favorA ? MASK_BACKGROUND : MASK_FOREGROUND;
            }
        }
    }

}
