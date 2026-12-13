// src/backend/core/checkpoint/final_verification_checkpoint.cpp
#include "core/checkpoint/final_verification_checkpoint.h"

#include "core/checkpoint/checkpoint.h"
#include "core/data/quality_report.h"
#include "core/data/verification_report.h"
#include "core/step/data_store.h"

#include <nlohmann/json_fwd.hpp>
#include <nlohmann/json.hpp> // NOLINT(misc-include-cleaner): parse nécessite le type JSON complet.
#include <opencv2/imgcodecs.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace CheckpointNs {

    namespace {

        // Écrit le JSON du rapport et sa vignette annotée dans le dossier du checkpoint.
        void saveReport(const StepNs::DataStoreClass& dataStore, const std::string& key, const std::filesystem::path& directory) {
            const auto& report = dataStore.get<DataNs::VerificationReport>(key);
            const nlohmann::json payload = {
                {"details", report.details.is_object() ? report.details : nlohmann::json::object()},
                {"quality", DataNs::qualityReportToJson(report.quality)}
            };

            std::ofstream output(directory / (key + ".json"), std::ios::binary);
            output << payload.dump(2);
            if (!output) throw std::runtime_error("cannot write verification report checkpoint");

            if (!report.quality.annotatedThumbnail.empty()) {
                std::vector<std::uint8_t> pngBytes;
                if (cv::imencode(".png", report.quality.annotatedThumbnail, pngBytes)) {
                    std::ofstream thumbOut(directory / (key + "_thumbnail.png"), std::ios::binary);
                    thumbOut.write(reinterpret_cast<const char*>(pngBytes.data()),
                                   static_cast<std::streamsize>(pngBytes.size()));
                    if (!thumbOut) throw std::runtime_error("cannot write verification thumbnail checkpoint");
                }
            }
        }

        // Relit le JSON et la vignette, puis republie VerificationReport dans le DataStore restauré.
        void loadReport(StepNs::DataStoreClass& dataStore, const std::string& key, const std::filesystem::path& directory) {
            std::ifstream input(directory / (key + ".json"), std::ios::binary);
            if (!input) throw std::runtime_error("cannot read verification report checkpoint");

            nlohmann::json payload = nlohmann::json::parse(input);
            DataNs::VerificationReport report;
            // Un checkpoint écrit avant l'audit qualité ne contient que le JSON de la comparaison de métadonnées.
            const bool hasQualityLayout = payload.is_object() && payload.contains("details") && payload.contains("quality");
            report.details = hasQualityLayout ? payload["details"] : payload;
            if (hasQualityLayout) {
                report.quality = DataNs::qualityReportFromJson(payload["quality"]);
            }

            const std::filesystem::path thumbPath = directory / (key + "_thumbnail.png");
            std::error_code ec;
            if (std::filesystem::is_regular_file(thumbPath, ec)) {
                std::ifstream thumbIn(thumbPath, std::ios::binary);
                const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(thumbIn)),
                                                      std::istreambuf_iterator<char>());
                if (!bytes.empty()) report.quality.annotatedThumbnail = cv::imdecode(bytes, cv::IMREAD_COLOR);
            }

            dataStore.replace(key, std::move(report));
        }

    }

    // Rend disponibles les fonctions de sauvegarde et de restauration pour le type VerificationReport.
    void registerFinalVerificationCheckpoint() {
        if (!CheckpointClass::hasType("VerificationReport"))
            CheckpointClass::registerType("VerificationReport", saveReport, loadReport);
    }

}
