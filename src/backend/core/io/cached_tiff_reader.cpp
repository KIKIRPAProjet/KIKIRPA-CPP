// src/backend/core/io/cached_tiff_reader.cpp
#include "core/io/cached_tiff_reader.h"

#include "core/io/unicode_path.h"

#include <opencv2/core/hal/interface.h>
#include <opencv2/core/cvdef.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace IONs {

    namespace {

        constexpr int EIGHT_BITS = 8;
        constexpr int SIXTEEN_BITS = 16;

        bool canReadDirectRows(TIFF* file) {
            std::uint16_t compression = COMPRESSION_NONE;
            std::uint16_t fillOrder = FILLORDER_MSB2LSB;
            TIFFGetFieldDefaulted(file, TIFFTAG_COMPRESSION, &compression);
            TIFFGetFieldDefaulted(file, TIFFTAG_FILLORDER, &fillOrder);
            return compression == COMPRESSION_NONE && fillOrder == FILLORDER_MSB2LSB && TIFFIsByteSwapped(file) == 0;
        }

        struct DecodedBlock {
            cv::Rect rectangle;
            std::vector<std::uint8_t> bytes;
            std::list<std::uint32_t>::iterator recency;
        };

        bool readFormat(TIFF* file, cv::Size& size, int& type, std::string& error) {
            std::uint32_t width = 0, height = 0;
            std::uint16_t bits = 0, channels = 0, planar = 0, format = 0, photometric = 0;
            TIFFGetField(file, TIFFTAG_IMAGEWIDTH, &width);
            TIFFGetField(file, TIFFTAG_IMAGELENGTH, &height);
            TIFFGetFieldDefaulted(file, TIFFTAG_BITSPERSAMPLE, &bits);
            TIFFGetFieldDefaulted(file, TIFFTAG_SAMPLESPERPIXEL, &channels);
            TIFFGetFieldDefaulted(file, TIFFTAG_PLANARCONFIG, &planar);
            TIFFGetFieldDefaulted(file, TIFFTAG_SAMPLEFORMAT, &format);
            TIFFGetField(file, TIFFTAG_PHOTOMETRIC, &photometric);
            const auto maximum = static_cast<std::uint32_t>(std::numeric_limits<int>::max());
            const bool colors = (channels == 1 && photometric == PHOTOMETRIC_MINISBLACK) ||
                                ((channels == 3 || channels == 4) && photometric == PHOTOMETRIC_RGB);
            if (!width || !height || width > maximum || height > maximum || !colors ||
                (bits != EIGHT_BITS && bits != SIXTEEN_BITS) || planar != PLANARCONFIG_CONTIG || format != SAMPLEFORMAT_UINT) {
                error = "unsupported TIFF region format";
                return false;
            }
            size = cv::Size(static_cast<int>(width), static_cast<int>(height));
            type = CV_MAKETYPE(bits == EIGHT_BITS ? CV_8U : CV_16U, channels);
            return true;
        }

        void copyRegion(const DecodedBlock& block, const cv::Rect& request, cv::Mat& output) {
            const cv::Rect overlap = block.rectangle & request;
            const std::size_t pixelBytes = output.elemSize();
            for (int row = overlap.y; row < overlap.br().y; ++row) {
                const std::size_t offset = (static_cast<std::size_t>(row - block.rectangle.y) * block.rectangle.width +
                                            overlap.x - block.rectangle.x) * pixelBytes;
                std::memcpy(output.ptr(row - request.y) + (overlap.x - request.x) * pixelBytes,
                            block.bytes.data() + offset, static_cast<std::size_t>(overlap.width) * pixelBytes);
            }
        }

    }

    struct CachedTiffReaderClass::Implementation {
        std::filesystem::path path;
        std::size_t limit;
        std::unique_ptr<TIFF, decltype(&TIFFClose)> file{nullptr, &TIFFClose};
        cv::Size size;
        int type = 0;
        int levelCount = 0;
        cv::Size chunkSize;
        bool tiled = false;
        bool directRows = false;
        TiffReadStatistics statistics;
        std::list<std::uint32_t> recency;
        std::map<std::uint32_t, DecodedBlock> blocks;

        bool readLayout(std::string& error) {
            if (!readFormat(file.get(), size, type, error)) return false;
            tiled = TIFFIsTiled(file.get()) != 0;
            std::uint32_t width = static_cast<std::uint32_t>(size.width), height = 0;
            if (tiled) {
                TIFFGetField(file.get(), TIFFTAG_TILEWIDTH, &width);
                TIFFGetField(file.get(), TIFFTAG_TILELENGTH, &height);
            } else {
                TIFFGetFieldDefaulted(file.get(), TIFFTAG_ROWSPERSTRIP, &height);
                height = std::min(height, static_cast<std::uint32_t>(size.height));
            }
            if (!width || !height || width > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
                height > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
                error = "invalid TIFF block dimensions";
                return false;
            }
            chunkSize = cv::Size(static_cast<int>(width), static_cast<int>(height));
            // LSB2MSB doit passer par libtiff : une copie brute rendrait des pixels aux bits inversés.
            directRows = !tiled && canReadDirectRows(file.get());
            return true;
        }

        bool readDirectRow(const cv::Rect& region, cv::Mat& output, int row, std::string& error) {
            std::uint64_t* offsets = nullptr;
            std::uint64_t* lengths = nullptr;
            if (!TIFFGetField(file.get(), TIFFTAG_STRIPOFFSETS, &offsets) ||
                !TIFFGetField(file.get(), TIFFTAG_STRIPBYTECOUNTS, &lengths) || !offsets || !lengths) {
                error = "cannot read TIFF strip offsets";
                return false;
            }
            const auto strip = static_cast<std::uint32_t>(row / chunkSize.height);
            const std::size_t pixelBytes = output.elemSize();
            const auto relative = (static_cast<std::uint64_t>(row % chunkSize.height) * size.width + region.x) * pixelBytes;
            const auto bytes = static_cast<std::uint64_t>(region.width) * pixelBytes;
            if (strip >= TIFFNumberOfStrips(file.get()) || relative > lengths[strip] || bytes > lengths[strip] - relative ||
                offsets[strip] > std::numeric_limits<std::uint64_t>::max() - relative) {
                error = "TIFF row is outside its strip";
                return false;
            }
            // Même handle : aucune réouverture et aucune bande entière allouée pour un TIFF brut.
            const auto handle = TIFFClientdata(file.get());
            const auto position = offsets[strip] + relative;
            if (TIFFGetSeekProc(file.get())(handle, position, SEEK_SET) != position ||
                TIFFGetReadProc(file.get())(handle, output.ptr(row - region.y), static_cast<tmsize_t>(bytes)) !=
                    static_cast<tmsize_t>(bytes)) {
                error = "cannot read TIFF row at its offset";
                return false;
            }
            return true;
        }

        void evictFor(std::size_t bytes) {
            while (!recency.empty() && statistics.cacheBytes > limit - bytes) {
                const auto oldest = recency.back();
                statistics.cacheBytes -= blocks.at(oldest).bytes.capacity();
                blocks.erase(oldest);
                recency.pop_back();
            }
        }

        DecodedBlock* getBlock(cv::Point origin, std::string& error) {
            const std::uint32_t index = tiled
                ? TIFFComputeTile(file.get(), origin.x, origin.y, 0, 0)
                : TIFFComputeStrip(file.get(), origin.y, 0);
            const auto found = blocks.find(index);
            if (found != blocks.end()) {
                ++statistics.cacheHitCount;
                recency.splice(recency.begin(), recency, found->second.recency);
                return &found->second;
            }
            return decodeBlock(index, origin, error);
        }

        DecodedBlock* decodeBlock(std::uint32_t index, cv::Point origin, std::string& error) {
            const tmsize_t bytes = tiled ? TIFFTileSize(file.get()) : TIFFStripSize(file.get());
            if (bytes <= 0 || static_cast<std::uint64_t>(bytes) > limit) {
                error = "TIFF decoded block exceeds the bounded reader cache; a full-resolution tiled cache is required";
                return nullptr;
            }
            evictFor(static_cast<std::size_t>(bytes));
            DecodedBlock block;
            block.rectangle = cv::Rect(origin, chunkSize);
            if (!tiled) block.rectangle.height = std::min(chunkSize.height, size.height - origin.y);
            block.bytes.resize(static_cast<std::size_t>(bytes));
            const tmsize_t decoded = tiled
                ? TIFFReadEncodedTile(file.get(), index, block.bytes.data(), bytes)
                : TIFFReadEncodedStrip(file.get(), index, block.bytes.data(), bytes);
            if (tiled) ++statistics.tileDecodeCount;
            else ++statistics.stripDecodeCount;
            const auto required = static_cast<std::uint64_t>(block.rectangle.width) * block.rectangle.height * CV_ELEM_SIZE(type);
            if (decoded < 0 || static_cast<std::uint64_t>(decoded) < required) {
                error = "cannot decode complete TIFF block";
                return nullptr;
            }
            recency.push_front(index);
            block.recency = recency.begin();
            statistics.cacheBytes += block.bytes.capacity();
            statistics.peakCacheBytes = std::max(statistics.peakCacheBytes, statistics.cacheBytes);
            return &blocks.emplace(index, std::move(block)).first->second;
        }

        bool read(const cv::Rect& region, cv::Mat& output, std::string& error) {
            output.create(region.size(), type);
            if (directRows) {
                for (int row = region.y; row < region.br().y; ++row)
                    if (!readDirectRow(region, output, row, error)) return false;
                return true;
            }
            const int firstY = region.y / chunkSize.height * chunkSize.height;
            const int firstX = region.x / chunkSize.width * chunkSize.width;
            for (int row = firstY; row < region.br().y; row += chunkSize.height)
                for (int column = firstX; column < region.br().x; column += chunkSize.width) {
                    const auto* block = getBlock(cv::Point(column, row), error);
                    if (!block) return false;
                    copyRegion(*block, region, output);
                }
            return true;
        }
    };

    CachedTiffReaderClass::CachedTiffReaderClass(std::filesystem::path path, std::size_t cacheBytes)
        : implementation(std::make_unique<Implementation>()) {
        implementation->path = std::move(path);
        implementation->limit = cacheBytes;
    }

    CachedTiffReaderClass::~CachedTiffReaderClass() = default;

    bool CachedTiffReaderClass::open(std::string& errorMessage) {
        errorMessage.clear();
        if (implementation->file) return true;
        implementation->file.reset(IONs::openTiff(implementation->path, "r"));
        if (!implementation->file) {
            errorMessage = "cannot open TIFF: " + pathToUtf8(implementation->path);
            return false;
        }
        ++implementation->statistics.openCount;
        if (implementation->readLayout(errorMessage)) {
            std::uint16_t count = 0;
            toff_t* offsets = nullptr;
            TIFFGetField(implementation->file.get(), TIFFTAG_SUBIFD, &count, &offsets);
            implementation->levelCount = 1 + count;
            return true;
        }
        implementation->file.reset();
        return false;
    }

    bool CachedTiffReaderClass::readRegion(const cv::Rect& region, cv::Mat& output, std::string& errorMessage) {
        output.release();
        if (!open(errorMessage)) return false;
        const auto size = implementation->size;
        if (region.x < 0 || region.y < 0 || region.width <= 0 || region.height <= 0 ||
            region.width > size.width || region.height > size.height ||
            region.x > size.width - region.width || region.y > size.height - region.height) {
            errorMessage = "region is outside the TIFF image";
            return false;
        }
        if (implementation->read(region, output, errorMessage)) return true;
        output.release();
        return false;
    }

    void CachedTiffReaderClass::reserveForRows(int rowCount) {
        if (!implementation->file || implementation->tiled || implementation->directRows || rowCount <= 0) return;
        const tmsize_t stripBytes = TIFFStripSize(implementation->file.get());
        if (stripBytes <= 0 || static_cast<std::uint64_t>(stripBytes) > implementation->limit) return;
        const int rowsPerStrip = implementation->chunkSize.height;
        // Pire alignement : la première ligne demandée est la dernière d'une bande.
        const int touchedStrips = (rowCount - 1 + rowsPerStrip - 1) / rowsPerStrip + 1;
        const int stripCount = std::min(touchedStrips, (implementation->size.height - 1) / rowsPerStrip + 1);
        implementation->limit = std::max(implementation->limit,
                                         static_cast<std::size_t>(stripCount) * static_cast<std::size_t>(stripBytes));
    }

    cv::Size CachedTiffReaderClass::getSize() const { return implementation->size; }
    int CachedTiffReaderClass::getType() const { return implementation->type; }
    int CachedTiffReaderClass::getLevelCount() const { return implementation->levelCount; }
    const TiffReadStatistics& CachedTiffReaderClass::getStatistics() const { return implementation->statistics; }

}
