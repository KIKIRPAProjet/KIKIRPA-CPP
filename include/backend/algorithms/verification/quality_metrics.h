// include/backend/algorithms/verification/quality_metrics.h
#pragma once

#include "core/data/algorithm_types.h"
#include "core/data/pair_residual.h"
#include "core/data/quality_report.h"
#include "core/data/tile.h"

#include <vector>

namespace VerificationNs {

    constexpr int DEFAULT_MIN_HOLE_PIXELS = 100;
    constexpr double DEFAULT_MAX_SEAM_INTENSITY_DIFF = 0.08;
    constexpr double DEFAULT_MAX_SEAM_GRADIENT_DIFF = 0.10;
    constexpr double DEFAULT_MAX_CLIPPED_RATE = 0.01;
    constexpr double DEFAULT_MAX_RESIDUAL_TO_CHECK_PX = 2.0;
    constexpr double DEFAULT_MAX_RESIDUAL_FAILED_PX = 5.0;
    constexpr double DEFAULT_MIN_COVERAGE_PERCENT = 99.0;

    // Seuils de l'audit. Valeurs initiales, à calibrer avec le KIK-IRPA.
    struct QualityThresholds {
        int minHolePixels = DEFAULT_MIN_HOLE_PIXELS;                    // un trou plus petit n'est pas listé
        double maxSeamIntensityDiff = DEFAULT_MAX_SEAM_INTENSITY_DIFF;  // écart de luminance normalisée (0..1)
        double maxSeamGradientDiff = DEFAULT_MAX_SEAM_GRADIENT_DIFF;    // écart de module de gradient normalisé
        double maxClippedRate = DEFAULT_MAX_CLIPPED_RATE;               // fraction de pixels écrêtés
        double maxResidualToCheckPx = DEFAULT_MAX_RESIDUAL_TO_CHECK_PX;
        double maxResidualFailedPx = DEFAULT_MAX_RESIDUAL_FAILED_PX;
        double minCoveragePercent = DEFAULT_MIN_COVERAGE_PERCENT;
    };

    // Entrées lues dans le DataStore. Seule la mosaïque est obligatoire ; ses fichiers peuvent manquer (cache
    // supprimé par l'export) : les critères qui en dépendent sont alors non mesurés, sans exception.
    struct QualityInputs {
        DataNs::Mosaic mosaic;
        const DataNs::TileList* tiles = nullptr;
        const std::vector<DataNs::TilePositionData>* positions = nullptr;   // pour situer paires et tuiles
        const std::vector<DataNs::PairMatches>* matches = nullptr;
        const std::vector<DataNs::PairResidual>* pairResiduals = nullptr;
    };

    // Audit de la mosaïque, lue par blocs de DataNs::BLOCK_SIZE (mémoire bornée, hors une ligne de canevas pour
    // relier les zones invalides d'une rangée de blocs à la suivante) :
    //   - couverture : les zones invalides de mask.tif reliées au bord du canevas sont hors de l'œuvre ; les autres
    //     sont des trous. Couverture = pixels valides / (pixels valides + pixels des trous) ; trous listés au-delà de
    //     minHolePixels, mesurés en pleine résolution ;
    //   - positionnement : résidus de pairResiduals, paires voisines non reliées, tuiles isolées ;
    //   - coutures : transitions d'identifiant dans provenance.tif, hors des 2 % extérieurs du canevas ; pour chaque
    //     tronçon (une couture coupée par la grille des blocs), luminance et gradient moyens sur 3 px de chaque côté ;
    //   - saturation : pixels valides dont un canal vaut 0 ou le maximum.
    DataNs::QualityReport computeQualityMetrics(const QualityInputs& inputs, const QualityThresholds& thresholds = {});

}
