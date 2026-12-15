// include/backend/steps/lightglue_step.h
#pragma once

#include "algorithms/stitching/feature_matcher.h"
#include "core/data/algorithm_types.h"
#include "core/step/step.h"
#include "steps/manual_pairs_aware.h"


#include <cstddef>
#include <functional>
#include <memory>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <vector>

namespace StepsNs {

    struct LightGlueInput {
        static constexpr float DEFAULT_OVERLAP = 0.2f;
        static constexpr float DEFAULT_MIN_CONFIDENCE = 0.6f;
        std::string modelPath;
        int minMatches = 4;
        float overlap = DEFAULT_OVERLAP;   // recouvrement nominal (paires horizontales si verticalOverlap > 0)
        float verticalOverlap = 0.f;       // recouvrement nominal des paires verticales ; 0 = comme overlap
        double railMargin = 0.0;           // marge du rail (px) de la première passe ; 0 = automatique (5 % de la tuile)
        float minConfidence = DEFAULT_MIN_CONFIDENCE;   // seuil de confiance dans [0, 1]
    };

    // Coordonnées dans les repères pleine résolution de chaque tuile.
    struct LightGlueOutput {
        std::string key = "matches";
        std::vector<DataNs::PairMatches> value;
        std::string type = "PairMatches";
    };

    void to_json(nlohmann::json& json, const LightGlueOutput& output);

    // Apparie les zones communes des voisines droite/bas. Une paire en échec est ignorée ;
    // execute() renvoie false si aucune paire ne réussit ou si une erreur globale survient.
    class LightGlueStepClass : public StepNs::StepClass, public ManualPairsAwareClass {

        public:
            // À la reprise : une liste vide n'est gardée que si manual-matches fournit encore des paires.
            std::string checkRestoredResult() override { return recheckEmptyMatches(result); }

            using MatcherFactory = std::function<std::unique_ptr<StitchingNs::FeatureMatcherClass>(const nlohmann::json&)>;

            // La fabrique optionnelle remplace seulement l'inférence dans les tests du step.
            explicit LightGlueStepClass(const LightGlueInput& input = {}, MatcherFactory factory = {});
            bool execute() override;
            const LightGlueOutput& getOutput() const { return output; }

        private:
            LightGlueInput readInput() const;
            void loadMatcher(const std::string& modelPath, float minConfidence, std::size_t maxMatches);

            MatcherFactory factory;
            std::unique_ptr<StitchingNs::FeatureMatcherClass> matcher;
            std::string loadedModel;
            float loadedMinConfidence = LightGlueInput::DEFAULT_MIN_CONFIDENCE;
            std::size_t loadedMaxMatches = 0U;
            LightGlueOutput output;
    };

}
