// include/backend/core/data/quality_report.h
#pragma once

#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace DataNs {

    // Verdict d'un critère de la vérification finale, et du résultat global (le pire des critères).
    enum class QualityVerdict : std::uint8_t {
        Ok,
        ToCheck,   // « à vérifier » : seuil dépassé, ou critère que les fichiers disponibles ne permettent pas de mesurer
        Failed     // « échec »
    };

    // État d'exécution de l'analyse qualité.
    enum class QualityStatus : std::uint8_t {
        NotComputed,   // pas de mosaïque dans le DataStore : seule la comparaison de métadonnées a pu être faite
        Completed,
        Failed
    };

    // Trou : zone de pixels invalides de mask.tif qui ne touche pas le bord du canevas (le vide relié au bord est
    // hors de l'œuvre). Positions en pixels de pleine résolution de la mosaïque.
    struct HoleIssue {
        cv::Point2d center;      // barycentre du trou, pour centrer la vue
        cv::Rect boundingBox;
        std::int64_t pixelCount = 0;
    };

    // Couture dont l'écart de part et d'autre dépasse un seuil, sur un tronçon d'au plus un bloc de côté.
    struct SeamIssue {
        int tileIdA = 0;                 // TileClass::getId(), comme dans provenance.tif
        int tileIdB = 0;
        cv::Point2d center;              // milieu du tronçon, pour centrer la vue
        double meanIntensityDiff = 0.0;  // écart des luminances moyennes normalisées (0..1) des deux côtés
        double gradientDiff = 0.0;       // écart des modules de gradient moyens normalisés des deux côtés
    };

    // Paire de tuiles voisines dans la grille que absolute-pos n'a pas reliée.
    struct RejectedPairIssue {
        int tileIdA = 0;
        int tileIdB = 0;
        cv::Point2d center;   // milieu des centres des deux tuiles ; (-1, -1) si les positions sont inconnues
    };

    // Tuile qu'aucune paire acceptée ne relie aux autres : elle est restée à sa position nominale.
    struct IsolatedTileIssue {
        int tileId = 0;
        cv::Point2d center;   // centre de la tuile ; (-1, -1) si sa position est inconnue
    };

    // Résultat de l'audit qualité d'une mosaïque. Un critère non mesuré (fichier absent) vaut « à vérifier ».
    struct QualityReport {
        cv::Mat annotatedThumbnail;   // BGR 8 bits réduite, trous et coutures marqués ; vide sans mosaic_image.tif
        std::vector<HoleIssue> holes;
        std::vector<RejectedPairIssue> rejectedPairs;
        std::vector<IsolatedTileIssue> isolatedTiles;
        std::vector<SeamIssue> problematicSeams;

        double validCoveragePercent = 0.0;   // pixels valides / (pixels valides + pixels des trous)
        double medianResidualPx = 0.0;
        double maxResidualPx = 0.0;
        double clippedPixelRate = 0.0;       // fraction [0..1] des pixels valides dont un canal vaut 0 ou le maximum

        QualityStatus status = QualityStatus::NotComputed;
        QualityVerdict coverageVerdict = QualityVerdict::ToCheck;
        QualityVerdict positioningVerdict = QualityVerdict::ToCheck;
        QualityVerdict seamVerdict = QualityVerdict::ToCheck;
        QualityVerdict saturationVerdict = QualityVerdict::ToCheck;
        QualityVerdict overallVerdict = QualityVerdict::ToCheck;

        // Faux quand les fichiers ou données nécessaires manquaient (ex. cache de la fusion supprimé par l'export).
        bool coverageMeasured = false;      // mosaic_image.tif et mask.tif
        bool positioningMeasured = false;   // pairResiduals d'absolute-pos
        bool seamsMeasured = false;         // mosaic_image.tif, mask.tif et provenance.tif
        bool saturationMeasured = false;    // mosaic_image.tif et mask.tif
    };

    // Le plus mauvais des deux verdicts.
    QualityVerdict worstVerdict(QualityVerdict first, QualityVerdict second);

    // "ok", "a_verifier" ou "echec" ; une chaîne inconnue est lue comme "a_verifier".
    std::string verdictToString(QualityVerdict verdict);
    QualityVerdict verdictFromString(const std::string& text);

    // Forme JSON du rapport (sans la vignette), écrite dans le résultat du step et dans son checkpoint.
    nlohmann::json qualityReportToJson(const QualityReport& report);
    QualityReport qualityReportFromJson(const nlohmann::json& json);

}
