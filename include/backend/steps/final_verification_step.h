// include/backend/steps/final_verification_step.h
#pragma once

#include "core/data/verification_report.h"
#include "core/step/step.h"

#include <nlohmann/json_fwd.hpp>

#include <string>

namespace StepsNs {

    using Json = nlohmann::json;

    // Chemins optionnels de la comparaison de métadonnées.
    struct FinalVerificationInput {
        std::string inputImagePath;   // Référence client (TIFF/JPEG). Vide : pas de comparaison.
        std::string outputImagePath;  // Fichier comparé à la référence. Vide : celui que l'export a publié.
    };

    // Rapport publié par le step dans le DataStore sous la clé verificationReport.
    struct FinalVerificationOutput {
        std::string key = "verificationReport"; // Clé stable consommée par le DataStore et le checkpoint.
        DataNs::VerificationReport value;        // Rapport complet exposé par le step.
        std::string type = "VerificationReport"; // Nom logique utilisé par le registre des données.
    };

    // Vérification finale, après l'export. Nom : "final-verification". Paramètres : inputImagePath, outputImagePath.
    //   - Audit qualité (VerificationNs::computeQualityMetrics) de la mosaïque du DataStore ("mosaic", lue sans être
    //     déclarée en entrée, comme "tiles", "positions", "matches" et "pairResiduals") : couverture, positionnement,
    //     coutures, saturation, verdicts et vignette. Sans mosaïque, l'audit n'est pas fait (status "not_computed").
    //     Si l'export a supprimé le cache de la fusion, les critères qui lisent ses fichiers sont « à vérifier ».
    //   - Comparaison des dimensions et métadonnées (sans DPI/PPI) de la référence avec outputImagePath ou, à défaut,
    //     le fichier publié par l'export ("exportedImage") s'il est en TIFF ou JPEG ; sinon elle est sautée
    //     (details.metadataComparison dit pourquoi). Sans mosaïque, une comparaison impossible est une erreur.
    // details.status vaut "report_ready" après un succès ; le verdict qualité est dans details.quality.
    class FinalVerificationStepClass : public StepNs::StepClass {

        public:
            // Crée le step avec les chemins par défaut du constructeur ou ceux fournis par l'appelant.
            explicit FinalVerificationStepClass(const FinalVerificationInput& input = {});

            // Publie le rapport ; false avec result["error"] si l'audit ou la comparaison demandée échoue.
            bool execute() override;

            // Empreinte des deux fichiers désignés par les paramètres, indépendante du DataStore.
            Json externalInputsFingerprint() const override;
            // 1 : le rapport porte l'audit qualité ; un checkpoint antérieur (comparaison seule) est refait.
            int checkpointFormatVersion() const override { return 1; }

            // Retourne le même objet rapport que celui placé dans le DataStore.
            const FinalVerificationOutput& getOutput() const { return output; }

        private:
            FinalVerificationOutput output;

    };

}
