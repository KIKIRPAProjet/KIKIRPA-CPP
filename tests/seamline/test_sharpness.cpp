#include "algorithms/seamline/sharpness.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <cmath>

// Test fixtures intentionally use compact constants and simple parameter groups.
// NOLINTBEGIN(readability-magic-numbers,bugprone-easily-swappable-parameters)

namespace {

    cv::Mat makeCheckerboard(int size, int cellSize, float low, float high) {
        cv::Mat image(size, size, CV_32F);
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
                image.at<float>(y, x) = ((x / cellSize + y / cellSize) % 2 == 0) ? low : high;
        return image;
    }

}  // namespace

TEST(SeamlineSharpness, FavorsFocusedDetailOverBlurredDetail) {
    const cv::Mat focused = makeCheckerboard(81, 5, 100.0F, 200.0F);
    cv::Mat blurred;
    cv::GaussianBlur(focused, blurred, cv::Size(0, 0), 2.0);

    const cv::Mat advantage = SeamlineSharpnessNs::computeSharpnessAdvantage(focused, blurred);
    EXPECT_GT(advantage.at<float>(40, 40), 0.2F);
}

TEST(SeamlineSharpness, ReversingInputsReversesAdvantage) {
    const cv::Mat focused = makeCheckerboard(81, 5, 100.0F, 200.0F);
    cv::Mat blurred;
    cv::GaussianBlur(focused, blurred, cv::Size(0, 0), 2.0);

    const cv::Mat forward = SeamlineSharpnessNs::computeSharpnessAdvantage(focused, blurred);
    const cv::Mat reverse = SeamlineSharpnessNs::computeSharpnessAdvantage(blurred, focused);
    EXPECT_LE(cv::norm(forward + reverse, cv::NORM_INF), 1e-6);
}

TEST(SeamlineSharpness, IdenticalImagesHaveNoTerritoryPreference) {
    const cv::Mat image = makeCheckerboard(31, 4, 20.0F, 220.0F);
    const cv::Mat advantage = SeamlineSharpnessNs::computeSharpnessAdvantage(image, image);
    EXPECT_EQ(cv::countNonZero(advantage), 0);
    EXPECT_EQ(cv::countNonZero(SeamlineSharpnessNs::buildTerritoryBias(advantage)), 0);
}

TEST(SeamlineSharpness, BiasFollowsTileSideForHorizontalAndVerticalSolves) {
    const cv::Mat advantage(3, 5, CV_32F, cv::Scalar(1.0F));
    const cv::Mat aOnLowSide = SeamlineSharpnessNs::buildTerritoryBias(advantage, true);
    const cv::Mat aOnHighSide = SeamlineSharpnessNs::buildTerritoryBias(advantage, false);

    EXPECT_GT(aOnLowSide.at<float>(1, 0), aOnLowSide.at<float>(1, 4));
    EXPECT_GT(aOnHighSide.at<float>(1, 4), aOnHighSide.at<float>(1, 0));
}

TEST(SeamlineSharpness, DoesNotRestorePixelsExcludedByEarlierTilePairs) {
    const cv::Mat advantage(2, 4, CV_32F, cv::Scalar(1.0F));
    cv::Mat maskA(2, 4, CV_8U, cv::Scalar(0));
    cv::Mat maskB(2, 4, CV_8U, cv::Scalar(255));
    cv::Mat eligible(2, 4, CV_8U, cv::Scalar(255));
    eligible.col(0).setTo(0);  // Simulates a prior exclusion at a three/four-tile junction.

    SeamlineSharpnessNs::applySharpnessPriority(advantage, maskA, maskB, eligible);

    EXPECT_EQ(maskA.at<unsigned char>(0, 0), 0);
    EXPECT_EQ(maskB.at<unsigned char>(0, 0), 255);
    EXPECT_EQ(cv::countNonZero(maskA.colRange(1, 4)), 6);
    EXPECT_EQ(cv::countNonZero(maskB.colRange(1, 4)), 0);
}

