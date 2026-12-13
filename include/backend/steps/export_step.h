// include/backend/steps/export_step.h
#pragma once

#include "core/step/step.h"

#include <opencv2/core/types.hpp>

#include <filesystem>
#include <string>

namespace StepsNs {

    inline constexpr int JPEG_BASELINE_MAXIMUM_SIDE = 65500;

    using Json = StepNs::Json;

    struct ExportInput {
        // Vide : dossier Téléchargements de l'utilisateur courant.
        std::string outputDirectory;
        // Nom du fichier de sortie. Vide : "mosaic.tif".
        std::string filename;
        // Supprimer le cache de la mosaïque (les trois TIFF de `fusion`) après un export réussi. Faux par
        // défaut : voir le header pour ce que ça coûte à une reprise.
        bool removeMosaicCache = false;
        // Écrire les réductions dans des SubIFD, jusqu'à une largeur et une hauteur sous 1 024 px.
        bool pyramid = true;
        // Ajouter le masque 8 bits au TIFF de sortie comme canal alpha 16 bits non prémultiplié.
        bool alpha = false;
        // Créer un aperçu JPEG dont le grand côté ne dépasse pas 4 000 px.
        bool preview = true;
        // Valeurs : none, lzw, deflate ou zstd. Deflate est la valeur par défaut.
        std::string compression = "deflate";
    };

    struct ExportOutput {
        std::filesystem::path imagePath;   // TIFF composite publié
        cv::Size canvasSize;               // dimensions globales en pixels
        bool isBigTiff = false;
    };

    // Exporte une région (ou toute l'image si region est vide) d'un TIFF tuilé RGB
    // vers un fichier JPEG Baseline 8 bits en streaming par bandes de BLOCK_SIZE lignes.
    // Si la région dépasse 65 500 px de côté, elle est sous-échantillonnée à la volée.
    bool exportTiffRegionToBaselineJpeg(const std::filesystem::path& tiffPath,
                                        const cv::Rect& region,
                                        const std::filesystem::path& outputPath,
                                        std::string& errorMessage,
                                        int maximumSide = JPEG_BASELINE_MAXIMUM_SIDE);

    // Exporte une région (ou toute l'image si region est vide) d'un TIFF RGB 16 bits vers un TIFF RGB 8 bits.
    // La conversion est faite par blocs, uniquement pour l'export ; la source 16 bits reste intacte.
    // Le profil ICC de la source est conservé. Renvoie false avec la cause dans errorMessage.
    bool exportTiffRegionToEightBitTiff(const std::filesystem::path& tiffPath,
                                        const cv::Rect& region,
                                        const std::filesystem::path& outputPath,
                                        std::string& errorMessage);

    // True when the TIFF path is taken, or when reservePreview is true and its companion JPEG already exists.
    bool isExportPathOccupied(const std::filesystem::path& imagePath, bool reservePreview = false);

    // Publie la mosaïque assemblée sous outputDirectory/<filename> (défaut mosaic.tif) : vérifie son en-tête
    // (dimensions, RGB 16 bits tuilé), puis la réécrit par blocs dans un TIFF tuilé avec pyramide, alpha et compression
    // sélectionnables. Un aperçu JPEG 8 bits est créé à côté si demandé. Les pixels restent bornés à quelques blocs en
    // mémoire. Si un export de ce nom existe déjà, le fichier prend le numéro qui suit le plus élevé présent :
    // " (1)", " (2)"... Le checkpoint du step reste valable tant que ce dernier export est là, inchangé.
    //
    // Avec removeMosaicCache (export TIFF uniquement, ignoré en JPEG), les trois TIFF de `fusion`
    // (<dossier des images>/.cache/mosaic) sont supprimés après une copie réussie, et leur dossier s'il ne reste
    // rien : l'image publiée est une copie exacte de la mosaïque, et `fusion` sait la refaire. Sur une grille
    // 10 x 10, c'est 40 à 60 Gio récupérés. Jamais le fichier qui vient d'être publié : si le dossier de sortie
    // tombe sur le cache, la destination peut être l'un des trois, et copyFileReplacing n'a alors rien copié. Deux
    // conséquences à connaître, et la raison du défaut à faux :
    //   - une **reprise** (`--resume`) refait `fusion`, dont l'empreinte porte sur ces trois fichiers, puis refait
    //     l'export, qui écrit une copie de plus (" (1)") ;
    //   - l'aperçu de la mosaïque de l'interface n'a plus rien à lire.
    //
    // Nom : "export". Paramètres : outputDirectory, filename, removeMosaicCache, pyramid, alpha, preview, compression.
    // Entrée : "Mosaic" ("mosaic"). Sortie de fichier : TIFF/JPEG numéroté et, si demandé, aperçu JPEG.
    // getResult() : "image", "canvasSize", optionnellement "preview" et "removedMosaicCacheFiles".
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
