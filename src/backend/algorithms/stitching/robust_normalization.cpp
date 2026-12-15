// src/backend/algorithms/stitching/robust_normalization.cpp
#include "algorithms/stitching/robust_normalization.h"

#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace StitchingNs {

    namespace {

        constexpr int CHANNEL_COUNT_RGB = 3;
        constexpr int CHANNEL_COUNT_RGBA = 4;
        constexpr std::size_t HISTOGRAM_SIZE_8BIT = 256;
        constexpr std::size_t HISTOGRAM_SIZE_16BIT = 65536;
        constexpr double LOW_PERCENTILE_FRACTION = 0.005;
        constexpr double HIGH_PERCENTILE_FRACTION = 0.995;
        constexpr double MAX_8BIT_VALUE = 255.0;

        void validateInput(const cv::Mat& image, const cv::Mat& mask) {
            if (image.dims != 2 || (image.depth() != CV_8U && image.depth() != CV_16U) ||
                (image.channels() != 1 && image.channels() != CHANNEL_COUNT_RGB && image.channels() != CHANNEL_COUNT_RGBA)) {
                throw std::invalid_argument("robustTo8Bit expects a 2D 8- or 16-bit image with 1, 3, or 4 channels");
            }
            if (!mask.empty() && (mask.type() != CV_8UC1 || mask.size() != image.size())) {
                throw std::invalid_argument("robustTo8Bit mask must be CV_8UC1 with the same size as image");
            }
        }

        struct RowLayout {
            int width = 0;
            int channelStride = 0;
            int sampledChannels = 0;
        };

        template <typename SampleT>
        std::uint64_t accumulateRow(const SampleT* rowPtr, const uchar* maskPtr, const RowLayout& layout,
                                    std::vector<std::uint64_t>& histogram) {
            std::uint64_t count = 0;
            for (int column = 0; column < layout.width; ++column) {
                if (maskPtr != nullptr && maskPtr[column] == 0) continue;
                const SampleT* pixel = rowPtr + static_cast<std::size_t>(column) * layout.channelStride;
                for (int channel = 0; channel < layout.sampledChannels; ++channel) {
                    ++histogram[pixel[channel]];
                }
                count += static_cast<std::uint64_t>(layout.sampledChannels);
            }
            return count;
        }

        struct MaskedImage {
            const cv::Mat& image;
            const cv::Mat& mask;
        };

        template <typename SampleT>
        std::uint64_t accumulateHistogram(const MaskedImage& input, std::vector<std::uint64_t>& histogram) {
            const RowLayout layout{input.image.cols, input.image.channels(),
                                   std::min(input.image.channels(), CHANNEL_COUNT_RGB)};
            std::uint64_t totalSamples = 0;
            for (int row = 0; row < input.image.rows; ++row) {
                const auto* rowPtr = input.image.ptr<SampleT>(row);
                const uchar* maskPtr = input.mask.empty() ? nullptr : input.mask.ptr<uchar>(row);
                totalSamples += accumulateRow(rowPtr, maskPtr, layout, histogram);
            }
            return totalSamples;
        }

        int findPercentileBin(const std::vector<std::uint64_t>& histogram, std::uint64_t totalSamples,
                              double fraction) {
            const auto targetRank = static_cast<std::uint64_t>(
                std::floor(fraction * static_cast<double>(totalSamples - 1)));
            std::uint64_t cumulative = 0;
            for (std::size_t bin = 0; bin < histogram.size(); ++bin) {
                cumulative += histogram[bin];
                if (cumulative > targetRank) return static_cast<int>(bin);
            }
            return static_cast<int>(histogram.size() - 1);
        }

    }

    // NOLINTNEXTLINE(readability-function-size) -- Histogramme, étirement robuste et préservation du canal alpha RGBA.
    cv::Mat robustTo8Bit(const cv::Mat& image, const cv::Mat& mask) {
        if (image.empty()) return {};
        validateInput(image, mask);

        const bool is16Bit = image.depth() == CV_16U;
        std::vector<std::uint64_t> histogram(is16Bit ? HISTOGRAM_SIZE_16BIT : HISTOGRAM_SIZE_8BIT, 0);
        const MaskedImage maskedInput{image, mask};
        const std::uint64_t totalSamples = is16Bit
            ? accumulateHistogram<std::uint16_t>(maskedInput, histogram)
            : accumulateHistogram<std::uint8_t>(maskedInput, histogram);

        const int outputType = CV_MAKETYPE(CV_8U, image.channels());
        if (totalSamples == 0) return cv::Mat::zeros(image.size(), outputType);

        const int lowBin = findPercentileBin(histogram, totalSamples, LOW_PERCENTILE_FRACTION);
        const int highBin = findPercentileBin(histogram, totalSamples, HIGH_PERCENTILE_FRACTION);
        if (highBin <= lowBin) return cv::Mat::zeros(image.size(), outputType);

        const double scale = MAX_8BIT_VALUE / static_cast<double>(highBin - lowBin);
        const double shift = -static_cast<double>(lowBin) * scale;
        cv::Mat output;
        image.convertTo(output, outputType, scale, shift);
        if (image.channels() == CHANNEL_COUNT_RGBA) {
            // Préserve le canal alpha d'origine au lieu de lui appliquer l'étirement de contraste RGB.
            const int width = image.cols;
            constexpr unsigned int SHIFT_16_TO_8 = 8U;
            if (is16Bit) {
                for (int row = 0; row < image.rows; ++row) {
                    const auto* src = image.ptr<std::uint16_t>(row);
                    auto* dst = output.ptr<std::uint8_t>(row);
                    for (int col = 0; col < width; ++col)
                        dst[static_cast<std::size_t>(col) * 4 + 3] =
                            static_cast<std::uint8_t>(src[static_cast<std::size_t>(col) * 4 + 3] >> SHIFT_16_TO_8);
                }
            } else {
                for (int row = 0; row < image.rows; ++row) {
                    const auto* src = image.ptr<std::uint8_t>(row);
                    auto* dst = output.ptr<std::uint8_t>(row);
                    for (int col = 0; col < width; ++col)
                        dst[static_cast<std::size_t>(col) * 4 + 3] = src[static_cast<std::size_t>(col) * 4 + 3];
                }
            }
        }
        return output;
    }

}
