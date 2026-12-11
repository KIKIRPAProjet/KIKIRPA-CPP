// include/backend/algorithms/brightness_equalization/preparation.h
#pragma once

#include "algorithms/brightness_equalization/brightness_equalization_types.h"

#include <functional>
#include <string>
#include <vector>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

namespace BrightnessEqualizationNs {

    // Étape 1 : des tuiles brutes (8 ou 16 bits, gris ou couleur) aux luminances réduites de l'estimation.
    // Les tuiles ne sont jamais modifiées.

    using RegionReader = std::function<cv::Mat(const cv::Rect&)>;
    class PreparationClass {

        public:
            // Lève std::invalid_argument si un paramètre est hors de son domaine
            static void validateParameters(const Parameters& parameters);

            // Tuile en pleine résolution → luminance réduite au 1/parameters.reductionFactor et floutée. Tuile vide :
            // ReducedTile vide.
            static ReducedTile reduceTile(const cv::Mat& tile, const Parameters& parameters);

            // Même chose à partir d'une version déjà réduite (ex. niveau 1/8 de la pyramide de TileClass) : seul le
            // flou est appliqué. `fullSize` est la taille de la tuile en pleine résolution ; l'échelle réelle en est
            // déduite.
            static ReducedTile prepareReducedTile(const cv::Mat& reducedImage, cv::Size fullSize, const Parameters& parameters);

            // Message d'erreur si les entrées de l'estimation sont inexploitables, vide sinon
            // (moins de 2 tuiles, tuile vide, indice de paire hors limites, paire d'une tuile avec elle-même)
            static std::string validateInputs(const std::vector<ReducedTile>& tiles, const std::vector<NeighbourPair>& pairs);

            // Luminance dans [0, 1], CV_32F : la profondeur effective est utilisée pour les pixels 16 bits.
            // Couleur : les canaux sont attendus en **RGB** (ou RGBA), l'ordre que rend IONs::readTileLevel.
            // Luminance pondérée, canal alpha ignoré. Donner du BGR échangerait les poids du rouge et du bleu.
            static cv::Mat computeLuminance(const cv::Mat& image);

            // Même calcul avec une profondeur utile explicite pour les images CV_16U stockées sur 16 bits.
            static cv::Mat computeLuminance(const cv::Mat& image, int effectiveBitDepth);

            // Plus grande valeur d'un pixel pour la profondeur OpenCV `depth` (255, 65535… ; 1 pour un flottant)
            static double maximumValueOfDepth(int depth);

            // Réduction avec lecture par bandes de l'image source.
            // readRegion doit fournir des pixels RGB, sans normalisation préalable.
            static ReducedTile reduceTile(
                cv::Size fullSize,
                const RegionReader& readRegion,
                const Parameters& parameters);

    };

}
