// src/backend/algorithms/seamline/dynamic_programming_dijkstra/cost_map.cpp
#include "algorithms/seamline/dynamic_programming_dijkstra/cost_map.h"

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <stdexcept>
#include <vector>

namespace DynamicProgrammingDijkstraNs {

    namespace {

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
            const size_t middleIndex = values.size() / 2;
            std::nth_element(values.begin(), values.begin() + middleIndex, values.end());
            const double upperValue = values[middleIndex];
            if (values.size() % 2 == 1) return upperValue;
            const double lowerValue = *std::max_element(values.begin(), values.begin() + middleIndex);
            return 0.5 * (lowerValue + upperValue);
        }

        // Équivalent de np.percentile (méthode par défaut : interpolation linéaire).
        double computePercentile(std::vector<double> values, double percentileRank) {
            if (values.empty()) throw std::invalid_argument("percentile: empty array");
            const double rank = percentileRank / 100.0 * double(values.size() - 1);
            const size_t lowerIndex = size_t(std::floor(rank));
            const size_t upperIndex = std::min(lowerIndex + 1, values.size() - 1);
            std::nth_element(values.begin(), values.begin() + lowerIndex, values.end());
            const double lowerValue = values[lowerIndex];
            const double upperValue = (upperIndex == lowerIndex)
                                          ? lowerValue
                                          : *std::min_element(values.begin() + lowerIndex + 1, values.end());
            return lowerValue + (upperValue - lowerValue) * (rank - double(lowerIndex));
        }

        bool isOneOf(const std::string& value, std::initializer_list<const char*> allowedValues) {
            for (const char* allowedValue : allowedValues)
                if (value == allowedValue) return true;
            return false;
        }

        // Integer inputs use their nominal range; floats support either [0, 1] or [0, 255] image units.
        double usefulMaximum(const cv::Mat& image) {
            if (image.depth() == CV_8U) return 255.0;
            if (image.depth() == CV_16U) return 65535.0;
            return cv::norm(image, cv::NORM_INF) <= 1.0 ? 1.0 : 255.0;
        }

