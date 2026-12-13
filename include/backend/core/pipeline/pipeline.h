// include/backend/core/pipeline/pipeline.h
#pragma once

#include "core/pipeline/run_state.h"
#include "core/step/data_store.h"
#include "core/step/step.h"

#include <nlohmann/json_fwd.hpp>

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace PipelineNs {

    using Json = nlohmann::json;

    // Avancement interne du step en cours, transmis par le pipeline à l'observateur.
    struct StepProgress {
        int stepIndex = 0; // rang 1-based du step dans le pipeline
        int stepCount = 0; // nombre total de steps du pipeline
        int completedCount = 0; // éléments déjà traités dans le step
        int totalCount = 0; // nombre total d'éléments à traiter
        std::string phase; // identifiant de phase en anglais (ex. "pyramids")
    };

    // Suite ordonnée de steps qui partagent un DataStoreClass, avec l'état de leur exécution (RunState).
    // Se construit avec buildPipeline (pipeline_builder.h) ou step par step avec addStep.
    class PipelineClass {

        public:
            // Reçoit chaque message de progression.
            using Logger = std::function<void(const std::string&)>;

            // Reçoit l'avancement interne du step en cours d'exécution.
            using StepProgressCallback = std::function<void(const StepProgress&)>;

            PipelineClass() = default;

            // Applique { "pipeline": { "steps": [...] }, "run": {...} } aux steps déjà ajoutés : steps[i] du JSON
            // configure le i-ème step ; "run" est facultatif. Lève std::invalid_argument si le JSON est invalide
            // ou si le nombre de steps diffère.
            void configure(const Json& scriptJson);
            // { "pipeline": ... } : la configuration seule.
            Json exportConfig() const;
            // { "pipeline": ..., "run": ... } : le script complet, qui permet de reprendre un run.
            Json exportScript() const;
            void addStep(std::unique_ptr<StepNs::StepClass> step) { steps.push_back(std::move(step)); }

            // Exécute les steps dans l'ordre. Renvoie false si un step échoue (retour false ou exception) ou si une
            // pause est demandée. Si runState.skipCompletedSteps est vrai et qu'un dossier de checkpoints est défini,
            // saute les steps déjà faits dont le checkpoint est valide et restaure leurs sorties ; startFromStep permet
            // de redémarrer plus tôt. Lève std::invalid_argument si startFromStep est inconnu ou situé après le premier
            // step à refaire. Les messages vont à `log` ; sans `log`, seuls les échecs vont sur std::cerr.
            // Si `progressCallback` est fourni, il reçoit l'avancement interne des steps qui en émettent.
            // `restorableStepCount` : nombre de steps de tête dont les sorties sont lisibles (restoreCompletedCheckpoints) ;
            // les suivants sont refaits. L'historique complet reste dans runState tant que le premier step refait n'a pas réussi.
            bool run(const Logger& log = {}, const StepProgressCallback& progressCallback = {},
                     std::size_t restorableStepCount = std::numeric_limits<std::size_t>::max());
            // Recharge le préfixe terminé et lisible sans exécuter de step ni modifier les fichiers du run.
            // Une sortie illisible arrête la lecture ; les résultats des steps précédents restent consultables.
            std::size_t restoreCompletedCheckpoints(const Logger& log = {});

            // Demande une pause, prise en compte entre deux steps (le step en cours va jusqu'au bout). Thread-safe.
            void requestPause() { pauseRequested->store(true); }

            // État et consignes du run (voir RunState).
            void setRunState(const RunState& newRunState) { runState = newRunState; }
            const RunState& getRunState() const { return runState; }
            // Index du step en échec lors du dernier run() ; NO_FAILED_STEP si aucun step n'a échoué.
            static constexpr std::size_t NO_FAILED_STEP = static_cast<std::size_t>(-1);
            std::size_t getFailedStepIndex() const { return failedStepIndex; }
            // Fichier où le script complet (exportScript) est réécrit après chaque step ; vide : pas d'écriture.
            void setScriptPath(std::filesystem::path newScriptPath) { scriptPath = std::move(newScriptPath); }

            // Sorties des steps déjà exécutés.
            const StepNs::DataStoreClass& getDataStore() const { return dataStore; }
            // Steps dans l'ordre d'exécution.
            const std::vector<std::unique_ptr<StepNs::StepClass>>& getSteps() const { return steps; }

        private:
            // Réécrit le script complet dans scriptPath (écriture atomique) ; un échec est signalé sans arrêter le pipeline.
            void saveScript(const Logger& log) const;

            std::vector<std::unique_ptr<StepNs::StepClass>> steps;
            StepNs::DataStoreClass dataStore;
            RunState runState;
            std::filesystem::path scriptPath;
            std::size_t failedStepIndex = NO_FAILED_STEP;
            // shared_ptr : un std::atomic n'est pas déplaçable, alors que PipelineClass doit l'être (buildPipeline la renvoie).
            std::shared_ptr<std::atomic<bool>> pauseRequested = std::make_shared<std::atomic<bool>>(false);

    };

}
