// src/backend/algorithms/brightness_equalization/preparation.cpp
#include "algorithms/brightness_equalization/preparation.h"
#include "algorithms/brightness_equalization/brightness_equalization_types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <stdexcept>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/core/fast_math.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <string>
#include <vector>

namespace BrightnessEqualizationNs {

    namespace {

        constexpr double MAXIMUM_8_BIT_VALUE = 255.0;
        constexpr double MAXIMUM_8_SIGNED_VALUE = 127.0;
        constexpr double MAXIMUM_16_BIT_VALUE = 65535.0;
        constexpr double MAXIMUM_16_SIGNED_VALUE = 32767.0;
        constexpr double MAXIMUM_32_SIGNED_VALUE = 2147483647.0;
        constexpr int MAXIMUM_EFFECTIVE_BIT_DEPTH = 16;
        // Bande alignée sur BLOCK_SIZE (512 lignes) pour éviter de décompresser 8× chaque tuile TIFF.
        constexpr int SOURCE_BAND_TARGET_ROWS = 512;
        constexpr double MASK_MAXIMUM = 255.0;
        constexpr double FULL_VALIDITY_WEIGHT_THRESHOLD = 1.0 - 1e-5;
        constexpr double MINIMUM_BLUR_WEIGHT = 1e-12;

        struct ValidityThresholds {
            double lowThreshold = 0.0;
            double highThreshold = 1.0;
            double channelCeiling = 0.0;
        };

        template <typename Sample>
        // NOLINTNEXTLINE(readability-function-size) -- Calcul parallèle mono-passe du masque de validité par type.
        cv::Mat computeSourceValidityTyped(const cv::Mat& image, const ValidityThresholds& thresholds,
                                           const cv::Mat& luminance) {
            cv::Mat validMask(image.size(), CV_8U);
            const int channels = image.channels();
            const int colorChannels = std::min(channels, 3);
            const int width = image.cols;
            cv::parallel_for_(cv::Range(0, image.rows), [&](const cv::Range& range) {
                for (int row = range.start; row < range.end; ++row) {
                    const auto* pixels = image.ptr<Sample>(row);
                    const auto* lum = luminance.ptr<float>(row);
                    auto* dst = validMask.ptr<std::uint8_t>(row);
                    for (int col = 0; col < width; ++col) {
                        const double l = lum[col];
                        bool valid = (l > thresholds.lowThreshold && l < thresholds.highThreshold);
                        if (valid) {
                            const int base = col * channels;
                            for (int ch = 0; ch < colorChannels; ++ch) {
                                if (!(static_cast<double>(pixels[base + ch]) < thresholds.channelCeiling)) {
                                    valid = false;
                                    break;
                                }
                            }
                        }
                        dst[col] = valid ? static_cast<std::uint8_t>(MASK_MAXIMUM) : 0U;
                    }
                }
            });
            return validMask;
        }

        // NOLINTNEXTLINE(readability-function-size) -- Dispatch par profondeur OpenCV vers la version typée ou générique.
        cv::Mat sourceValidity(
            const cv::Mat& image,
            const Parameters& parameters,
            const cv::Mat& luminance) {
            const double maximumValue =
                image.depth() == CV_16U
                ? static_cast<double>(
                    (std::uint32_t{ 1 } << parameters.effectiveBitDepth) - 1)
                : PreparationClass::maximumValueOfDepth(image.depth());
            const double channelCeiling = maximumValue * parameters.highThreshold;
            const ValidityThresholds thresholds{parameters.lowThreshold, parameters.highThreshold, channelCeiling};
            switch (image.depth()) {
                case CV_8U:
                    return computeSourceValidityTyped<std::uint8_t>(image, thresholds, luminance);
                case CV_16U:
                    return computeSourceValidityTyped<std::uint16_t>(image, thresholds, luminance);
                case CV_32F:
                    return computeSourceValidityTyped<float>(image, thresholds, luminance);
                case CV_64F:
                    return computeSourceValidityTyped<double>(image, thresholds, luminance);
                default: break;
            }
            cv::Mat validMask =
                (luminance > parameters.lowThreshold) &
                (luminance < parameters.highThreshold);
            const int channelCount = std::min(image.channels(), 3);
            for (int channelIndex = 0; channelIndex < channelCount; ++channelIndex) {
                cv::Mat channel;
                cv::extractChannel(image, channel, channelIndex);
                cv::Mat channelValid;
                cv::compare(channel, channelCeiling, channelValid, cv::CMP_LT);
                cv::bitwise_and(validMask, channelValid, validMask);
            }
            return validMask;
        }

