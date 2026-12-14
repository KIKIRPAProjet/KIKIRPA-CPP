// src/backend/steps/final_verification_step.cpp
#include "steps/final_verification_step.h"

#include "algorithms/verification/final_verification.h"
#include "algorithms/verification/quality_metrics.h"
#include "core/checkpoint/final_verification_checkpoint.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/exported_image.h"
#include "core/data/pair_residual.h"
#include "core/data/quality_report.h"
#include "core/data/tile.h"
#include "core/data/verification_report.h"
#include "core/io/unicode_path.h"
#include "core/step/data_store.h"
#include "steps/export_step.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <exception>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace StepsNs {

    namespace fs = std::filesystem;

    namespace {

        template <typename ValueT>
        const ValueT* findInStore(const StepNs::DataStoreClass& store, const std::string& key) {
            return store.has(key) ? &store.get<ValueT>(key) : nullptr;
        }

        VerificationNs::QualityInputs buildQualityInputs(const StepNs::DataStoreClass& store) {
            VerificationNs::QualityInputs inputs;
            inputs.mosaic = store.get<DataNs::Mosaic>("mosaic");
            inputs.tiles = findInStore<DataNs::TileList>(store, "tiles");
            inputs.positions = findInStore<std::vector<DataNs::TilePositionData>>(store, "positions");
            inputs.matches = findInStore<std::vector<DataNs::PairMatches>>(store, "matches");
            inputs.pairResiduals = findInStore<std::vector<DataNs::PairResidual>>(store, "pairResiduals");
            return inputs;
        }

        // compareImages accepte une référence TIFF ou JPEG, mais une sortie TIFF seulement : un JPEG, un PSD ou un PSB
        // exporté ne se compare pas.
        bool isComparableImage(const fs::path& path) {
            std::string extension = IONs::pathToUtf8(path.extension());
            std::transform(extension.begin(), extension.end(), extension.begin(),
                           [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
            return extension == ".tif" || extension == ".tiff";
        }

        // Fichier comparé à la référence : outputImagePath s'il est donné, sinon celui que l'export vient de publier.
        // Vide si aucun ne convient ; `reason` dit pourquoi.
        fs::path comparisonTarget(const StepNs::DataStoreClass& store, const fs::path& outputImagePath,
                                  std::string& reason) {
            if (!outputImagePath.empty()) return outputImagePath;
            const auto* exported = findInStore<DataNs::ExportedImage>(store, EXPORTED_IMAGE_KEY);
            if (exported == nullptr || exported->path.empty()) {
                reason = "no exported image in data store and no outputImagePath";
                return {};
            }
            if (!isComparableImage(exported->path)) {
                reason = "exported " + exported->format + " file cannot be compared (TIFF only)";
                return {};
            }
            return exported->path;
        }

        // Comparaison de métadonnées avec la référence client, quand elle est demandée et possible. Sans mosaïque,
        // c'est la seule chose à vérifier : son absence est alors une erreur.
        Json compareWithReference(const StepNs::DataStoreClass& store, const FinalVerificationInput& paths,
                                  bool hasQualityAudit) {
            const fs::path inputImagePath = IONs::pathFromUtf8(paths.inputImagePath);
            if (inputImagePath.empty()) {
                if (!hasQualityAudit)
                    throw std::runtime_error("final-verification: no mosaic in data store and no inputImagePath");
                return {{"status", "report_ready"}, {"metadataComparison", {{"status", "not_requested"}}}};
            }
            std::string reason;
            const fs::path target = comparisonTarget(store, IONs::pathFromUtf8(paths.outputImagePath), reason);
            if (target.empty()) {
                if (!hasQualityAudit) throw std::runtime_error("final-verification: " + reason);
                return {{"status", "report_ready"}, {"metadataComparison", {{"status", "skipped"}, {"reason", reason}}}};
            }
            Json details = VerificationNs::compareImages(inputImagePath, target);
            details["metadataComparison"] = {{"status", "done"}, {"comparedImagePath", IONs::pathToUtf8(target)}};
            return details;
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
            return {{"path", IONs::pathToUtf8(imagePath)}, {"exists", true}, {"size", fileSize}, {"modified", modified}};
        }

    }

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

    // Audit qualité de la mosaïque (si le DataStore en a une) puis comparaison de métadonnées (si une référence est
    // donnée). Publie un état d'échec explicite sans conserver un résultat précédent.
    bool FinalVerificationStepClass::execute() {
        // Publier d'abord un état vide afin d'éviter de laisser un ancien rapport après un échec.
        output.value = {};
        output.value.details = Json::object();
        result = {{"status", "failed"}, {"error", ""}};
        if (dataStore) dataStore->replace(output.key, output.value);
        try {
            if (!dataStore) throw std::runtime_error("final-verification: no data store is attached");
            const bool hasMosaic = dataStore->has("mosaic");
            if (hasMosaic) output.value.quality = VerificationNs::computeQualityMetrics(buildQualityInputs(*dataStore));
            const FinalVerificationInput paths{getParameter("inputImagePath").get<std::string>(),
                                               getParameter("outputImagePath").get<std::string>()};
            output.value.details = compareWithReference(*dataStore, paths, hasMosaic);
            output.value.details["quality"] = DataNs::qualityReportToJson(output.value.quality);
            result = output.value.details;
            dataStore->replace(output.key, output.value);
            return true;
        } catch (const std::exception& exception) {
            // Un audit terminé reste affiché ; seule la comparaison a échoué.
            if (output.value.quality.status != DataNs::QualityStatus::Completed)
                output.value.quality.status = DataNs::QualityStatus::Failed;
            output.value.details["quality"] = DataNs::qualityReportToJson(output.value.quality);
            if (dataStore) dataStore->replace(output.key, output.value);
            result["error"] = exception.what();
            return false;
        }
    }

    // Empreinte des fichiers externes désignés par les paramètres, connue avant execute() comme sans DataStore. La
    // mosaïque et le fichier exporté viennent de steps précédents, dont les checkpoints suivent déjà les fichiers.
    Json FinalVerificationStepClass::externalInputsFingerprint() const {
        Json fingerprint = Json::array();
        for (const char* parameterName : {"inputImagePath", "outputImagePath"}) {
            fingerprint.push_back(fingerprintForFile(IONs::pathFromUtf8(getParameter(parameterName).get<std::string>())));
        }
        return fingerprint;
    }

}
