// src/backend/core/pipeline/pipeline_builder.cpp
#include "core/pipeline/pipeline_builder.h"

#include "core/config/pipeline_config.h"
#include "core/io/unicode_path.h"
#include "core/pipeline/pipeline.h"
#include "core/pipeline/run_state.h"
#include "core/step/step.h"
#include "steps/absolute_pos_step.h"
#include "steps/dynamic_programming_dijkstra_step.h"
#include "steps/export_step.h"
#include "steps/final_verification_step.h"
#include "steps/fusion_step.h"
#include "steps/graph_cut_step.h"
#include "steps/import_step.h"
#include "steps/intensity_correction_step.h"
#include "steps/lightglue_step.h"
#include "steps/manual_pairs_aware.h"
#include "steps/manual_matches_step.h"
#include "steps/phase_correlation_step.h"
#include "steps/overlap_estimation_step.h"
#include "steps/sift_step.h"
#include "steps/vote_2d_step.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace PipelineNs {

    namespace {

        using StepCreator = std::function<std::unique_ptr<StepNs::StepClass>()>;

        // Registre des steps : une ligne par step. Le nom doit être celui que le step écrit dans sa config (stepConfig.name).
        const std::map<std::string, StepCreator>& stepRegistry() {
            static const std::map<std::string, StepCreator> registry = {
                {"sift", [] { return std::make_unique<StepsNs::SiftStepClass>(); }},
                {"absolute-pos", [] { return std::make_unique<StepsNs::AbsolutePosStepClass>(); }},
                {"lightglue", [] { return std::make_unique<StepsNs::LightGlueStepClass>(); }},
                {"import", [] { return std::make_unique<StepsNs::ImportStepClass>(); }},
                {"phase-correlation", [] { return std::make_unique<StepsNs::PhaseCorrelationStepClass>(); }},
                {"overlap-estimation", [] { return std::make_unique<StepsNs::OverlapEstimationStepClass>(); }},
                {"dynamic-programming-dijkstra", [] { return std::make_unique<StepsNs::DynamicProgrammingDijkstraStepClass>(); }},
                {"graphcut", [] { return std::make_unique<StepsNs::GraphCutStepClass>(); }},
                {"manual-matches", [] { return std::make_unique<StepsNs::ManualMatchesStepClass>(); }},
                {"intensity-correction", [] { return std::make_unique<StepsNs::IntensityCorrectionStepClass>(); }},
                {"fusion", [] { return std::make_unique<StepsNs::FusionStepClass>(); }},
                // Cette vérification autonome s'ajoute à la fin quand les chemins des deux images sont disponibles.
                {"final-verification", [] { return std::make_unique<StepsNs::FinalVerificationStepClass>(); }},
                {"export", [] { return std::make_unique<StepsNs::ExportStepClass>(); }},
                {"vote-2d", [] { return std::make_unique<StepsNs::Vote2DStepClass>(); }},
            };
            return registry;
        }

        constexpr const char* CACHE_DIRECTORY_PARAMETER = "cacheDirectory";

        // Structure générale du script : un objet dont "pipeline.steps" est un tableau.
        void validateScriptStructure(const Json& scriptJson) {
            if (!scriptJson.is_object()) throw std::invalid_argument("pipeline script must be a JSON object");
            if (!scriptJson.contains("pipeline") || !scriptJson.at("pipeline").is_object())
                throw std::invalid_argument("field 'pipeline' must be an object");
            if (!scriptJson.at("pipeline").contains("steps") || !scriptJson.at("pipeline").at("steps").is_array())
                throw std::invalid_argument("field 'pipeline.steps' must be an array");
        }

        // Enchaînement des steps : chaque entrée doit avoir été produite par un step précédent, avec le même type.
        void checkStepInputs(const ConfigNs::StepConfig& stepConfig, const std::string& stepPath, const std::string& stepName,
                             const std::map<std::string, std::string>& producedDataTypeByKey) {
            for (const ConfigNs::DataSlot& inputSlot : stepConfig.inputs) {
                const auto producedEntry = producedDataTypeByKey.find(inputSlot.key);
                if (producedEntry == producedDataTypeByKey.end())
                    throw std::invalid_argument(std::string(stepPath).append(" ('").append(stepName).append("'): input '")
                                                .append(inputSlot.key).append("' is not produced by a previous step"));
                if (producedEntry->second != inputSlot.dataType)
                    throw std::invalid_argument(std::string(stepPath).append(" ('").append(stepName).append("'): input '")
                                                .append(inputSlot.key).append("' expects type '").append(inputSlot.dataType)
                                                .append("', got '").append(producedEntry->second).append("'"));
            }
        }

        std::unique_ptr<StepNs::StepClass> createConfiguredStep(const Json& stepJson, const std::string& stepPath) {
            if (!stepJson.is_object() || !stepJson.contains("name") || !stepJson.at("name").is_string())
                throw std::invalid_argument(stepPath + ": a step must be an object with a string 'name'");
            try {
                auto step = createStep(stepJson.at("name").get<std::string>());
                step->importConfig(stepJson);
                return step;
            } catch (const std::exception& exception) {
                throw std::invalid_argument(stepPath + ": " + exception.what());
            }
        }

        // Paires {tileIdA, tileIdB} du paramètre "corrections" de manual-matches. Les entrées mal formées sont
        // ignorées ici : manual-matches les refusera lui-même, avec un message précis.
        std::set<std::pair<int, int>> correctedPairsOf(const StepNs::StepClass& manualMatchesStep) {
            std::set<std::pair<int, int>> pairs;
            const ConfigNs::StepConfig config = manualMatchesStep.getConfigJson().get<ConfigNs::StepConfig>();
            for (const ConfigNs::StepParameter& parameter : config.parameters) {
                if (parameter.name != "corrections" || !parameter.value.is_array()) continue;
                for (const Json& correction : parameter.value) {
                    if (!correction.is_object() || !correction.contains("tileIdA") || !correction.contains("tileIdB") ||
                        !correction.at("tileIdA").is_number_integer() || !correction.at("tileIdB").is_number_integer())
                        continue;
                    pairs.emplace(correction.at("tileIdA").get<int>(), correction.at("tileIdB").get<int>());
                }
            }
            return pairs;
        }

        // Une paire dont l'utilisateur a saisi les points (manual-matches plus loin dans le script) ne doit pas arrêter
        // overlap-estimation ni l'appariement quand elle n'est pas mesurée : c'est justement pour elle que les points ont
        // été saisis. Transmis hors paramètres (ManualPairsAwareClass), pour qu'une correction ne rende pas invalides
        // leurs checkpoints ; à la reprise, ils revérifient leur compte rendu (StepClass::checkRestoredResult).
        void shareManualCorrections(const std::vector<std::unique_ptr<StepNs::StepClass>>& steps) {
            std::set<std::pair<int, int>> correctedPairs;
            for (const auto& step : steps)
                if (step->getConfigJson().value("name", std::string()) == "manual-matches") {
                    const auto pairs = correctedPairsOf(*step);
                    correctedPairs.insert(pairs.begin(), pairs.end());
                }
            for (const auto& step : steps)
                if (auto* manualPairsAware = dynamic_cast<StepsNs::ManualPairsAwareClass*>(step.get()))
                    manualPairsAware->setManuallyCorrectedPairs(correctedPairs);
        }

    }

    // La std::map étant triée par clé, les noms sortent par ordre alphabétique.
    std::vector<std::string> getRegisteredStepNames() {
        std::vector<std::string> stepNames;
        for (const auto& registryEntry : stepRegistry()) stepNames.push_back(registryEntry.first);
        return stepNames;
    }

    // Appelle la fonction de création enregistrée pour ce nom ; le step est créé avec sa configuration par défaut.
    std::unique_ptr<StepNs::StepClass> createStep(const std::string& stepName) {
        const auto registryEntry = stepRegistry().find(stepName);
        if (registryEntry == stepRegistry().end()) throw std::invalid_argument("unknown step '" + stepName + "'");
        return registryEntry->second();
    }

    // Lit les steps dans l'ordre. Pour chacun : lecture du nom, création, configuration, puis vérification que ses entrées
    // sont produites plus haut dans le script. L'ordre compte : une entrée ne peut venir que d'un step précédent.
    PipelineClass buildPipeline(const Json& scriptJson) {
        validateScriptStructure(scriptJson);

        std::vector<std::unique_ptr<StepNs::StepClass>> steps;
        std::map<std::string, std::string> producedDataTypeByKey;   // clé -> type des données produites par les steps déjà lus
        const Json& stepsJson = scriptJson.at("pipeline").at("steps");
        for (size_t stepIndex = 0; stepIndex < stepsJson.size(); ++stepIndex) {
            const Json& stepJson = stepsJson.at(stepIndex);
            const std::string stepPath = "pipeline.steps[" + std::to_string(stepIndex) + "]";   // préfixe des messages d'erreur
            auto step = createConfiguredStep(stepJson, stepPath);
            // Contrôle des entrées de ce step, puis enregistrement de ses sorties pour les steps suivants.
            // Une même clé produite deux fois garde le type du dernier producteur.
            const ConfigNs::StepConfig stepConfig = step->getConfigJson().get<ConfigNs::StepConfig>();
            checkStepInputs(stepConfig, stepPath, stepConfig.name, producedDataTypeByKey);
            for (const ConfigNs::DataSlot& outputSlot : stepConfig.outputs) producedDataTypeByKey[outputSlot.key] = outputSlot.dataType;

            steps.push_back(std::move(step));
        }
        shareManualCorrections(steps);

        PipelineClass pipeline;
        for (auto& step : steps) pipeline.addStep(std::move(step));
        if (scriptJson.contains("run")) pipeline.setRunState(RunState::fromJson(scriptJson.at("run")));   // état d'un run précédent
        return pipeline;
    }

    // Un step déclare le paramètre s'il est dans sa configuration par défaut ; le nom n'est écrit nulle part ici,
    // pour qu'un futur step qui écrit dans le cache en profite sans toucher à cette fonction.
    void fillEmptyCacheDirectory(Json& scriptJson, const std::filesystem::path& cacheDirectory) {
        if (cacheDirectory.empty() || !scriptJson.is_object() || !scriptJson.contains("pipeline") ||
            !scriptJson.at("pipeline").is_object() || !scriptJson.at("pipeline").contains("steps") ||
            !scriptJson.at("pipeline").at("steps").is_array())
            return;   // buildPipeline signalera le script mal formé
        const std::string cacheDirectoryText = IONs::pathToUtf8(cacheDirectory);
        for (Json& stepJson : scriptJson.at("pipeline").at("steps")) {
            if (!stepJson.is_object() || !stepJson.contains("name") || !stepJson.at("name").is_string()) continue;
            const auto registryEntry = stepRegistry().find(stepJson.at("name").get<std::string>());
            if (registryEntry == stepRegistry().end()) continue;
            const ConfigNs::StepConfig defaultConfig = registryEntry->second()->getConfigJson().get<ConfigNs::StepConfig>();
            const bool declaresCacheDirectory =
                std::any_of(defaultConfig.parameters.begin(), defaultConfig.parameters.end(),
                            [](const ConfigNs::StepParameter& parameter) { return parameter.name == CACHE_DIRECTORY_PARAMETER; });
            if (!declaresCacheDirectory) continue;
            // Un "parameters" présent mais mal formé est laissé tel quel : buildPipeline le refusera, au lieu que le
            // step parte avec ses réglages par défaut.
            if (!stepJson.contains("parameters")) stepJson["parameters"] = Json::array();
            if (!stepJson.at("parameters").is_array()) continue;
            Json& parameters = stepJson.at("parameters");
            const auto parameter = std::find_if(parameters.begin(), parameters.end(), [](const Json& candidate) {
                return candidate.is_object() && candidate.value("name", "") == CACHE_DIRECTORY_PARAMETER;
            });
            if (parameter == parameters.end())
                parameters.push_back({{"valueType", "string"}, {"name", CACHE_DIRECTORY_PARAMETER}, {"value", cacheDirectoryText}});
            else if (parameter->contains("value") && parameter->at("value") == "")
                (*parameter)["value"] = cacheDirectoryText;
        }
    }

    // Trois étapes : ouvrir le fichier, l'analyser en JSON, construire le pipeline. Chaque erreur nomme le fichier.
    // Deux chemins de même type : le script, puis le dossier de cache par défaut (ordre de la déclaration).
    PipelineClass buildPipelineFromFile(const std::filesystem::path& scriptFile,  // NOLINT(bugprone-easily-swappable-parameters)
                                        const std::filesystem::path& defaultCacheDirectory) {
        std::ifstream input(scriptFile, std::ios::binary);
        if (!input) throw std::runtime_error("cannot open " + IONs::pathToUtf8(scriptFile));
        Json scriptJson;
        try {
            scriptJson = Json::parse(input);
        } catch (const Json::parse_error& exception) {
            throw std::runtime_error("invalid JSON in " + IONs::pathToUtf8(scriptFile) + ": " + exception.what());
        }
        fillEmptyCacheDirectory(scriptJson, defaultCacheDirectory);
        try {
            return buildPipeline(scriptJson);
        } catch (const std::invalid_argument& exception) {
            throw std::invalid_argument(IONs::pathToUtf8(scriptFile) + ": " + exception.what());   // indique quel fichier est en cause
        }
    }

}
