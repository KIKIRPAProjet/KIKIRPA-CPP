// src/backend/core/io/tiff_deflate_codec.cpp
#include "core/io/tiff_deflate_codec.h"

#include <opencv2/core/hal/interface.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#ifdef KIKIRPA_HAS_ZLIB
#include <zlib.h>
#endif

namespace IONs {

    namespace {

        template <typename SampleT>
        void applyHorizontalPredictorRow(const SampleT* src, SampleT* dst, int rowSamples, int channels) {
            for (int i = 0; i < channels; ++i) dst[i] = src[i];
            for (int i = channels; i < rowSamples; ++i)
                dst[i] = static_cast<SampleT>(src[i] - src[i - channels]);
        }

        template <typename SampleT>
        void undoHorizontalPredictorRow(SampleT* row, int rowSamples, int channels) {
            for (int i = channels; i < rowSamples; ++i)
                row[i] = static_cast<SampleT>(row[i] + row[i - channels]);
        }

    } // namespace

    bool hasParallelDeflateCodec() {
#ifdef KIKIRPA_HAS_ZLIB
        return true;
#else
        return false;
#endif
    }

    bool encodeDeflateTileWithPredictor(const cv::Mat& paddedTile, int deflateQuality,
                                        std::vector<std::uint8_t>& compressedOut) {
#ifdef KIKIRPA_HAS_ZLIB
        if (paddedTile.empty() || !paddedTile.isContinuous()) return false;
        const int depth = paddedTile.depth();
        const int channels = paddedTile.channels();
        if ((depth != CV_8U && depth != CV_16U) || (channels != 1 && channels != 3 && channels != 4))
            return false;

        const std::size_t rawBytes = paddedTile.total() * paddedTile.elemSize();
        std::vector<std::uint8_t> predicted(rawBytes);
        const int rowSamples = paddedTile.cols * channels;
        if (depth == CV_8U) {
            for (int row = 0; row < paddedTile.rows; ++row) {
                const auto* src = paddedTile.ptr<std::uint8_t>(row);
                auto* dst = predicted.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(rowSamples);
                applyHorizontalPredictorRow(src, dst, rowSamples, channels);
            }
        } else {
            for (int row = 0; row < paddedTile.rows; ++row) {
                const auto* src = paddedTile.ptr<std::uint16_t>(row);
                auto* dst = reinterpret_cast<std::uint16_t*>(
                    predicted.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(rowSamples) * sizeof(std::uint16_t));
                applyHorizontalPredictorRow(src, dst, rowSamples, channels);
            }
        }

        const int level = std::clamp(deflateQuality, 1, 9);
        uLongf destLen = compressBound(static_cast<uLong>(rawBytes));
        compressedOut.resize(static_cast<std::size_t>(destLen));
        if (compress2(compressedOut.data(), &destLen, predicted.data(), static_cast<uLong>(rawBytes), level) != Z_OK) {
            compressedOut.clear();
            return false;
        }
        compressedOut.resize(static_cast<std::size_t>(destLen));
        return true;
#else
        (void)paddedTile;
        (void)deflateQuality;
        compressedOut.clear();
        return false;
#endif
    }

    bool decodeDeflateTileWithPredictor(const std::uint8_t* compressed, std::size_t compressedSize,
                                        cv::Size tileSize, int imageType, cv::Mat& decodedOut) {
#ifdef KIKIRPA_HAS_ZLIB
        if (compressed == nullptr || compressedSize == 0 || tileSize.width <= 0 || tileSize.height <= 0)
            return false;
        const int depth = CV_MAT_DEPTH(imageType);
        const int channels = CV_MAT_CN(imageType);
        if ((depth != CV_8U && depth != CV_16U) || (channels != 1 && channels != 3 && channels != 4))
            return false;

        decodedOut.create(tileSize, imageType);
        if (!decodedOut.isContinuous()) return false;
        const std::size_t expectedBytes = decodedOut.total() * decodedOut.elemSize();
        uLongf destLen = static_cast<uLongf>(expectedBytes);
        if (uncompress(decodedOut.data, &destLen, compressed, static_cast<uLong>(compressedSize)) != Z_OK ||
            destLen != static_cast<uLongf>(expectedBytes)) {
            decodedOut.release();
            return false;
        }

        const int rowSamples = tileSize.width * channels;
        if (depth == CV_8U) {
            for (int row = 0; row < tileSize.height; ++row)
                undoHorizontalPredictorRow(decodedOut.ptr<std::uint8_t>(row), rowSamples, channels);
        } else {
            for (int row = 0; row < tileSize.height; ++row)
                undoHorizontalPredictorRow(decodedOut.ptr<std::uint16_t>(row), rowSamples, channels);
        }
        return true;
#else
        (void)compressed;
        (void)compressedSize;
        (void)tileSize;
        (void)imageType;
        decodedOut.release();
        return false;
#endif
    }

}
