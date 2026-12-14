// include/backend/steps/export_step.h
#pragma once

#include "core/step/step.h"

#include <opencv2/core/types.hpp>

#include <cstdint>
#include <filesystem>
#include <string>

namespace StepsNs {

    inline constexpr int JPEG_BASELINE_MAXIMUM_SIDE = 65500;
    inline constexpr int TIFF_PREVIEW_MAXIMUM_SIDE = 4000;

    using Json = StepNs::Json;

    struct ExportInput {
        // Vide : dossier Téléchargements de l'utilisateur courant.
        std::string outputDirectory;
        // Nom du fichier de sortie. Vide : "mosaic" suivi de l'extension du format choisi.
        std::string filename;
        // Supprimer le cache de la mosaïque (les trois TIFF de `fusion`) après un export réussi. Faux par
        // défaut : voir le header pour ce que ça coûte à une reprise.
        bool removeMosaicCache = false;
        // Format de sortie : "auto" (défaut : PSB si l'image dépasse PSB_THRESHOLD_BYTES, sinon TIFF), "tiff", "jpeg",
        // "psd" ou "psb", sans tenir compte de la casse.
        std::string format = "auto";
        // En PSD/PSB, répartir les pixels dans un calque par tuile source.
        bool splitLayers = true;
        // Écrire les réductions dans des SubIFD, jusqu'à une largeur et une hauteur sous 1 024 px.
        bool pyramid = true;
        // Ajouter le masque 8 bits au TIFF de sortie comme canal alpha 16 bits non prémultiplié.
        bool alpha = false;
        // Créer un aperçu JPEG dont le grand côté ne dépasse pas 4 000 px.
        bool preview = true;
        // Valeurs : none, lzw, deflate ou zstd. Deflate est la valeur par défaut.
        std::string compression = "deflate";
        // Remplacer le fichier existant au lieu de numéroter « (1) », « (2) »... (utilisé pour le cache projet).
        bool replaceExisting = false;
    };

    // Taille brute (largeur x hauteur x 6 octets, RGB 16 bits) au-delà de laquelle le format "auto" choisit PSB
    // plutôt que TIFF : 4 Gio, la limite d'un TIFF classique, au-delà de laquelle il faudrait un BigTIFF (issue 297).
    // Clé DataStore du fichier publié (type "ExportedImage").
    inline constexpr const char* EXPORTED_IMAGE_KEY = "exportedImage";

    constexpr std::uint64_t PSB_THRESHOLD_BYTES = 4ULL * 1024 * 1024 * 1024;

    // Vrai si une mosaïque de cette taille doit être exportée en PSB plutôt qu'en TIFF. Partagé par le step (format
    // "auto") et la fenêtre d'export de l'interface, qui présélectionne PSB dans ce cas.
    bool shouldExportAsPsb(cv::Size canvasSize);

    struct ExportOutput {
        std::filesystem::path imagePath;   // image exportée (TIFF, JPEG, PSD ou PSB)
        cv::Size canvasSize;               // dimensions globales en pixels
        bool isBigTiff = false;
    };

    struct JpegExportGeometry {
        cv::Size writtenSize;
        double scale = 1.0;
    };

    // Exporte une région (ou toute l'image si region est vide) d'un TIFF tuilé RGB
    // vers un fichier JPEG Baseline 8 bits en streaming par bandes de BLOCK_SIZE lignes.
    // Si la région dépasse 65 500 px de côté, elle est sous-échantillonnée à la volée.
    bool exportTiffRegionToBaselineJpeg(const std::filesystem::path& tiffPath,
                                        const cv::Rect& region,
                                        const std::filesystem::path& outputPath,
                                        std::string& errorMessage,
                                        int maximumSide = JPEG_BASELINE_MAXIMUM_SIDE,
                                        bool replaceExisting = true,
                                        JpegExportGeometry *geometry = nullptr);

    // Exporte une région (ou toute l'image si region est vide) d'un TIFF RGB 16 bits vers un TIFF RGB 8 bits.
    // La conversion est faite par blocs, uniquement pour l'export ; la source 16 bits reste intacte.
    // Le profil ICC de la source est conservé. Renvoie false avec la cause dans errorMessage.
    bool exportTiffRegionToEightBitTiff(const std::filesystem::path& tiffPath,
                                        const cv::Rect& region,
                                        const std::filesystem::path& outputPath,
                                        std::string& errorMessage);

