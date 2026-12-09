// include/backend/core/data/verification_report.h
#pragma once

#include "algorithms/verification/quality_metrics.h"

#include <nlohmann/json_fwd.hpp>
#include <nlohmann/json.hpp> // NOLINT(misc-include-cleaner): le membre stocke le JSON par valeur.

#include <filesystem>

namespace DataNs {

    // Rapport descriptif de vérification finale (métadonnées + métriques qualité de la mosaïque).
    struct VerificationReport {
        nlohmann::json details; // Rapport JSON complet (métadonnées et/ou résumé qualité).
        VerificationNs::QualityReport quality;
        std::filesystem::path thumbnailPath;
    };

    using FinalVerificationResult = VerificationReport;

}
