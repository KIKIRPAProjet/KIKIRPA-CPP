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

    struct PhotoshopExportRequest {
        std::filesystem::path sourceTiffPath;
        cv::Rect region;
        std::filesystem::path provenanceTiffPath;
        std::filesystem::path maskTiffPath;
        std::vector<PhotoshopLayer> layers;
        std::filesystem::path destinationPath;
        bool isLargeDocument = false;
        bool splitLayers = true;
    };

    // Écrit le composite RGB 16 bits, avec éventuellement un calque par tuile, sans charger toute l'image en mémoire.
    // PSB autorise jusqu'à 300 000 pixels par côté et des données au-delà de 4 Gio.
    bool writePhotoshopDocument(const PhotoshopExportRequest& request, std::string& errorMessage);

}