        ReducedTile finishReduction(
            ReducedTile tile,
            const Parameters& parameters) {
            // Une valeur invalide ne doit pas contaminer ses voisins au floutage.
            tile.luminance.setTo(0, tile.validMask == 0);

            if (parameters.blurSigma > 0) {
                cv::Mat weights;
                tile.validMask.convertTo(weights, CV_32F, 1.0 / MASK_MAXIMUM);

                cv::GaussianBlur(
                    tile.luminance, tile.luminance,
                    cv::Size(), parameters.blurSigma);
                cv::GaussianBlur(
                    weights, weights,
                    cv::Size(), parameters.blurSigma);

                cv::max(weights, MINIMUM_BLUR_WEIGHT, weights);
                cv::divide(tile.luminance, weights, tile.luminance);
            }

            // Le floutage ne rend pas les pixels invalides de nouveau utilisables.
            tile.luminance.setTo(0, tile.validMask == 0);
            return tile;
        }

    }

    void PreparationClass::validateParameters(const Parameters& parameters) {
        // Vérifié une fois à la construction : une valeur hors domaine est une erreur de configuration,
        // pas un échec d'estimation, d'où l'exception plutôt qu'un résultat vide
        if (parameters.reductionFactor < 1 || !std::isfinite(parameters.blurSigma) || parameters.blurSigma < 0 ||
            parameters.borderMargin < 0 ||
            !std::isfinite(parameters.lowThreshold) || !std::isfinite(parameters.highThreshold) ||
            parameters.lowThreshold < 0 || parameters.highThreshold > 1 || parameters.lowThreshold >= parameters.highThreshold ||
            parameters.effectiveBitDepth < 1 || parameters.effectiveBitDepth > MAXIMUM_EFFECTIVE_BIT_DEPTH ||
            parameters.iterationCount < 1 || !std::isfinite(parameters.huberThreshold) || parameters.huberThreshold <= 0 ||
            !std::isfinite(parameters.gaugeWeight) || parameters.gaugeWeight <= 0)
            throw std::invalid_argument("brightness equalization: invalid parameter (reductionFactor >= 1, "
                                        "iterationCount >= 1, blurSigma >= 0, borderMargin >= 0, "
                                        "0 <= lowThreshold < highThreshold <= 1, effectiveBitDepth in [1, 16], "
                                        "huberThreshold > 0, gaugeWeight > 0)");
    }

    ReducedTile PreparationClass::reduceTile(
        const cv::Mat& tile,
        const Parameters& parameters) {
        if (tile.empty()) return {};

        return reduceTile(
            tile.size(),
            [&tile](const cv::Rect& region) -> cv::Mat {
                return tile(region);
            },
            parameters);
    }

