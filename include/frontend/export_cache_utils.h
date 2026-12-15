// include/frontend/export_cache_utils.h
#pragma once

#include "core/io/tiled_tiff_writer.h"

#include <opencv2/core/types.hpp>

#include <filesystem>
#include <string>

namespace FrontendUtils {

    struct CachedPyramidalTiffCheck {
        std::filesystem::path sourcePath;
        std::filesystem::path cachedPath;
        cv::Rect region;
        IONs::TiffCompression compression = IONs::TiffCompression::Deflate;
        bool includeAlpha = false;
        bool includePyramid = true;
        std::string expectedAssemblyId;
        std::string cachedAssemblyId;
    };

    // Empreinte déterministe reliant la mosaïque source et sa configuration de calcul au TIFF pyramidal en cache.
    std::string computeAssemblyCacheId(const std::filesystem::path &sourcePath,
                                       const std::string &pipelineConfigJson = {});

    // Vérifie que le TIFF pyramidal en cache correspond strictement à l'assemblage et aux pixels source courants.
    bool canReuseCachedPyramidalTiff(const CachedPyramidalTiffCheck &check);

}