TEST(SeamlineSharpness, DenoisesBeforeEstimatingSharpness) {
    const int size = 81;
    cv::RNG random(12345);
    cv::Mat noise(size, size, CV_32F);
    cv::Mat noisy(size, size, CV_32F, cv::Scalar(2.0F));
    random.fill(noise, cv::RNG::NORMAL, cv::Scalar(0.0), cv::Scalar(0.3));
    noisy += noise;
    const cv::Mat darkDetail = makeCheckerboard(size, 5, 0.5F, 3.5F);
    EXPECT_GT(cv::mean(SeamlineSharpnessNs::computeSharpnessAdvantage(darkDetail, noisy)).val[0], 0.0);

    random.fill(noise, cv::RNG::NORMAL, cv::Scalar(0.0), cv::Scalar(800.0));
    cv::Mat infraredNoiseFloat = noise + 13000.0;
    cv::Mat infraredNoise;
    infraredNoiseFloat.convertTo(infraredNoise, CV_16U);
    const cv::Mat infraredDetail = makeCheckerboard(size, 5, 9000.0F, 17000.0F);
    cv::Mat infraredDetail16;
    infraredDetail.convertTo(infraredDetail16, CV_16U);
    EXPECT_GT(cv::mean(SeamlineSharpnessNs::computeSharpnessAdvantage(
                          infraredDetail16, infraredNoise)).val[0], 0.0);
}

TEST(SeamlineSharpness, SmoothSharpnessAdvantageSuppressesIsolatedSpeckles) {
    constexpr int SIZE = 120;
    constexpr int PATCH = 5;
    constexpr int STEP = 12;
    cv::Mat advantage(SIZE, SIZE, CV_32F, cv::Scalar(0.0F));
    int count = 0;
    for (int y = 0; y + PATCH <= SIZE; y += STEP) {
        for (int x = 0; x + PATCH <= SIZE; x += STEP) {
            const float sign = (count++ % 2 == 0) ? 0.8F : -0.8F;
            advantage(cv::Rect(x, y, PATCH, PATCH)).setTo(sign);
        }
    }
    const cv::Mat eligible(SIZE, SIZE, CV_8U, cv::Scalar(255));
    const cv::Mat smoothed = SeamlineSharpnessNs::smoothSharpnessAdvantage(advantage, eligible);
    double minVal = 0.0;
    double maxVal = 0.0;
    cv::minMaxLoc(smoothed, &minVal, &maxVal);
    EXPECT_LT(std::abs(minVal), 0.2);
    EXPECT_LT(std::abs(maxVal), 0.2);

    cv::Mat maskA(SIZE, SIZE, CV_8U, cv::Scalar(0));
    cv::Mat maskB(SIZE, SIZE, CV_8U, cv::Scalar(0));
    maskA.colRange(0, SIZE / 2).setTo(255);
    maskB.colRange(SIZE / 2, SIZE).setTo(255);
    const cv::Mat expectedA = maskA.clone();
    const cv::Mat expectedB = maskB.clone();
    SeamlineSharpnessNs::applySharpnessPriority(advantage, maskA, maskB, eligible);
    EXPECT_EQ(cv::countNonZero(maskA != expectedA), 0);
    EXPECT_EQ(cv::countNonZero(maskB != expectedB), 0);
}

TEST(SeamlineSharpness, SmoothSharpnessAdvantagePreservesCoherentFocusDifference) {
    const cv::Mat focused = makeCheckerboard(120, 5, 100.0F, 200.0F);
    cv::Mat blurred;
    cv::GaussianBlur(focused, blurred, cv::Size(0, 0), 2.0);
    const cv::Mat advantage = SeamlineSharpnessNs::computeSharpnessAdvantage(focused, blurred);
    const cv::Mat eligible(focused.size(), CV_8U, cv::Scalar(255));
    const cv::Mat smoothed = SeamlineSharpnessNs::smoothSharpnessAdvantage(advantage, eligible);
    EXPECT_GT(smoothed.at<float>(60, 60), 0.25F);
}

// NOLINTEND(readability-magic-numbers,bugprone-easily-swappable-parameters)