    // NOLINTNEXTLINE(readability-function-size) -- bounded band reduction keeps luminance and validity aligned.
    ReducedTile PreparationClass::reduceTile(
        cv::Size fullSize,
        const RegionReader& readRegion,
        const Parameters& parameters) {
        validateParameters(parameters);
        if (fullSize.width <= 0 || fullSize.height <= 0) return {};

        const cv::Size reducedSize(
            std::max(1, cvRound(
                fullSize.width / static_cast<double>(parameters.reductionFactor))),
            std::max(1, cvRound(
                fullSize.height / static_cast<double>(parameters.reductionFactor))));

        ReducedTile result;
        result.fullSize = fullSize;
        result.luminance = cv::Mat::zeros(reducedSize, CV_32F);
        result.validMask = cv::Mat(
            reducedSize, CV_8U, cv::Scalar(MASK_MAXIMUM));

        const double scaleY =
            fullSize.height / static_cast<double>(reducedSize.height);

        const int reducedRowsPerBand = std::max(
            1, static_cast<int>(std::floor(SOURCE_BAND_TARGET_ROWS / scaleY)));

        for (int firstRow = 0; firstRow < reducedSize.height;
            firstRow += reducedRowsPerBand) {
            const int endRow = std::min(
                firstRow + reducedRowsPerBand, reducedSize.height);
            const int sourceTop =
                static_cast<int>(std::floor(firstRow * scaleY));
            const int sourceBottom = std::min(
                fullSize.height,
                static_cast<int>(std::ceil(endRow * scaleY)));

            const cv::Rect region(
                0, sourceTop, fullSize.width, sourceBottom - sourceTop);
            const cv::Mat pixels = readRegion(region);

            if (pixels.empty() || pixels.size() != region.size())
                throw std::runtime_error(
                    "brightness equalization: invalid source region");

            const cv::Mat luminance =
                computeLuminance(pixels, parameters.effectiveBitDepth);
            const cv::Mat sourceMask =
                sourceValidity(pixels, parameters, luminance);

            cv::Mat horizontalLuminance;
            cv::resize(
                luminance, horizontalLuminance,
                cv::Size(reducedSize.width, pixels.rows),
                0, 0, cv::INTER_AREA);

            cv::Mat sourceWeights;
            sourceMask.convertTo(
                sourceWeights, CV_32F, 1.0 / MASK_MAXIMUM);

            cv::Mat horizontalWeights;
            cv::resize(
                sourceWeights, horizontalWeights,
                cv::Size(reducedSize.width, pixels.rows),
                0, 0, cv::INTER_AREA);

            cv::Mat horizontalMask;
            cv::compare(
                horizontalWeights, FULL_VALIDITY_WEIGHT_THRESHOLD, horizontalMask, cv::CMP_GE);

            for (int row = firstRow; row < endRow; ++row) {
                const double top = row * scaleY;
                const double bottom = (row + 1) * scaleY;
                const int firstSourceRow =
                    static_cast<int>(std::floor(top));
                const int endSourceRow = std::min(
                    sourceBottom,
                    static_cast<int>(std::ceil(bottom)));

                cv::Mat destination = result.luminance.row(row);
                cv::Mat destinationMask = result.validMask.row(row);

                for (int sourceRow = firstSourceRow;
                    sourceRow < endSourceRow; ++sourceRow) {
                    const double overlap =
                        std::min(bottom, static_cast<double>(sourceRow + 1)) -
                        std::max(top, static_cast<double>(sourceRow));
                    if (overlap <= 0) continue;

                    const int localRow = sourceRow - sourceTop;
                    cv::scaleAdd(
                        horizontalLuminance.row(localRow),
                        overlap / scaleY,
                        destination, destination);

                    cv::bitwise_and(
                        destinationMask,
                        horizontalMask.row(localRow),
                        destinationMask);
                }
            }
        }

        return finishReduction(result, parameters);
    }

    ReducedTile PreparationClass::prepareReducedTile(
        const cv::Mat& reducedImage,
        cv::Size fullSize,
        const Parameters& parameters) {
        validateParameters(parameters);
        if (reducedImage.empty() ||
            fullSize.width <= 0 || fullSize.height <= 0)
            return {};

        ReducedTile result;
        result.fullSize = fullSize;
        result.luminance =
            computeLuminance(reducedImage, parameters.effectiveBitDepth);
        result.validMask =
            sourceValidity(reducedImage, parameters, result.luminance);

        return finishReduction(result, parameters);
    }

