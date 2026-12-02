#pragma once

#include <opencv2/core/types.hpp>

#include <filesystem>
#include <string>

namespace IONs {

    // Écrit une région RGB 16 bits d'un TIFF dans un PSD aplati.
    bool writePsd(const std::filesystem::path& sourceTiffPath, const cv::Rect& region,
                  const std::filesystem::path& destinationPath, std::string& errorMessage);

    // Écrit une région RGB 16 bits dans un PSB aplati, sans charger l'image complète en mémoire.
    // Le format autorise jusqu'à 300 000 pixels par côté et des données au-delà de 4 Gio.
    bool writePsb(const std::filesystem::path& sourceTiffPath, const cv::Rect& region,
                  const std::filesystem::path& destinationPath, std::string& errorMessage);

}
