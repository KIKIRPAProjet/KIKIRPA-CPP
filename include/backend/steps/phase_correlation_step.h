// include/backend/steps/phase_correlation_step.h
#pragma once

#include "algorithms/stitching/phase_correlation/phase_correlation_matcher.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/step/step.h"
#include "steps/manual_pairs_aware.h"

#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace StepsNs {

    constexpr float DEFAULT_OVERLAP = 0.2f;   // recouvrement nominal, en fraction de la tuile
    constexpr double DEFAULT_NCC_MIN = 0.3;
    constexpr double DEFAULT_AUTOSIM_MAX = 0.6;

    // Contrôles de confiance appliqués à chaque paire mesurée (voir docs/algorithms/stitching/phase_correlation/EtudeConfiance.md).
    // Une paire qui échoue à un contrôle est rejetée (getResult()["failures"]), comme une paire non mesurable.
    struct ConfidenceControl {
        double nccMin = DEFAULT_NCC_MIN;          // NCC médiane minimale des points locaux (fond sombre, bruit). <= 0 : contrôle désactivé
        // Écart médian maximal (px du niveau analysé) entre les points et la translation. <= 0 : désactivé (défaut) :
        // sur de vraies tuiles, cet écart dépasse 0,5 px même quand la mesure est juste (voir l'étude, § 6).
        double dispersionMax = 0.0;
        double autosimMax = DEFAULT_AUTOSIM_MAX;  // auto-similarité maximale de la bande de A (motif répété : mesure ambiguë). >= 1 : désactivé
    };

    // État de confiance d'une paire
    enum class ConfidenceState : std::uint8_t {
        Reliable,     // "fiable" : gardée, contrôles passés
        Unverified,   // "non_verifie" : gardée sans point local (zone commune trop étroite pour un patch, ou nbPoints = 0)
        Ambiguous,    // "ambigu" : rejetée, motif répété (auto-similarité >= autosimMax), plusieurs positions possibles
        Rejected      // "rejete" : rejetée, mesure impossible, NCC trop basse, points en désaccord ou aucun point fiable
    };

    // Ce que checkConfidence doit connaître d'une paire en plus de sa mesure.
    struct ConfidenceContext {
        DataNs::Direction direction = DataNs::Direction::Right;
        float overlap = DEFAULT_OVERLAP;
        PhaseCorrelationNs::Parameters parameters;
        ConfidenceControl control;
    };

    // Point de correspondance d'une paire et son score
    struct PointConfidence {
        cv::Point2f pointInA, pointInB;   // dans la tuile A et dans la tuile B (px pleine résolution)
        float ncc = 0.f;                  // ressemblance des deux patchs recalés (0 à 1)
    };

    // Indicateurs de confiance d'une paire (getResult()["confidence"]). Indicateur absent : non mesurable.
    struct PairConfidence {
        int tileIdA = 0, tileIdB = 0;
        DataNs::Direction direction = DataNs::Direction::Right;
        ConfidenceState state = ConfidenceState::Reliable;
        std::string reason;                   // pourquoi la paire est rejetée (vide si gardée)
        std::optional<double> ncc;            // NCC médiane des points (0 à 1) : le score de la paire
        std::optional<double> dispersion;     // écart médian (px pleine résolution) entre pointsInA − pointsInB et la translation
        std::optional<double> autosim;        // auto-similarité de la zone commune de A (0 à 1 ; 1 = motif répété)
        bool ambiguityTestSkipped = false;    // second pic non contrôlé : marge du rail trop petite (voir
                                              // PhaseCorrelationMatcherClass::isAmbiguityTestSkipped)
        std::vector<PointConfidence> points;  // paires de points avec leur score
    };

    // Valeurs initiales des paramètres du step.
    struct PhaseCorrelationInput {
        float overlap = DEFAULT_OVERLAP;   // recouvrement nominal entre deux tuiles voisines (toutes les paires, ou
                                           // seulement les horizontales si verticalOverlap > 0)
        float verticalOverlap = 0.f;       // recouvrement nominal des paires verticales ; 0 = comme overlap
        bool overlapCalibration = true;    // recalage du recouvrement nominal par direction (voir calibrateOverlap)
        int level = 0;          // niveau de la pyramide analysé : 0 = pleine résolution, n = 1/2^n (0 à LEVEL_COUNT - 1)
        PhaseCorrelationNs::Parameters parameters;   // réglages de l'algorithme, en px du niveau analysé
        ConfidenceControl confiance;   // seuils des contrôles de confiance
    };

    // Sortie du step.
    struct PhaseCorrelationOutput {
        std::vector<DataNs::PairMatches> pairs;   // toujours en px de pleine résolution, quel que soit le niveau analysé
        std::vector<PairConfidence> confidence;   // une par paire mesurée ou rejetée, dans l'ordre de parcours
    };

    // Mesure, par corrélation de phase, la translation au sous-pixel entre chaque paire de tuiles voisines
    // (voir docs/steps/PhaseCorrelationStep.md).
    //
    // Nom : "phase-correlation".
    // Paramètres : overlap, verticalOverlap (float), overlapCalibration (bool), level (int) et les champs de
    //   PhaseCorrelationNs::Parameters, sous le même nom : smoothingSigma, minimumPeakRatio, localSmoothingSigma,
    //   maximumLocalDeviation, minimumPointSpacing, railMargin, minimumValidFraction (float) ; maximumPointCount,
    //   patchSize, upsamplingFactor (int). Contrôles de confiance : nccMin, dispersionMax, autosimMax (float).
    //   Un paramètre absent du JSON garde sa valeur par défaut. Les anciens noms français (niveau, lissage,
    //   seuilRapport…, voir importConfig) sont encore acceptés à la lecture.
    // Entrée : "Tiles" (clé "tiles").   Sortie : "PairMatches" (clé "matches").
    //
    // Paires : pour chaque tuile A, sa voisine de droite puis celle du dessous (B). Chaque PairMatches contient
    //   tileIdA, tileIdB et direction (Right ou Bottom : position de B par rapport à A).
    // Repère : origine au centre du pixel haut-gauche de A, x vers la droite, y vers le bas.
    // Signe : (translationX, translationY) = coin haut-gauche de B dans le repère de A. Un pixel (X, Y) de A correspond
    //   au pixel (X − translationX, Y − translationY) de B, et pointsInA[i] − pointsInB[i] ≈ (translationX, translationY).
    //   Right : translationX > 0, translationY du signe du décalage vertical de B (négatif si B est plus haute que A).
    //   Bottom : translationY > 0, translationX négatif si B est décalée vers la gauche.
    // Niveau réduit (level = n, s = 2^n) : la mesure est faite sur les images réduites, puis ramenée en pleine
    //   résolution : translation × s, et chaque point p devient (p + 0,5)·s − 0,5 (centre des pixels moyennés). Les
    //   longueurs des paramètres (railMargin, patchSize, maximumLocalDeviation...) et les messages d'échec sont en px
    //   du niveau analysé.
    //
    // Confiance : chaque paire mesurée passe les contrôles actifs (NCC, auto-similarité ; dispersion désactivée par
    //   défaut). Une paire qui en échoue un est rejetée comme une paire non mesurable. Chaque paire, gardée ou non, a ses indicateurs (PairConfidence) dans
    //   getOutput().confidence et dans getResult()["confidence"] (voir toJson).
    // Recalage (overlapCalibration) : quand des paires d'une direction sont refusées sur un pic franc hors de la marge du
    //   rail, et que ces pics s'accordent avec les autres paires de la direction (StepsNs::calibrateOverlap), le
    //   recouvrement nominal de la direction est faux : les paires refusées sont mesurées une seconde fois au
    //   recouvrement recalé. Détail dans getResult()["overlapCalibration"] ({dir, nominal, calibrated, recoveredPairs}).
    // Échecs : une paire non mesurable est ignorée et listée dans getResult()["failures"] ({idA, idB, reason}). Le
    //   step lui-même échoue (cause dans getResult()["error"]) si aucune paire ne réussit, si un paramètre est invalide,
    //   si le DataStoreClass n'a pas de tuiles, ou si une image est illisible.
    class PhaseCorrelationStepClass : public StepNs::StepClass, public ManualPairsAwareClass {

        public:
            // À la reprise : une liste vide n'est gardée que si manual-matches fournit encore des paires.
            std::string checkRestoredResult() override { return recheckEmptyMatches(result); }

            explicit PhaseCorrelationStepClass(const PhaseCorrelationInput& initialInput = {});
            bool execute() override;

            // Comme StepClass::importConfig, en acceptant aussi les anciens noms français des paramètres (niveau,
            // lissage, seuilRapport, lissageLocal, ecartMax, espacementMin, marge, fractionValideMin, nbPoints, fenetre,
            // facteurDft) : ils sont renommés avant la lecture.
            void importConfig(const nlohmann::json& newConfig) override;
            const PhaseCorrelationOutput& getOutput() const { return output; }

            // Pixels de la tuile au niveau `level` de la pyramide, type d'origine (8/16 bits, gris ou couleur),
            // **en RGB**. Vide si le fichier est illisible. Seul point d'accès aux pixels du step, et aussi celui
            // d'`overlap-estimation` et d'`intensity-correction`. Depuis le 24/11/2026 il délègue à
            // `IONs::readTileLevel` : le niveau demandé est lu dans le cache quand celui-ci le contient, au
            // lieu de
            // relire la pleine résolution et de la réduire (core/io/tile_pixel_reader.h).
            static cv::Mat readPixels(const DataNs::TileClass& tile, int level);

            // Ramène une mesure faite au niveau `level` vers la pleine résolution (voir « Niveau réduit » ci-dessus).
            static void scaleToFullResolution(DataNs::Matches& matches, int level);

            // Auto-similarité de la zone commune de A, B (de taille `sizeB`, côté Right ou Bottom) placée à
            // `translation` (coin de B dans A, px de imageA) : la zone ressemble-t-elle à elle-même à un décalage non nul
            // de la marge du rail (hors ±10 px) ? 1 = motif répété (plusieurs positions de B possibles), proche de 0 =
            // aucune répétition. NaN si la zone est vide (ou à plus de 75 %) ou trop étroite. Calculée sur la zone
            // réduite de moitié. margin : Parameters::railMargin (0 = automatique, même règle que l'algorithme).
            static double selfSimilarity(const cv::Mat& imageA, cv::Size sizeB, DataNs::Direction direction,
                                         cv::Point2d translation, double margin);

            // Indicateurs et état de confiance d'une paire mesurée (matches, imageA et sizeB, la taille de la tuile B, au
            // niveau analysé ; tileIdA, tileIdB et points ne sont pas remplis). Tous les indicateurs mesurables sont calculés, puis la décision est prise :
            // Rejected (NCC < nccMin, dispersion > dispersionMax, aucun point alors que la zone commune en permettait),
            // Ambiguous (auto-similarité >= autosimMax), sinon Unverified (sans point) ou Reliable.
            // Ici, dispersion est en px du niveau analysé (comparée à dispersionMax) ; execute() la ramène en pleine résolution.
            static PairConfidence checkConfidence(const DataNs::Matches& matches, const cv::Mat& imageA, cv::Size sizeB,
                                                  const ConfidenceContext& context);

            static const char* stateName(ConfidenceState state);   // "fiable", "non_verifie", "ambigu", "rejete"

            // Une paire en JSON : { idA, idB, dir, etat, ncc, dispersion, autosim, points: [{ a, b, ncc }] }
            // (indicateur absent : null ; valeurs arrondies au millième), plus "ambiguityTestSkipped": true si le
            // second pic n'a pas pu être contrôlé
            static nlohmann::json toJson(const PairConfidence& confidence);

        private:
            void readInput(PhaseCorrelationInput& input) const;
            bool loadInput(PhaseCorrelationInput& input);
            bool measureAllTiles(const PhaseCorrelationInput& input,
                                 PhaseCorrelationNs::PhaseCorrelationMatcherClass& matcher);

            PhaseCorrelationOutput output;

    };

}
