// include/backend/core/data/verification_report.h
#pragma once

#include "core/data/quality_report.h"

#include <nlohmann/json_fwd.hpp>
#include <nlohmann/json.hpp> // NOLINT(misc-include-cleaner): le membre stocke le JSON par valeur.

namespace DataNs {

    // Rapport de la vérification finale : comparaison de métadonnées avec la référence client (details) et audit
    // qualité de la mosaïque assemblée (quality, dont la vignette annotée).
    struct VerificationReport {
        nlohmann::json details; // Rapport JSON : status "report_ready", comparaison éventuelle, et "quality".
        QualityReport quality;
    };

}
