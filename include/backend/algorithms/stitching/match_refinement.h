// include/backend/algorithms/stitching/match_refinement.h
#pragma once

#include "core/data/algorithm_types.h"

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <filesystem>

namespace StitchingNs {

    // Région pleine résolution utilisée pour affiner localement des correspondances (sans charger toute la tuile).
    struct RefinementRegion {
        cv::Mat image;      // pixels 8 ou 16 bits, 1, 3 ou 4 canaux
        cv::Point origin;   // coin haut-gauche de `image` dans le repère de la tuile pleine résolution
    };

    constexpr int REFINEMENT_WINDOW_SIZE = 32;
    constexpr int MANUAL_DEFAULT_SEARCH_RADIUS_PX = 160;
    constexpr int MANUAL_MAX_SEARCH_RADIUS_PX = 4096;

    // Résultat du recalage automatique d'un point manuel posé dans B à partir d'un point fixe dans A.
    struct ManualPointRefinementResult {
        bool refined = false;
        cv::Point2f pointA;
        cv::Point2f pointB;
        double shiftX = 0.0;
        double shiftY = 0.0;
        double nccScore = 0.0;
    };

    // Affine chaque correspondance de `matches` par corrélation locale (fenêtre 32×32 px via
    // cv::matchTemplate TM_CCOEFF_NORMED et interpolation parabolique sous-pixel) dans un rayon de recherche
    // `searchRadius` (px), puis recalcule la médiane de la translation.
    void refineMatchesInRegions(const RefinementRegion& regionA, const RefinementRegion& regionB,
                                int searchRadius, DataNs::Matches& matches);

    // Affine les correspondances en pleine résolution après une détection sur image réduite d'un facteur `scale`
    // (ex. 2,5 pour LightGlue avec MAXIMUM_EDGE = 3200, ou 2/4 pour SIFT pyramidal). Réutilisable par SIFT et LightGlue.
    void refineMatchesAtFullResolution(const cv::Mat& imageA, const cv::Mat& imageB,
                                       DataNs::Matches& matches, double scale);

    // Paire de points manuels (point fixe dans A, point cliqué dans B à recaler).
    struct ManualPointPair {
        cv::Point2f pointA;
        cv::Point2f pointB;
    };

    // Chemins disque d'une tuile pour la lecture fenêtrée (image source et cache pyramidal éventuel).
    struct ManualTileSource {
        std::filesystem::path source;
        std::filesystem::path pyramid;
    };

    // Recale un point saisi manuellement dans B par rapport au point fixe dans A, en deux passes gros->fin :
    // une passe grossière réduite pour absorber un clic imprécis (jusqu'à `maxSearchRadiusPx`), suivie d'un
    // affinage pleine résolution avec interpolation parabolique sous-pixel. Conserve `pointB` si la zone est
    // trop plate, ambiguë ou hors limites.
    ManualPointRefinementResult refineManualPointFromImages(const cv::Mat& imageA, const cv::Mat& imageB,
                                                            ManualPointPair points,
                                                            int maxSearchRadiusPx = MANUAL_DEFAULT_SEARCH_RADIUS_PX);

    // Le clic initial est conservé avec un score négatif si la lecture interactive est trop coûteuse.
    ManualPointRefinementResult refineInteractivePoint(const ManualTileSource& tileA,
                                                       const ManualTileSource& tileB, ManualPointPair points);

    // Les deux tuiles doivent permettre une lecture régionale à mémoire bornée.
    bool canRefineManualPointCheaply(const ManualTileSource& tileA, const ManualTileSource& tileB);

    // Variante lisant uniquement les petites fenêtres nécessaires depuis le cache pyramidal et/ou l'image source
    // (sans charger les tuiles entières en mémoire). Retourne {false, ...} sans lever si la lecture échoue.
    ManualPointRefinementResult refineManualPointFromTiles(const ManualTileSource& tileA,
                                                           const ManualTileSource& tileB,
                                                           ManualPointPair points,
                                                           int maxSearchRadiusPx = MANUAL_DEFAULT_SEARCH_RADIUS_PX);

}
