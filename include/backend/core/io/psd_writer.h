#pragma once

#include <opencv2/core/types.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace IONs {

    struct PhotoshopLayer {
        int tileId = 0;
        std::string name;
    };

    // Écrit une région RGB 16 bits d'un TIFF dans un PSD avec un calque par tuile attribuée.
    bool writePsd(const std::filesystem::path& sourceTiffPath, const cv::Rect& region,
                  const std::filesystem::path& provenanceTiffPath, const std::filesystem::path& maskTiffPath,
                  const std::vector<PhotoshopLayer>& layers, const std::filesystem::path& destinationPath,
                  std::string& errorMessage);

    // Écrit une région RGB 16 bits dans un PSB avec un calque par tuile, sans charger l'image complète en mémoire.
    // Le format autorise jusqu'à 300 000 pixels par côté et des données au-delà de 4 Gio.
    bool writePsb(const std::filesystem::path& sourceTiffPath, const cv::Rect& region,
                  const std::filesystem::path& provenanceTiffPath, const std::filesystem::path& maskTiffPath,
                  const std::vector<PhotoshopLayer>& layers, const std::filesystem::path& destinationPath,
                  std::string& errorMessage);

    // Écrit uniquement le composite aplati, sans carte de provenance ni calques.
    bool writeFlattenedPsd(const std::filesystem::path& sourceTiffPath, const cv::Rect& region,
                           const std::filesystem::path& destinationPath, std::string& errorMessage);

    // Écrit uniquement le composite aplati dans un grand document Photoshop.
    bool writeFlattenedPsb(const std::filesystem::path& sourceTiffPath, const cv::Rect& region,
                           const std::filesystem::path& destinationPath, std::string& errorMessage);

}
