// src/backend/core/data/tile.cpp
#include "core/data/tile.h"
#include <opencv2/core/cvdef.h>
#include <opencv2/core/fast_math.hpp>
#include <opencv2/core/hal/interface.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <stdexcept>

#include <utility>

namespace DataNs {

    namespace {

        // Profondeurs usuelles des acquisitions prises en charge.
        // NOLINTNEXTLINE(readability-magic-numbers)
        constexpr std::array<int, 5> SUPPORTED_BIT_DEPTHS{ 8, 10, 12, 14, 16 };

        constexpr int STORAGE_BITS_8 = 8;
        constexpr int STORAGE_BITS_16 = 16;
        constexpr double PYRAMID_HALF_SCALE = 0.5;

        double maximumForBitDepth(int bitDepth) {
            return static_cast<double>((std::uint32_t{ 1 } << bitDepth) - 1);
        }

    }

    // Construit la fiche et calcule la pyramide. Aucun pixel n'est lu : tout se déduit des dimensions de la pleine résolution.
    // NOLINTNEXTLINE(readability-function-size, bugprone-easily-swappable-parameters) -- Signature publique existante : identité, chemins, dimensions et type.
    TileClass::TileClass(int tileId, std::filesystem::path sourcePath, std::filesystem::path tiffPath, int fullWidth, int fullHeight, int tileType)
        : id(tileId), source(std::move(sourcePath)), tiff(std::move(tiffPath)), type(tileType) {
        for (int levelIndex = 0; levelIndex < LEVEL_COUNT; ++levelIndex) {
            Level& level = pyramid[levelIndex];
            // Même réduction itérative que pyramidal_tiff_writer.cpp (cv::resize avec facteur 0.5) :
            // évite tout niveau de dimension nulle sur de petites tuiles et colle aux dimensions réelles écrites.
            if (levelIndex == 0) {
                level.width = fullWidth;
                level.height = fullHeight;
            } else {
                const Level& previous = pyramid[levelIndex - 1];
                level.width = fullWidth > 0 ? std::max(1, cvRound(previous.width * PYRAMID_HALF_SCALE)) : 0;
                level.height = fullHeight > 0 ? std::max(1, cvRound(previous.height * PYRAMID_HALF_SCALE)) : 0;
            }
            // Nombre de blocs nécessaires pour couvrir le niveau : division arrondie au supérieur, le dernier bloc pouvant être partiel.
            level.blocksCountX = (level.width + BLOCK_SIZE - 1) / BLOCK_SIZE;
            level.blocksCountY = (level.height + BLOCK_SIZE - 1) / BLOCK_SIZE;
            level.greyscale = (CV_MAT_CN(tileType) == 1);
        }
    }

    double storageMaximumOf(int imageType) {
        switch (CV_MAT_DEPTH(imageType)) {
        case CV_8U:
            return maximumForBitDepth(STORAGE_BITS_8);
        case CV_16U:
            return maximumForBitDepth(STORAGE_BITS_16);
        default:
            throw std::invalid_argument(
                "intensity metadata requires unsigned 8-bit or 16-bit pixels");
        }
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- API : maximum observé, puis profondeur déclarée.
    void TileClass::setIntensityMetadata(double maximum, int declaredBitDepth) {
        const double storageMaximum = storageMaximumOf(type);

        if (!std::isfinite(maximum) ||
            (maximum != -1.0 && maximum < 0.0) ||
            maximum > storageMaximum)
            throw std::invalid_argument("invalid observed pixel maximum");

        if (declaredBitDepth != 0) {
            const auto found = std::find(
                SUPPORTED_BIT_DEPTHS.begin(),
                SUPPORTED_BIT_DEPTHS.end(),
                declaredBitDepth);

            if (found == SUPPORTED_BIT_DEPTHS.end())
                throw std::invalid_argument("unsupported effective bit depth");

            const double declaredMaximum = maximumForBitDepth(declaredBitDepth);
            if (declaredMaximum > storageMaximum || maximum > declaredMaximum)
                throw std::invalid_argument(
                    "effective bit depth is inconsistent with pixel values");
        }

        observedMaximum = maximum;
        effectiveBitDepth = declaredBitDepth;
    }

    int TileClass::getEstimatedBitDepth() const {
        if (observedMaximum <= 0.0)
            return 0;

        for (const int bitDepth : SUPPORTED_BIT_DEPTHS) {
            if (observedMaximum <= maximumForBitDepth(bitDepth))
                return bitDepth;
        }

        return 0;
    }

    double effectiveMaximumOf(const TileClass& tile) {
        const int bitDepth = tile.getEffectiveBitDepth();
        return bitDepth == 0
            ? storageMaximumOf(tile.getType())
            : maximumForBitDepth(bitDepth);
    }

}
