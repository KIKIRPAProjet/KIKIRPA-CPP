// src/backend/core/io/tiled_tiff_writer.cpp
#include "core/io/tiled_tiff_writer.h"

#include "core/data/tile.h"
#include "core/io/file_replacement.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"

#include <opencv2/core.hpp>
#include <opencv2/core/cvdef.h>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>
#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace IONs {

    namespace FsNs = std::filesystem;

    namespace {

        constexpr int BITS_PER_BYTE = 8;
        constexpr int MAXIMUM_PYRAMID_LEVELS = 32;
        constexpr int MAXIMUM_OVERVIEW_SIDE = 1024;
        constexpr int EXPORT_PERCENT_SCALE = 100;
        constexpr int EXPORT_BLOCK_PERCENT_LIMIT = 99;
        constexpr double MASK_8_TO_16_BIT_MULTIPLIER = 257.0;
        constexpr double MAX_16_BIT_CHANNEL_VALUE = 65535.0;
        // Estimation prudente de la taille du fichier, pour choisir BigTIFF avant d'écrire : la compression peut
        // ne rien gagner sur une image bruitée, chaque bloc a ses entrées dans les tables d'offsets, plus une
        // marge pour l'en-tête. Le Deflate avec prédicteur mesure 0,83 sur de vraies tuiles : la marge de 1,5 est
        // large, mais la surévaluer ne coûte rien (elle ne sert qu'à choisir BigTIFF), alors que la sous-évaluer
        // casserait l'écriture à 4 Gio.
        constexpr long double WORST_CASE_COMPRESSION_RATIO = 1.5L;
        constexpr long double BYTES_PER_BLOCK_ENTRY = 256.0L;
        constexpr long double HEADER_MARGIN_BYTES = 1024.0L * 1024.0L;

        // Nombre de blocs nécessaires, y compris les blocs partiels des bords.
        std::uint64_t exportBlockCount(const cv::Size& size) {
            const auto blockSize =
                static_cast<std::uint64_t>(DataNs::BLOCK_SIZE);

            const auto blocksX =
                (static_cast<std::uint64_t>(size.width) + blockSize - 1)
                / blockSize;

            const auto blocksY =
                (static_cast<std::uint64_t>(size.height) + blockSize - 1)
                / blockSize;

            return blocksX * blocksY;
        }

        // Avec une pyramide, le niveau de base est d'abord écrit dans
        // un fichier temporaire, puis copié dans le fichier définitif.
        std::uint64_t totalExportBlockCount(
            const std::vector<cv::Size>& dimensions) {
            std::uint64_t total = 0;

            for (const cv::Size& size : dimensions)
                total += exportBlockCount(size);

            if (dimensions.size() > 1)
                total += exportBlockCount(dimensions.front());

            return total;
        }

        struct TiffExportProgressTracker {
            TiffExportProgress callback;
            std::uint64_t totalBlocks = 0;
            std::uint64_t completedBlocks = 0;
            int lastPercentage = -1;
            TiffExportPhase lastPhase = TiffExportPhase::BaseImage;

            void advance(TiffExportPhase phase) {
                if (!callback || totalBlocks == 0)
                    return;

                ++completedBlocks;

                const int percentage = std::min(
                    EXPORT_BLOCK_PERCENT_LIMIT,
                    static_cast<int>(
                        completedBlocks * EXPORT_PERCENT_SCALE / totalBlocks));

                if (percentage == lastPercentage && phase == lastPhase)
                    return;

                lastPercentage = percentage;
                lastPhase = phase;
                callback(percentage, phase);
            }
        };

        bool isSupportedType(int imageType) {
            const int depth = CV_MAT_DEPTH(imageType);
            const int channelCount = CV_MAT_CN(imageType);
            return (depth == CV_8U || depth == CV_16U) &&
                   (channelCount == 1 || channelCount == 3 || channelCount == 4);
        }

        // Nombre de blocs nécessaires pour couvrir `length` pixels (le dernier peut être incomplet).
        int blockCountAlong(int length) { return 1 + (length - 1) / DataNs::BLOCK_SIZE; }

        // Un TIFF classique est limité à 4 Gio (offsets sur 32 bits).
        bool shouldUseBigTiff(cv::Size imageSize, int levelCount, TiffCompression compression,
                              std::size_t bytesPerPixel) {
            const long double compressionRatio = compression == TiffCompression::None
                                                     ? 1.0L
                                                     : WORST_CASE_COMPRESSION_RATIO;
            long double estimatedFileSize = 0.0L;
            for (int level = 0; level < levelCount; ++level) {
                const long double blockCount =
                    static_cast<long double>(blockCountAlong(imageSize.width)) * blockCountAlong(imageSize.height);
                const long double paddedTileBytes = blockCount * DataNs::BLOCK_SIZE * DataNs::BLOCK_SIZE *
                                                     static_cast<long double>(bytesPerPixel);
                estimatedFileSize += paddedTileBytes * compressionRatio +
                                      blockCount * BYTES_PER_BLOCK_ENTRY + HEADER_MARGIN_BYTES;
                imageSize = {imageSize.width / 2 + imageSize.width % 2,
                             imageSize.height / 2 + imageSize.height % 2};
            }
            return estimatedFileSize >= std::numeric_limits<std::uint32_t>::max();
        }

        // Dimensions, canaux, bits par canal, origine en haut à gauche, canaux entrelacés (RGBRGB), modèle
        // colorimétrique, compression sélectionnée avec prédicteur horizontal (posé après la compression : c'est un
        // champ du codec) et taille des blocs.
        bool configureTiff(TIFF* tiffFile, cv::Size imageSize, int imageType, const TiledTiffOptions& options,  // NOLINT(readability-function-size)
                           std::string& errorMessage) {
            const auto channelCount = static_cast<std::uint16_t>(CV_MAT_CN(imageType));
            const auto bitsPerSample = static_cast<std::uint16_t>(CV_ELEM_SIZE1(imageType) * BITS_PER_BYTE);
            const std::uint16_t photometric = channelCount == 1 ? PHOTOMETRIC_MINISBLACK : PHOTOMETRIC_RGB;
            const auto blockSize = static_cast<std::uint32_t>(DataNs::BLOCK_SIZE);
            std::uint16_t compression = COMPRESSION_ADOBE_DEFLATE;
            switch (options.compression) {
                case TiffCompression::None: compression = COMPRESSION_NONE; break;
                case TiffCompression::Lzw: compression = COMPRESSION_LZW; break;
                case TiffCompression::Deflate: compression = COMPRESSION_ADOBE_DEFLATE; break;
#ifdef COMPRESSION_ZSTD
                case TiffCompression::Zstd: compression = COMPRESSION_ZSTD; break;
#else
                case TiffCompression::Zstd:
                    errorMessage = "this libtiff build does not support ZSTD compression";
                    return false;
#endif
            }
            if (!TIFFSetField(tiffFile, TIFFTAG_IMAGEWIDTH, static_cast<std::uint32_t>(imageSize.width)) ||
                !TIFFSetField(tiffFile, TIFFTAG_IMAGELENGTH, static_cast<std::uint32_t>(imageSize.height)) ||
                !TIFFSetField(tiffFile, TIFFTAG_SAMPLESPERPIXEL, channelCount) ||
                !TIFFSetField(tiffFile, TIFFTAG_BITSPERSAMPLE, bitsPerSample) ||
                !TIFFSetField(tiffFile, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT) ||
                !TIFFSetField(tiffFile, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT) ||
                !TIFFSetField(tiffFile, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG) ||
                !TIFFSetField(tiffFile, TIFFTAG_PHOTOMETRIC, photometric) ||
                !TIFFSetField(tiffFile, TIFFTAG_COMPRESSION, compression) ||
                !TIFFSetField(tiffFile, TIFFTAG_TILEWIDTH, blockSize) ||
                !TIFFSetField(tiffFile, TIFFTAG_TILELENGTH, blockSize)) {
                errorMessage = "cannot configure TIFF image";
                return false;
            }
            if (channelCount == 4) {
                const std::uint16_t alpha = EXTRASAMPLE_UNASSALPHA;
                if (!TIFFSetField(tiffFile, TIFFTAG_EXTRASAMPLES, 1, &alpha)) {
                    errorMessage = "cannot configure TIFF alpha channel";
                    return false;
                }
            }
            if (compression != COMPRESSION_NONE &&
                (compression == COMPRESSION_LZW || compression == COMPRESSION_ADOBE_DEFLATE
#ifdef COMPRESSION_ZSTD
                 || compression == COMPRESSION_ZSTD
#endif
                ) && !TIFFSetField(tiffFile, TIFFTAG_PREDICTOR, PREDICTOR_HORIZONTAL)) {
                errorMessage = "cannot configure TIFF horizontal predictor";
                return false;
            }
            const auto setTextTag = [tiffFile](ttag_t tag, const std::string& value) {
                return value.empty() || TIFFSetField(tiffFile, tag, value.c_str()) != 0;
            };
            if (!setTextTag(TIFFTAG_IMAGEDESCRIPTION, options.imageDescription) ||
                !setTextTag(TIFFTAG_DATETIME, options.dateTime) || !setTextTag(TIFFTAG_ARTIST, options.artist) ||
                !setTextTag(TIFFTAG_COPYRIGHT, options.copyright) || !setTextTag(TIFFTAG_MAKE, options.cameraMake) ||
                !setTextTag(TIFFTAG_MODEL, options.cameraModel)) {
                errorMessage = "cannot configure TIFF descriptive metadata";
                return false;
            }
            return true;
        }

        // Embarque le profil ICC, s'il y en a un.
        bool embedIccProfile(TIFF* tiffFile, const std::vector<std::uint8_t>& iccProfile, std::string& errorMessage) {
            if (iccProfile.empty()) return true;
            if (!TIFFSetField(tiffFile, TIFFTAG_ICCPROFILE, static_cast<std::uint32_t>(iccProfile.size()),
                              iccProfile.data())) {
                errorMessage = "cannot configure TIFF ICC profile";
                return false;
            }
            return true;
        }

        bool embedResolution(TIFF* file, const TiffResolution& resolution, std::string& error) {
            if (resolution.horizontal == 0.0 && resolution.vertical == 0.0) return true;
            if (!std::isfinite(resolution.horizontal) || !std::isfinite(resolution.vertical) ||
                resolution.horizontal <= 0.0 || resolution.vertical <= 0.0) {
                error = "invalid TIFF physical resolution";
                return false;
            }
            if (TIFFSetField(file, TIFFTAG_XRESOLUTION, resolution.horizontal) &&
                TIFFSetField(file, TIFFTAG_YRESOLUTION, resolution.vertical) &&
                TIFFSetField(file, TIFFTAG_RESOLUTIONUNIT, resolution.unit)) return true;
            error = "cannot configure TIFF resolution";
            return false;
        }

        bool validateImageFormat(cv::Size imageSize, int imageType, std::string& errorMessage) {
            if (imageSize.width <= 0 || imageSize.height <= 0) {
                errorMessage = "TIFF image size must be positive";
                return false;
            }
            if (!isSupportedType(imageType)) {
                errorMessage = "only CV_8U/CV_16U images with 1, 3, or 4 channels are supported";
                return false;
            }
            return true;
        }

        bool createParentDirectory(const FsNs::path& outputPath, std::string& errorMessage) {
            const FsNs::path parentDirectory = outputPath.parent_path();
            if (parentDirectory.empty()) return true;
            std::error_code directoryError;
            FsNs::create_directories(parentDirectory, directoryError);
            if (!directoryError) return true;
            errorMessage = "cannot create directory '" + IONs::pathToUtf8(parentDirectory) + "': " + directoryError.message();
            return false;
        }

    }

    namespace {

        bool copyBlocks(const PyramidalTiffReaderClass& reader, TiledTiffWriterClass& writer,
                        const cv::Rect& region, std::string& errorMessage) {
            for (int top = 0; top < region.height; top += DataNs::BLOCK_SIZE) {
                for (int left = 0; left < region.width; left += DataNs::BLOCK_SIZE) {
                    const cv::Rect blockInRegion(left, top, std::min(DataNs::BLOCK_SIZE, region.width - left),
                                                std::min(DataNs::BLOCK_SIZE, region.height - top));
                    cv::Mat block;
                    if (!reader.readRegion(0, blockInRegion + region.tl(), block, errorMessage) ||
                        !writer.writeBlock(blockInRegion.tl(), block, errorMessage)) return false;
                }
            }
            return writer.close(errorMessage);
        }

    }

    TiffResolution readTiffResolution(const FsNs::path& path) {
        const std::unique_ptr<TIFF, decltype(&TIFFClose)> file(IONs::openTiff(path, "r"), &TIFFClose);
        if (!file) return {};
        float horizontal = 0.0F, vertical = 0.0F;
        TiffResolution resolution;
        if (!TIFFGetField(file.get(), TIFFTAG_XRESOLUTION, &horizontal) ||
            !TIFFGetField(file.get(), TIFFTAG_YRESOLUTION, &vertical) ||
            !std::isfinite(horizontal) || !std::isfinite(vertical) || horizontal <= 0.0F || vertical <= 0.0F) return {};
        TIFFGetFieldDefaulted(file.get(), TIFFTAG_RESOLUTIONUNIT, &resolution.unit);
        TIFFGetFieldDefaulted(file.get(), TIFFTAG_ORIENTATION, &resolution.orientation);
        resolution.horizontal = horizontal;
        resolution.vertical = vertical;
        return resolution;
    }

    TiffResolution readDecodedTiffResolution(const FsNs::path& path) {
        auto resolution = readTiffResolution(path);
        if (resolution.orientation >= ORIENTATION_LEFTTOP && resolution.orientation <= ORIENTATION_LEFTBOT)
            std::swap(resolution.horizontal, resolution.vertical);
        resolution.orientation = ORIENTATION_TOPLEFT;
        return resolution;
    }

    TiledTiffWriterClass::~TiledTiffWriterClass() { abandon(); }

    bool TiledTiffWriterClass::open(const FsNs::path& outputPath, cv::Size imageSize, int imageType,  // NOLINT(readability-function-size)
                                    std::string& errorMessage) {
        if (tiffFile) {
            errorMessage = "TIFF writer is already open";
            return false;
        }
        if (!validateImageFormat(imageSize, imageType, errorMessage) ||
            !createParentDirectory(outputPath, errorMessage))
            return false;
        if (options.pyramidLevelCount < 1 || options.pyramidLevelCount > MAXIMUM_PYRAMID_LEVELS) {
            errorMessage = "pyramid level count must be between 1 and 32";
            return false;
        }

        bigTiff = shouldUseBigTiff(imageSize, options.pyramidLevelCount, options.compression,
                                   CV_ELEM_SIZE(imageType));
        temporaryPath = makeTemporaryPath(outputPath);
        tiffFile.reset(IONs::openTiff(temporaryPath, bigTiff ? "w8" : "w"));
        if (!tiffFile) {
            errorMessage = "cannot open output TIFF '" + IONs::pathToUtf8(temporaryPath) + "'";
            abandon();
            return false;
        }
        if (!configureTiff(tiffFile.get(), imageSize, imageType, options, errorMessage) ||
            !embedIccProfile(tiffFile.get(), options.iccProfile, errorMessage) ||
            !embedResolution(tiffFile.get(), options.resolution, errorMessage)) {
            abandon();
            return false;
        }
        if (options.pyramidLevelCount > 1) {
            subIfdOffsets.assign(static_cast<std::size_t>(options.pyramidLevelCount - 1), 0);
            if (!TIFFSetField(tiffFile.get(), TIFFTAG_SUBIFD, static_cast<std::uint16_t>(subIfdOffsets.size()),
                              subIfdOffsets.data())) {
                errorMessage = "cannot configure TIFF pyramid directories";
                abandon();
                return false;
            }
        } else {
            subIfdOffsets.clear();
        }
        destinationPath = outputPath;
        baseImageSize = imageSize;
        canvasSize = imageSize;
        pixelType = imageType;
        columnCount = blockCountAlong(canvasSize.width);
        tileBuffer = cv::Mat::zeros(DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE, pixelType);
        writtenBlocks.assign(static_cast<std::size_t>(columnCount) * blockCountAlong(canvasSize.height), false);
        subDirectoriesRemaining = options.pyramidLevelCount - 1;
        return true;
    }

    bool TiledTiffWriterClass::finishCurrentDirectory(std::string& errorMessage) {
        const auto missingBlockCount = std::count(writtenBlocks.begin(), writtenBlocks.end(), false);
        if (missingBlockCount > 0) {
            errorMessage = std::to_string(missingBlockCount) + " block(s) of the grid were not written";
            return false;
        }
        if (!TIFFWriteDirectory(tiffFile.get())) {
            errorMessage = "cannot finalize TIFF directory";
            return false;
        }
        writtenBlocks.clear();
        return true;
    }

    bool TiledTiffWriterClass::configureDirectory(cv::Size imageSize, int imageType, std::string& errorMessage) {
        if (!validateImageFormat(imageSize, imageType, errorMessage)) return false;
        TiffResolution overviewResolution = options.resolution;
        overviewResolution.horizontal *= static_cast<double>(imageSize.width) / baseImageSize.width;
        overviewResolution.vertical *= static_cast<double>(imageSize.height) / baseImageSize.height;
        if (!configureTiff(tiffFile.get(), imageSize, imageType, options, errorMessage) ||
            !embedIccProfile(tiffFile.get(), options.iccProfile, errorMessage) ||
            !embedResolution(tiffFile.get(), overviewResolution, errorMessage)) {
            return false;
        }
        if (!TIFFSetField(tiffFile.get(), TIFFTAG_SUBFILETYPE, FILETYPE_REDUCEDIMAGE)) {
            errorMessage = "cannot mark TIFF overview as a reduced-resolution image";
            return false;
        }
        canvasSize = imageSize;
        pixelType = imageType;
        columnCount = blockCountAlong(canvasSize.width);
        tileBuffer = cv::Mat::zeros(DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE, pixelType);
        writtenBlocks.assign(static_cast<std::size_t>(columnCount) * blockCountAlong(canvasSize.height), false);
        return true;
    }

    bool TiledTiffWriterClass::nextDirectory(cv::Size imageSize, int imageType, std::string& errorMessage) {
        if (!tiffFile) {
            errorMessage = "TIFF writer is not open";
            return false;
        }
        if (subDirectoriesRemaining <= 0) {
            errorMessage = "the configured TIFF pyramid has no more subdirectories";
            abandon();
            return false;
        }
        if (!finishCurrentDirectory(errorMessage)) {
            abandon();
            return false;
        }
        --subDirectoriesRemaining;
        if (!configureDirectory(imageSize, imageType, errorMessage)) {
            abandon();
            return false;
        }
        return true;
    }

    bool TiledTiffWriterClass::validateBlock(cv::Point blockOrigin, const cv::Mat& block,
                                             std::string& errorMessage) const {
        if (blockOrigin.x < 0 || blockOrigin.y < 0 || blockOrigin.x >= canvasSize.width ||
            blockOrigin.y >= canvasSize.height || blockOrigin.x % DataNs::BLOCK_SIZE != 0 ||
            blockOrigin.y % DataNs::BLOCK_SIZE != 0) {
            errorMessage = "block origin must lie inside the image and be aligned to the block grid";
            return false;
        }
        const cv::Size expectedSize{std::min(DataNs::BLOCK_SIZE, canvasSize.width - blockOrigin.x),
                                    std::min(DataNs::BLOCK_SIZE, canvasSize.height - blockOrigin.y)};
        if (block.dims != 2 || block.type() != pixelType || block.size() != expectedSize) {
            errorMessage = "block has an unexpected type or size";
            return false;
        }
        if (writtenBlocks[blockIndex(blockOrigin)]) {
            errorMessage = "block at (" + std::to_string(blockOrigin.x) + ", " + std::to_string(blockOrigin.y) +
                           ") was already written";
            return false;
        }
        return true;
    }

    std::size_t TiledTiffWriterClass::blockIndex(cv::Point blockOrigin) const {
        return static_cast<std::size_t>(blockOrigin.y / DataNs::BLOCK_SIZE) * columnCount +
               static_cast<std::size_t>(blockOrigin.x / DataNs::BLOCK_SIZE);
    }

    bool TiledTiffWriterClass::writeBlock(cv::Point blockOrigin, const cv::Mat& block, std::string& errorMessage) {
        if (!tiffFile) {
            errorMessage = "TIFF writer is not open";
            return false;
        }
        if (!validateBlock(blockOrigin, block, errorMessage)) return false;
        // Les blocs de bord sont complétés par du noir : TIFF n'enregistre que des blocs entiers.
        if (block.size() != tileBuffer.size()) tileBuffer.setTo(cv::Scalar::all(0));
        block.copyTo(tileBuffer(cv::Rect{0, 0, block.cols, block.rows}));
        const ttile_t tileIndex = TIFFComputeTile(tiffFile.get(), static_cast<std::uint32_t>(blockOrigin.x),
                                                  static_cast<std::uint32_t>(blockOrigin.y), 0, 0);
        const auto tileBytes = static_cast<tmsize_t>(tileBuffer.total()) * static_cast<tmsize_t>(tileBuffer.elemSize());
        if (TIFFWriteEncodedTile(tiffFile.get(), tileIndex, tileBuffer.data, tileBytes) == -1) {
            errorMessage = "cannot write TIFF tile";
            return false;
        }
        writtenBlocks[blockIndex(blockOrigin)] = true;
        return true;
    }

    bool TiledTiffWriterClass::close(std::string& errorMessage) {
        if (!tiffFile) {
            errorMessage = "TIFF writer is not open";
            return false;
        }
        if (subDirectoriesRemaining != 0) {
            errorMessage = "not all configured TIFF pyramid levels were written";
            abandon();
            return false;
        }
        if (!finishCurrentDirectory(errorMessage)) {
            abandon();
            return false;
        }
        tiffFile.reset();   // fermé avant le renommage : Windows ne renomme pas un fichier ouvert
        const bool published = options.replaceExisting
            ? replaceFile(temporaryPath, destinationPath, errorMessage)
            : renameWithoutReplacing(temporaryPath, destinationPath, errorMessage);
        if (!published) {
            abandon();
            return false;
        }
        temporaryPath.clear();
        writtenBlocks.clear();
        return true;
    }

    void TiledTiffWriterClass::abandon() {
        tiffFile.reset();
        writtenBlocks.clear();
        subDirectoriesRemaining = 0;
        if (temporaryPath.empty()) return;
        std::error_code ignoredError;   // rien à faire de plus si le temporaire ne peut pas être supprimé
        FsNs::remove(temporaryPath, ignoredError);
        temporaryPath.clear();
    }

    // Parcours de la grille de blocs de la destination ; le dernier bloc d'une ligne ou d'une colonne est
    // incomplet, et writeBlock l'accepte tel quel.
    bool copyRegionToTiledTiff(const FsNs::path& sourcePath, cv::Rect region, const FsNs::path& destinationPath,  // NOLINT(readability-function-size)
                               std::string& errorMessage, const TiledTiffOptions& options) {
        errorMessage.clear();
        if (region.width <= 0 || region.height <= 0 || region.x < 0 || region.y < 0) {
            errorMessage = "region to copy must be non-empty and inside the image";
            return false;
        }
        const PyramidalTiffReaderClass reader(sourcePath);
        // Un pixel suffit pour connaître le type à donner au writer, sans charger quoi que ce soit.
        cv::Mat firstPixel;
        if (!reader.readRegion(0, cv::Rect(region.x, region.y, 1, 1), firstPixel, errorMessage)) return false;

        std::vector<std::uint8_t> iccProfile;
        double scaleX = 1.0;
        double scaleY = 1.0;
        if (!reader.readMetadata(iccProfile, scaleX, scaleY, errorMessage)) return false;

        TiledTiffWriterClass writer;
        TiledTiffOptions outputOptions = options;
        if (outputOptions.iccProfile.empty()) outputOptions.iccProfile = std::move(iccProfile);
        if (outputOptions.resolution.horizontal == 0.0 && outputOptions.resolution.vertical == 0.0)
            outputOptions.resolution = readTiffResolution(sourcePath);
        writer.setOptions(std::move(outputOptions));
        if (!writer.open(destinationPath, region.size(), firstPixel.type(), errorMessage)) return false;
        return copyBlocks(reader, writer, region, errorMessage);
    }

    bool createPyramidalTiledTiffFromTiff(const FsNs::path& sourcePath, const FsNs::path& maskPath,  // NOLINT(readability-function-size,bugprone-easily-swappable-parameters)
                                          const FsNs::path& destinationPath, bool includeAlpha,
                                          bool includePyramid, const TiledTiffOptions& requestedOptions,
                                          std::string& errorMessage, const cv::Rect& requestedRegion,
                                          bool* outputIsBigTiff) {
        errorMessage.clear();
        const PyramidalTiffReaderClass sourceReader(sourcePath);
        int width = 0;
        int height = 0;
        if (!sourceReader.getLevelDimensions(0, width, height, errorMessage)) return false;
        const cv::Rect fullCanvas(0, 0, width, height);
        const cv::Rect region = requestedRegion.empty() ? fullCanvas : requestedRegion;
        if (region.x < 0 || region.y < 0 || region.width <= 0 || region.height <= 0 ||
            (region & fullCanvas) != region) {
            errorMessage = "export region must be non-empty and inside the mosaic";
            return false;
        }
        const cv::Size fullSize = region.size();

        TiledTiffOptions options = requestedOptions;
        double scaleX = 1.0;
        double scaleY = 1.0;
        if (!sourceReader.readMetadata(options.iccProfile, scaleX, scaleY, errorMessage)) return false;
        if (options.resolution.horizontal == 0.0 && options.resolution.vertical == 0.0)
            options.resolution = readTiffResolution(sourcePath);
        TIFF* sourceTiff = openTiff(sourcePath, "r");
        if (sourceTiff) {
            const auto readTextTag = [sourceTiff](ttag_t tag, std::string& value) {
                char* text = nullptr;
                if (TIFFGetField(sourceTiff, tag, &text) && text) value = text;
            };
            readTextTag(TIFFTAG_IMAGEDESCRIPTION, options.imageDescription);
            readTextTag(TIFFTAG_DATETIME, options.dateTime);
            readTextTag(TIFFTAG_ARTIST, options.artist);
            readTextTag(TIFFTAG_COPYRIGHT, options.copyright);
            readTextTag(TIFFTAG_MAKE, options.cameraMake);
            readTextTag(TIFFTAG_MODEL, options.cameraModel);
            TIFFClose(sourceTiff);
        }

        PyramidalTiffReaderClass maskReader(maskPath);
        if (includeAlpha) {
            int maskWidth = 0;
            int maskHeight = 0;
            cv::Mat sample;
            if (maskPath.empty() || !maskReader.getLevelDimensions(0, maskWidth, maskHeight, errorMessage) ||
                maskWidth != width || maskHeight != height ||
                !maskReader.readRegion(0, cv::Rect(region.x, region.y, 1, 1), sample, errorMessage) ||
                sample.type() != CV_8UC1) {
                if (errorMessage.empty()) errorMessage = "alpha mask must be an 8-bit single-channel image matching the mosaic";
                return false;
            }
        }

        std::vector<cv::Size> dimensions{fullSize};
        while (includePyramid && std::max(dimensions.back().width, dimensions.back().height) > MAXIMUM_OVERVIEW_SIDE) {
            dimensions.emplace_back((dimensions.back().width + 1) / 2, (dimensions.back().height + 1) / 2);
        }
        options.pyramidLevelCount = static_cast<int>(dimensions.size());
        TiffExportProgressTracker exportProgress;
        exportProgress.callback = options.progress;
        exportProgress.totalBlocks = totalExportBlockCount(dimensions);

        struct TemporaryFiles {
            std::vector<FsNs::path> paths;
            ~TemporaryFiles() {
                std::error_code ignored;
                for (const FsNs::path& path : paths) FsNs::remove(path, ignored);
            }
        } temporaryFiles;

        TiledTiffOptions stageOptions = options;
        stageOptions.pyramidLevelCount = 1;
        const int baseType = includeAlpha ? CV_16UC4 : CV_16UC3;
        const auto writeBaseLevel = [&](TiledTiffWriterClass& writer) {
            for (int top = 0; top < fullSize.height; top += DataNs::BLOCK_SIZE) {
                for (int left = 0; left < fullSize.width; left += DataNs::BLOCK_SIZE) {
                    const cv::Rect blockRect(left, top, std::min(DataNs::BLOCK_SIZE, fullSize.width - left),
                                             std::min(DataNs::BLOCK_SIZE, fullSize.height - top));
                    cv::Mat pixels;
                    if (!sourceReader.readRegion(0, blockRect + region.tl(), pixels, errorMessage)) return false;
                    if (includeAlpha) {
                        cv::Mat mask;
                        if (!maskReader.readRegion(0, blockRect + region.tl(), mask, errorMessage)) return false;
                        cv::Mat alpha;
                        mask.convertTo(alpha, CV_16U, MASK_8_TO_16_BIT_MULTIPLIER);
                        std::vector<cv::Mat> channels;
                        cv::split(pixels, channels);
                        channels.push_back(std::move(alpha));
                        cv::merge(channels, pixels);
                    }
                    if (!writer.writeBlock(blockRect.tl(), pixels, errorMessage)) return false;
                    exportProgress.advance(TiffExportPhase::BaseImage);
                }
            }
            return true;
        };

        if (dimensions.size() == 1) {
            TiledTiffWriterClass outputWriter;
            outputWriter.setOptions(options);
            if (!outputWriter.open(destinationPath, fullSize, baseType, errorMessage)) return false;
            if (outputIsBigTiff) *outputIsBigTiff = outputWriter.isBigTiff();
            return writeBaseLevel(outputWriter) && outputWriter.close(errorMessage);
        }

        const FsNs::path basePath = makeTemporaryPath(destinationPath);
        temporaryFiles.paths.push_back(basePath);
        TiledTiffWriterClass baseWriter;
        baseWriter.setOptions(stageOptions);
        if (!baseWriter.open(basePath, fullSize, baseType, errorMessage) || !writeBaseLevel(baseWriter) ||
            !baseWriter.close(errorMessage)) return false;

        TiledTiffWriterClass outputWriter;
        outputWriter.setOptions(options);
        if (!outputWriter.open(destinationPath, fullSize, baseType, errorMessage)) return false;
        if (outputIsBigTiff) *outputIsBigTiff = outputWriter.isBigTiff();
        const PyramidalTiffReaderClass baseReader(basePath);
        for (int top = 0; top < fullSize.height; top += DataNs::BLOCK_SIZE) {
            for (int left = 0; left < fullSize.width; left += DataNs::BLOCK_SIZE) {
                const cv::Rect blockRect(left, top, std::min(DataNs::BLOCK_SIZE, fullSize.width - left),
                                         std::min(DataNs::BLOCK_SIZE, fullSize.height - top));
                cv::Mat block;
                if (!baseReader.readRegion(0, blockRect, block, errorMessage) ||
                    !outputWriter.writeBlock(blockRect.tl(), block, errorMessage))
                    return false;

                exportProgress.advance(TiffExportPhase::BaseImage);
            }
        }

        FsNs::path previousPath = basePath;
        for (std::size_t level = 1; level < dimensions.size(); ++level) {
            const cv::Size levelSize = dimensions[level];
            if (!outputWriter.nextDirectory(levelSize, baseType, errorMessage)) return false;
            const FsNs::path levelPath = makeTemporaryPath(destinationPath);
            temporaryFiles.paths.push_back(levelPath);
            TiledTiffWriterClass levelWriter;
            levelWriter.setOptions(stageOptions);
            if (!levelWriter.open(levelPath, levelSize, baseType, errorMessage)) return false;
            const PyramidalTiffReaderClass previousReader(previousPath);
            for (int top = 0; top < levelSize.height; top += DataNs::BLOCK_SIZE) {
                for (int left = 0; left < levelSize.width; left += DataNs::BLOCK_SIZE) {
                    const cv::Rect outputRect(left, top, std::min(DataNs::BLOCK_SIZE, levelSize.width - left),
                                              std::min(DataNs::BLOCK_SIZE, levelSize.height - top));
                    const int sourceX = left * 2;
                    const int sourceY = top * 2;
                    const cv::Rect sourceRect(sourceX, sourceY,
                        std::min(outputRect.width * 2, dimensions[level - 1].width - sourceX),
                        std::min(outputRect.height * 2, dimensions[level - 1].height - sourceY));
                    cv::Mat sourceBlock;
                    cv::Mat reducedBlock;
                    if (!previousReader.readRegion(0, sourceRect, sourceBlock, errorMessage)) return false;
                    if (sourceBlock.channels() == 4) {
                        cv::Mat normalized;
                        sourceBlock.convertTo(normalized, CV_32FC4, 1.0 / MAX_16_BIT_CHANNEL_VALUE);
                        std::vector<cv::Mat> channels;
                        cv::split(normalized, channels);
                        for (int channel = 0; channel < 3; ++channel)
                            cv::multiply(channels[channel], channels[3], channels[channel]);
                        cv::merge(channels, normalized);
                        cv::resize(normalized, reducedBlock, outputRect.size(), 0.0, 0.0, cv::INTER_AREA);
                        cv::split(reducedBlock, channels);
                        for (int row = 0; row < reducedBlock.rows; ++row) {
                            auto* red = channels[0].ptr<float>(row);
                            auto* green = channels[1].ptr<float>(row);
                            auto* blue = channels[2].ptr<float>(row);
                            const auto* alpha = channels[3].ptr<float>(row);
                            for (int column = 0; column < reducedBlock.cols; ++column) {
                                const float divisor = alpha[column];
                                if (divisor > 0.0F) {
                                    red[column] /= divisor;
                                    green[column] /= divisor;
                                    blue[column] /= divisor;
                                } else {
                                    red[column] = green[column] = blue[column] = 0.0F;
                                }
                            }
                        }
                        cv::merge(channels, reducedBlock);
                        cv::Mat rgba16;
                        reducedBlock.convertTo(rgba16, CV_16UC4, MAX_16_BIT_CHANNEL_VALUE);
                        reducedBlock = std::move(rgba16);
                    } else {
                        cv::resize(sourceBlock, reducedBlock, outputRect.size(), 0.0, 0.0, cv::INTER_AREA);
                    }
                    if (!outputWriter.writeBlock(outputRect.tl(), reducedBlock, errorMessage) ||
                        !levelWriter.writeBlock(outputRect.tl(), reducedBlock, errorMessage))
                        return false;

                    exportProgress.advance(TiffExportPhase::Pyramid);
                }
            }
            if (!levelWriter.close(errorMessage)) return false;
            previousPath = levelPath;
        }
        return outputWriter.close(errorMessage);
    }

}