        cv::Mat computeImageGradientMagnitude(const cv::Mat& image) {
            const cv::Mat grey = convertToRawGrey(image);
            cv::Mat gradientX, gradientY, magnitude;
            cv::Sobel(grey, gradientX, CV_32F, 1, 0, 3);
            cv::Sobel(grey, gradientY, CV_32F, 0, 1, 3);
            cv::magnitude(gradientX, gradientY, magnitude);
            return magnitude;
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
        // Comme en Python : si ceiling vaut 0, la division produit des NaN.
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
    CostMaps computeCostMaps(const cv::Mat& overlapA, const cv::Mat& overlapB, const CostMapParameters& parameters) {
        if (!isOneOf(parameters.normalization, {"noise", "percentile"}))
            throw std::invalid_argument("normalization must be 'noise' or 'percentile'.");
        if (!isOneOf(parameters.colorNorm, {"manhattan", "euclidian"}))
            throw std::invalid_argument("colorNorm must be 'manhattan' or 'euclidian'.");
        if (!isOneOf(parameters.treatment, {"sigmoid", "linear", "squared", "caped"}))
            throw std::invalid_argument("treatment must be sigmoid, linear, squared or caped");
        // 1 canal (gris, ex. IRR) ou 3 canaux (RGB). En gris, l'écart de couleur se réduit à |A − B|.
        CV_Assert((overlapA.channels() == 1 || overlapA.channels() == 3) && overlapA.channels() == overlapB.channels() &&
                  overlapA.size() == overlapB.size());

        const bool isNoiseNormalization = (parameters.normalization == "noise");
        const int channelCount = overlapA.channels();
        const double noiseFloor =
            std::max(usefulMaximum(overlapA), usefulMaximum(overlapB)) / 255.0;

        // 1a. Écart de couleur
        // colorDifference = A − B, calculé dans le buffer de A : deux images float au lieu de trois.
        cv::Mat colorDifference;
        overlapA.convertTo(colorDifference, CV_MAKETYPE(CV_32F, channelCount));
        {
            cv::Mat floatOverlapB;
            overlapB.convertTo(floatOverlapB, CV_MAKETYPE(CV_32F, channelCount));
            colorDifference -= floatOverlapB;
        }   // floatOverlapB libéré

        // Un canal à la fois (au lieu de split, qui garde les 3 en mémoire) : norme et MAD.
        cv::Mat colorTerm = cv::Mat::zeros(colorDifference.size(), CV_32F);
        double medianAbsoluteDeviationSum = 0.0;
        {
            cv::Mat channel;
            for (int channelIndex = 0; channelIndex < channelCount; ++channelIndex) {
                cv::extractChannel(colorDifference, channel, channelIndex);
                if (parameters.colorNorm == "manhattan")
                    colorTerm += cv::abs(channel);
                else
                    colorTerm += channel.mul(channel);
                if (isNoiseNormalization) medianAbsoluteDeviationSum += computeMedianAbsoluteDeviation(channel);
            }
        }   // canal libéré
        if (parameters.colorNorm == "manhattan")
            colorTerm /= double(channelCount);
        else
            cv::sqrt(colorTerm, colorTerm);

        // 2. Normalisation de la couleur
        if (isNoiseNormalization) {
            const double medianAbsoluteDeviation = medianAbsoluteDeviationSum / double(channelCount);   // moyenne des MAD par canal
            const double colorNoise = std::max(medianAbsoluteDeviation * 1.4826, noiseFloor);
            colorTerm = colorTerm / colorNoise;
        } else {
            colorTerm = normalizeByPercentile(colorTerm, 99);
        }

        // 1b. Écart de gradient + normalisation
        double gradientNoise = 1.0;
        cv::Mat gradientTerm;
        {
            Gradients gradients;
            {
                const cv::Mat greyDifference = convertToRawGrey(colorDifference);
                colorDifference.release();                                   // dernière utilisation de A − B
                gradients = computeGradients(greyDifference);
            }   // greyDifference libéré
            gradientNoise = std::max((computeMedianAbsoluteDeviation(gradients.gradientX) +
                                      computeMedianAbsoluteDeviation(gradients.gradientY)) * 1.4826 / 2.0,
                                     4.0 * noiseFloor);
            gradients.gradientX.release();                                   // Gx et Gy ne servaient qu'au bruit
            gradients.gradientY.release();
            if (isNoiseNormalization)
                gradientTerm = gradients.magnitude / gradientNoise;
            else
                gradientTerm = normalizeByPercentile(gradients.magnitude, 99);
        }   // norme du gradient libérée

        // 3. Combinaison
        cv::Mat weightedColor, weightedGradient, combined;
        colorTerm.convertTo(weightedColor, CV_32F, parameters.colorWeight);
        gradientTerm.convertTo(weightedGradient, CV_32F, 1.0 - parameters.colorWeight);
        cv::add(weightedColor, weightedGradient, combined);

        // 4. Texture : le gradient dans les deux directions pondère les hautes fréquences
        {
            cv::Mat textureA = computeImageGradientMagnitude(overlapA);
            cv::Mat textureB = computeImageGradientMagnitude(overlapB);
            cv::Mat texture;
            cv::min(textureA, textureB, texture);
            cv::Mat textureFactor;
            cv::divide(gradientNoise, gradientNoise + texture, textureFactor);
            texture.release();
            textureA.release();
            textureB.release();
            combined = combined.mul(textureFactor);
        }   // textureFactor libéré

        // 5. Traitement
        cv::Mat treated;
        if (parameters.treatment == "sigmoid" && isNoiseNormalization) {
            cv::Mat exponentialInput, exponential;
            cv::subtract(combined, cv::Scalar::all(3.0), exponentialInput);
            cv::multiply(exponentialInput, cv::Scalar::all(-4.0), exponentialInput);
            cv::exp(exponentialInput, exponential);
            cv::Mat denominator = cv::Mat::ones(exponential.size(), CV_32F);
            cv::add(denominator, exponential, denominator);
            cv::divide(cv::Mat::ones(exponential.size(), CV_32F), denominator, treated);
            combined.release();
        } else if (parameters.treatment == "squared") {
            treated = combined.mul(combined);
        } else if (parameters.treatment == "caped") {
            treated = cv::max(combined, 0.0);
            treated = cv::min(treated, 5.0);
        } else {
            treated = combined;
        }
        combined.release();

        // 6. Rappel vers le centre
        if (parameters.recall) {
            // Rappel vers le centre : nul sur la moitié centrale, quadratique jusqu'au bord, recallWeight par ligne
            const int width = treated.cols;
            const double halfWidth = std::max((width - 1) / 2.0, 1.0);
            cv::Mat recallRow(1, width, CV_32F);
            for (int column = 0; column < width; ++column) {
                const double distanceToCenter = std::abs(column - (width - 1) / 2.0) / halfWidth;   // 0 au centre, 1 au bord
                const double excess = std::max((distanceToCenter - 0.5) / 0.5, 0.0);
                recallRow.at<float>(0, column) = static_cast<float>(excess * excess);
            }
            cv::Mat recallPenalty;
            cv::repeat(recallRow, treated.rows, 1).convertTo(recallPenalty, CV_32F, parameters.recallWeight);
            cv::add(treated, recallPenalty, treated);
        }

        CostMaps maps;
        maps.colorTerm = colorTerm;
        maps.gradientTerm = gradientTerm;
        treated.convertTo(maps.treated, CV_32F);
        return maps;
    }

}
