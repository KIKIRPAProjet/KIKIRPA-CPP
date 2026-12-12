// include/backend/steps/fusion_renderer.h
#pragma once

#include "core/data/algorithm_types.h"
#include "steps/fusion_step.h"

#include <opencv2/core/types.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>

namespace StepsNs {

    // Pixels décodés gardés par lecteur. Dépassé seulement pour une source aux bandes décodées et très larges : le
    // lecteur garde alors les bandes d'une rangée de blocs (CachedTiffReaderClass::reserveForRows).
    inline constexpr std::size_t FUSION_READER_CACHE_BYTES = 64ULL * 1024 * 1024;

    struct FusionReaderOptions {
        std::size_t maximumOpenReaders = 4;
        std::size_t cacheBytesPerReader = FUSION_READER_CACHE_BYTES;
    };

    struct FusionRenderStatistics {
        std::uint64_t openCount = 0;
        std::uint64_t tileDecodeCount = 0;
        std::uint64_t stripDecodeCount = 0;
        std::uint64_t cacheHitCount = 0;
        std::uint64_t tileVisitCount = 0;
        std::uint64_t validPixelCount = 0;
        std::uint64_t clippedPixelCount = 0;
        std::size_t peakCacheBytes = 0;
        std::size_t peakOpenReaders = 0;
    };

    // Rendu séquentiel : index spatial pré-calculé, lecteurs réutilisés et LRU borné.
    // Le contexte doit vivre aussi longtemps que le renderer. Aucun fil ne partage ses handles TIFF.
    class FusionRendererClass {

        public:
            explicit FusionRendererClass(const FusionContext& context, const FusionReaderOptions& options = {});
            ~FusionRendererClass();
            FusionRendererClass(const FusionRendererClass&) = delete;
            FusionRendererClass& operator=(const FusionRendererClass&) = delete;
            DataNs::CompositeBlock render(const cv::Rect& rectangle);
            FusionRenderStatistics getStatistics() const;

        private:
            struct Implementation;
            std::unique_ptr<Implementation> implementation;

    };

}
