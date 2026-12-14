// include/backend/steps/overlap_estimation_step.h
#pragma once

#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "core/data/algorithm_types.h"
#include "core/step/step.h"
#include "steps/manual_pairs_aware.h"

#include <string>

namespace StepsNs {

    constexpr float DEFAULT_OVERLAP_FRACTION = 0.2f;
    // Marge automatique du rail (railMargin = 0) : 10 % de la tuile dans le sens du déplacement, le double de celle de la
    // corrélation de phase. Cette passe est grossière (au pixel près) et les steps d'appariement affinent ensuite.
    constexpr double OVERLAP_ESTIMATION_MARGIN_FRACTION = 0.10;

    // Paramètres de l'estimation des zones de recouvrement.
    struct OverlapEstimationInput {
        float overlap = DEFAULT_OVERLAP_FRACTION;   // recouvrement nominal (paires horizontales si verticalOverlap > 0)
        float verticalOverlap = 0.f;                // recouvrement nominal des paires verticales ; 0 = comme overlap
        bool overlapCalibration = true;             // recalage du recouvrement nominal par direction (calibrateOverlap)
        bool allowMissingOverlaps = false;          // true : continue et publie les paires mesurées même si certaines manquent
        PhaseCorrelationNs::Parameters parameters;  // automaticRailMarginFraction est remplacé par
                                                    // OVERLAP_ESTIMATION_MARGIN_FRACTION
    };

    // Estimations publiées sous la clé overlapEstimates.
    struct OverlapEstimationOutput {
        std::string key = "overlapEstimates";
        DataNs::OverlapEstimates value;
        std::string type = "OverlapEstimates";
    };

    // Estime la translation et la zone commune des voisines droite et dessous de chaque tuile.
    // Si une paire reste impossible à mesurer (même après recalage), le step échoue : getResult()["error"] liste les
    // paires en cause et demande d'augmenter le recouvrement ; les raisons détaillées sont dans getResult()["failures"].
    // Exception : une paire corrigée à la main (ManualPairsAwareClass, donné par buildPipeline) n'arrête pas le step :
    // elle reste dans getResult()["failures"], est citée dans getResult()["manualPairs"], et manual-matches la relie.
    //
    // Nom : "overlap-estimation".   Paramètres : overlap, verticalOverlap, smoothingSigma, minimumPeakRatio, railMargin
    // (px ; 0 = OVERLAP_ESTIMATION_MARGIN_FRACTION de la tuile, au moins 48 px), minimumValidFraction (type "float") ;
    // overlapCalibration, allowMissingOverlaps (type "bool").
    // Entrée : "Tiles" (clé "tiles").   Sortie : "OverlapEstimates" (clé "overlapEstimates").
    //
    // Étapes de execute() : lecture des tuiles, contrôle de overlap et verticalOverlap, recherche des paires voisines
    // (voisines droite et dessous, dédoublonnées), estimation de chacune à son recouvrement nominal, recalage (comme
    // phase-correlation : voir getResult()["overlapCalibration"]), arrêt si une paire reste sans recouvrement, sinon
    // publication des paires mesurées.
    class OverlapEstimationStepClass : public StepNs::StepClass, public ManualPairsAwareClass {

        public:
            explicit OverlapEstimationStepClass(const OverlapEstimationInput& input = {});
            bool execute() override;
            const OverlapEstimationOutput& getOutput() const { return output; }

            // À la reprise : refait le contrôle des paires non mesurées avec les corrections actuelles. Une paire
            // dont la correction a été retirée arrête le calcul, avec le même message qu'une mesure. Ajouter ou
            // modifier des points ne change rien : le checkpoint et ses estimations restent valables.
            std::string checkRestoredResult() override;

            // 1 : "failures" porte la direction de chaque paire, et une paire non mesurée arrête le step sauf si elle
            // est corrigée à la main. Un checkpoint écrit avant (paires manquantes tolérées sans condition) est refait.
            int checkpointFormatVersion() const override { return 1; }

        private:
            OverlapEstimationInput readInput() const;
            bool estimatePairs(const OverlapEstimationInput& input);
            OverlapEstimationOutput output;

    };

}
