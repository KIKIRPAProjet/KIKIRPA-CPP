// include/backend/steps/manual_pairs_aware.h
#pragma once

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <algorithm>
#include <set>
#include <string>
#include <utility>

namespace StepsNs {

    // Paires de tuiles {idA, idB} dont l'utilisateur a saisi les points d'alignement dans le step manual-matches du
    // même script. Donné par buildPipeline (pipeline_builder.cpp) aux steps qui en héritent : overlap-estimation,
    // phase-correlation, sift et lightglue. Une paire de cette liste qu'ils ne savent pas mesurer n'arrête pas le
    // calcul, puisque manual-matches la relie ensuite avec les points saisis.
    // Ce n'est pas un paramètre de ces steps : corriger une paire ne rend pas leur checkpoint invalide. À la reprise,
    // leur compte rendu restauré est revérifié avec la liste actuelle (StepClass::checkRestoredResult).
    class ManualPairsAwareClass {

        public:
            // Les paires sont rangées {min(id), max(id)} : une correction saisie dans l'autre sens compte aussi.
            void setManuallyCorrectedPairs(const std::set<std::pair<int, int>>& pairs) {
                manuallyCorrectedPairs.clear();
                for (const auto& [firstId, secondId] : pairs)
                    manuallyCorrectedPairs.emplace(std::min(firstId, secondId), std::max(firstId, secondId));
            }

            const std::set<std::pair<int, int>>& getManuallyCorrectedPairs() const { return manuallyCorrectedPairs; }

            bool isManuallyCorrected(int tileIdA, int tileIdB) const {
                return manuallyCorrectedPairs.count({std::min(tileIdA, tileIdB), std::max(tileIdA, tileIdB)}) != 0;
            }

        protected:
            // Un step d'appariement qui ne mesure aucune paire peut continuer, avec une liste vide, si manual-matches
            // fournit au moins une paire ; sinon il échoue, comme avant.
            bool allowsEmptyMatches() const { return !manuallyCorrectedPairs.empty(); }

            // Revérifie, à la reprise, le compte rendu d'un step d'appariement : une liste vide gardée grâce à des
            // corrections qui n'existent plus arrête le calcul (erreur écrite aussi dans stepResult["error"]).
            // Renvoie l'erreur, vide si le compte rendu reste valable.
            std::string recheckEmptyMatches(nlohmann::json& stepResult) const {
                const bool noPair = stepResult.is_object() && stepResult.value("pairs", 0) == 0;
                if (!noPair || allowsEmptyMatches()) return {};
                stepResult["error"] = NO_PAIR_MEASURED;
                return NO_PAIR_MEASURED;
            }

            static constexpr const char* NO_PAIR_MEASURED = "no pair could be measured";

        private:
            std::set<std::pair<int, int>> manuallyCorrectedPairs;   // {min(id), max(id)}

    };

}
