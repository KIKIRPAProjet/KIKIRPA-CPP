// src/backend/steps/final_verification_step.cpp
#include "steps/final_verification_step.h"

#include "algorithms/verification/final_verification.h"
#include "algorithms/verification/quality_metrics.h"
#include "core/checkpoint/final_verification_checkpoint.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/pair_residual.h"
#include "core/data/tile.h"
#include "core/io/file_fingerprint.h"
#include "core/io/unicode_path.h"
#include "core/step/data_store.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <exception>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace StepsNs {

    namespace fs = std::filesystem;

    // Configure le step et s'assure que le type de rapport est connu du système de checkpoint.
    FinalVerificationStepClass::FinalVerificationStepClass(const FinalVerificationInput& input) {
        // Enregistrer le sérialiseur avant qu'un pipeline puisse demander un checkpoint de ce type.
        CheckpointNs::registerFinalVerificationCheckpoint();
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "final-verification";
        stepConfig.parameters = {
            {"string", "inputImagePath", input.inputImagePath},
            {"string", "outputImagePath", input.outputImagePath}
        };
        stepConfig.inputs = {{"Mosaic", "mosaic"}};
        stepConfig.outputs = {{output.type, output.key}};
        configJson = stepConfig;
    }

    // Produit le rapport qualité (et la comparaison de métadonnées si une référence est fournie)
    // ou publie un état d'échec explicite sans conserver un résultat précédent.
    bool FinalVerificationStepClass::execute() {
        // Publier d'abord un état vide afin d'éviter de laisser un ancien rapport après un échec.
        output.value = {};
        output.value.details = Json::object();
        result = {{"status", "failed"}, {"error", ""}};
        if (dataStore) dataStore->replace(output.key, output.value);
        try {
            if (!dataStore) throw std::runtime_error("final-verification: no data store is attached");
            const fs::path inputImagePath = IONs::pathFromUtf8(getParameter("inputImagePath").get<std::string>());

            if (dataStore->has("mosaic")) {
                const auto& mosaic = dataStore->get<DataNs::Mosaic>("mosaic");
                VerificationNs::QualityInputs qualityInputs;
                qualityInputs.mosaic = mosaic;
                if (dataStore->has("tiles")) {
                    qualityInputs.tiles = &dataStore->get<DataNs::TileList>("tiles");
                }
                if (dataStore->has("matches")) {
                    qualityInputs.matches = &dataStore->get<std::vector<DataNs::PairMatches>>("matches");
                }
                if (dataStore->has("pairResiduals")) {
                    qualityInputs.pairResiduals = &dataStore->get<std::vector<DataNs::PairResidual>>("pairResiduals");
                }
                if (dataStore->has("intensityCorrection")) {
                    qualityInputs.intensityCorrection =
                        &dataStore->get<DataNs::IntensityCorrection>("intensityCorrection");
                }

                output.value.quality = VerificationNs::computeQualityMetrics(qualityInputs);
                if (!inputImagePath.empty()) {
                    output.value.details = VerificationNs::compareImages(inputImagePath, mosaic.imagePath);
                }
                output.value.details["quality"] = VerificationNs::qualityReportToJson(output.value.quality);
                output.value.details["status"] = VerificationNs::verdictToString(output.value.quality.overallVerdict);
                result = output.value.details;
                dataStore->replace(output.key, output.value);
                return true;
            }

            // Mode de repli si aucune mosaïque n'est publiée dans le DataStore (comparaison directe de métadonnées).
            const fs::path outputImagePath = IONs::pathFromUtf8(getParameter("outputImagePath").get<std::string>());
            if (outputImagePath.empty()) {
                throw std::runtime_error("final-verification: no mosaic in data store and no outputImagePath");
            }
            output.value.details = VerificationNs::compareImages(inputImagePath, outputImagePath);
            result = output.value.details;
            dataStore->replace(output.key, output.value);
            return true;
        } catch (const std::exception& exception) {
            result["error"] = exception.what();
            return false;
        }
    }

    // Décrit l'identité et les métadonnées des fichiers utilisés pour invalider une reprise obsolète.
    Json FinalVerificationStepClass::externalInputsFingerprint() const {
        if (dataStore && dataStore->has("mosaic")) {
            const auto& mosaic = dataStore->get<DataNs::Mosaic>("mosaic");
            return Json::array({
                IONs::computeFileFingerprint(mosaic.imagePath),
                IONs::computeFileFingerprint(mosaic.provenancePath),
                IONs::computeFileFingerprint(mosaic.maskPath)
            });
        }

        Json fingerprint = Json::array();
        // Le résultat dépend des fichiers externes s'ils sont fournis en paramètres.
        for (const char* parameterName : {"inputImagePath", "outputImagePath"}) {
            const fs::path imagePath = IONs::pathFromUtf8(getParameter(parameterName).get<std::string>());
            if (imagePath.empty()) continue;
            std::error_code errorCode;
            const bool exists = fs::is_regular_file(imagePath, errorCode);
            if (!exists || errorCode) {
                fingerprint.push_back({{"path", IONs::pathToUtf8(imagePath)}, {"exists", false}});
                continue;
            }
            const auto fileSize = fs::file_size(imagePath, errorCode);
            if (errorCode) {
                fingerprint.push_back({{"path", IONs::pathToUtf8(imagePath)}, {"exists", true}, {"sizeError", errorCode.message()}});
                continue;
            }
            const auto modifiedTime = fs::last_write_time(imagePath, errorCode);
            fingerprint.push_back({{"path", IONs::pathToUtf8(imagePath)}, {"exists", true}, {"size", fileSize},
                                   {"modified", errorCode ? std::string() : std::to_string(static_cast<long long>(modifiedTime.time_since_epoch().count()))}});
        }
        return fingerprint;
    }

}
