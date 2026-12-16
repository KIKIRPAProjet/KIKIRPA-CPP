// src/backend/core/io/pyramidal_tiff_reader.cpp
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"

#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/core/cvdef.h>
#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace IONs {

    namespace {

        constexpr uint16_t BITS_PER_SAMPLE_8 = 8;
        constexpr uint16_t BITS_PER_SAMPLE_16 = 16;
        constexpr uint16_t CHANNEL_COUNT_GRAY = 1;
        constexpr uint16_t CHANNEL_COUNT_RGB = 3;
        constexpr uint16_t CHANNEL_COUNT_RGBA = 4;

        struct ImageMetadata {
            int width = 0;
            int height = 0;
            int type = 0;
        };

        struct TiffMetadata {
            uint32_t width = 0;
            uint32_t height = 0;
            uint16_t samplesPerPixel = CHANNEL_COUNT_GRAY;
            uint16_t bitsPerSample = 0;
            uint16_t planarConfig = PLANARCONFIG_CONTIG;
            uint16_t sampleFormat = SAMPLEFORMAT_UINT;
        };

        struct TileMetadata {
            uint32_t width = 0;
            uint32_t height = 0;
            tmsize_t size = 0;
            size_t requiredBytes = 0;
            size_t pixelSize = 0;
        };

        struct ReadRequest {
            int level = 0;
            cv::Rect region;
        };

        struct OpenedRegionContext {
            const std::filesystem::path& tiffPath;
            TIFF* tiffFile;
            ReadRequest request;
            cv::Mat& output;
            std::string& errorMessage;
        };

        struct RegionReadContext {
            TIFF* tiffFile = nullptr;
            cv::Rect region;
            TileMetadata tile;
            cv::Mat& output;
            std::vector<std::uint8_t>& tileBuffer;
            std::string& errorMessage;
        };

        struct StripReadContext {
            TIFF* tiffFile;
            const cv::Rect& region;
            const ImageMetadata& image;
            cv::Mat& output;
            std::string& errorMessage;
        };

        struct StripCopyContext {
            const cv::Rect& region;
            cv::Mat& output;
            size_t pixelSize;
            size_t imageRowBytes;
            size_t copiedBytes;
            std::string& errorMessage;
        };

        struct StripRows {
            int first;
            int end;
            int stripFirst;
        };

        struct StripIterationContext {
            const StripReadContext& read;
            const StripCopyContext& copy;
            std::vector<std::uint8_t>& buffer;
            tmsize_t size;
            int height;
        };

        struct RowOffsetReadContext {
            TIFF* tiffFile;
            TIFFSeekProc seekProc;
            TIFFReadWriteProc readProc;
            const cv::Rect& region;
            cv::Mat& output;
            std::string& errorMessage;
            std::uint64_t* stripOffsets;
            std::uint64_t* stripByteCounts;
            size_t pixelSize;
            size_t imageRowBytes;
            size_t copiedBytes;
            int stripHeight;
            std::uint32_t stripCount;
        };

        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
        void copyTilePixels(
            const RegionReadContext& context,
            const cv::Rect& copiedRect,
            uint32_t tileOriginX,
            uint32_t tileOriginY
        );

        // Nombre de niveaux d'un fichier **déjà ouvert**. C'est ce qui permet à l'appelant de vérifier la mise
        // en page du fichier qu'il vient de lire, et non d'un autre, ouvert un instant plus tôt : entre deux
        // ouvertures, le cache peut avoir été republié, et c'est précisément ce qu'on cherche à détecter.
        int levelCountOfOpenFile(TIFF* tiffFile) {
            if (!TIFFSetDirectory(tiffFile, 0)) return 0;
            uint16_t subIfdCount = 0;
            toff_t* subIfdOffsets = nullptr;
            if (TIFFGetField(tiffFile, TIFFTAG_SUBIFD, &subIfdCount, &subIfdOffsets))
                return 1 + static_cast<int>(subIfdCount);
            return 1;
        }

        TIFF* openTiffForReading(const std::filesystem::path& tiffPath, std::string& errorMessage) {
            TIFF* tiffFile = IONs::openTiff(tiffPath, "r");
            if (tiffFile == nullptr)
                errorMessage = "cannot open TIFF: " + IONs::pathToUtf8(tiffPath);
            return tiffFile;
        }

        void recordFileLevelCount(TIFF* tiffFile, int* fileLevelCount) {
            // Compte les niveaux avec le même handle que celui qui sera lu.
            if (fileLevelCount != nullptr) *fileLevelCount = levelCountOfOpenFile(tiffFile);
        }

        bool validateLevel(int level, std::string& errorMessage) {
            if (level >= 0) return true;
            errorMessage = "pyramid level must be non-negative";
            return false;
        }

        bool validateRegion(const cv::Rect& region, std::string& errorMessage) {
            if (region.x >= 0 && region.y >= 0 && region.width > 0 && region.height > 0) return true;
            errorMessage = "region must have positive dimensions and non-negative coordinates";
            return false;
        }

        bool selectLevel(TIFF* tiffFile, int level, std::string& errorMessage) {
            if (!TIFFSetDirectory(tiffFile, 0)) {
                errorMessage = "cannot select TIFF base directory";
                return false;
            }
            if (level == 0) return true;

            uint16_t subIfdCount = 0;
            toff_t* subIfdOffsets = nullptr;
            if (!TIFFGetField(tiffFile, TIFFTAG_SUBIFD, &subIfdCount, &subIfdOffsets) ||
                level > static_cast<int>(subIfdCount) ||
                !TIFFSetSubDirectory(tiffFile, subIfdOffsets[level - 1])) {
                errorMessage = "requested pyramid level does not exist";
                return false;
            }
            return true;
        }

        bool isSupportedMetadata(const TiffMetadata& metadata) {
            const bool dimensionsValid =
                metadata.width > 0 && metadata.height > 0 &&
                metadata.width <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
                metadata.height <= static_cast<uint32_t>(std::numeric_limits<int>::max());
            const bool bitsValid =
                metadata.bitsPerSample == BITS_PER_SAMPLE_8 ||
                metadata.bitsPerSample == BITS_PER_SAMPLE_16;
            const bool channelsValid =
                metadata.samplesPerPixel == CHANNEL_COUNT_GRAY ||
                metadata.samplesPerPixel == CHANNEL_COUNT_RGB ||
                metadata.samplesPerPixel == CHANNEL_COUNT_RGBA;
            return dimensionsValid && bitsValid && channelsValid &&
                   metadata.planarConfig == PLANARCONFIG_CONTIG &&
                   metadata.sampleFormat == SAMPLEFORMAT_UINT;
        }

        bool getImageMetadata(TIFF* tiffFile, ImageMetadata& metadata, std::string& errorMessage) {
            TiffMetadata tiffMetadata;
            if (!TIFFGetField(tiffFile, TIFFTAG_IMAGEWIDTH, &tiffMetadata.width) ||
                !TIFFGetField(tiffFile, TIFFTAG_IMAGELENGTH, &tiffMetadata.height) ||
                !TIFFGetFieldDefaulted(
                    tiffFile, TIFFTAG_SAMPLESPERPIXEL, &tiffMetadata.samplesPerPixel) ||
                !TIFFGetField(tiffFile, TIFFTAG_BITSPERSAMPLE, &tiffMetadata.bitsPerSample) ||
                // Defaulted : PlanarConfig a une valeur par défaut normative (entrelacé), que beaucoup
                // d'écrivains omettent. L'exiger faisait refuser des fichiers que la sonde avait pourtant
                // déclarés lisibles par région, donc un cache sans niveau 0 dont le niveau 0 était illisible.
                !TIFFGetFieldDefaulted(tiffFile, TIFFTAG_PLANARCONFIG, &tiffMetadata.planarConfig)) {
                errorMessage = "cannot read TIFF image metadata";
                return false;
            }

            TIFFGetField(tiffFile, TIFFTAG_SAMPLEFORMAT, &tiffMetadata.sampleFormat);
            if (!isSupportedMetadata(tiffMetadata)) {
                errorMessage = "unsupported TIFF image format";
                return false;
            }

            const int depth =
                tiffMetadata.bitsPerSample == BITS_PER_SAMPLE_8 ? CV_8U : CV_16U;
            metadata.width = static_cast<int>(tiffMetadata.width);
            metadata.height = static_cast<int>(tiffMetadata.height);
            metadata.type = CV_MAKETYPE(depth, tiffMetadata.samplesPerPixel);
            return true;
        }

        // Le décodage de la pleine résolution doit garder le nombre de canaux annoncé par l'en-tête.
        //  - Orientations 1 à 4 : OpenCV (pyramid_cache.cpp) convertit MINISWHITE et YCbCr sans changer ce
        //    nombre. Une palette ou du CMJN deviendraient du RGB à 3 canaux : ils sont refusés.
        //  - Orientations 5 à 8 : libtiff lit les échantillons sans conversion : seuls MINISBLACK et RGB conviennent.
        bool validateImportPhotometric(
            TIFF* tiffFile,
            int imageType,
            std::string& errorMessage,
            bool decodedByLibtiff) {
            std::uint16_t photometric = 0;
            if (!TIFFGetField(tiffFile, TIFFTAG_PHOTOMETRIC, &photometric)) {
                errorMessage = "missing TIFF photometric interpretation";
                return false;
            }

            const int channels = CV_MAT_CN(imageType);
            const bool gray = photometric == PHOTOMETRIC_MINISBLACK ||
                (!decodedByLibtiff && photometric == PHOTOMETRIC_MINISWHITE);
            const bool color = photometric == PHOTOMETRIC_RGB ||
                (!decodedByLibtiff && photometric == PHOTOMETRIC_YCBCR);
            const bool supported =
                (channels == CHANNEL_COUNT_GRAY && gray) ||
                ((channels == CHANNEL_COUNT_RGB || channels == CHANNEL_COUNT_RGBA) && color);

            if (!supported)
                errorMessage = "unsupported TIFF photometric interpretation";
            return supported;
        }


        bool applyImportOrientation(
            TIFF* tiffFile,
            TileHeader& header,
            std::string& errorMessage) {
            std::uint16_t orientation = ORIENTATION_TOPLEFT;
            if (!TIFFGetFieldDefaulted(
                tiffFile, TIFFTAG_ORIENTATION, &orientation) ||
                orientation < ORIENTATION_TOPLEFT ||
                orientation > ORIENTATION_LEFTBOT) {
                errorMessage = "unsupported TIFF orientation";
                return false;
            }

            if (orientation >= ORIENTATION_LEFTTOP)
                std::swap(header.width, header.height);

            return true;
        }

        bool getTileMetadata(TIFF* tiffFile, int imageType, TileMetadata& metadata, std::string& errorMessage) {
            if (!TIFFGetField(tiffFile, TIFFTAG_TILEWIDTH, &metadata.width) ||
                !TIFFGetField(tiffFile, TIFFTAG_TILELENGTH, &metadata.height) ||
                metadata.width == 0 || metadata.height == 0 ||
                metadata.width > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
                metadata.height > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
                errorMessage = "TIFF level is not tiled";
                return false;
            }

            metadata.size = TIFFTileSize(tiffFile);
            if (metadata.size <= 0) {
                errorMessage = "cannot determine TIFF tile size";
                return false;
            }
            metadata.pixelSize = CV_ELEM_SIZE(imageType);
            metadata.requiredBytes =
                static_cast<size_t>(metadata.width) * metadata.height * metadata.pixelSize;
            if (metadata.requiredBytes > static_cast<size_t>(metadata.size)) {
                errorMessage = "TIFF tile buffer is smaller than the declared tile";
                return false;
            }
            return true;
        }

        bool readTile(
            RegionReadContext& context,
            int tileX,
            int tileY
        ) {
            const uint32_t tileOriginX = static_cast<uint32_t>(tileX) * context.tile.width;
            const uint32_t tileOriginY = static_cast<uint32_t>(tileY) * context.tile.height;
            const ttile_t tileIndex = TIFFComputeTile(
                context.tiffFile, tileOriginX, tileOriginY, 0, 0);
            const tmsize_t decodedBytes = TIFFReadEncodedTile(
                context.tiffFile, tileIndex, context.tileBuffer.data(), context.tile.size);
            if (decodedBytes < static_cast<tmsize_t>(context.tile.requiredBytes)) {
                context.errorMessage = "cannot read TIFF tile";
                return false;
            }

            const cv::Rect tileRect{
                static_cast<int>(tileOriginX),
                static_cast<int>(tileOriginY),
                static_cast<int>(context.tile.width),
                static_cast<int>(context.tile.height)
            };
            const cv::Rect copiedRect = tileRect & context.region;
            copyTilePixels(context, copiedRect, tileOriginX, tileOriginY);
            return true;
        }

        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
        void copyTilePixels(
            const RegionReadContext& context,
            const cv::Rect& copiedRect,
            uint32_t tileOriginX,
            uint32_t tileOriginY
        ) {
            for (int y = copiedRect.y; y < copiedRect.y + copiedRect.height; ++y) {
                const size_t sourceOffset =
                    (static_cast<size_t>(y) - tileOriginY) * context.tile.width * context.tile.pixelSize +
                    (static_cast<size_t>(copiedRect.x) - tileOriginX) * context.tile.pixelSize;
                const size_t destinationOffset =
                    static_cast<size_t>(y - context.region.y) * context.output.step +
                    static_cast<size_t>(copiedRect.x - context.region.x) * context.tile.pixelSize;
                std::memcpy(
                    context.output.data + destinationOffset,
                    context.tileBuffer.data() + sourceOffset,
                    static_cast<size_t>(copiedRect.width) * context.tile.pixelSize
                );
            }
        }

        bool readTiles(RegionReadContext& context) {
            const int firstTileX =
                context.region.x / static_cast<int>(context.tile.width);
            const int lastTileX =
                (context.region.x + context.region.width - 1) / static_cast<int>(context.tile.width);
            const int firstTileY =
                context.region.y / static_cast<int>(context.tile.height);
            const int lastTileY =
                (context.region.y + context.region.height - 1) / static_cast<int>(context.tile.height);

            for (int tileY = firstTileY; tileY <= lastTileY; ++tileY) {
                for (int tileX = firstTileX; tileX <= lastTileX; ++tileX) {
                    if (!readTile(context, tileX, tileY)) return false;
                }
            }
            return true;
        }

        // Ces helpers lisent une image à BANDES. Le cache, lui, est toujours tuilé : ils ne servent qu'à lire une
        // région directement dans l'image de l'œuvre, qui est l'organisation habituelle des TIFF d'acquisition.

        // RowsPerStrip vaut très souvent 0xFFFFFFFF : c'est la façon normative d'écrire « toute l'image dans une
        // seule bande », et le défaut de libtiff dans ce cas. Le convertir tel quel en int donne **-1**, et
        // « row / -1 » indexe les bandes à l'envers : stripOffsets[-row] dès la première ligne. Borner à la
        // hauteur de l'image donne la bonne réponse dans tous les cas, celui-là compris : une bande unique
        // couvre exactement l'image, donc toutes les lignes tombent dans la bande 0.
        int stripHeightOf(std::uint32_t rowsPerStrip, int imageHeight) {
            return static_cast<int>(
                std::min<std::uint32_t>(rowsPerStrip, static_cast<std::uint32_t>(imageHeight)));
        }

        bool copyStripRows(
            const StripCopyContext& context,
            const std::vector<std::uint8_t>& strip,
            tmsize_t decodedBytes,
            const StripRows& rows
        ) {
            for (int row = rows.first; row < rows.end; ++row) {
                const size_t sourceOffset = static_cast<size_t>(row - rows.stripFirst) * context.imageRowBytes +
                    static_cast<size_t>(context.region.x) * context.pixelSize;
                if (sourceOffset + context.copiedBytes > static_cast<size_t>(decodedBytes)) {
                    context.errorMessage = "TIFF strip is shorter than its declared rows";
                    return false;
                }
                std::memcpy(
                    context.output.ptr(row - context.region.y),
                    strip.data() + sourceOffset,
                    context.copiedBytes);
            }
            return true;
        }

        bool readStrip(StripIterationContext& context, int firstRow, int& nextRow) {
            const int stripIndex = firstRow / context.height;
            const int stripFirstRow = stripIndex * context.height;
            const tmsize_t decodedBytes = TIFFReadEncodedStrip(
                context.read.tiffFile, static_cast<tstrip_t>(stripIndex), context.buffer.data(), context.size);
            if (decodedBytes <= 0) {
                context.read.errorMessage = "cannot read TIFF strip";
                return false;
            }
            nextRow = std::min(
                context.read.region.y + context.read.region.height, stripFirstRow + context.height);
            return copyStripRows(
                context.copy, context.buffer, decodedBytes, {firstRow, nextRow, stripFirstRow});
        }

        // libtiff décode chaque bande recoupée par la région; le coût dépend de la hauteur des bandes.
        bool readStrips(const StripReadContext& context) {
            uint32_t rowsPerStrip = 0;
            if (!TIFFGetField(context.tiffFile, TIFFTAG_ROWSPERSTRIP, &rowsPerStrip) || rowsPerStrip == 0) {
                context.errorMessage = "cannot read TIFF rows per strip";
                return false;
            }
            const tmsize_t stripSize = TIFFStripSize(context.tiffFile);
            if (stripSize <= 0) {
                context.errorMessage = "cannot determine TIFF strip size";
                return false;
            }
            const size_t pixelSize = CV_ELEM_SIZE(context.image.type);
            const size_t imageRowBytes = static_cast<size_t>(context.image.width) * pixelSize;
            const size_t copiedBytes = static_cast<size_t>(context.region.width) * pixelSize;
            const StripCopyContext copyContext{
                context.region, context.output, pixelSize, imageRowBytes, copiedBytes, context.errorMessage};
            std::vector<std::uint8_t> strip(static_cast<size_t>(stripSize));
            const int stripHeight = stripHeightOf(rowsPerStrip, context.image.height);
            StripIterationContext iterationContext{context, copyContext, strip, stripSize, stripHeight};
            for (int firstRow = context.region.y; firstRow < context.region.y + context.region.height;) {
                int nextRow = 0;
                if (!readStrip(iterationContext, firstRow, nextRow)) return false;
                firstRow = nextRow;
            }
            return true;
        }

        // Une image non compressée à canaux entrelacés se lit par simple décalage : l'octet d'une ligne se calcule.
        // On lit alors exactement les lignes de la région, même quand l'image n'a qu'une seule bande de plusieurs
        // milliers de lignes — le cas des TIFF du KIKIRPA, où readStrips aurait décodé l'image entière à chaque
        // région. L'ordre des octets doit être celui de la machine, sinon les valeurs 16 bits sortiraient inversées.
        bool canReadRowsByOffset(TIFF* tiffFile) {
            uint16_t compression = COMPRESSION_NONE;
            // Defaulted, et non GetField : un TIFF qui omet la compression n'est pas compressé (défaut de la
            // norme). C'est aussi ce que suppose la sonde de tile_pixel_reader.cpp ; les deux doivent répondre
            // la même chose, sinon la sonde promet une lecture par région que ce chemin refuse.
            return TIFFGetFieldDefaulted(tiffFile, TIFFTAG_COMPRESSION, &compression) &&
                   compression == COMPRESSION_NONE && TIFFIsByteSwapped(tiffFile) == 0;
        }

        bool readRowByOffset(const RowOffsetReadContext& context, int row) {
            const int stripIndex = row / context.stripHeight;
            if (stripIndex < 0 || static_cast<std::uint32_t>(stripIndex) >= context.stripCount) {
                context.errorMessage = "TIFF strip index is out of range";
                return false;
            }
            const std::uint64_t relativeOffset =
                static_cast<std::uint64_t>(row - stripIndex * context.stripHeight) * context.imageRowBytes +
                static_cast<std::uint64_t>(context.region.x) * context.pixelSize;
            const std::uint64_t stripLength = context.stripByteCounts[stripIndex];
            const std::uint64_t stripOffset = context.stripOffsets[stripIndex];
            if (relativeOffset > stripLength || context.copiedBytes > stripLength - relativeOffset ||
                stripOffset > std::numeric_limits<std::uint64_t>::max() - relativeOffset) {
                context.errorMessage = "TIFF row is outside its strip";
                return false;
            }
            const thandle_t handle = TIFFClientdata(context.tiffFile);
            const std::uint64_t position = stripOffset + relativeOffset;
            const auto expectedBytes = static_cast<tmsize_t>(context.copiedBytes);
            if (context.seekProc(handle, position, SEEK_SET) != position ||
                context.readProc(handle, context.output.ptr(row - context.region.y), expectedBytes) != expectedBytes) {
                context.errorMessage = "cannot read TIFF rows at their offset";
                return false;
            }
            return true;
        }

        // L'échec est fatal; unsupported indique seulement que le chemin par offsets ne s'applique pas.
        bool readRowsByOffset(const OpenedRegionContext& opened, const ImageMetadata& image, bool& unsupported) {
            unsupported = true;
            uint32_t rowsPerStrip = 0;
            std::uint64_t* stripOffsets = nullptr;
            std::uint64_t* stripByteCounts = nullptr;
            const TIFFSeekProc seekProc = TIFFGetSeekProc(opened.tiffFile);
            const TIFFReadWriteProc readProc = TIFFGetReadProc(opened.tiffFile);
            if (!TIFFGetFieldDefaulted(opened.tiffFile, TIFFTAG_ROWSPERSTRIP, &rowsPerStrip) || rowsPerStrip == 0 ||
                !TIFFGetField(opened.tiffFile, TIFFTAG_STRIPOFFSETS, &stripOffsets) || stripOffsets == nullptr ||
                !TIFFGetField(opened.tiffFile, TIFFTAG_STRIPBYTECOUNTS, &stripByteCounts) || stripByteCounts == nullptr ||
                seekProc == nullptr || readProc == nullptr)
                return false;
            unsupported = false;

            const size_t pixelSize = CV_ELEM_SIZE(image.type);
            const size_t imageRowBytes = static_cast<size_t>(image.width) * pixelSize;
            const size_t copiedBytes = static_cast<size_t>(opened.request.region.width) * pixelSize;
            const int stripHeight = stripHeightOf(rowsPerStrip, image.height);
            const RowOffsetReadContext context{
                opened.tiffFile, seekProc, readProc, opened.request.region, opened.output, opened.errorMessage,
                stripOffsets, stripByteCounts, pixelSize, imageRowBytes, copiedBytes, stripHeight,
                static_cast<std::uint32_t>(TIFFNumberOfStrips(opened.tiffFile))};
            for (int row = opened.request.region.y;
                 row < opened.request.region.y + opened.request.region.height; ++row) {
                if (!readRowByOffset(context, row)) return false;
            }
            return true;
        }

        bool readTiledRegion(const OpenedRegionContext& opened, const ImageMetadata& image) {
            TileMetadata tile;
            if (!getTileMetadata(opened.tiffFile, image.type, tile, opened.errorMessage)) return false;
            std::vector<std::uint8_t> tileBuffer(static_cast<size_t>(tile.size));
            RegionReadContext context{
                opened.tiffFile, opened.request.region, tile, opened.output, tileBuffer, opened.errorMessage};
            return readTiles(context);
        }

        bool readStripRegion(const OpenedRegionContext& opened, const ImageMetadata& image) {
            if (canReadRowsByOffset(opened.tiffFile)) {
                bool unsupported = false;
                if (readRowsByOffset(opened, image, unsupported)) return true;
                if (!unsupported) return false;
            }
            return readStrips({
                opened.tiffFile, opened.request.region, image, opened.output, opened.errorMessage});
        }

        bool readOpenedRegion(const OpenedRegionContext& opened) {
            if (!selectLevel(opened.tiffFile, opened.request.level, opened.errorMessage)) return false;

            ImageMetadata image;
            if (!getImageMetadata(opened.tiffFile, image, opened.errorMessage)) return false;
            const cv::Rect& region = opened.request.region;
            if (region.x > image.width - region.width || region.y > image.height - region.height) {
                opened.errorMessage = "region is outside the requested pyramid level";
                return false;
            }

            opened.output.create(region.height, region.width, image.type);
            // Cache/source tuilé, bandes non compressées lues par décalage, ou bandes compressées décodées.
            return TIFFIsTiled(opened.tiffFile)
                ? readTiledRegion(opened, image)
                : readStripRegion(opened, image);
        }

    }

    PyramidalTiffReaderClass::PyramidalTiffReaderClass(std::filesystem::path path)
        : tiffPath(std::move(path)) {}

    bool PyramidalTiffReaderClass::readLevel(
        int level,
        cv::Mat& output,
        std::string& errorMessage,
        int* fileLevelCount
    ) const {
        errorMessage.clear();
        output.release();
        if (!validateLevel(level, errorMessage)) return false;

        // Fermé aussi si la lecture lève (allocation) : l'appelant peut rattraper l'exception et continuer.
        const std::unique_ptr<TIFF, decltype(&TIFFClose)> file(
            openTiffForReading(tiffPath, errorMessage), TIFFClose);
        if (!file) return false;
        TIFF* tiffFile = file.get();
        recordFileLevelCount(tiffFile, fileLevelCount);

        ImageMetadata image;
        if (!selectLevel(tiffFile, level, errorMessage) || !getImageMetadata(tiffFile, image, errorMessage))
            return false;

        const ReadRequest request{level, cv::Rect(0, 0, image.width, image.height)};
        const bool success = readOpenedRegion({tiffPath, tiffFile, request, output, errorMessage});
        if (!success) output.release();
        return success;
    }

    // Conserver l'API existante à paramètres de sortie pour les appelants externes.
    // NOLINTNEXTLINE(readability-function-size)
    bool PyramidalTiffReaderClass::getLevelDimensions(
        int level,
        int& width, // NOLINT(bugprone-easily-swappable-parameters)
        int& height,
        std::string& errorMessage,
        int* fileLevelCount
    ) const {
        errorMessage.clear();
        width = 0;
        height = 0;
        if (!validateLevel(level, errorMessage)) return false;

        TIFF* tiffFile = openTiffForReading(tiffPath, errorMessage);
        if (tiffFile == nullptr) return false;
        recordFileLevelCount(tiffFile, fileLevelCount);

        ImageMetadata image;
        const bool success =
            selectLevel(tiffFile, level, errorMessage) && getImageMetadata(tiffFile, image, errorMessage);
        TIFFClose(tiffFile);
        if (success) {
            width = image.width;
            height = image.height;
        }
        return success;
    }

    bool PyramidalTiffReaderClass::regionBlocksFit(std::uint64_t maxBytes, bool allLevels) const {
        const std::unique_ptr<TIFF, decltype(&TIFFClose)> file(IONs::openTiff(tiffPath, "r"), &TIFFClose);
        if (!file) return false;
        const int levels = allLevels ? levelCountOfOpenFile(file.get()) : 1;
        std::string error;
        for (int level = 0; level < levels; ++level) {
            if (!selectLevel(file.get(), level, error)) return false;
            const bool tiled = TIFFIsTiled(file.get()) != 0;
            // Une bande brute accessible par décalage ne nécessite pas de tampon de bande entière.
            if (!tiled && canReadRowsByOffset(file.get())) continue;
            const auto bytes = tiled ? TIFFTileSize64(file.get()) : TIFFStripSize64(file.get());
            if (bytes == 0 || bytes > maxBytes) return false;
        }
        return levels > 0;
    }

    int PyramidalTiffReaderClass::getLevelCount() const {
        TIFF* tiffFile = IONs::openTiff(tiffPath, "r");
        if (tiffFile == nullptr) return 0;
        const int levelCount = levelCountOfOpenFile(tiffFile);
        TIFFClose(tiffFile);
        return levelCount;
    }

    // NOLINTNEXTLINE(readability-function-size)
    bool PyramidalTiffReaderClass::readPyramidDimensions(
        std::vector<cv::Size>& dimensions,
        std::string& errorMessage
    ) const {
        errorMessage.clear();
        dimensions.clear();

        TIFF* tiffFile = IONs::openTiff(tiffPath, "r");
        if (tiffFile == nullptr) {
            errorMessage = "cannot open TIFF: " + IONs::pathToUtf8(tiffPath);
            return false;
        }

        if (!TIFFSetDirectory(tiffFile, 0)) {
            errorMessage = "cannot select TIFF base directory";
            TIFFClose(tiffFile);
            return false;
        }

        ImageMetadata image;
        if (!getImageMetadata(tiffFile, image, errorMessage)) {
            TIFFClose(tiffFile);
            return false;
        }
        dimensions.emplace_back(image.width, image.height);

        uint16_t subIfdCount = 0;
        toff_t* subIfdOffsets = nullptr;
        const bool hasSubIfds =
            TIFFGetField(tiffFile, TIFFTAG_SUBIFD, &subIfdCount, &subIfdOffsets) != 0;
        if (hasSubIfds && subIfdCount > 0 && subIfdOffsets == nullptr) {
            errorMessage = "cannot read TIFF pyramid offsets";
            dimensions.clear();
            TIFFClose(tiffFile);
            return false;
        }
        for (uint16_t index = 0; hasSubIfds && index < subIfdCount; ++index) {
            if (!selectLevel(tiffFile, static_cast<int>(index) + 1, errorMessage)) {
                dimensions.clear();
                TIFFClose(tiffFile);
                return false;
            }
            if (!getImageMetadata(tiffFile, image, errorMessage)) {
                dimensions.clear();
                TIFFClose(tiffFile);
                return false;
            }
            dimensions.emplace_back(image.width, image.height);
        }

        TIFFClose(tiffFile);
        return true;
    }

    // Conserver l'API existante à paramètres de sortie pour les appelants externes.
    // NOLINTNEXTLINE(readability-function-size,bugprone-easily-swappable-parameters)
    bool PyramidalTiffReaderClass::readViewport(
        const cv::Point2d& origin,
        const cv::Size& viewportSize,
        double zoomPercent,
        PyramidViewportRegion& output,
        std::string& errorMessage
    ) const {
        output = {};
        errorMessage.clear();
        if (viewportSize.width <= 0 || viewportSize.height <= 0) {
            errorMessage = "viewport size must be positive";
            return false;
        }
        if (zoomPercent <= 0.0) {
            errorMessage = "zoom percentage must be positive";
            return false;
        }

        std::vector<cv::Size> dimensions;
        if (!readPyramidDimensions(dimensions, errorMessage) || dimensions.empty()) {
            return false;
        }

        const cv::Size fullSize = dimensions.front();
        const double scale = zoomPercent / 100.0;
        const double requestedRight = origin.x + viewportSize.width / scale;
        const double requestedBottom = origin.y + viewportSize.height / scale;
        if (!std::isfinite(requestedRight) || !std::isfinite(requestedBottom)) {
            errorMessage = "viewport coordinates exceed the supported range";
            return false;
        }

        const double left = std::max(0.0, origin.x);
        const double top = std::max(0.0, origin.y);
        const double right = std::min(static_cast<double>(fullSize.width), requestedRight);
        const double bottom = std::min(static_cast<double>(fullSize.height), requestedBottom);
        if (right <= left || bottom <= top) {
            errorMessage = "viewport does not intersect the TIFF image";
            return false;
        }

        int selectedLevel = 0;
        double bestDistance = std::numeric_limits<double>::infinity();
        for (int level = 0; level < static_cast<int>(dimensions.size()); ++level) {
            const cv::Size levelSize = dimensions.at(static_cast<size_t>(level));
            const double displayPixelsPerLevelPixelX =
                scale * fullSize.width / levelSize.width;
            const double displayPixelsPerLevelPixelY =
                scale * fullSize.height / levelSize.height;
            const double distance = std::max(
                std::abs(std::log(displayPixelsPerLevelPixelX)),
                std::abs(std::log(displayPixelsPerLevelPixelY)));
            if (distance < bestDistance) {
                selectedLevel = level;
                bestDistance = distance;
            }
        }

        const cv::Size levelSize = dimensions.at(static_cast<size_t>(selectedLevel));
        const double levelScaleX = static_cast<double>(levelSize.width) / fullSize.width;
        const double levelScaleY = static_cast<double>(levelSize.height) / fullSize.height;
        const int regionLeft = static_cast<int>(std::floor(left * levelScaleX));
        const int regionTop = static_cast<int>(std::floor(top * levelScaleY));
        const int regionRight = std::min(
            levelSize.width, static_cast<int>(std::ceil(right * levelScaleX)));
        const int regionBottom = std::min(
            levelSize.height, static_cast<int>(std::ceil(bottom * levelScaleY)));
        if (regionRight <= regionLeft || regionBottom <= regionTop) {
            errorMessage = "viewport maps to an empty pyramid region";
            return false;
        }

        output.level = selectedLevel;
        output.region = cv::Rect(regionLeft, regionTop,
                                 regionRight - regionLeft, regionBottom - regionTop);
        output.fullResolutionRegion = cv::Rect2d(
            regionLeft / levelScaleX, regionTop / levelScaleY,
            output.region.width / levelScaleX, output.region.height / levelScaleY);
        if (!readRegion(output.level, output.region, output.pixels, errorMessage)) {
            output = {};
            return false;
        }
        return true;
    }

    // NOLINTNEXTLINE(readability-function-size,bugprone-easily-swappable-parameters)
    bool PyramidalTiffReaderClass::readRegion(
        int level,
        const cv::Rect& region,
        cv::Mat& output,
        std::string& errorMessage,
        int* fileLevelCount
    ) const {
        errorMessage.clear();
        output.release();
        if (!validateLevel(level, errorMessage) || !validateRegion(region, errorMessage)) return false;

        // Fermé aussi si la lecture lève (allocation) : l'appelant peut rattraper l'exception et continuer.
        const std::unique_ptr<TIFF, decltype(&TIFFClose)> file(
            openTiffForReading(tiffPath, errorMessage), TIFFClose);
        if (!file) return false;
        recordFileLevelCount(file.get(), fileLevelCount);

        const ReadRequest request{level, region};
        const bool success = readOpenedRegion({tiffPath, file.get(), request, output, errorMessage});
        if (!success) output.release();
        return success;
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    bool PyramidalTiffReaderClass::readMetadata(
        std::vector<uint8_t>& iccProfile,
        double& scaleX,
        double& scaleY,
        std::string& errorMessage
    ) const {
        errorMessage.clear();
        iccProfile.clear();
        scaleX = 1.0;
        scaleY = 1.0;

        TIFF* tiffFile = IONs::openTiff(tiffPath, "r");
        if (tiffFile == nullptr) {
            errorMessage = "cannot open TIFF: " + IONs::pathToUtf8(tiffPath);
            return false;
        }

        // Pas besoin de faire de vérification d'erreur ici, car ces champs sont optionnels et peuvent ne pas exister.
        extractResolution(tiffFile, scaleX, scaleY);
        extractIccProfile(tiffFile, iccProfile);

        TIFFClose(tiffFile);
        
        return true; // On renvoie true même si ICC/Echelle sont absents, car ils sont optionnels
    }

    void PyramidalTiffReaderClass::extractResolution(TIFF* tiffFile, double& scaleX, double& scaleY) const {
        // Récupération de l'échelle
        // LibTIFF utilise généralement des floats pour la résolution
        float resX = 1.0f;
        float resY = 1.0f;
        if (TIFFGetField(tiffFile, TIFFTAG_XRESOLUTION, &resX)) {
            scaleX = static_cast<double>(resX);
        }
        if (TIFFGetField(tiffFile, TIFFTAG_YRESOLUTION, &resY)) {
            scaleY = static_cast<double>(resY);
        }
    }

    void PyramidalTiffReaderClass::extractIccProfile(TIFF* tiffFile, std::vector<uint8_t>& iccProfile) const {
        // Récupération du profil ICC
        uint32_t iccSize = 0;
        void* iccBuffer = nullptr;
        if (TIFFGetField(tiffFile, TIFFTAG_ICCPROFILE, &iccSize, &iccBuffer) && iccSize > 0 && iccBuffer != nullptr) {
            iccProfile.resize(iccSize);
            std::memcpy(iccProfile.data(), iccBuffer, iccSize);
        }
    }
    bool PyramidalTiffReaderClass::readHeader(
        TileHeader& header,
        std::string& errorMessage) const {
        header = {};
        errorMessage.clear();

        const std::unique_ptr<TIFF, decltype(&TIFFClose)> file(
            openTiffForReading(tiffPath, errorMessage), TIFFClose);
        if (!file)
            return false;

        // Orientations 5 à 8 : la pyramide est lue par libtiff sans conversion de couleur (pyramid_cache.cpp).
        // Les orientations 1 à 4 passent par OpenCV, qui accepte les mêmes fichiers que l'import de base.
        std::uint16_t orientation = ORIENTATION_TOPLEFT;
        TIFFGetFieldDefaulted(file.get(), TIFFTAG_ORIENTATION, &orientation);
        const bool decodedByLibtiff = orientation >= ORIENTATION_LEFTTOP;

        ImageMetadata metadata;
        if (!getImageMetadata(file.get(), metadata, errorMessage) ||
            !validateImportPhotometric(file.get(), metadata.type, errorMessage, decodedByLibtiff))
            return false;
        TileHeader decodedHeader{
            metadata.width, metadata.height, metadata.type
        };
        if (!applyImportOrientation(file.get(), decodedHeader, errorMessage))
            return false;

        header = decodedHeader;
        return true;
    }

    struct PyramidalTiffSessionClass::Implementation {
        std::filesystem::path tiffPath;
        std::unique_ptr<TIFF, decltype(&TIFFClose)> tiffFile{nullptr, &TIFFClose};
        int currentLevel = -1;
        ImageMetadata currentImage;
        bool currentTiled = false;
        TileMetadata currentTile;
        std::vector<std::uint8_t> tileBuffer;

        void resetLevelCache() {
            currentLevel = -1;
            currentImage = {};
            currentTiled = false;
            currentTile = {};
        }

        bool ensureLevelSelected(int level, std::string& errorMessage) {
            if (currentLevel == level) return true;
            resetLevelCache();
            if (!selectLevel(tiffFile.get(), level, errorMessage) ||
                !getImageMetadata(tiffFile.get(), currentImage, errorMessage)) {
                return false;
            }
            currentTiled = TIFFIsTiled(tiffFile.get()) != 0;
            if (currentTiled) {
                if (!getTileMetadata(tiffFile.get(), currentImage.type, currentTile, errorMessage)) {
                    return false;
                }
                tileBuffer.resize(static_cast<size_t>(currentTile.size));
            }
            currentLevel = level;
            return true;
        }
    };

    PyramidalTiffSessionClass::PyramidalTiffSessionClass(std::filesystem::path path)
        : implementation(std::make_unique<Implementation>()) {
        implementation->tiffPath = std::move(path);
    }

    PyramidalTiffSessionClass::~PyramidalTiffSessionClass() = default;
    PyramidalTiffSessionClass::PyramidalTiffSessionClass(PyramidalTiffSessionClass&&) noexcept = default;
    PyramidalTiffSessionClass& PyramidalTiffSessionClass::operator=(PyramidalTiffSessionClass&&) noexcept = default;

    bool PyramidalTiffSessionClass::open(std::string& errorMessage) {
        errorMessage.clear();
        if (!implementation) {
            errorMessage = "TIFF session has been moved from";
            return false;
        }
        if (implementation->tiffFile) return true;
        TIFF* handle = openTiffForReading(implementation->tiffPath, errorMessage);
        if (handle == nullptr) return false;
        implementation->tiffFile.reset(handle);
        implementation->resetLevelCache();
        return true;
    }

    void PyramidalTiffSessionClass::close() {
        if (!implementation) return;
        implementation->tiffFile.reset();
        implementation->resetLevelCache();
    }

    bool PyramidalTiffSessionClass::isOpen() const {
        return implementation && implementation->tiffFile != nullptr;
    }

    bool PyramidalTiffSessionClass::readRegion(
        int level,
        const cv::Rect& region,
        cv::Mat& output,
        std::string& errorMessage
    ) {
        errorMessage.clear();
        output.release();
        if (!validateLevel(level, errorMessage) || !validateRegion(region, errorMessage)) return false;
        if (!open(errorMessage)) return false;
        if (!implementation->ensureLevelSelected(level, errorMessage)) return false;

        const ImageMetadata& image = implementation->currentImage;
        if (region.x > image.width - region.width || region.y > image.height - region.height) {
            errorMessage = "region is outside the requested pyramid level";
            return false;
        }

        output.create(region.height, region.width, image.type);
        bool success = false;
        if (implementation->currentTiled) {
            RegionReadContext context{
                implementation->tiffFile.get(), region, implementation->currentTile, output,
                implementation->tileBuffer, errorMessage};
            success = readTiles(context);
        } else {
            const ReadRequest request{level, region};
            success = readStripRegion(
                {implementation->tiffPath, implementation->tiffFile.get(), request, output, errorMessage}, image);
        }
        if (!success) output.release();
        return success;
    }

    // NOLINTNEXTLINE(readability-function-size) -- Lecture du répertoire de base et de tous les SubIFD de la pyramide.
    bool PyramidalTiffSessionClass::readPyramidDimensions(
        std::vector<cv::Size>& dimensions,
        std::string& errorMessage
    ) {
        errorMessage.clear();
        dimensions.clear();
        if (!open(errorMessage)) return false;

        TIFF* handle = implementation->tiffFile.get();
        implementation->resetLevelCache();
        if (!TIFFSetDirectory(handle, 0)) {
            errorMessage = "cannot select TIFF base directory";
            return false;
        }

        ImageMetadata image;
        if (!getImageMetadata(handle, image, errorMessage)) return false;
        dimensions.emplace_back(image.width, image.height);

        uint16_t subIfdCount = 0;
        toff_t* subIfdOffsets = nullptr;
        const bool hasSubIfds = TIFFGetField(handle, TIFFTAG_SUBIFD, &subIfdCount, &subIfdOffsets) != 0;
        if (hasSubIfds && subIfdCount > 0 && subIfdOffsets == nullptr) {
            errorMessage = "cannot read TIFF pyramid offsets";
            dimensions.clear();
            return false;
        }
        for (uint16_t index = 0; hasSubIfds && index < subIfdCount; ++index) {
            if (!selectLevel(handle, static_cast<int>(index) + 1, errorMessage) ||
                !getImageMetadata(handle, image, errorMessage)) {
                dimensions.clear();
                return false;
            }
            dimensions.emplace_back(image.width, image.height);
        }
        return true;
    }
}
