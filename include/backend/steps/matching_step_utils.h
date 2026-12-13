// include/backend/steps/matching_step_utils.h
#pragma once

#include "algorithms/stitching/feature_matcher.h"
#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/step/data_store.h"

#include <nlohmann/json_fwd.hpp>

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace StepsNs {

    struct NeighborPair {
        const DataNs::TileClass* tileA;
        const DataNs::TileClass* tileB;
        DataNs::Direction direction;
    };


    struct FullTileCache {
        cv::Mat pixels;
        int tileId = -1;
    };

    struct MatchingReadCache {
        FullTileCache first;
        FullTileCache second;
    };

    struct MatchingCrop {
        cv::Point2d translation;
        double margin;
    };

    // Les deux régions ont la même taille et contiennent la zone commune avec la marge disponible.
    std::pair<cv::Rect, cv::Rect> computeMatchingAreas(cv::Size sizeA, cv::Size sizeB, const MatchingCrop& crop);

    std::optional<DataNs::OverlapEstimate> estimateMatchingOverlap(
        const NeighborPair& pair, const DataNs::PairContext& context,
        OverlapEstimationNs::OverlapEstimatorClass& estimator, MatchingReadCache& cache);

    // Dimensions réellement lues. Garde la tuile en cache si le format exige une lecture complète.
    cv::Size readMatchingTileSize(const DataNs::TileClass& tile, FullTileCache& cache);

    cv::Mat readMatchingRegion(const DataNs::TileClass& tile, const cv::Rect& region, FullTileCache& cache);

    std::string checkMatchesSufficiency(const DataNs::Matches& matches, int minMatches);

    // Collecte chaque voisine droite/bas une fois. Lève std::invalid_argument si le graphe
    // contient des tuiles nulles, des identifiants dupliqués ou des voisinages incohérents.
    std::vector<NeighborPair> collectPairs(const DataNs::TileList& tiles);

    // Lit la pleine résolution sans modifier la profondeur, **en RGB** (core/io/tile_pixel_reader.h : par le
    // cache quand celui-ci contient le niveau 0, sinon par l'image de l'œuvre — un cache réduit n'a pas la pleine
    // résolution). Lève une exception si le fichier est illisible ou si son format n'est pas
    // une image 2D non signée 8/16 bits à 1, 3 ou 4 canaux.
    cv::Mat readImage(const DataNs::TileClass& tile);

    // Lit uniquement la région `region` de la pleine résolution (niveau 0), **en RGB**, par lecture ciblée quand le
    // cache pyramidal ou la source TIFF le permet. Repli sur readImage() + découpe sinon (ex. tuiles de test sans
    // cache ou source non lisible par région). Contrôle le même format que readImage(). Si `usedDirectRead` est non
    // nul, reçoit true lorsque la lecture ciblée a abouti sans décoder toute la tuile.
    cv::Mat readTileRegion(const DataNs::TileClass& tile, const cv::Rect& region, bool* usedDirectRead = nullptr);

    // Retire les correspondances dont un point est non fini ou hors de [0, size[ ou dont le score est non fini ou
    // hors de [0, 1], et renvoie le nombre de correspondances retirées. Recalcule translationX/translationY (médiane)
    // si au moins une correspondance a été retirée et qu'il en reste. Lève std::runtime_error si les vecteurs ont des
    // tailles incohérentes.
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) : tailles de A puis de B, ordre fixé par l'API des paires
    std::size_t filterInvalidMatches(DataNs::Matches& matches, cv::Size imageSizeA, cv::Size imageSizeB);

    // Ajoute les origines des bandes aux points et leur différence à la translation (pixels).
    void restoreCoordinates(DataNs::Matches& matches, const cv::Rect& regionA, const cv::Rect& regionB);

    // Paramètres communs aux steps d'appariement travaillant sur la zone commune (SIFT, LightGlue).
    struct PairMatchingConfig {
        float overlap = 0.f;
        float verticalOverlap = 0.f;
        int minMatches = 1;
        const char* matchFailureMessage = "matcher could not find correspondences";
    };

    // Contexte d'exécution partagé pour mesurer des paires voisines sur leur zone commune.
    struct PairMatchingContext {
        PairMatchingConfig config;
        StitchingNs::FeatureMatcherClass& matcher;
        OverlapEstimationNs::OverlapEstimatorClass& estimator;
        const DataNs::OverlapEstimates* overlapEstimates = nullptr;   // sortie de overlap-estimation, si présente
    };

    // Résultat de la mesure d'une paire voisine.
    struct PairMeasurement {
        std::optional<DataNs::PairMatches> value;
        std::string error;
        std::size_t removedMatches = 0;
        bool usedDirectRegionRead = false;
    };

    // Mesure une paire voisine sur sa zone commune (lecture par région quand la translation est déjà estimée).
    PairMeasurement measurePair(const NeighborPair& pair, const PairMatchingContext& context);

    // Mesure toutes les paires, ajoute les paires valides à `output`, enregistre les échecs dans result["failures"]
    // et écrit le total des correspondances invalides retirées dans result["removedMatches"].
    void measurePairs(const std::vector<NeighborPair>& pairs, const PairMatchingContext& context,
                      std::vector<DataNs::PairMatches>& output, nlohmann::json& result);

    // Mesures de la première passe publiées par le step overlap-estimation (clé "overlapEstimates"), ou nullptr si le
    // pipeline n'en contient pas. Les steps d'appariement s'en servent quand elles existent, sans l'exiger.
    const DataNs::OverlapEstimates* findOverlapEstimates(const StepNs::DataStoreClass& dataStore);

    // Translation de B dans A (pixels pleine résolution) mesurée par overlap-estimation pour la paire (tileIdA, tileIdB).
    // Absente si `estimates` est nul ou si la paire n'a pas été mesurée : le step fait alors sa propre première passe.
    std::optional<cv::Point2d> findEstimatedTranslation(const DataNs::OverlapEstimates* estimates, int tileIdA, int tileIdB);

    // Recouvrement nominal d'une paire : verticalOverlap pour une voisine du dessus ou du dessous s'il est > 0, overlap
    // sinon (voisine de droite ou de gauche, ou verticalOverlap = 0 : « comme overlap »).
    float overlapForDirection(DataNs::Direction direction, float overlap, float verticalOverlap);

    // Contrôle les paramètres overlap (dans ]0, 1[) et verticalOverlap (0, ou dans ]0, 1[). Message d'erreur, vide si
    // les deux sont valides.
    std::string checkOverlaps(float overlap, float verticalOverlap);

    // Recouvrement réel d'une paire, tel que l'a vu la première passe : mesuré (paire réussie) ou indiqué par un pic
    // franc refusé parce qu'hors de la marge du rail (PhaseCorrelationNs::OutOfMarginPeak).
    struct OverlapObservation {
        DataNs::Direction direction;   // Right ou Bottom (position de B par rapport à A)
        double overlapFraction;        // fraction de la tuile dans le sens du déplacement
        bool isOutOfMargin;            // true : pic hors marge (paire refusée) ; false : paire mesurée
    };

    // Recouvrement réel de la paire mesurée : la translation (coin de B dans A) dans une tuile de taille tileSize.
    double measuredOverlapFraction(DataNs::Direction direction, cv::Size tileSize, cv::Point2d translation);

    // Recalage du recouvrement nominal d'une direction (Right : paires horizontales ; Bottom : verticales). Le rail fait
    // le même pas pour toutes les paires d'une direction : si plusieurs pics francs hors marge s'accordent avec les
    // paires mesurées, le recouvrement nominal annoncé est faux, et la médiane des observations le remplace. Renvoie
    // cette médiane si au moins une paire de la direction a un pic hors marge, si au moins
    // MINIMUM_AGREEING_OBSERVATIONS observations sont à moins de OVERLAP_AGREEMENT_TOLERANCE de la médiane, et si elles
    // sont la majorité. Vide sinon : un seul pic hors marge (motif répété possible) n'est jamais cru.
    inline constexpr int MINIMUM_AGREEING_OBSERVATIONS = 2;
    inline constexpr double OVERLAP_AGREEMENT_TOLERANCE = 0.02;   // fraction de la tuile (2 %)
    std::optional<double> calibrateOverlap(const std::vector<OverlapObservation>& observations, DataNs::Direction direction);

    // Enveloppe JSON key/value/type ; lève std::invalid_argument pour une direction non prise en charge.
    nlohmann::json serializeOutput(const std::string& key, const std::vector<DataNs::PairMatches>& pairs,
                                  const std::string& type);

}
