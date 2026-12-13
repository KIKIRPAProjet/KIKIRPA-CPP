// include/backend/steps/absolute_pos_step.h
#pragma once

#include "algorithms/stitching/positioning/position_solver.h"
#include "core/data/algorithm_types.h"
#include "core/data/pair_residual.h"
#include "core/step/step.h"

#include <string>
#include <vector>

namespace StepsNs {

    struct AbsolutePosInput {
        static constexpr double DEFAULT_OVERLAP = 0.2;
        // -1 : tuile de plus petit identifiant numérique ; sinon identifiant TileClass explicite.
        int referenceTileId = -1;
        // Recouvrements nominaux, en fraction de la tuile, comme les steps d'appariement : ils ne servent qu'à placer les
        // tuiles qu'aucune paire ne relie à la référence, à leur position de grille.
        double overlap = DEFAULT_OVERLAP;   // paires horizontales (et verticales si verticalOverlap = 0)
        double verticalOverlap = 0.0;       // paires verticales ; 0 = comme overlap
        // Ajustement robuste (PositioningNs::RobustSolverSettings), en pixels de pleine résolution.
        // Résolutions repondérées après la première ; 0 = moindres carrés pondérés simples.
        int huberIterations = PositioningNs::DEFAULT_HUBER_ITERATIONS;
        // Résidu au-delà duquel le poids d'une paire décroît (Huber).
        double huberThreshold = PositioningNs::DEFAULT_HUBER_THRESHOLD_PIXELS;
        // Résidu final au-delà duquel une paire est retirée.
        double rejectionThreshold = PositioningNs::DEFAULT_REJECTION_THRESHOLD_PIXELS;
    };

    struct AbsolutePosOutput {
        std::string key = "positions";
        std::vector<DataNs::TilePositionData> value;
        std::string type = "Positions";
        // 2e sortie : l'écart de chaque paire après ajustement (clé, valeur et type, comme pour les positions).
        std::string residualsKey = "pairResiduals";
        std::vector<DataNs::PairResidual> residuals;   // écart de chaque paire après ajustement, dans l'ordre des paires utilisées
        std::string residualsType = "PairResiduals";
    };

    // Transforme les translations relatives de matches en positions globales ; ne relit aucune image.
    // Moindres carrés pondérés par la confiance de chaque paire et robustes (Huber) ; les paires incohérentes sont
    // retirées (result["rejectedPairs"]) et les tuiles sans lien avec la référence sont placées à leur position de
    // grille nominale (result["isolatedTiles"]) au lieu de faire échouer le step.
    class AbsolutePosStepClass : public StepNs::StepClass {

        public:
            explicit AbsolutePosStepClass(const AbsolutePosInput& input = {});
            bool execute() override;
            const AbsolutePosOutput& getOutput() const { return output; }

        private:
            AbsolutePosInput readInput() const;
            // Résout les positions à partir du DataStore ; remplit output, et result (paires, retraits, isolées).
            void computePositions(const AbsolutePosInput& input);

            AbsolutePosOutput output;
    };

}
