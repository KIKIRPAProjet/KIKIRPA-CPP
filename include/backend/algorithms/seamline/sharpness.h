#pragma once

#include <opencv2/core/mat.hpp>

namespace SeamlineSharpnessNs {

    // Signed local sharpness advantage in [-1, 1]: positive values favor A.
    // Sharpness is the locally averaged Laplacian energy, which responds to
    // focus detail while suppressing isolated pixel noise.
    cv::Mat computeSharpnessAdvantage(const cv::Mat& imageA, const cv::Mat& imageB);

    // Bias a left-to-right seam so the sharper source keeps more of the overlap.
    // The returned map is non-negative and has the same size as the inputs.
    cv::Mat buildTerritoryBias(const cv::Mat& sharpnessAdvantage);

    // In a graph-cut overlap, assign pixels to the sharper tile when the local
    // advantage is clear; leave near-ties to the graph-cut result.
    void applySharpnessPriority(const cv::Mat& sharpnessAdvantage,
                                cv::Mat& maskA, cv::Mat& maskB);

}
