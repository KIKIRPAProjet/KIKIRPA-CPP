// include/backend/algorithms/stitching/lightglue/lightglue_matcher.h
#pragma once

#include "algorithms/stitching/feature_matcher.h"
#include "core/data/algorithm_types.h"

#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/mat.hpp>

#include <cstddef>
#include <memory>

namespace LightGlueNs {

    using Json = nlohmann::json;

    // Plafond par défaut des correspondances retenues par paire (0 = illimité).
    inline constexpr std::size_t DEFAULT_MAXIMUM_MATCHES = 150U;

    // Appariement par un modèle LightGlue exporté en ONNX (modèles batchés v2.0 SuperPoint/DISK ou v3.0 RACO/ALIKED,
    // ou modèles à deux entrées v0.x), sur des bandes de recouvrement déjà découpées. Le SDK ONNX reste privé à ce module.
    //
    // Réglages (JSON du constructeur) :
    //   - model_path : chemin du modèle ONNX (absolu, ou relatif au dossier de l'exécutable, au répertoire de
    //     travail, à son parent, à la racine du projet ou à build/). std::invalid_argument s'il manque ou n'existe pas.
    //   - min_confidence (optionnel, défaut 0.6) : seuil de confiance dans [0, 1].
    //   - max_matches (optionnel, défaut 150) : nombre maximal de correspondances retenues par paire (0 = illimité).
    // Sortie : jusqu'à max_matches meilleures correspondances de score ≥ min_confidence (triées par score décroissant),
    //   affinées en pleine résolution par corrélation locale ; translation = médiane de pointsInA − pointsInB ; false si aucune.
    class LightGlueMatcherClass : public StitchingNs::FeatureMatcherClass {

        public:
            LightGlueMatcherClass();
            explicit LightGlueMatcherClass(const Json& initialParameters);
            ~LightGlueMatcherClass() override;

            bool match(const cv::Mat& imageA, const cv::Mat& imageB, const DataNs::PairContext& context,
                       DataNs::Matches& matches) override;

        private:
            struct SessionState;
            std::unique_ptr<SessionState> state;

    };

}
