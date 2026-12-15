// include/backend/core/data/exported_image.h
#pragma once

#include <filesystem>
#include <string>

namespace DataNs {

    // Fichier publié par le step export (type de donnée "ExportedImage", clé "exportedImage"). Vide après un export
    // en échec : un step suivant ne relit jamais un fichier d'un run précédent.
    struct ExportedImage {
        std::filesystem::path path;
        std::string format;   // "tiff", "jpeg", "psd" ou "psb"
        std::string sourceFingerprint;
    };

}
