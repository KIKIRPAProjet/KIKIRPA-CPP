// include/backend/core/data/algorithm_types.h
#pragma once

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace DataNs {

    // Position de la tuile B par rapport à la tuile A. PairMatches n'utilise que Right (B à droite de A) et Bottom (B sous A).
    enum class Direction : std::uint8_t {
        Top,
        Bottom,
        Left,
        Right,
    };

    // Image d'une tuile chargée en mémoire ; gridColumn/gridRow = position dans la grille, lue dans le nom du fichier.
    struct TileImage {
        std::filesystem::path filePath;
        int gridColumn = 0;
        int gridRow = 0;
        cv::Mat pixels;
    };
    using TileImages = std::vector<TileImage>;

    // Contexte d'une paire de tuiles voisines, transmis aux algorithmes d'appariement.
    struct PairContext {
        Direction direction = Direction::Right;
        float overlapFraction = 0.f;   // recouvrement en fraction de la tuile : nominal, ou réel une fois estimé
        // Coin haut-gauche de B dans le repère de A, au pixel près, mesuré par la première passe (OverlapEstimationNs::OverlapEstimatorClass).
        // Absent : l'algorithme part du recouvrement nominal overlapFraction.
        std::optional<cv::Point2d> estimatedTranslation;
    };

    // Sortie de la première passe (OverlapEstimationNs::OverlapEstimatorClass), commune à toutes les méthodes d'appariement.
    struct OverlapEstimate {
        cv::Point2d translationBInA;   // coin haut-gauche de B dans le repère de A, au pixel près
        float overlapFraction = 0.f;   // recouvrement réel, en fraction de la tuile dans le sens du déplacement
        double peakRatio = 0.0;        // rapport pic / second pic de la mesure : confiance
    };

    // Estimation du recouvrement d'une paire voisine, produite par le step « recouvrement ».
    // commonAreaInA et commonAreaInB sont en pixels de pleine résolution, dans les repères locaux de A et de B.
    struct PairOverlapEstimate {
        int tileIdA = 0;
        int tileIdB = 0;
        Direction direction = Direction::Right;
        OverlapEstimate estimate;
        cv::Rect commonAreaInA;
        cv::Rect commonAreaInB;
    };
    using OverlapEstimates = std::vector<PairOverlapEstimate>;

    // Sortie d'un StitchingNs::FeatureMatcherClass : pointsInA[i] correspond à pointsInB[i].
    struct Matches {
        std::vector<cv::Point2f> pointsInA;
        std::vector<cv::Point2f> pointsInB;
        std::vector<float> confidenceScores;   // un score entre 0 et 1 par paire de points
        float translationX = 0.f;              // translation estimée de B dans le repère de A, en pixels
        float translationY = 0.f;              // (pointsInA - pointsInB)
        float downscaleFactor = 1.f;           // facteur de réduction appliqué avant appariement (>= 1)
    };

    // Origine des points d'une paire : un step d'appariement, ou une saisie de l'opérateur (manual-matches).
    enum class MatchSource : std::uint8_t {
        Automatic,
        Manual,
    };

    // Appariement d'une paire de tuiles voisines (type "PairMatches", clé "matches"),
    // produit par les steps d'appariement (corrélation de phase, SIFT, LightGlue...).
    struct PairMatches {
        int tileIdA = 0;   // TileClass::getId() de A et de B
        int tileIdB = 0;
        Direction direction = Direction::Right;   // position de B par rapport à A
        Matches featureMatches;
        // Manual : points saisis à la main, posé par manual-matches ; absolute-pos fait alors confiance à la paire.
        MatchSource source = MatchSource::Automatic;
        float confidence = 1.f;                // confiance globale de la paire dans [0, 1]
    };

    // Sortie d'un RejectionNs::OutlierRejectorClass.
    struct Alignment {
        cv::Mat transformBToA;           // transformation de B vers A (3x3, CV_64F)
        std::vector<std::uint8_t> inlierMask;   // 1 = inlier ; même taille que les points de Matches
        double confidence = 1.0;               // confiance estimée par le rejector dans [0, 1]
    };

    // Position finale d'une tuile, calculée par le placement global (PositioningNs::computeTilePositions).
    struct TilePositionData {
        int tileId = 0;         // TileClass::getId() de la tuile, comme PairMatches
        cv::Point2d position;   // coin haut-gauche dans le repère absolu de la mosaïque
        double rotationRadians = 0.0;   // rotation absolue de la tuile, en radians
    };

    // Coutures calculées entre deux tuiles. Les points sont en pixels de pleine résolution,
    // dans le repère absolu de la mosaïque.
    struct Seamline {
        int tileIdA = 0;   // TileClass::getId() des deux tuiles adjacentes
        int tileIdB = 0;
        Direction direction = Direction::Right;   // position de B par rapport à A
        std::vector<cv::Point2d> points;   // chemin de couture dans le repère de la mosaïque
    };
    using Seamlines = std::vector<Seamline>;

    // Territoire d'une tuile : polygones, dans le repère de la mosaïque, délimitant les pixels pris dans cette tuile.
    // polygons[i] = contour extérieur ; holes[i] = trous du polygone i.
    struct TileTerritory {
        int tileIndex = 0;   // indice de la tuile dans la liste des tuiles
        std::vector<std::vector<cv::Point>> polygons;
        std::vector<std::vector<std::vector<cv::Point>>> holes;
        // Masque d'œuvre dans le repère local réduit de la tuile (255 = valide), indépendant de la couture.
        // Vide dans les anciens checkpoints : la fusion le recalcule sans changer les territoires.
        cv::Mat artworkMask;
    };

    // Correction d'intensité de chaque tuile (type "IntensityCorrection", clé "intensityCorrection"),
    // produite par le step intensity-correction. La correction divise les pixels par le gain,
    // qui inclut la conversion d'échelle lorsque les profondeurs utiles diffèrent.
    struct IntensityCorrection {
        std::vector<double> tileGains;           // un gain par tuile, dans l'ordre de la TileList
        double fieldStrength = 0.0;              // force c du champ d'éclairage exp(c · r²) ; 0 si seuls les gains sont utilisés
        std::vector<int> isolatedTileIndices;    // tuiles sans voisine exploitable : gain 1, non égalisées
        std::vector<std::vector<int>> disconnectedComponents;   // groupes sans niveau relatif mesurable
    };

    // Un bloc de la mosaïque calculé par l'assemblage, en mémoire le temps de l'écrire sur disque
    // (IONs::TiledTiffWriterClass) ; les matrices ont la taille de blockRect. Jamais rangé dans le DataStore.
    struct CompositeBlock {
        cv::Mat imageRgb;       // CV_16UC3, canaux RGB
        cv::Mat provenance;     // CV_16UC1, TileClass::getId() de la tuile source ; 0 là où mask vaut 0
        cv::Mat mask;           // CV_8UC1, 255 = pixel valide
        cv::Rect blockRect;     // rectangle du bloc sur la mosaïque, en pixels
    };

    // Mosaïque assemblée (type "Mosaic", clé "mosaic"). Les pixels sont sur disque, dans trois TIFF tuilés pleine
    // résolution (blocs de BLOCK_SIZE, Deflate avec prédicteur horizontal) de canvasSize pixels, écrits bloc par
    // bloc : le DataStore ne garde que les chemins, jamais l'image (6 octets par pixel).
    struct Mosaic {
        std::filesystem::path imagePath;        // CV_16UC3, canaux RGB
        std::filesystem::path provenancePath;   // CV_16UC1, comme CompositeBlock::provenance
        std::filesystem::path maskPath;         // CV_8UC1, 255 = pixel valide
        cv::Size canvasSize;                    // dimensions de la mosaïque, en pixels pleine résolution
    };

    // Fichier vide que `fusion` dépose dans le dossier où il écrit ses trois TIFF : il dit que ce dossier est un
    // cache qui lui appartient. `export` (removeMosaicCache) ne supprime une mosaïque qu'à côté de ce marqueur,
    // jamais d'après le seul nom du dossier : une mosaïque venue d'ailleurs reste intacte.
    inline constexpr const char* MOSAIC_CACHE_MARKER = ".fusion-cache";

}
