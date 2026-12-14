// src/backend/core/pipeline/pipeline.cpp
#include "core/pipeline/pipeline.h"

#include "core/checkpoint/checkpoint.h"
#include "core/config/pipeline_config.h"
#include "core/io/file_replacement.h"
#include "core/io/unicode_path.h"
#include "core/pipeline/run_state.h"
#include "core/step/data_store.h"
#include "core/step/step.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace PipelineNs {

    namespace fs = std::filesystem;

    namespace {

        // Nom du step lu dans sa config JSON ; chaîne vide si le step n'a pas de config.
        std::string stepName(const StepNs::StepClass& step) {
            return step.getConfigJson().is_object() ? step.getConfigJson().value("name", "") : "";
        }

        // Envoie le message au logger s'il existe ; sinon, seuls les messages d'erreur vont sur std::cerr.
        void report(const PipelineClass::Logger& log, const std::string& message, bool isError) {
            if (log) log(message);
            else if (isError) std::cerr << message << '\n';
        }

        // Index du step où démarrer :
        //  - validStepCount = nombre de steps de tête déjà faits (runState.completedSteps), de même nom, dont le checkpoint
        //    est complet et à jour. Dès qu'un step est invalide, lui et tous les suivants sont à refaire ;
        //  - startFromStep permet de revenir plus tôt (refaire un step), jamais d'aller au-delà de validStepCount
        //    (les données des steps précédents manqueraient).
        // NOLINTNEXTLINE(readability-function-size) -- Validation des checkpoints en tête et résolution du step de reprise.
        size_t resolveStart(const std::vector<std::unique_ptr<StepNs::StepClass>>& steps, const RunState& runState,
                            const CheckpointNs::CheckpointClass& checkpoint, const PipelineClass::Logger& log) {
            // On avance tant que le step d'index validStepCount est déjà fait ET a un checkpoint valide ; on s'arrête au premier qui ne l'est pas.
            // Un DataStore léger fournit les sorties déjà validées (ex. Mosaic) aux steps dont externalInputsFingerprint() les consulte.
            StepNs::DataStoreClass previewStore;
            size_t validStepCount = 0;
            while (validStepCount < runState.completedSteps.size() && validStepCount < steps.size() &&
                runState.completedSteps[validStepCount] == stepName(*steps[validStepCount])) {
                steps[validStepCount]->setDataStore(previewStore);
                if (!checkpoint.valid(validStepCount, *steps[validStepCount]))
                    break;
                if (checkpoint.enabled() && validStepCount + 1 < runState.completedSteps.size() && validStepCount + 1 < steps.size()) {
                    try {
                        const auto config = steps[validStepCount]->getConfigJson().get<ConfigNs::StepConfig>();
                        for (const auto& outputSlot : config.outputs) {
                            if (outputSlot.dataType == "Mosaic")
                                checkpoint.load(validStepCount, *steps[validStepCount], outputSlot.key, outputSlot.dataType, previewStore);
                        }
                    } catch (const std::exception&) {
                        // Une sortie de checkpoint corrompue sera signalée proprement lors de la phase 3.
                        previewStore = StepNs::DataStoreClass{};
                    }
                }
                ++validStepCount;
            }
            if (checkpoint.enabled() && validStepCount < runState.completedSteps.size())
                report(log, "checkpoint of step " + std::to_string(validStepCount + 1) + " ('" + runState.completedSteps[validStepCount] +
                                "') is missing or outdated: resuming from there", false);

            // Sans consigne de départ, on reprend au premier step à refaire. Sinon on cherche le step demandé.
            if (runState.startFromStep.empty()) return validStepCount;
            for (size_t stepIndex = 0; stepIndex < steps.size(); ++stepIndex) {
                if (stepName(*steps[stepIndex]) != runState.startFromStep) continue;
                if (stepIndex > validStepCount)
                    throw std::invalid_argument("cannot start at '" + runState.startFromStep + "': step " + std::to_string(validStepCount + 1) +
                                                " ('" + stepName(*steps[validStepCount]) + "') must be done first");
                return stepIndex;
            }
            throw std::invalid_argument("run.startFromStep: unknown step '" + runState.startFromStep + "'");
        }

        // Garantit la remise à zéro du callback de progression même en cas de sortie anormale.
        struct ScopedProgressCallback {
            StepNs::StepClass& step;
            explicit ScopedProgressCallback(StepNs::StepClass& targetStep) : step(targetStep) {}
            ScopedProgressCallback(const ScopedProgressCallback&) = delete;
            ScopedProgressCallback& operator=(const ScopedProgressCallback&) = delete;
            ~ScopedProgressCallback() { step.setProgressCallback({}); }
        };

        // Supprime le temporaire en sortie de portée (y compris sur exception) tant que le remplacement n'a pas réussi.
        struct TemporaryFileGuard {
            fs::path path;
            bool committed = false;

            ~TemporaryFileGuard() {
                if (!committed && !path.empty()) {
                    std::error_code removeError;
                    fs::remove(path, removeError);
                }
            }
        };

    }

    void PipelineClass::configure(const Json& scriptJson) {
        // Le script doit avoir exactement autant de steps que le pipeline : configure ne crée ni ne supprime de step.
        if (!scriptJson.is_object() || !scriptJson.contains("pipeline") || !scriptJson.at("pipeline").is_object() ||
            !scriptJson.at("pipeline").contains("steps") || !scriptJson.at("pipeline").at("steps").is_array())
            throw std::invalid_argument("expected { \"pipeline\": { \"steps\": [...] } }");
        const Json& stepsJson = scriptJson.at("pipeline").at("steps");
        if (stepsJson.size() != steps.size())
            throw std::invalid_argument("pipeline JSON has " + std::to_string(stepsJson.size()) +
                                        " steps, expected " + std::to_string(steps.size()));
        for (size_t stepIndex = 0; stepIndex < steps.size(); ++stepIndex) {
            try {
                steps[stepIndex]->importConfig(stepsJson.at(stepIndex));
            } catch (const std::exception& exception) {
                throw std::invalid_argument("pipeline.steps[" + std::to_string(stepIndex) + "]: " + exception.what());
            }
        }
        if (scriptJson.contains("run")) runState = RunState::fromJson(scriptJson.at("run"));
    }

    // Chaque step est converti de son JSON en StepConfig ; un step sans config (JSON non objet) donne une config vide.
    Json PipelineClass::exportConfig() const {
        ConfigNs::PipelineConfig pipelineConfig;
        for (const auto& step : steps)
            pipelineConfig.steps.push_back(step->getConfigJson().is_object() ? step->getConfigJson().get<ConfigNs::StepConfig>() : ConfigNs::StepConfig{});
        return {{"pipeline", pipelineConfig}};
    }

    // Le script complet = la configuration + l'état du run : c'est ce fichier qui permet de reprendre un run interrompu.
    Json PipelineClass::exportScript() const {
        Json script = exportConfig();
        script["run"] = runState;
        return script;
    }

    // NOLINTNEXTLINE(readability-function-size) -- Écriture atomique via fichier temporaire et gestion d'erreurs.
    void PipelineClass::saveScript(const Logger& log) const {
        if (scriptPath.empty()) return;
        try {
            if (scriptPath.has_parent_path()) fs::create_directories(scriptPath.parent_path());
            // Fichier temporaire puis renommage : le script n'est jamais écrit à moitié ni laissé orphelin si le JSON lève.
            TemporaryFileGuard temporaryFile{IONs::makeTemporaryPath(scriptPath)};
            {
                std::ofstream output(temporaryFile.path, std::ios::binary);
                output << std::setw(2) << exportScript() << '\n';
                output.close();
                if (!output) throw std::runtime_error("write failed");
            }
            std::string replaceError;
            if (!IONs::replaceFile(temporaryFile.path, scriptPath, replaceError))
                throw std::runtime_error(replaceError);
            temporaryFile.committed = true;
        } catch (const std::exception& exception) {
            report(log, "warning: cannot write " + IONs::pathToUtf8(scriptPath) + ": " + exception.what(), true);
        }
    }

    size_t PipelineClass::restoreCompletedCheckpoints(const Logger& log) {
        const CheckpointNs::CheckpointClass checkpoint(IONs::pathFromUtf8(runState.checkpointDirectory));
        dataStore = StepNs::DataStoreClass();
        for (const auto& step : steps) step->restoreResult(Json::object());
        size_t restoredCount = 0;
        while (restoredCount < steps.size() && restoredCount < runState.completedSteps.size()) {
            const auto& step = steps[restoredCount];
            if (runState.completedSteps[restoredCount] != stepName(*step)) break;
            try {
                step->setDataStore(dataStore);
                if (!checkpoint.valid(restoredCount, *step)) break;
                // Le step entier doit être lisible avant de remplacer une clé produite plus tôt.
                StepNs::DataStoreClass loaded;
                const auto config = step->getConfigJson().get<ConfigNs::StepConfig>();
                for (const auto& output : config.outputs)
                    checkpoint.load(restoredCount, *step, output.key, output.dataType, loaded);
                checkpoint.loadResult(restoredCount, *step);
                dataStore.replaceAll(std::move(loaded));
            } catch (const std::exception& exception) {
                report(log, "cannot restore checkpoint of step '" + stepName(*step) + "': " + exception.what(), false);
                break;
            }
            ++restoredCount;
        }
        return restoredCount;
    }

    // Quatre phases : 1. choisir le step de départ ; 2. remettre l'état à zéro ; 3. restaurer les sorties des steps sautés ;
    // 4. exécuter les steps restants. Le script est réécrit à chaque changement d'état, pour qu'un crash soit rattrapable.
    // NOLINTNEXTLINE(readability-function-size) -- keep the pipeline lifecycle phases together.
    bool PipelineClass::run(const Logger& log, const StepProgressCallback& progressCallback, std::size_t restorableStepCount) {
        const size_t stepCount = steps.size();
        failedStepIndex = NO_FAILED_STEP;
        const CheckpointNs::CheckpointClass checkpoint(IONs::pathFromUtf8(runState.checkpointDirectory));
        // Consigne de reprise d'avant ce run. Remise telle quelle si le premier step à refaire échoue ou est mis
        // en pause : les anciens checkpoints restent valides et le prochain run refait les mêmes steps.
        const std::vector<std::string> previousCompletedSteps = runState.completedSteps;
        const std::string previousStartFromStep = runState.startFromStep;
        const bool previousSkipCompletedSteps = runState.skipCompletedSteps;
        RunState restorableState = runState;
        restorableState.completedSteps.resize(std::min(restorableState.completedSteps.size(), restorableStepCount));
        const auto restorePendingRerun = [&]() {
            runState.completedSteps = previousCompletedSteps;
            runState.startFromStep = previousStartFromStep;
            runState.skipCompletedSteps = previousSkipCompletedSteps;
            };

        // 1. Où démarrer ?
        size_t startIndex = 0;
        if (runState.skipCompletedSteps) startIndex = resolveStart(steps, restorableState, checkpoint, log);
        else if (!runState.startFromStep.empty()) report(log, "run.startFromStep ignored: skipCompletedSteps=false restarts from the first step", false);
        if (startIndex < stepCount && pauseRequested->exchange(false)) {
            runState.status = RunStatus::Paused;
            report(log, "Step " + std::to_string(startIndex + 1) + "/" + std::to_string(stepCount) + " paused", false);
            return false;
        }
        if (startIndex > 0 && startIndex < stepCount) report(log, "resuming at step " + std::to_string(startIndex + 1) + "/" + std::to_string(stepCount), false);

        // Prépare le nouvel état sans supprimer les anciens checkpoints.
        // Ils restent disponibles tant que le premier step à refaire n'a pas réussi.
        runState.completedSteps.resize(startIndex);
        runState.skipCompletedSteps = true;
        runState.startFromStep.clear();
        dataStore = StepNs::DataStoreClass();

        // 3. Restauration des sorties des steps sautés : pour chaque clé, la version du dernier step qui l'a produite.
        std::map<std::string, std::pair<size_t, std::string>> latestOutputByKey;   // clé -> (index du step producteur, type)
        for (size_t stepIndex = 0; stepIndex < startIndex; ++stepIndex)
            for (const ConfigNs::DataSlot& outputSlot : steps[stepIndex]->getConfigJson().get<ConfigNs::StepConfig>().outputs)
                latestOutputByKey[outputSlot.key] = {stepIndex, outputSlot.dataType};
        try {
            for (size_t stepIndex = 0; stepIndex < startIndex; ++stepIndex)
                checkpoint.loadResult(stepIndex, *steps[stepIndex]);
            for (const auto& [key, producer] : latestOutputByKey) checkpoint.load(producer.first, *steps[producer.first], key, producer.second, dataStore);
        } catch (const std::exception& exception) {
            report(log, std::string("cannot restore checkpoint: ") + exception.what(), true);
            restorePendingRerun();
            runState.status = RunStatus::Failed;
            saveScript(log);
            return false;
        }

        // Un compte rendu restauré peut ne plus tenir (ex. overlap-estimation : une paire non mesurée dont la
        // correction manuelle a été retirée) : le calcul s'arrête alors sur ce step, comme s'il venait d'échouer.
        for (size_t stepIndex = 0; stepIndex < startIndex; ++stepIndex) {
            const std::string restoredError = steps[stepIndex]->checkRestoredResult();
            if (restoredError.empty()) continue;
            report(log, "Step " + std::to_string(stepIndex + 1) + "/" + std::to_string(stepCount) + " failed: " + restoredError, true);
            failedStepIndex = stepIndex;
            restorePendingRerun();
            runState.status = RunStatus::Failed;
            saveScript(log);
            return false;
        }

        // 4. Exécution des steps restants.
        runState.status = RunStatus::Running;
        saveScript(log);
        for (size_t stepIndex = startIndex; stepIndex < stepCount; ++stepIndex) {
            const auto& step = steps[stepIndex];
            const std::string messagePrefix = "Step " + std::to_string(stepIndex + 1) + "/" + std::to_string(stepCount);

            if (pauseRequested->exchange(false)) {   // pause demandée : arrêt propre entre deux steps
                if (stepIndex == startIndex)
                    restorePendingRerun();
                runState.status = RunStatus::Paused;
                saveScript(log);
                report(log, messagePrefix + " paused", false);
                return false;
            }

            step->setDataStore(dataStore);
            if (progressCallback) {
                // On passe le rang 1-based du step et le total pour que l'interface situe l'étape dans le pipeline.
                step->setProgressCallback(
                    [&progressCallback, stepIndex, stepCount](const StepNs::Progress& progress) {
                        progressCallback({static_cast<int>(stepIndex + 1), static_cast<int>(stepCount),
                                          progress.completedCount, progress.totalCount, progress.phase});
                    });
            }
            const ScopedProgressCallback progressGuard{*step};
            bool succeeded = false;
            std::string errorMessage;
            try {
                succeeded = step->execute();
            } catch (const std::exception& exception) {   // une exception d'un step = un step en échec, pas un crash
                errorMessage = exception.what();
            }
            if (!succeeded) {
                report(log, messagePrefix + " failed: " + (errorMessage.empty() ? step->getResult().dump() : errorMessage), true);
                failedStepIndex = stepIndex;
                if (stepIndex == startIndex)
                    restorePendingRerun();
                runState.status = RunStatus::Failed;
                saveScript(log);
                return false;   // reprise possible : completedSteps et checkpoints sont à jour
            }

            // Le premier step recalculé a réussi : les anciennes sorties de ce
            // step et des suivants peuvent maintenant être remplacées.
            if (stepIndex == startIndex)
                checkpoint.removeFrom(startIndex);

            // Step réussi : on sauvegarde ses sorties PUIS on le déclare fait, jamais l'inverse.
            std::string failureReason;
            if (checkpoint.enabled() && !checkpoint.save(stepIndex, *step, dataStore, failureReason)) {
                std::string warning = messagePrefix;
                warning.append(" warning: checkpoint incomplete (").append(failureReason).append("), this step will be redone on resume");
                report(log, warning, false);
            }
            runState.completedSteps.push_back(stepName(*step));
            saveScript(log);
            report(log, messagePrefix + " OK " + step->getResult().dump(), false);
        }
        if (startIndex == stepCount && stepCount > 0) report(log, "nothing to do: all steps are already done", false);
        runState.status = RunStatus::Completed;
        saveScript(log);
        return true;
    }

}
