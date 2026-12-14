// include/backend/steps/overlap_estimation_step.h
#pragma once

#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "core/data/algorithm_types.h"
#include "core/step/step.h"

#include <set>
#include <string>
#include <utility>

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
    // Exception : une paire corrigée à la main (setManuallyCorrectedPairs) n'arrête pas le step.
    //
    // Nom : "overlap-estimation".   Paramètres : overlap, verticalOverlap, smoothingSigma, minimumPeakRatio, railMargin
    // (px ; 0 = OVERLAP_ESTIMATION_MARGIN_FRACTION de la tuile, au moins 48 px), minimumValidFraction (type "float") ;
    // overlapCalibration (type "bool").
    // Entrée : "Tiles" (clé "tiles").   Sortie : "OverlapEstimates" (clé "overlapEstimates").
    //
    // Étapes de execute() : lecture des tuiles, contrôle de overlap et verticalOverlap, recherche des paires voisines
    // (voisines droite et dessous, dédoublonnées), estimation de chacune à son recouvrement nominal, recalage (comme
    // phase-correlation : voir getResult()["overlapCalibration"]), arrêt si une paire reste sans recouvrement, sinon
    // publication des paires mesurées.
    class OverlapEstimationStepClass : public StepNs::StepClass {

        public:
            explicit OverlapEstimationStepClass(const OverlapEstimationInput& input = {});
            bool execute() override;
            const OverlapEstimationOutput& getOutput() const { return output; }

            // Paires {idA, idB} (dans un sens ou l'autre) qui ont des points d'alignement saisis à la main dans le
            // step manual-matches du même script. Une telle paire dont le recouvrement n'est pas trouvé n'arrête pas
            // le step : elle reste dans getResult()["failures"], est listée dans getResult()["manualPairs"], et
            // manual-matches la relie ensuite avec les points saisis. Donné par buildPipeline (pipeline_builder.cpp).
            // Ce n'est pas un paramètre du step : corriger une paire ne rend pas son checkpoint invalide.
            void setManuallyCorrectedPairs(std::set<std::pair<int, int>> pairs);
            const std::set<std::pair<int, int>>& getManuallyCorrectedPairs() const { return manuallyCorrectedPairs; }

        private:
            bool estimatePairs(const OverlapEstimationInput& input);
            bool isManuallyCorrected(int tileIdA, int tileIdB) const;
            OverlapEstimationOutput output;
            std::set<std::pair<int, int>> manuallyCorrectedPairs;   // {min(id), max(id)}

    };

}
