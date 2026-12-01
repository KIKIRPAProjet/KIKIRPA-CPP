// src/backend/core/pipeline/pipeline.cpp
#include "core/pipeline/pipeline.h"

#include "core/checkpoint/checkpoint.h"
#include "core/config/pipeline_config.h"
#include "core/io/unicode_path.h"
#include "core/pipeline/run_state.h"
#include "core/step/step.h"

#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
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
        size_t resolveStart(const std::vector<std::unique_ptr<StepNs::StepClass>>& steps, const RunState& runState,
                            const CheckpointNs::CheckpointClass& checkpoint, const PipelineClass::Logger& log) {
            // On avance tant que le step d'index validStepCount est déjà fait ET a un checkpoint valide ; on s'arrête au premier qui ne l'est pas.
            size_t validStepCount = 0;
            while (validStepCount < runState.completedSteps.size() && validStepCount < steps.size() &&
                runState.completedSteps[validStepCount] == stepName(*steps[validStepCount]) && checkpoint.valid(validStepCount, *steps[validStepCount]))
                ++validStepCount;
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

    void PipelineClass::saveScript(const Logger& log) const {
        if (scriptPath.empty()) return;
        try {
            if (scriptPath.has_parent_path()) fs::create_directories(scriptPath.parent_path());
            // Fichier temporaire puis renommage : le script n'est jamais écrit à moitié.
            fs::path temporaryPath = scriptPath;
            temporaryPath += ".tmp";
            {
                std::ofstream output(temporaryPath, std::ios::binary);
                output << exportScript().dump(2) << '\n';
                if (!output) throw std::runtime_error("write failed");
            }
            fs::rename(temporaryPath, scriptPath);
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
                StepNs::DataStoreClass restored = dataStore;
                const auto config = step->getConfigJson().get<ConfigNs::StepConfig>();
                for (const auto& output : config.outputs)
                    checkpoint.load(restoredCount, *step, output, restored);
                checkpoint.loadResult(restoredCount, *step);
                dataStore = std::move(restored);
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
    bool PipelineClass::run(const Logger& log) {
        const size_t stepCount = steps.size();
        const CheckpointNs::CheckpointClass checkpoint(IONs::pathFromUtf8(runState.checkpointDirectory));

        // 1. Où démarrer ?
        size_t startIndex = 0;
        if (runState.skipCompletedSteps) startIndex = resolveStart(steps, runState, checkpoint, log);
        else if (!runState.startFromStep.empty()) report(log, "run.startFromStep ignored: skipCompletedSteps=false restarts from the first step", false);
        if (startIndex > 0 && startIndex < stepCount) report(log, "resuming at step " + std::to_string(startIndex + 1) + "/" + std::to_string(stepCount), false);

        // 2. État propre : les checkpoints des steps à refaire sont périmés, les consignes sont consommées.
        checkpoint.removeFrom(startIndex);
        runState.completedSteps.resize(startIndex);
        runState.skipCompletedSteps = true;
        runState.startFromStep.clear();
        dataStore = StepNs::DataStoreClass();

        if (!restoreSkippedOutputs(startIndex, checkpoint, log)) return false;
        return executeRemainingSteps(startIndex, checkpoint, log);
    }

    bool PipelineClass::restoreSkippedOutputs(size_t startIndex, const CheckpointNs::CheckpointClass& checkpoint, const Logger& log) {
        // Pour chaque clé, seule la version du dernier step producteur est nécessaire à la reprise.
        std::map<std::string, std::pair<size_t, std::string>> latestOutputByKey;   // clé -> (index du step producteur, type)
        try {
            for (size_t stepIndex = 0; stepIndex < startIndex; ++stepIndex) {
                checkpoint.loadResult(stepIndex, *steps[stepIndex]);
                const auto config = steps[stepIndex]->getConfigJson().get<ConfigNs::StepConfig>();
                for (const auto& outputSlot : config.outputs)
                    latestOutputByKey[outputSlot.key] = {stepIndex, outputSlot.dataType};
            }
            for (const auto& [key, producer] : latestOutputByKey)
                checkpoint.load(producer.first, *steps[producer.first], {producer.second, key}, dataStore);
        } catch (const std::exception& exception) {
            report(log, std::string("cannot restore checkpoint: ") + exception.what(), true);
            runState.status = RunStatus::Failed;
            saveScript(log);
            return false;
        }
        return true;
    }

    bool PipelineClass::executeRemainingSteps(size_t startIndex, const CheckpointNs::CheckpointClass& checkpoint, const Logger& log) {
        const size_t stepCount = steps.size();
        runState.status = RunStatus::Running;
        saveScript(log);
        for (size_t stepIndex = startIndex; stepIndex < stepCount; ++stepIndex) {
            if (pauseRequested->exchange(false)) {   // pause demandée : arrêt propre entre deux steps
                runState.status = RunStatus::Paused;
                saveScript(log);
                report(log, "Step " + std::to_string(stepIndex + 1) + "/" + std::to_string(stepCount) + " paused", false);
                return false;
            }

            if (!executeStep(stepIndex, checkpoint, log)) return false;
        }
        if (startIndex == stepCount && stepCount > 0) report(log, "nothing to do: all steps are already done", false);
        runState.status = RunStatus::Completed;
        saveScript(log);
        return true;
    }

    bool PipelineClass::executeStep(size_t stepIndex, const CheckpointNs::CheckpointClass& checkpoint, const Logger& log) {
        const auto& step = steps[stepIndex];
        const std::string messagePrefix = "Step " + std::to_string(stepIndex + 1) + "/" + std::to_string(steps.size());
        step->setDataStore(dataStore);
        bool succeeded = false;
        std::string errorMessage;
        try {
            succeeded = step->execute();
        } catch (const std::exception& exception) {   // Une exception d'un step reste un échec reprenable.
            errorMessage = exception.what();
        }
        if (!succeeded) {
            report(log, messagePrefix + " failed: " + (errorMessage.empty() ? step->getResult().dump() : errorMessage), true);
            runState.status = RunStatus::Failed;
            saveScript(log);
            return false;
        }
        recordCompletedStep(stepIndex, checkpoint, log);
        return true;
    }

    void PipelineClass::recordCompletedStep(size_t stepIndex, const CheckpointNs::CheckpointClass& checkpoint, const Logger& log) {
        const auto& step = steps[stepIndex];
        const std::string messagePrefix = "Step " + std::to_string(stepIndex + 1) + "/" + std::to_string(steps.size());
        std::string failureReason;
        if (checkpoint.enabled() && !checkpoint.save(stepIndex, *step, dataStore, failureReason)) {
            std::string warning = messagePrefix;
            warning += " warning: checkpoint incomplete (";
            warning += failureReason;
            warning += "), this step will be redone on resume";
            report(log, warning, false);
        }
        runState.completedSteps.push_back(stepName(*step));
        saveScript(log);
        report(log, messagePrefix + " OK " + step->getResult().dump(), false);
    }

}
