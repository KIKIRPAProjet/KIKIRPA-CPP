// include/backend/steps/vote_2d_step.h
#pragma once

#include "core/data/algorithm_types.h"
#include "core/step/step.h"

#include <string>
#include <vector>

namespace StepsNs {

    // Paramètres de l'input step de rejector Vote 2D, avec leurs valeurs par défaut.
    struct Vote2DInput {
        static constexpr float DEFAULT_SEUIL = 0.f;           // 0 = automatique selon la taille des tuiles
        static constexpr float DEFAULT_CASE = 0.f;            // 0 = automatique, proportionnel au seuil effectif
        static constexpr float AUTO_SEUIL_FLOOR = 1.5f;       // plancher (px) pour les petites tuiles ou sans "tiles"
        static constexpr float AUTO_CASE_FLOOR = 1.0f;        // plancher (px) pour la taille de cellule
        // 0,08 % de la grande dimension : reste à 1,5 px jusqu'à ~1874 px, 4 px à 5000 px, 9 px à 11 600 px
        // (rayon d'exclusion de 18 px cohérent avec DEFAULT_OVERLAP_MARGIN = 20 px).
        static constexpr double TILE_SEUIL_RATIO = 0.0008;
        static constexpr double AUTO_CASE_DIVISOR = 1.5;      // garde la grille 3×3 proportionnelle au seuil
        static constexpr int DEFAULT_MIN_MATCHES = 3;
        static constexpr int DEFAULT_MIN_INLIERS = 3;
        static constexpr float DEFAULT_MAX_SECOND_PEAK_RATIO = 0.5f;
        // overlap-estimation mesure au pixel près : 20 px laisse passer son imprécision, pas un recalage d'une période.
        static constexpr float DEFAULT_OVERLAP_MARGIN = 20.0f;
        float seuil = DEFAULT_SEUIL;            // seuil de tolérance euclidienne (px) pour qualifier un inlier (0 = auto)
        float cellSize = DEFAULT_CASE;          // taille des cellules de la grille de vote (px), paramètre JSON "case" (0 = auto)
        int minMatches = DEFAULT_MIN_MATCHES;   // nombre minimal de correspondances fournis en amont pour tenter l'estimation
        int minInliers = DEFAULT_MIN_INLIERS;   // nombre minimal d'inliers requis pour valider une paire de tuile
        float maxSecondPeakRatio = DEFAULT_MAX_SECOND_PEAK_RATIO; // rejet si votes2 / votes1 dépasse ce ratio (1.0 = désactivé)
        float overlapMargin = DEFAULT_OVERLAP_MARGIN;  // écart maximal (px) à la translation de overlap-estimation (0 = désactivé)
    };

    // Sortie du step : la clé, les PairMatches filtrés et leur types.
    struct Vote2DOutput {
        std::string key = "matches";
        std::vector<DataNs::PairMatches> value;
        std::string type = "PairMatches";
    };

    // Filtre les correspondances aberrantes de chaque paire de `matches` par vote de Hough 2D et médiane itérative
    // (RejectionNs::VoteRejectorClass), met à jour (translationX, translationY) et retire les paires invalides. Si
    // overlap-estimation a publié "overlapEstimates", une paire dont la translation s'en écarte de plus de overlapMargin
    // est aussi retirée (recalage d'une période sur un motif répété, #325).
    class Vote2DStepClass : public StepNs::StepClass {

        public:
            explicit Vote2DStepClass(const Vote2DInput& input = {});
            bool execute() override;
            const Vote2DOutput& getOutput() const { return output; }

        private:
            Vote2DInput readInput() const;
            Vote2DOutput output;

    };

}
