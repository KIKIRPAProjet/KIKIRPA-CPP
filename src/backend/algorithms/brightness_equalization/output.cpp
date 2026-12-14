// src/backend/algorithms/brightness_equalization/output.cpp
#include "algorithms/brightness_equalization/output.h"

#include "algorithms/brightness_equalization/brightness_equalization_types.h"
#include "algorithms/brightness_equalization/preparation.h"

#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/core/utility.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace BrightnessEqualizationNs {

    namespace {

        constexpr unsigned char CLIPPED_PIXEL = 255;
        constexpr int FORMATTED_NUMBER_SIZE = 64;      // tampon de formatNumber, largement suffisant pour un double
        constexpr double MAXIMUM_16_BIT_VALUE = 65535.0;

        // Profondeur de sortie et facteur d'échelle de la correction, selon la profondeur d'entrée.
        struct DepthConversion {
            int outputDepth = CV_16U;
            double scale = 1.0;                          // entier : ramène sur 0-65535 (8 bits : × 257)
            double maximumValue = MAXIMUM_16_BIT_VALUE;  // valeur maximale de la sortie
            bool isFloatingPoint = false;                // flottant : même type en sortie, pas d'arrondi
        };

        // Tout ce qu'il faut pour corriger une ligne de la région ; `corrected` partage ses pixels avec la sortie.
        struct RegionCorrection {
            cv::Mat region;
            cv::Mat corrected;
            RegionInTile placement;
            double gain = 1.0;
            double fieldStrength = 0.0;
            DepthConversion conversion;
            std::vector<double> columnExp;   // exp(-c · u²) de chaque colonne de la région
            cv::Mat clippedMask;
        };

        // Nombre écrit avec `decimalCount` chiffres après la virgule
        std::string formatNumber(double value, int decimalCount) {
            char buffer[FORMATTED_NUMBER_SIZE];
            std::snprintf(buffer, sizeof buffer, "%.*f", decimalCount, value);
            return buffer;
        }

        // Gains séparés par des espaces, 4 décimales
        std::string formatGains(const std::vector<double>& gains) {
            std::string text;
            for (std::size_t gainIndex = 0; gainIndex < gains.size(); ++gainIndex)
                text += (gainIndex ? " " : "") + formatNumber(gains[gainIndex], 4);
            return text;
        }

        // Une ligne du bilan : écart moyen, variation basse fréquence et résidus
        std::string formatQualityLine(const char* label, const QualityReport& qualityReport) {
            return std::string("  ") + label + " mean difference " + formatNumber(qualityReport.meanDifference, 2) +
                   " %, low-frequency variation " + formatNumber(qualityReport.lowFrequencyVariation, 2) +
                   " %, residual RMS " + formatNumber(qualityReport.residualRms, 2) + " %, median residual " +
                   formatNumber(qualityReport.medianResidual, 2) + " %\n";
        }

        DepthConversion makeDepthConversion(int depth) {
            if (depth == CV_32F || depth == CV_64F) return {depth, 1.0, 1.0, true};
            if (depth == CV_8U || depth == CV_16U) {
                return {CV_16U, MAXIMUM_16_BIT_VALUE / PreparationClass::maximumValueOfDepth(depth),
                        MAXIMUM_16_BIT_VALUE, false};
            }
            throw std::invalid_argument("brightness correction supports only CV_8U, CV_16U, CV_32F, and CV_64F");
        }

        // Carré de la coordonnée normalisée sur [−1, 1] du centre du pixel `pixelIndex`, sur `length` pixels.
        double squaredNormalizedCoordinate(int pixelIndex, int length) {
            const double normalizedCoordinate = 2.0 * (pixelIndex + 0.5) / length - 1.0;
            return normalizedCoordinate * normalizedCoordinate;
        }

        struct IntegerLutScaling {
            unsigned int clipThreshold = 0;
            std::uint16_t alphaScale = 1;
        };

        std::vector<double> computeColumnExp(int regionWidth, const RegionInTile& placement, double fieldStrength) {
            std::vector<double> columnExp(static_cast<std::size_t>(regionWidth), 1.0);
            if (fieldStrength == 0.0) return columnExp;
            for (int column = 0; column < regionWidth; ++column) {
                const double squaredU =
                    squaredNormalizedCoordinate(placement.origin.x + column, placement.tileSize.width);
                columnExp[static_cast<std::size_t>(column)] = std::exp(-fieldStrength * squaredU);
            }
            return columnExp;
        }

        template <typename InputSample>
        // NOLINTNEXTLINE(readability-function-size) -- Boucles spécialisées par nombre de canaux (RGB, gris, RGBA).
        void applyIntegerLut(const RegionCorrection& correction, const std::vector<std::uint16_t>& lut,
                             const IntegerLutScaling& scaling) {
            const unsigned int clipThreshold = scaling.clipThreshold;
            const std::uint16_t alphaScale = scaling.alphaScale;
            const int channelCount = correction.region.channels();
            const int colorChannels = channelCount == 4 ? 3 : channelCount;
            const int width = correction.region.cols;
            const bool trackClipped = !correction.clippedMask.empty();

            cv::Mat corrected = correction.corrected;
            cv::Mat clippedMask = correction.clippedMask;

            cv::parallel_for_(cv::Range(0, correction.region.rows), [&](const cv::Range& range) {
                for (int row = range.start; row < range.end; ++row) {
                    const auto* src = correction.region.ptr<InputSample>(row);
                    auto* dst = corrected.ptr<std::uint16_t>(row);
                    auto* clipped = trackClipped ? clippedMask.ptr<unsigned char>(row) : nullptr;
                    if (channelCount == 3) {
                        for (int col = 0; col < width; ++col) {
                            const int base = col * 3;
                            const unsigned int v0 = src[base];
                            const unsigned int v1 = src[base + 1];
                            const unsigned int v2 = src[base + 2];
                            dst[base] = lut[v0];
                            dst[base + 1] = lut[v1];
                            dst[base + 2] = lut[v2];
                            if (clipped && (v0 >= clipThreshold || v1 >= clipThreshold || v2 >= clipThreshold))
                                clipped[col] = CLIPPED_PIXEL;
                        }
                    } else if (channelCount == 1) {
                        for (int col = 0; col < width; ++col) {
                            const unsigned int v0 = src[col];
                            dst[col] = lut[v0];
                            if (clipped && v0 >= clipThreshold) clipped[col] = CLIPPED_PIXEL;
                        }
                    } else {
                        for (int col = 0; col < width; ++col) {
                            const int base = col * channelCount;
                            bool pixelClipped = false;
                            for (int ch = 0; ch < colorChannels; ++ch) {
                                const unsigned int value = src[base + ch];
                                dst[base + ch] = lut[value];
                                if (value >= clipThreshold) pixelClipped = true;
                            }
                            for (int ch = colorChannels; ch < channelCount; ++ch) {
                                dst[base + ch] = static_cast<std::uint16_t>(
                                    static_cast<unsigned int>(src[base + ch]) * alphaScale);
                            }
                            if (clipped && pixelClipped) clipped[col] = CLIPPED_PIXEL;
                        }
                    }
                }
            });
        }

        template <typename InputSample>
        // NOLINTNEXTLINE(readability-function-size) -- Boucle séparable entière avec suivi d'écrêtage et canal alpha.
        void applyIntegerSeparable(const RegionCorrection& correction, const cv::Range& rowRange) {
            const int channelCount = correction.region.channels();
            const int colorChannels = channelCount == 4 ? 3 : channelCount;
            const int width = correction.region.cols;
            const double maximumValue = correction.conversion.maximumValue;
            const double alphaScale = correction.conversion.scale;
            const bool trackClipped = !correction.clippedMask.empty();
            const double* colExp = correction.columnExp.data();
            cv::Mat corrected = correction.corrected;
            cv::Mat clippedMask = correction.clippedMask;

            for (int row = rowRange.start; row < rowRange.end; ++row) {
                const double squaredRow =
                    squaredNormalizedCoordinate(correction.placement.origin.y + row,
                                                correction.placement.tileSize.height);
                const double rowFactor =
                    std::exp(-correction.fieldStrength * squaredRow) / correction.gain * alphaScale;
                const auto* src = correction.region.ptr<InputSample>(row);
                auto* dst = corrected.ptr<std::uint16_t>(row);
                auto* clipped = trackClipped ? clippedMask.ptr<unsigned char>(row) : nullptr;

                for (int col = 0; col < width; ++col) {
                    const double factor = rowFactor * colExp[col];
                    const int base = col * channelCount;
                    bool pixelClipped = false;
                    for (int ch = 0; ch < colorChannels; ++ch) {
                        const double scaled = static_cast<double>(src[base + ch]) * factor;
                        if (scaled > maximumValue) pixelClipped = true;
                        dst[base + ch] = static_cast<std::uint16_t>(
                            std::clamp(std::round(scaled), 0.0, maximumValue));
                    }
                    for (int ch = colorChannels; ch < channelCount; ++ch) {
                        const double scaled = static_cast<double>(src[base + ch]) * alphaScale;
                        dst[base + ch] = static_cast<std::uint16_t>(
                            std::clamp(std::round(scaled), 0.0, maximumValue));
                    }
                    if (clipped && pixelClipped) clipped[col] = CLIPPED_PIXEL;
                }
            }
        }

        template <typename FloatSample>
        // NOLINTNEXTLINE(readability-function-size) -- Boucle séparable flottante avec suivi d'écrêtage et canal alpha.
        void applyFloatSeparable(const RegionCorrection& correction, const cv::Range& rowRange) {
            const int channelCount = correction.region.channels();
            const int colorChannels = channelCount == 4 ? 3 : channelCount;
            const int width = correction.region.cols;
            const double maximumValue = correction.conversion.maximumValue;
            const double baseScale = correction.conversion.scale / correction.gain;
            const bool trackClipped = !correction.clippedMask.empty();
            const double* colExp = correction.columnExp.data();
            cv::Mat corrected = correction.corrected;
            cv::Mat clippedMask = correction.clippedMask;

            for (int row = rowRange.start; row < rowRange.end; ++row) {
                const double rowFactor = correction.fieldStrength == 0.0
                    ? baseScale
                    : std::exp(-correction.fieldStrength *
                               squaredNormalizedCoordinate(correction.placement.origin.y + row,
                                                           correction.placement.tileSize.height)) * baseScale;
                const auto* src = correction.region.ptr<FloatSample>(row);
                auto* dst = corrected.ptr<FloatSample>(row);
                auto* clipped = trackClipped ? clippedMask.ptr<unsigned char>(row) : nullptr;

                for (int col = 0; col < width; ++col) {
                    const double factor = rowFactor * colExp[col];
                    const int base = col * channelCount;
                    bool pixelClipped = false;
                    for (int ch = 0; ch < colorChannels; ++ch) {
                        const double scaled = static_cast<double>(src[base + ch]) * factor;
                        if (scaled > maximumValue) pixelClipped = true;
                        dst[base + ch] = static_cast<FloatSample>(std::clamp(scaled, 0.0, maximumValue));
                    }
                    for (int ch = colorChannels; ch < channelCount; ++ch) {
                        dst[base + ch] = static_cast<FloatSample>(
                            std::clamp(static_cast<double>(src[base + ch]), 0.0, maximumValue));
                    }
                    if (clipped && pixelClipped) clipped[col] = CLIPPED_PIXEL;
                }
            }
        }

        RegionCorrection prepareCorrection(const cv::Mat& region, const RegionInTile& placement, double gain,
                                           double fieldStrength) {
            const auto conversion = makeDepthConversion(region.depth());
            return {region, cv::Mat(region.size(), CV_MAKETYPE(conversion.outputDepth, region.channels())), placement,
                    gain, fieldStrength, conversion, computeColumnExp(region.cols, placement, fieldStrength), {}};
        }

        void applyCorrection(const RegionCorrection& correction) {
            const int depth = correction.region.depth();
            if (!correction.conversion.isFloatingPoint && correction.fieldStrength == 0.0) {
                if (depth == CV_16U && correction.gain == 1.0) {
                    correction.region.copyTo(correction.corrected);
                    return;
                }
                const unsigned int tableSize = depth == CV_8U ? 256U : 65536U;
                const double factor = correction.conversion.scale / correction.gain;
                std::vector<std::uint16_t> lut(tableSize);
                unsigned int clipThreshold = tableSize;
                for (unsigned int sample = 0; sample < tableSize; ++sample) {
                    const double scaled = static_cast<double>(sample) * factor;
                    if (scaled > MAXIMUM_16_BIT_VALUE && clipThreshold == tableSize) clipThreshold = sample;
                    lut[sample] = static_cast<std::uint16_t>(
                        std::clamp(std::round(scaled), 0.0, MAXIMUM_16_BIT_VALUE));
                }
                const IntegerLutScaling scaling{
                    clipThreshold, static_cast<std::uint16_t>(std::round(correction.conversion.scale))};
                if (depth == CV_8U) applyIntegerLut<std::uint8_t>(correction, lut, scaling);
                else applyIntegerLut<std::uint16_t>(correction, lut, scaling);
                return;
            }

            cv::parallel_for_(cv::Range(0, correction.region.rows), [&correction, depth](const cv::Range& range) {
                if (depth == CV_8U) applyIntegerSeparable<std::uint8_t>(correction, range);
                else if (depth == CV_16U) applyIntegerSeparable<std::uint16_t>(correction, range);
                else if (depth == CV_32F) applyFloatSeparable<float>(correction, range);
                else applyFloatSeparable<double>(correction, range);
            });
        }

    }

    cv::Mat OutputClass::correctTile(const cv::Mat& tile, double gain, double fieldStrength) {
        return correctRegion(tile, {cv::Point(0, 0), tile.size()}, gain, fieldStrength);
    }

    cv::Mat OutputClass::correctRegion(const cv::Mat& region, const RegionInTile& placement, double gain,
                                       double fieldStrength) {
        if (region.empty()) return {};
        const auto correction = prepareCorrection(region, placement, gain, fieldStrength);
        applyCorrection(correction);
        return correction.corrected;
    }

    CorrectedRegion OutputClass::correctRegionWithClipping(const cv::Mat& region, const RegionInTile& placement,
                                                           double gain, double fieldStrength) {
        if (region.empty()) return {};
        auto correction = prepareCorrection(region, placement, gain, fieldStrength);
        correction.clippedMask = cv::Mat::zeros(region.size(), CV_8UC1);
        applyCorrection(correction);
        return {correction.corrected, correction.clippedMask};
    }

    std::string OutputClass::buildReport(const EqualizationResult& result) {
        std::string report = "Brightness equalization: " + std::to_string(result.sampleCount) + " samples\n";
        report += "  gains A (global gain)   : " + formatGains(result.gainsA) + "\n";
        report += "  gains B (gain + field)  : " + formatGains(result.gainsB) + "\n";
        report += "  field B: c = " + formatNumber(result.fieldStrength, 4) + " (border " +
                  formatNumber(std::exp(result.fieldStrength), 3) + ", corner " +
                  formatNumber(std::exp(2 * result.fieldStrength), 3) + ")\n";
        report += formatQualityLine("before:", result.before);
        report += formatQualityLine("A     :", result.afterA);
        report += formatQualityLine("B     :", result.afterB);
        if (!result.isolatedTiles.empty()) {
            report += "  tiles without a usable pair (gain 1, not equalized):";
            for (int tileIndex : result.isolatedTiles) report += " " + std::to_string(tileIndex);
            report += '\n';
        }
        if (!result.emptyPairs.empty()) {
            report += "  pairs without a sample (no usable overlap):";
            for (int pairIndex : result.emptyPairs) report += " " + std::to_string(pairIndex);
            report += '\n';
        }
        return report;
    }

    std::string OutputClass::describeNoSampleFailure(std::size_t pairCount) {
        const std::string pairsText = pairCount == 1 ? "the pair has no"
                                                     : "none of the " + std::to_string(pairCount) + " pairs has a";
        return "brightness equalization: " + pairsText + " usable pixel in its overlap "
               "(wrong translations, empty or saturated tiles, or margin too large)";
    }

}
