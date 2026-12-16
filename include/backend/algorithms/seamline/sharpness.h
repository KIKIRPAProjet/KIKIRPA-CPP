#pragma once

#include <opencv2/core/mat.hpp>

namespace SeamlineSharpnessNs {

    inline constexpr double DEFAULT_SHARPNESS_TERRITORY_WEIGHT = 0.25;

    // Signed local sharpness advantage in [-1, 1]: positive values favor A.
    // Sharpness is the locally averaged Laplacian energy, which responds to
    // focus detail while suppressing isolated pixel noise.
    cv::Mat computeSharpnessAdvantage(const cv::Mat& imageA, const cv::Mat& imageB);

    // Smooth local sharpness advantage over eligible overlap pixels at a macroscopic
    // scale so isolated micro-contrast, specular or noise speckles cancel out.
    cv::Mat smoothSharpnessAdvantage(const cv::Mat& sharpnessAdvantage,
                                     const cv::Mat& eligibleMask);

    // Bias a seam along its traversal axis so the sharper source keeps more overlap.
    // aOwnsLowCoordinate describes whether A is on the left/top side of that axis.
    // The returned map is non-negative and has the same size as the inputs.
    cv::Mat buildTerritoryBias(const cv::Mat& sharpnessAdvantage, bool aOwnsLowCoordinate = true);

    // In a graph-cut overlap, assign pixels to the sharper tile when the local
    // advantage is clear; leave near-ties to the graph-cut result.
    void applySharpnessPriority(const cv::Mat& sharpnessAdvantage,
                                cv::Mat& maskA, cv::Mat& maskB,
                                const cv::Mat& eligibleMask);

}
