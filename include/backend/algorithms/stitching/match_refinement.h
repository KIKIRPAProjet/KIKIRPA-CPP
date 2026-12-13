// include/backend/algorithms/stitching/match_refinement.h
#pragma once

#include "core/data/algorithm_types.h"

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

namespace StitchingNs {

    // Région pleine résolution utilisée pour affiner localement des correspondances (sans charger toute la tuile).
    struct RefinementRegion {
        cv::Mat image;      // pixels 8 ou 16 bits, 1, 3 ou 4 canaux
        cv::Point origin;   // coin haut-gauche de `image` dans le repère de la tuile pleine résolution
    };

    constexpr int REFINEMENT_WINDOW_SIZE = 32;

    // Affine chaque correspondance de `matches` par corrélation locale (fenêtre 32×32 px via
    // cv::matchTemplate TM_CCOEFF_NORMED et interpolation parabolique sous-pixel) dans un rayon de recherche
    // `searchRadius` (px), puis recalcule la médiane de la translation.
    void refineMatchesInRegions(const RefinementRegion& regionA, const RefinementRegion& regionB,
                                int searchRadius, DataNs::Matches& matches);

    // Affine les correspondances en pleine résolution après une détection sur image réduite d'un facteur `scale`
    // (ex. 2,5 pour LightGlue avec MAXIMUM_EDGE = 3200, ou 2/4 pour SIFT pyramidal). Réutilisable par SIFT et LightGlue.
    void refineMatchesAtFullResolution(const cv::Mat& imageA, const cv::Mat& imageB,
                                       DataNs::Matches& matches, double scale);

}
