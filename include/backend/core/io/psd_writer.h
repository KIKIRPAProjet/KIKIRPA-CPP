// include/backend/core/io/psd_writer.h
#pragma once

#include <opencv2/core/types.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace IONs {

    // Un calque par tuile source : `tileId` est la valeur que la carte de provenance de `fusion` donne à ses pixels
    // (DataNs::TileClass::getId()), `name` le nom affiché dans Photoshop.
    struct PhotoshopLayer {
        int tileId = 0;
        std::string name;
    };

    struct PhotoshopExportRequest {
        std::filesystem::path sourceTiffPath;       // image de la mosaïque, TIFF tuilé RGB 16 bits
        cv::Rect region;                            // zone exportée, dans le repère de la source
        std::filesystem::path provenanceTiffPath;   // carte de provenance (16 bits), lue seulement avec splitLayers
        std::filesystem::path maskTiffPath;         // masque des pixels valides (8 bits), lu seulement avec splitLayers
        std::vector<PhotoshopLayer> layers;
        std::filesystem::path destinationPath;
        bool isLargeDocument = false;               // PSB plutôt que PSD
        bool splitLayers = true;                    // un calque par tuile en plus du composite
        // Faux : la publication échoue si la destination existe, au lieu de l'écraser ; contrôle et renommage sont une
        // seule opération du système (IONs::renameWithoutReplacing).
        bool replaceExisting = true;
    };

    // Ce que l'écriture a coûté en lectures : sert aux tests à vérifier que chaque bloc source est décodé un nombre
    // borné de fois, quelle que soit la taille de l'image.
    struct PhotoshopWriteStatistics {
        std::uint64_t tileDecodeCount = 0;
    };

    // Écrit un document Photoshop RGB 16 bits (PSD ou PSB) : le composite et, avec splitLayers, un calque par tuile
    // limité à la boîte englobante de ses pixels, transparent là où la provenance donne le pixel à une autre tuile.
    // L'image est lue par bandes calées sur les blocs du TIFF : chaque bloc est décodé une fois par passe, et la
    // mémoire dépend de la largeur exportée, pas de la hauteur. Le fichier est écrit sous un nom temporaire, puis
    // publié une fois complet ; en cas d'échec, la destination n'est pas touchée.
    // PSD : 30 000 px de côté et 2 Gio au plus ; PSB : 300 000 px de côté. 32 767 calques au plus.
    bool writePhotoshopDocument(const PhotoshopExportRequest& request, std::string& errorMessage,
                                PhotoshopWriteStatistics* statistics = nullptr);

}
