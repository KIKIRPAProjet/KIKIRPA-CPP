// include/backend/steps/manual_matches_step.h
#pragma once

#include "algorithms/stitching/match_refinement.h"
#include "core/data/algorithm_types.h"
#include "core/step/step.h"

#include <nlohmann/json_fwd.hpp>

#include <string>
#include <vector>

namespace StepsNs {

    struct ManualMatchesInput {
        // Corrections saisies par l'utilisateur, une par paire :
        //   [ { "tileIdA": 0, "tileIdB": 1, "pointsInA": [[x, y], ...], "pointsInB": [[x, y], ...] }, ... ]
        // Tableau vide : matches est transmis sans changement.
        nlohmann::json corrections = nlohmann::json::array();
        // Si vrai, affine chaque point dans B par corrélation gros->fin sur les tuiles avant calcul de la médiane.
        bool refinePoints = false;
        int refineSearchRadius = StitchingNs::MANUAL_DEFAULT_SEARCH_RADIUS_PX;
    };

    struct ManualMatchesOutput {
        std::string key = "matches";
        std::vector<DataNs::PairMatches> value;
        std::string type = "PairMatches";
    };

    // Remplace les points appariés des paires corrigées à la main, puis recalcule leur translation
    // (médiane de pointsInA - pointsInB), seule valeur lue par absolute-pos. Les autres paires ne changent pas.
    // Une paire absente de matches (écartée par l'appariement ou par vote-2d) est ajoutée à la fin : c'est ainsi
    // qu'on relie à la main une tuile qu'aucune paire ne reliait plus. Une correction saisie dans le sens inverse
    // (B à gauche ou au-dessus de A) est retournée pour suivre le sens de matches.
    // Les corrections sont des paramètres du step : en modifier une invalide son checkpoint, donc ce step et
    // les suivants sont refaits à la reprise, sans refaire l'import ni l'appariement.
    // Échoue (false, raison dans getResult()["error"]) si une correction désigne une tuile inconnue ou deux tuiles
    // non voisines, corrige deux fois la même paire, ou a des listes de points vides, de tailles différentes ou mal formées.
    class ManualMatchesStepClass : public StepNs::StepClass {

        public:
            explicit ManualMatchesStepClass(const ManualMatchesInput& input = {});
            bool execute() override;
            // 1 : paires corrigées marquées PairMatches::source = Manual (#327). Un checkpoint plus ancien relirait ses
            // paires comme automatiques et absolute-pos ne leur donnerait plus la priorité : il est refait.
            int checkpointFormatVersion() const override { return 1; }
            const ManualMatchesOutput& getOutput() const { return output; }

        private:
            ManualMatchesOutput output;
    };

}
