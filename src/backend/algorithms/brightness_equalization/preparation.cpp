// src/backend/algorithms/brightness_equalization/preparation.cpp
#include "algorithms/brightness_equalization/preparation.h"
#include "algorithms/brightness_equalization/brightness_equalization_types.h"

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <opencv2/core/fast_math.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <string>
#include <vector>

namespace BrightnessEqualizationNs {

    namespace {

        constexpr double PROMOTED_8_BIT_SCALE = 257.0;
        constexpr double MAXIMUM_8_BIT_VALUE = 255.0;
        constexpr double MAXIMUM_8_SIGNED_VALUE = 127.0;
        constexpr double MAXIMUM_16_BIT_VALUE = 65535.0;
        constexpr double MAXIMUM_16_SIGNED_VALUE = 32767.0;
        constexpr double MAXIMUM_32_SIGNED_VALUE = 2147483647.0;

    }

    void PreparationClass::validateParameters(const Parameters& parameters) {
        // Vérifié une fois à la construction : une valeur hors domaine est une erreur de configuration,
        // pas un échec d'estimation, d'où l'exception plutôt qu'un résultat vide
        if (parameters.reductionFactor < 1 || parameters.blurSigma < 0 || parameters.borderMargin < 0 ||
            parameters.lowThreshold < 0 || parameters.highThreshold > 1 || parameters.lowThreshold >= parameters.highThreshold ||
            parameters.effectiveBitDepth < 1 || parameters.effectiveBitDepth > 16 ||
            parameters.iterationCount < 1 || parameters.huberThreshold <= 0 || parameters.gaugeWeight <= 0)
            throw std::invalid_argument("brightness equalization: invalid parameter (reductionFactor >= 1, "
                                        "iterationCount >= 1, blurSigma >= 0, borderMargin >= 0, "
                                        "0 <= lowThreshold < highThreshold <= 1, effectiveBitDepth in [1, 16], "
                                        "huberThreshold > 0, gaugeWeight > 0)");
    }

    ReducedTile PreparationClass::reduceTile(const cv::Mat& tile, const Parameters& parameters) {
        if (tile.empty()) return {};
        // Réduction AVANT la conversion en luminance : la tuile n'est jamais copiée en flottant pleine résolution
        // (1,2 Go pour une tuile couleur de 100 Mpx). La luminance et la moyenne INTER_AREA sont linéaires,
        // l'ordre ne change pas le résultat. Une tuile 8 bits passe d'abord en 16 bits (× 257) pour que la moyenne
        // ne soit pas arrondie au 1/255.
        cv::Mat source = tile;
        if (tile.depth() == CV_8U) tile.convertTo(source, CV_MAKETYPE(CV_16U, tile.channels()), PROMOTED_8_BIT_SCALE);
        const cv::Size reducedSize(std::max(1, cvRound(tile.cols / static_cast<double>(parameters.reductionFactor))),
                                   std::max(1, cvRound(tile.rows / static_cast<double>(parameters.reductionFactor))));
        cv::Mat reducedImage;
        cv::resize(source, reducedImage, reducedSize, 0, 0, cv::INTER_AREA);
        Parameters normalizationParameters = parameters;
        if (tile.depth() == CV_8U) normalizationParameters.effectiveBitDepth = 16;
        return prepareReducedTile(reducedImage, tile.size(), normalizationParameters);
    }

    ReducedTile PreparationClass::prepareReducedTile(const cv::Mat& reducedImage, cv::Size fullSize,
                                                     const Parameters& parameters) {
        if (reducedImage.empty() || fullSize.area() <= 0) return {};
        ReducedTile reducedTile;
        reducedTile.luminance = computeLuminance(reducedImage, parameters.effectiveBitDepth);
        if (parameters.blurSigma > 0)
            cv::GaussianBlur(reducedTile.luminance, reducedTile.luminance, cv::Size(0, 0), parameters.blurSigma);
        reducedTile.fullSize = fullSize;
        return reducedTile;
    }

    std::string PreparationClass::validateInputs(const std::vector<ReducedTile>& tiles,
                                                 const std::vector<NeighbourPair>& pairs) {
        if (tiles.size() < 2) return "brightness equalization: at least 2 tiles are needed";
        if (pairs.empty()) return "brightness equalization: no pair of neighbouring tiles";
        for (std::size_t tileIndex = 0; tileIndex < tiles.size(); ++tileIndex)
            if (tiles[tileIndex].luminance.empty() || tiles[tileIndex].fullSize.area() <= 0)
                return "brightness equalization: tile " + std::to_string(tileIndex) + " is empty (unreadable?)";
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
        return computeLuminance(image, 16);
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
