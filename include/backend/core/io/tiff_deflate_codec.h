// include/backend/core/io/tiff_deflate_codec.h
#pragma once

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace IONs {

    // Indique si l'encodeur/décodeur DEFLATE natif (zlib) est disponible dans ce build.
    bool hasParallelDeflateCodec();

    // Applique le prédicteur horizontal TIFF (PREDICTOR_HORIZONTAL) puis compresse en flux zlib
    // (COMPRESSION_ADOBE_DEFLATE), strictement compatible avec libtiff.
    // Thread-safe : aucun état partagé, utilisable en parallèle sur tous les cœurs CPU.
    bool encodeDeflateTileWithPredictor(const cv::Mat& paddedTile, int deflateQuality,
                                        std::vector<std::uint8_t>& compressedOut);

    // Décompresse un flux zlib (COMPRESSION_ADOBE_DEFLATE) puis inverse le prédicteur horizontal TIFF.
    // Thread-safe : aucun état partagé.
    bool decodeDeflateTileWithPredictor(const std::uint8_t* compressed, std::size_t compressedSize,
                                        cv::Size tileSize, int imageType, cv::Mat& decodedOut);

}
