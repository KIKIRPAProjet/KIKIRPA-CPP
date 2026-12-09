#pragma once

#include "core/data/algorithm_types.h"
#include "core/data/pair_residual.h"
#include "core/data/tile.h"

#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace VerificationNs {

    constexpr int DEFAULT_MIN_HOLE_PIXELS = 100;
    constexpr double DEFAULT_MAX_SEAM_INTENSITY_DIFF = 0.08;
    constexpr double DEFAULT_MAX_SEAM_GRADIENT_DIFF = 0.10;
    constexpr double DEFAULT_MAX_CLIPPED_RATE = 0.01;
    constexpr double DEFAULT_MAX_RESIDUAL_TO_CHECK_PX = 2.0;
    constexpr double DEFAULT_MAX_RESIDUAL_FAILED_PX = 5.0;
    constexpr double DEFAULT_MIN_COVERAGE_PERCENT = 99.0;

    // Verdict commun à chaque critère et au résultat global.
    enum class QualityVerdict : std::uint8_t {
        Ok,
        ToCheck,   // "à vérifier"
        Failed     // "échec"
    };

    // État d'exécution de l'analyse qualité.
    enum class QualityStatus : std::uint8_t {
        NotComputed,
        Completed,
        Failed
    };

    // Un trou détecté dans mask.tif (zone de pixels à 0 de taille > N px).
    struct HoleIssue {
        cv::Point2d center;   // position (x, y) en pixels pleine résolution (pour centrer la vue)
        cv::Rect boundingBox;
        int pixelCount = 0;
    };

    // Une couture problématique repérée dans provenance.tif.
    struct SeamIssue {
        int tileIdA = 0;
        int tileIdB = 0;
        cv::Point2d center;          // position (x, y) pour centrer la vue
        double meanIntensityDiff = 0.0; // écart moyen d'intensité (normalisé 0..1 ou %)
        double gradientDiff = 0.0;      // différence de gradient de part et d'autre
    };

    // Résultat complet de l'audit qualité d'une mosaïque.
    // Champs ordonnés par taille/alignement décroissant pour éviter le padding.
    struct QualityReport {
        cv::Mat annotatedThumbnail; // BGR 8 bits réduite avec trous/coutures marqués
        std::vector<HoleIssue> holes;
        std::vector<std::pair<int, int>> rejectedPairs; // (tileIdA, tileIdB)
        std::vector<int> isolatedTileIds;
        std::vector<SeamIssue> problematicSeams;

        double validCoveragePercent = 0.0;
        double medianResidualPx = 0.0;
        double maxResidualPx = 0.0;
        double clippedPixelRate = 0.0; // fraction [0..1] de pixels à 0 ou 65535

        QualityStatus status = QualityStatus::NotComputed;
        QualityVerdict coverageVerdict = QualityVerdict::Ok;
        QualityVerdict positioningVerdict = QualityVerdict::Ok;
        QualityVerdict seamVerdict = QualityVerdict::Ok;
        QualityVerdict saturationVerdict = QualityVerdict::Ok;
        QualityVerdict overallVerdict = QualityVerdict::Ok;
    };

    // Seuils configurables (avec valeurs par défaut).
    struct QualityThresholds {
        int minHolePixels = DEFAULT_MIN_HOLE_PIXELS;             // taille min d'un trou signalé
        double maxSeamIntensityDiff = DEFAULT_MAX_SEAM_INTENSITY_DIFF;  // 8 % d'écart d'intensité locale sur la bande de 3 px
        double maxSeamGradientDiff = DEFAULT_MAX_SEAM_GRADIENT_DIFF;
        double maxClippedRate = DEFAULT_MAX_CLIPPED_RATE;        // 1 % de saturation
        double maxResidualToCheckPx = DEFAULT_MAX_RESIDUAL_TO_CHECK_PX;
        double maxResidualFailedPx = DEFAULT_MAX_RESIDUAL_FAILED_PX;
        double minCoveragePercent = DEFAULT_MIN_COVERAGE_PERCENT;
    };

    // Entrées provenant du DataStore.
    struct QualityInputs {
        DataNs::Mosaic mosaic;
        const DataNs::TileList* tiles = nullptr;
        const std::vector<DataNs::PairMatches>* matches = nullptr;
        const std::vector<DataNs::PairResidual>* pairResiduals = nullptr;
        const DataNs::IntensityCorrection* intensityCorrection = nullptr;
    };

    QualityReport computeQualityMetrics(const QualityInputs& inputs,
                                        const QualityThresholds& thresholds = {});

    std::string verdictToString(QualityVerdict verdict);
    QualityVerdict verdictFromString(const std::string& text);
    nlohmann::json qualityReportToJson(const QualityReport& report);
    QualityReport qualityReportFromJson(const nlohmann::json& json);

}