    std::string PreparationClass::validateInputs(const std::vector<ReducedTile>& tiles,
                                                 const std::vector<NeighbourPair>& pairs) {
        if (tiles.size() < 2) return "brightness equalization: at least 2 tiles are needed";
        if (pairs.empty()) return "brightness equalization: no pair of neighbouring tiles";
      
        for (std::size_t tileIndex = 0; tileIndex < tiles.size(); ++tileIndex) {
            const ReducedTile& tile = tiles[tileIndex];

            if (tile.luminance.empty() ||
                tile.fullSize.width <= 0 || tile.fullSize.height <= 0)
                return "brightness equalization: tile " +
                std::to_string(tileIndex) + " is empty (unreadable?)";

            if (tile.luminance.type() != CV_32FC1 ||
                tile.validMask.type() != CV_8UC1 ||
                tile.validMask.size() != tile.luminance.size())
                return "brightness equalization: invalid luminance or mask for tile " +
                std::to_string(tileIndex);
        }
        const int tileCount = static_cast<int>(tiles.size());
        for (std::size_t pairIndex = 0; pairIndex < pairs.size(); ++pairIndex) {
            const auto& pair = pairs[pairIndex];
            if (pair.tileIndexA < 0 || pair.tileIndexA >= tileCount || pair.tileIndexB < 0 || pair.tileIndexB >= tileCount ||
                pair.tileIndexA == pair.tileIndexB)
                return "brightness equalization: pair " + std::to_string(pairIndex) + " is invalid (" +
                       std::to_string(pair.tileIndexA) + ", " + std::to_string(pair.tileIndexB) + ") for " +
                       std::to_string(tileCount) + " tiles";
        }
        return {};
    }

    cv::Mat PreparationClass::computeLuminance(const cv::Mat& image) {
        return computeLuminance(image, MAXIMUM_EFFECTIVE_BIT_DEPTH);
    }

    cv::Mat PreparationClass::computeLuminance(const cv::Mat& image, int effectiveBitDepth) {
        cv::Mat luminance;
        const double maximumValue = image.depth() == CV_16U
                                        ? static_cast<double>((std::uint32_t{1} << effectiveBitDepth) - 1)
                                        : maximumValueOfDepth(image.depth());
        image.convertTo(luminance, CV_MAKETYPE(CV_32F, image.channels()), 1.0 / maximumValue);
        // RGB, et non BGR : depuis le 24/11/2026 le step intensity-correction prend ses pixels par
        // IONs::readTileLevel, qui rend toujours du RGB (core/io/tile_pixel_reader.h). Les poids de la
        // luminance ne sont pas symétriques (0,299 rouge, 0,587 vert, 0,114 bleu) : se tromper d'ordre
        // échange les poids du rouge et du bleu et fausse les gains, **sans rien casser**.
        if (luminance.channels() == 3) cv::cvtColor(luminance, luminance, cv::COLOR_RGB2GRAY);
        else if (luminance.channels() == 4) cv::cvtColor(luminance, luminance, cv::COLOR_RGBA2GRAY);   // alpha ignoré
        else if (luminance.channels() != 1) cv::extractChannel(luminance, luminance, 0);
        return luminance;
    }

    double PreparationClass::maximumValueOfDepth(int depth) {
        switch (depth) {
            case CV_8U:  return MAXIMUM_8_BIT_VALUE;
            case CV_8S:  return MAXIMUM_8_SIGNED_VALUE;
            case CV_16U: return MAXIMUM_16_BIT_VALUE;
            case CV_16S: return MAXIMUM_16_SIGNED_VALUE;
            case CV_32S: return MAXIMUM_32_SIGNED_VALUE;
            default:     return 1.0;   // flottant : supposé déjà dans [0, 1]
        }
    }

}
