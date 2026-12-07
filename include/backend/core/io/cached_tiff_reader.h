// include/backend/core/io/cached_tiff_reader.h
#pragma once

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace IONs {

    struct TiffReadStatistics {
        std::uint64_t openCount = 0;
        std::uint64_t tileDecodeCount = 0;
        std::uint64_t stripDecodeCount = 0;
        std::uint64_t cacheHitCount = 0;
        std::size_t cacheBytes = 0;
        std::size_t peakCacheBytes = 0;
    };

    // Session de lecture d'un niveau physique 0, réservée à un seul fil. Le fichier reste ouvert jusqu'à
    // destruction ; les blocs décodés sont conservés dans un LRU borné. Aucun niveau réduit n'est substitué.
    class CachedTiffReaderClass {

        public:
            CachedTiffReaderClass(std::filesystem::path path, std::size_t cacheBytes);
            ~CachedTiffReaderClass();
            CachedTiffReaderClass(const CachedTiffReaderClass&) = delete;
            CachedTiffReaderClass& operator=(const CachedTiffReaderClass&) = delete;
            bool open(std::string& errorMessage);
            bool readRegion(const cv::Rect& region, cv::Mat& output, std::string& errorMessage);
            cv::Size getSize() const;
            int getType() const;
            int getLevelCount() const;   // compté sur le handle qui fournit les pixels, sans rouvrir le fichier
            const TiffReadStatistics& getStatistics() const;

        private:
            struct Implementation;
            std::unique_ptr<Implementation> implementation;

    };

}