    // True when the TIFF path is taken, or when reservePreview is true and its companion JPEG already exists.
    bool isExportPathOccupied(const std::filesystem::path& imagePath, bool reservePreview = false);

    // Publie l'image de la mosaïque assemblée sous outputDirectory/<filename>, après contrôle de son en-tête
    // (dimensions, RGB 16 bits tuilé). Selon le format :
    //   - TIFF : réécriture tuilée, avec pyramide, alpha et aperçu à la demande ;
    //   - JPEG : conversion Baseline 8 bits en streaming (format "jpeg", ou nom en .jpg/.jpeg) ;
    //   - PSD / PSB : document Photoshop 16 bits (IONs::writePhotoshopDocument), un calque par tuile si splitLayers.
    // Le format "auto" (défaut) choisit PSB dès que l'image dépasse PSB_THRESHOLD_BYTES, sinon TIFF ; un nom de
    // fichier dont l'extension désigne un format (.tif, .jpg, .psd, .psb) l'emporte sur ce choix. L'extension du
    // fichier est ensuite celle du format écrit. Les pixels ne sont jamais chargés en entier en mémoire. Si un export
    // de ce nom existe déjà, le fichier prend le numéro qui suit le plus élevé présent : " (1)", " (2)"... Le
    // checkpoint du step reste valable tant que ce dernier export est là, inchangé.
    //
    // Avec removeMosaicCache (ignoré en JPEG, qui perd la précision 16 bits), les trois TIFF de `fusion`
    // (<cacheDirectory>/mosaic) sont supprimés après un export réussi, et leur dossier s'il ne reste rien : le
    // fichier publié garde tous les pixels 16 bits, et `fusion` sait refaire la mosaïque. Sur une grille 10 x 10,
    // c'est 40 à 60 Gio récupérés. Jamais le fichier qui vient d'être publié : si le dossier de sortie tombe sur le
    // cache, la destination peut être l'un des trois, et copyFileReplacing n'a alors rien copié. Deux conséquences
    // à connaître, et la raison du défaut à faux :
    //   - une **reprise** (`--resume`) refait `fusion`, dont l'empreinte porte sur ces trois fichiers, puis refait
    //     l'export, qui écrit une copie de plus (" (1)") ;
    //   - l'aperçu de la mosaïque de l'interface n'a plus rien à lire.
    //
    // Nom : "export". Paramètres : outputDirectory (string, vide = Téléchargements), filename (string, vide =
    // "mosaic" + extension du format), removeMosaicCache (bool, faux par défaut), format ("auto", "tiff", "jpeg",
    // "psd" ou "psb", défaut "auto"), splitLayers (bool, vrai par défaut ; utilisé en PSD/PSB), pyramid, alpha, preview et compression (en TIFF).
    // Entrées : "Mosaic" ("mosaic") et, pour les calques PSD/PSB, "Tiles" ("tiles"). Sortie de fichier : l'image
    // exportée seule (ni provenance ni masque). Sortie de données : "ExportedImage" ("exportedImage"), le fichier
    // publié et son format, lu par final-verification ; vide après un échec.
    // getResult() : "image" (path, bigTiff, format écrit), "canvasSize", éventuellement "preview" et, avec
    // removeMosaicCache hors JPEG,
    // "removedMosaicCacheFiles".
    class ExportStepClass : public StepNs::StepClass {

        public:
            explicit ExportStepClass(const ExportInput& initialInput = {});
            bool execute() override;
            // Empreinte du fichier exporté, pour refaire ce step si le résultat a disparu ou changé.
            Json externalInputsFingerprint() const override;
            // 1 : le step publie exportedImage ; un checkpoint antérieur, qui ne l'a pas, est refait.
            int checkpointFormatVersion() const override { return 1; }
            // Chemin et dimensions renseignés après une exécution réussie.
            const ExportOutput& getOutput() const { return output; }

        private:
            ExportOutput output;

    };

}
