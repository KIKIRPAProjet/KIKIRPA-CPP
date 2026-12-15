// src/backend/algorithms/seamline/dynamic_programming_dijkstra/cost_map.cpp
#include "algorithms/seamline/dynamic_programming_dijkstra/cost_map.h"
#include "algorithms/seamline/sharpness.h"

#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/core/utility.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace DynamicProgrammingDijkstraNs {

    namespace {
        constexpr double BYTE_PIXEL_MAX = std::numeric_limits<std::uint8_t>::max();
        constexpr double UINT16_PIXEL_MAX = std::numeric_limits<std::uint16_t>::max();
        constexpr double MEDIAN_WEIGHT = 0.5;
        constexpr double MAD_TO_STANDARD_DEVIATION = 1.4826;
        constexpr double TWO_GRADIENT_AXES = 2.0;
        constexpr double MIN_GRADIENT_NOISE_MULTIPLIER = 4.0;
        constexpr double PERCENTILE_CEILING = 99.0;
        constexpr double SIGMOID_CENTER = 3.0;
        constexpr double SIGMOID_SLOPE = -4.0;
        constexpr double MAX_TREATED_COST = 5.0;
        constexpr double RECALL_HALF_WIDTH = 0.5;

        struct OverlapPair {
            const cv::Mat& first;
            const cv::Mat& second;
        };

        struct DifferenceTerms {
            cv::Mat color;
            cv::Mat gradient;
            double gradientNoise = 1.0;
        };

        // Copie toutes les valeurs (tous canaux) dans un vecteur de doubles.
        std::vector<double> toVector(const cv::Mat& matrix) {
            const cv::Mat flatMatrix = matrix.reshape(1, 1);
            std::vector<double> values(flatMatrix.total());
            cv::Mat view(1, static_cast<int>(values.size()), CV_64F, values.data());
            flatMatrix.convertTo(view, CV_64F);   // même taille et même type : OpenCV écrit dans `view` sans réallouer
            return values;
        }

        // Équivalent de np.median. Réordonne `values` sur place au lieu d'en faire une copie.
        double computeMedianInPlace(std::vector<double>& values) {
            if (values.empty()) throw std::invalid_argument("median: empty array");
            const auto middlePosition =
                values.begin() + static_cast<std::vector<double>::difference_type>(values.size() / 2);
            std::nth_element(values.begin(), middlePosition, values.end());
            const double upperValue = *middlePosition;
            if (values.size() % 2 == 1) return upperValue;
            const double lowerValue = *std::max_element(values.begin(), middlePosition);
            return MEDIAN_WEIGHT * (lowerValue + upperValue);
        }

        // Équivalent de np.percentile (méthode par défaut : interpolation linéaire).
        double computePercentile(std::vector<double> values, double percentileRank) {
            if (values.empty()) throw std::invalid_argument("percentile: empty array");
            const double rank = percentileRank / 100.0 * double(values.size() - 1);
            const auto lowerIndex =
                static_cast<std::vector<double>::difference_type>(std::floor(rank));
            const auto lowerPosition = values.begin() + lowerIndex;
            std::nth_element(values.begin(), lowerPosition, values.end());
            const double lowerValue = *lowerPosition;
            const double upperValue = (lowerPosition + 1 == values.end())
                                          ? lowerValue
                                          : *std::min_element(lowerPosition + 1, values.end());
            return lowerValue + (upperValue - lowerValue) * (rank - double(lowerIndex));
        }

        bool isOneOf(const std::string& value, std::initializer_list<const char*> allowedValues) {
            for (const char* allowedValue : allowedValues)
                if (value == allowedValue) return true;
            return false;
        }

        // Integer inputs use their nominal range; floats support either [0, 1] or [0, 255] image units.
        double usefulMaximum(const cv::Mat& image) {
            if (image.depth() == CV_8U) return BYTE_PIXEL_MAX;
            if (image.depth() == CV_16U) return UINT16_PIXEL_MAX;
            const double maximum = cv::norm(image, cv::NORM_INF);
            if (maximum <= 1.0) return 1.0;
            return maximum > BYTE_PIXEL_MAX ? UINT16_PIXEL_MAX : BYTE_PIXEL_MAX;
        }

        cv::Mat computeImageGradientMagnitude(const cv::Mat& image) {
            const cv::Mat grey = convertToRawGrey(image);
            cv::Mat gradientX, gradientY, magnitude;
            cv::Sobel(grey, gradientX, CV_32F, 1, 0, 3);
            cv::Sobel(grey, gradientY, CV_32F, 0, 1, 3);
            cv::magnitude(gradientX, gradientY, magnitude);
            return magnitude;
        }

        void validateCostMapInputs(const cv::Mat& overlapA, const cv::Mat& overlapB,
                                   const CostMapParameters& parameters) {
            if (!isOneOf(parameters.normalization, {"noise", "percentile"}))
                throw std::invalid_argument("normalization must be 'noise' or 'percentile'.");
            if (!isOneOf(parameters.colorNorm, {"manhattan", "euclidian"}))
                throw std::invalid_argument("colorNorm must be 'manhattan' or 'euclidian'.");
            if (!isOneOf(parameters.treatment, {"sigmoid", "linear", "squared", "caped"}))
                throw std::invalid_argument("treatment must be sigmoid, linear, squared or caped");
            CV_Assert((overlapA.channels() == 1 || overlapA.channels() == 3 || overlapA.channels() == 4) &&
                      overlapA.channels() == overlapB.channels() && overlapA.size() == overlapB.size());
        }

        cv::Mat computeColorTerm(const cv::Mat& colorDifference, bool isNoiseNormalization,
                                 bool isManhattanNorm, double noiseFloor) {
            const int channelCount = colorDifference.channels();
            cv::Mat colorTerm = cv::Mat::zeros(colorDifference.size(), CV_32F);
            double medianAbsoluteDeviationSum = 0.0;
            cv::Mat channel;
            for (int channelIndex = 0; channelIndex < channelCount; ++channelIndex) {
                cv::extractChannel(colorDifference, channel, channelIndex);
                if (isNoiseNormalization)
                    medianAbsoluteDeviationSum += computeMedianAbsoluteDeviation(channel);
                if (isManhattanNorm)
                    colorTerm += cv::abs(channel);
                else
                    colorTerm += channel.mul(channel);
            }
            if (isManhattanNorm)
                colorTerm /= static_cast<double>(channelCount);
            else
                cv::sqrt(colorTerm, colorTerm);

            if (isNoiseNormalization) {
                const double medianAbsoluteDeviation =
                    medianAbsoluteDeviationSum / static_cast<double>(channelCount);
                const double colorNoise = std::max(medianAbsoluteDeviation * MAD_TO_STANDARD_DEVIATION, noiseFloor);
                return colorTerm / colorNoise;
            }
            return normalizeByPercentile(colorTerm, PERCENTILE_CEILING);
        }

        cv::Mat computeGradientTerm(cv::Mat& colorDifference, bool isNoiseNormalization,
                                   double noiseFloor, double& gradientNoise) {
            const cv::Mat greyDifference = convertToRawGrey(colorDifference);
            colorDifference.release();
            Gradients gradients = computeGradients(greyDifference);
            gradientNoise = std::max(
                (computeMedianAbsoluteDeviation(gradients.gradientX) +
                 computeMedianAbsoluteDeviation(gradients.gradientY)) *
                    MAD_TO_STANDARD_DEVIATION / TWO_GRADIENT_AXES,
                MIN_GRADIENT_NOISE_MULTIPLIER * noiseFloor);
            gradients.gradientX.release();
            gradients.gradientY.release();
            if (isNoiseNormalization) return gradients.magnitude / gradientNoise;
            return normalizeByPercentile(gradients.magnitude, PERCENTILE_CEILING);
        }

        DifferenceTerms computeDifferenceTerms(cv::Mat& colorDifference, bool isNoiseNormalization,
                                               bool isManhattanNorm, double noiseFloor) {
            DifferenceTerms terms;
            terms.color = computeColorTerm(
                colorDifference, isNoiseNormalization, isManhattanNorm, noiseFloor);
            terms.gradient = computeGradientTerm(
                colorDifference, isNoiseNormalization, noiseFloor, terms.gradientNoise);
            return terms;
        }

        cv::Mat computeTextureFactor(const OverlapPair& overlaps, double gradientNoise) {
            cv::Mat textureA = computeImageGradientMagnitude(overlaps.first);
            cv::Mat textureB = computeImageGradientMagnitude(overlaps.second);
            cv::Mat texture, textureFactor;
            cv::min(textureA, textureB, texture);
            cv::divide(gradientNoise, gradientNoise + texture, textureFactor);
            textureA.release();
            textureB.release();
            texture.release();
            return textureFactor;
        }

        void addSharpnessTerritoryBias(cv::Mat& treated, const cv::Mat& overlapA, const cv::Mat& overlapB,
                                       bool firstImageOnLowSide) {
            const cv::Mat sharpnessAdvantage =
                SeamlineSharpnessNs::computeSharpnessAdvantage(overlapA, overlapB);
            const cv::Mat territoryBias =
                SeamlineSharpnessNs::buildTerritoryBias(sharpnessAdvantage, firstImageOnLowSide);
            cv::addWeighted(treated, 1.0, territoryBias,
                            SeamlineSharpnessNs::DEFAULT_SHARPNESS_TERRITORY_WEIGHT, 0.0, treated);
        }

        cv::Mat computeCombinedCost(const DifferenceTerms& terms, const OverlapPair& overlaps,
                                    const CostMapParameters& parameters) {
            cv::Mat weightedColor, weightedGradient, combined;
            terms.color.convertTo(weightedColor, CV_32F, parameters.colorWeight);
            terms.gradient.convertTo(weightedGradient, CV_32F, 1.0 - parameters.colorWeight);
            cv::add(weightedColor, weightedGradient, combined);
            weightedColor.release();
            weightedGradient.release();
            return combined.mul(computeTextureFactor(overlaps, terms.gradientNoise));
        }

        // NOLINTNEXTLINE(readability-function-size) -- Applique le traitement sigmoïde parallèle ou carré/borné.
        cv::Mat applyTreatment(const cv::Mat& combined, const CostMapParameters& parameters,
                               bool isNoiseNormalization) {
            if (parameters.treatment == "sigmoid" && isNoiseNormalization) {
                cv::Mat treated(combined.size(), CV_32F);
                const float slope = static_cast<float>(SIGMOID_SLOPE);
                const float center = static_cast<float>(SIGMOID_CENTER);
                const int width = combined.cols;
                cv::parallel_for_(cv::Range(0, combined.rows), [&](const cv::Range& range) {
                    for (int row = range.start; row < range.end; ++row) {
                        const auto* src = combined.ptr<float>(row);
                        auto* dst = treated.ptr<float>(row);
                        for (int col = 0; col < width; ++col) {
                            dst[col] = 1.0F / (1.0F + std::exp(slope * (src[col] - center)));
                        }
                    }
                });
                return treated;
            }
            if (parameters.treatment == "squared") return combined.mul(combined);
            if (parameters.treatment == "caped") return cv::min(cv::max(combined, 0.0), MAX_TREATED_COST);
            return combined;
        }

        // NOLINTNEXTLINE(readability-function-size) -- Précalcule le rappel au centre 1D puis l'ajoute en parallèle.
        void applyCenterRecall(cv::Mat& treated, const CostMapParameters& parameters) {
            if (!parameters.recall) return;
            const int width = treated.cols;
            const double halfWidth = std::max((width - 1) / 2.0, 1.0);
            std::vector<float> recallRow(static_cast<std::size_t>(width));
            for (int column = 0; column < width; ++column) {
                const double distanceToCenter = std::abs(column - (width - 1) / 2.0) / halfWidth;
                const double excess = std::max(
                    (distanceToCenter - RECALL_HALF_WIDTH) / RECALL_HALF_WIDTH, 0.0);
                recallRow[static_cast<std::size_t>(column)] =
                    static_cast<float>(excess * excess * parameters.recallWeight);
            }
            const float* recallData = recallRow.data();
            cv::parallel_for_(cv::Range(0, treated.rows), [&](const cv::Range& range) {
                for (int row = range.start; row < range.end; ++row) {
                    auto* dst = treated.ptr<float>(row);
                    for (int column = 0; column < width; ++column) {
                        dst[column] += recallData[column];
                    }
                }
            });
        }

    }

    Gradients computeGradients(const cv::Mat& grey) {
        CV_Assert(grey.channels() == 1);
        Gradients gradients;
        cv::Sobel(grey, gradients.gradientX, CV_32F, 1, 0, 3);
        cv::Sobel(grey, gradients.gradientY, CV_32F, 0, 1, 3);
        cv::magnitude(gradients.gradientX, gradients.gradientY, gradients.magnitude);   // sqrt(Gx^2 + Gy^2) élément par élément
        return gradients;
    }

    cv::Mat computeGradientMagnitude(const cv::Mat& grey) {
        return computeGradients(grey).magnitude;
    }

    cv::Mat normalizeMinMax(const cv::Mat& values) {
        double lowestValue = 0.0, highestValue = 0.0;
        cv::minMaxLoc(values, &lowestValue, &highestValue);
        if (highestValue > lowestValue) return (values - lowestValue) / (highestValue - lowestValue);
        return cv::Mat::zeros(values.size(), values.type());
    }

    double computeMedianAbsoluteDeviation(const cv::Mat& image) {
        // Un seul vecteur : la médiane le réordonne, ce qui ne change ni la médiane ni les écarts.
        std::vector<double> values = toVector(image);
        const double median = computeMedianInPlace(values);
        for (double& value : values) value = std::abs(value - median);
        return computeMedianInPlace(values);
    }

    cv::Mat normalizeByPercentile(const cv::Mat& image, double percentileRank) {
        const double ceiling = computePercentile(toVector(image), percentileRank);
        if (!std::isfinite(ceiling) || ceiling <= 0.0)
            return cv::Mat::zeros(image.size(), image.type());
        cv::Mat clipped = cv::max(image, 0.0);
        clipped = cv::min(clipped, ceiling);
        return clipped / ceiling;
    }

    cv::Mat convertToRawGrey(const cv::Mat& image) {
        CV_Assert(image.channels() == 1 || image.channels() == 3);
        cv::Mat grey;
        if (image.channels() == 1) {               // déjà en gris (ex. IRR) : rien à mélanger
            image.convertTo(grey, CV_32F);
            return grey;
        }
        if (image.depth() == CV_32F) {             // déjà en float : pas de copie intermédiaire
            cv::cvtColor(image, grey, cv::COLOR_RGB2GRAY);
            return grey;
        }
        cv::Mat floatImage;
        image.convertTo(floatImage, CV_32FC3);
        cv::cvtColor(floatImage, grey, cv::COLOR_RGB2GRAY);
        return grey;
    }

    // Mémoire : chaque matrice intermédiaire vit dans un bloc { } ou est libérée par release()
    // dès sa dernière utilisation. Les calculs et leur ordre sont ceux de la version d'origine.
    // NOLINTNEXTLINE(readability-function-size) -- Pipeline séquentiel avec libération explicite des matrices intermédiaires.
    CostMaps computeCostMaps(const cv::Mat& overlapA, const cv::Mat& overlapB, const CostMapParameters& parameters) {
        validateCostMapInputs(overlapA, overlapB, parameters);
        cv::Mat effectiveA = overlapA;
        cv::Mat effectiveB = overlapB;
        if (overlapA.channels() == 4) {
            cv::cvtColor(overlapA, effectiveA, cv::COLOR_RGBA2RGB);
            cv::cvtColor(overlapB, effectiveB, cv::COLOR_RGBA2RGB);
        }
        const bool isNoiseNormalization = (parameters.normalization == "noise");
        const int channelCount = effectiveA.channels();
        const double noiseFloor =
            std::max(usefulMaximum(effectiveA), usefulMaximum(effectiveB)) / BYTE_PIXEL_MAX;
        cv::Mat colorDifference;
        effectiveA.convertTo(colorDifference, CV_MAKETYPE(CV_32F, channelCount));
        {
            cv::Mat floatOverlapB;
            effectiveB.convertTo(floatOverlapB, CV_MAKETYPE(CV_32F, channelCount));
            colorDifference -= floatOverlapB;
        }   // floatOverlapB libéré

        const bool isManhattanNorm = (parameters.colorNorm == "manhattan");
        DifferenceTerms terms = computeDifferenceTerms(
            colorDifference, isNoiseNormalization, isManhattanNorm, noiseFloor);
        const OverlapPair overlaps{effectiveA, effectiveB};
        cv::Mat combined = computeCombinedCost(terms, overlaps, parameters);
        cv::Mat treated = applyTreatment(combined, parameters, isNoiseNormalization);
        combined.release();
        addSharpnessTerritoryBias(treated, effectiveA, effectiveB, parameters.firstImageOnLowSide);
        applyCenterRecall(treated, parameters);

        CostMaps maps;
        maps.colorTerm = terms.color;
        maps.gradientTerm = terms.gradient;
        if (treated.type() == CV_32F) {
            maps.treated = std::move(treated);
        } else {
            treated.convertTo(maps.treated, CV_32F);
        }
        return maps;
    }

}
