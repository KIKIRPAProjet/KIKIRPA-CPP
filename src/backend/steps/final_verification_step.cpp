// src/backend/steps/final_verification_step.cpp
#include "steps/final_verification_step.h"

#include "algorithms/verification/final_verification.h"
#include "algorithms/verification/quality_metrics.h"
#include "core/checkpoint/final_verification_checkpoint.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/pair_residual.h"
#include "core/data/tile.h"
#include "core/data/verification_report.h"
#include "core/io/file_fingerprint.h"
#include "core/io/unicode_path.h"
#include "core/step/data_store.h"

#include <nlohmann/json.hpp>

#include <exception>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace StepsNs {

    namespace fs = std::filesystem;

    namespace {

        VerificationNs::QualityInputs buildQualityInputs(const StepNs::DataStoreClass& store,
                                                           const DataNs::Mosaic& mosaic) {
            VerificationNs::QualityInputs inputs;
            inputs.mosaic = mosaic;
            if (store.has("tiles")) inputs.tiles = &store.get<DataNs::TileList>("tiles");
            if (store.has("matches")) inputs.matches = &store.get<std::vector<DataNs::PairMatches>>("matches");
            if (store.has("pairResiduals")) {
                inputs.pairResiduals = &store.get<std::vector<DataNs::PairResidual>>("pairResiduals");
            }
            if (store.has("intensityCorrection")) {
                inputs.intensityCorrection = &store.get<DataNs::IntensityCorrection>("intensityCorrection");
            }
            return inputs;
        }

        Json fingerprintForFile(const fs::path& imagePath) {
            std::error_code errorCode;
            if (!fs::is_regular_file(imagePath, errorCode) || errorCode) {
                return {{"path", IONs::pathToUtf8(imagePath)}, {"exists", false}};
            }
            const auto fileSize = fs::file_size(imagePath, errorCode);
            if (errorCode) {
                return {{"path", IONs::pathToUtf8(imagePath)}, {"exists", true}, {"sizeError", errorCode.message()}};
            }
            const auto modifiedTime = fs::last_write_time(imagePath, errorCode);
            const std::string modified = errorCode
                ? std::string()
                : std::to_string(static_cast<long long>(modifiedTime.time_since_epoch().count()));
            return {{"path", IONs::pathToUtf8(imagePath)}, {"exists", true},
                    {"size", fileSize}, {"modified", modified}};
        }

        Json runMosaicVerification(const StepNs::DataStoreClass& store, const fs::path& inputImagePath,
                                   DataNs::VerificationReport& report) {
            const auto& mosaic = store.get<DataNs::Mosaic>("mosaic");
            report.quality = VerificationNs::computeQualityMetrics(buildQualityInputs(store, mosaic));
            if (!inputImagePath.empty()) {
                report.details = VerificationNs::compareImages(inputImagePath, mosaic.imagePath);
            }
            report.details["quality"] = VerificationNs::qualityReportToJson(report.quality);
            report.details["status"] = VerificationNs::verdictToString(report.quality.overallVerdict);
            return report.details;
        }

        Json runMetadataVerification(const fs::path& inputImagePath, const fs::path& outputImagePath,
                                     DataNs::VerificationReport& report) {
            if (outputImagePath.empty()) {
                throw std::runtime_error("final-verification: no mosaic in data store and no outputImagePath");
            }
            report.details = VerificationNs::compareImages(inputImagePath, outputImagePath);
            return report.details;
        }

    } // namespace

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
            const fs::path outputImagePath = IONs::pathFromUtf8(getParameter("outputImagePath").get<std::string>());
            result = dataStore->has("mosaic")
                ? runMosaicVerification(*dataStore, inputImagePath, output.value)
                : runMetadataVerification(inputImagePath, outputImagePath, output.value);
            dataStore->replace(output.key, output.value);
            return true;
        } catch (const std::exception& exception) {
            output.value.quality.status = VerificationNs::QualityStatus::Failed;
            if (dataStore) dataStore->replace(output.key, output.value);
            result["error"] = exception.what();
            return false;
        }
    }

    // Décrit l'identité et les métadonnées des fichiers utilisés pour invalider une reprise obsolète.
    Json FinalVerificationStepClass::externalInputsFingerprint() const {
        const fs::path inputImagePath = IONs::pathFromUtf8(getParameter("inputImagePath").get<std::string>());
        if (dataStore && dataStore->has("mosaic")) {
            const auto& mosaic = dataStore->get<DataNs::Mosaic>("mosaic");
            Json fingerprint = Json::array({
                IONs::computeFileFingerprint(mosaic.imagePath),
                IONs::computeFileFingerprint(mosaic.provenancePath),
                IONs::computeFileFingerprint(mosaic.maskPath)
            });
            if (!inputImagePath.empty()) fingerprint.push_back(fingerprintForFile(inputImagePath));
            return fingerprint;
        }

        Json fingerprint = Json::array();
        if (!inputImagePath.empty()) fingerprint.push_back(fingerprintForFile(inputImagePath));
        const fs::path outputImagePath = IONs::pathFromUtf8(getParameter("outputImagePath").get<std::string>());
        if (!outputImagePath.empty()) fingerprint.push_back(fingerprintForFile(outputImagePath));
        return fingerprint;
    }

} // namespace StepsNs
