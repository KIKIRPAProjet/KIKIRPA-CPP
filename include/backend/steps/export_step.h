// include/backend/steps/export_step.h
#pragma once

#include "core/step/step.h"

#include <opencv2/core/types.hpp>

#include <filesystem>
#include <string>

namespace StepsNs {

    using Json = StepNs::Json;

    struct ExportInput {
        // Vide : dossier Téléchargements de l'utilisateur courant.
        std::string outputDirectory;
        // Nom du fichier de sortie. Vide : "mosaic.tif".
        std::string filename;
        // Supprimer le cache de la mosaïque (les trois TIFF de `fusion`) après un export réussi. Faux par
        // défaut : voir le header pour ce que ça coûte à une reprise.
        bool removeMosaicCache = false;
        // Format de sortie : "tiff" (défaut), "psd" ou "psb".
        std::string format = "tiff";
        // En PSD/PSB, répartir les pixels dans un calque par tuile source.
        bool splitLayers = true;
    };

    struct ExportOutput {
        std::filesystem::path imagePath;   // image exportée (TIFF, PSD ou PSB)
        cv::Size canvasSize;               // dimensions globales en pixels
        bool isBigTiff = false;
    };

    // Exporte une région (ou toute l'image si region est vide) d'un TIFF tuilé RGB
    // vers un fichier JPEG Baseline 8 bits en streaming par bandes de BLOCK_SIZE lignes.
    // Si la région dépasse 65 500 px de côté, elle est sous-échantillonnée à la volée.
    bool exportTiffRegionToBaselineJpeg(const std::filesystem::path& tiffPath,
                                        const cv::Rect& region,
                                        const std::filesystem::path& outputPath,
                                        std::string& errorMessage);

    // Exporte une région (ou toute l'image si region est vide) d'un TIFF RGB 16 bits vers un TIFF RGB 8 bits.
    // La conversion est faite par blocs, uniquement pour l'export ; la source 16 bits reste intacte.
    // Le profil ICC de la source est conservé. Renvoie false avec la cause dans errorMessage.
    bool exportTiffRegionToEightBitTiff(const std::filesystem::path& tiffPath,
                                        const cv::Rect& region,
                                        const std::filesystem::path& outputPath,
                                        std::string& errorMessage);

    // Publie l'image de la mosaïque assemblée sous outputDirectory/<filename> (défaut mosaic.tif) : contrôle de son
    // en-tête (dimensions, RGB 16 bits tuilé), puis copie sous un nom temporaire, conversion JPEG Baseline 8 bits
    // en streaming si filename se termine par .jpg/.jpeg, ou écrit un document Photoshop 16 bits (PSD ou PSB),
    // en calques par défaut ou aplati selon splitLayers. Les pixels ne sont jamais chargés en entier en mémoire.
    // Si un export de ce nom existe
    // déjà, le fichier prend le numéro qui suit le plus élevé présent : " (1)", " (2)"... Le checkpoint du step reste
    // valable tant que ce dernier export est là, inchangé.
    //
    // Avec removeMosaicCache, les trois TIFF de `fusion` (<dossier des images>/.cache/mosaic) sont supprimés après
    // un export réussi, et leur dossier s'il ne reste rien : en TIFF, l'image publiée est une copie exacte de la mosaïque,
    // et `fusion` sait la refaire. Sur une grille 10 x 10, c'est 40 à 60 Gio récupérés. Jamais le fichier qui vient
    // d'être publié : si le dossier de sortie tombe sur le cache, la destination peut être l'un des trois, et
    // copyFileReplacing n'a alors rien copié. Deux conséquences à connaître, et la raison du défaut à faux :
    //   - une **reprise** (`--resume`) refait `fusion`, dont l'empreinte porte sur ces trois fichiers, puis refait
    //     l'export, qui écrit une copie de plus (" (1)") ;
    //   - l'aperçu de la mosaïque de l'interface n'a plus rien à lire.
    //
    // Nom : "export". Paramètres : outputDirectory (string, vide = Téléchargements), filename (string, vide =
    // mosaic.tif), removeMosaicCache (bool, faux par défaut), format ("tiff", "psd" ou "psb", défaut "tiff"),
    // splitLayers (bool, vrai par défaut ; utilisé en PSD/PSB).
    // Entrées : "Mosaic" ("mosaic") et "Tiles" ("tiles"). Sortie : TIFF, JPEG (si filename finit par .jpg/.jpeg),
    // PSD ou PSB (ni provenance ni masque).
    // getResult() : "image" (path, bigTiff, format), "canvasSize" et, avec removeMosaicCache,
    // "removedMosaicCacheFiles".
    // Ce step est terminal : il ne publie pas de donnée pour un step suivant.
    class ExportStepClass : public StepNs::StepClass {

        public:
            explicit ExportStepClass(const ExportInput& initialInput = {});
            bool execute() override;
            // Empreinte du fichier exporté, pour refaire ce step si le résultat a disparu ou changé.
            Json externalInputsFingerprint() const override;
            // Chemin et dimensions renseignés après une exécution réussie.
            const ExportOutput& getOutput() const { return output; }

        private:
            ExportOutput output;

    };

}
