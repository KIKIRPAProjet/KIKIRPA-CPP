// src/backend/core/io/tiled_tiff_writer.cpp
#include "core/io/tiled_tiff_writer.h"

#include "core/data/tile.h"
#include "core/io/file_replacement.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tiff_deflate_codec.h"
#include "core/io/unicode_path.h"

#include <opencv2/core/cvdef.h>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/core/utility.hpp>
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
        constexpr std::uint64_t EXPORT_PERCENT_SCALE = 100;
        constexpr int EXPORT_BLOCK_PERCENT_LIMIT = 99;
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

        void accumulatePaddedLevelBytes(std::uint64_t& total, cv::Size size, std::uint64_t elemBytes) {
            const std::uint64_t tileBytes =
                static_cast<std::uint64_t>(DataNs::BLOCK_SIZE) * static_cast<std::uint64_t>(DataNs::BLOCK_SIZE) *
                elemBytes;
            const std::uint64_t blocks = exportBlockCount(size);
            const std::uint64_t levelBytes =
                (tileBytes > 0 && blocks > std::numeric_limits<std::uint64_t>::max() / tileBytes)
                    ? std::numeric_limits<std::uint64_t>::max()
                    : blocks * tileBytes;
            total = total > std::numeric_limits<std::uint64_t>::max() - levelBytes
                ? std::numeric_limits<std::uint64_t>::max()
                : total + levelBytes;
        }

        // Choisit des fichiers temporaires non compressés lorsque l'espace disque disponible suffit pour la grille
        // physique de tuiles des niveaux intermédiaires et du fichier de sortie ouvert simultanément.
        TiledTiffOptions chooseStageOptions(const FsNs::path& destinationPath,
                                            const std::vector<cv::Size>& dimensions,
                                            int baseType,
                                            const TiledTiffOptions& outputOptions) {
            TiledTiffOptions stageOptions;
            stageOptions.compression = outputOptions.compression;
            stageOptions.deflateQuality = outputOptions.deflateQuality;
            stageOptions.pyramidLevelCount = 1;
            stageOptions.replaceExisting = true;
            if (dimensions.size() <= 1 || outputOptions.compression == TiffCompression::None) return stageOptions;

            const std::uint64_t elemBytes = CV_ELEM_SIZE(baseType);
            std::uint64_t requiredScratchBytes = 0;
            accumulatePaddedLevelBytes(requiredScratchBytes, dimensions[0], elemBytes);
            accumulatePaddedLevelBytes(requiredScratchBytes, dimensions[1], elemBytes);
            for (const cv::Size& levelSize : dimensions)
                accumulatePaddedLevelBytes(requiredScratchBytes, levelSize, elemBytes);

            const FsNs::path probeDirectory =
                destinationPath.has_parent_path() ? destinationPath.parent_path() : FsNs::current_path();
            std::error_code spaceError;
            const FsNs::space_info spaceInfo = FsNs::space(probeDirectory, spaceError);
            if (!spaceError && spaceInfo.available >= requiredScratchBytes)
                stageOptions.compression = TiffCompression::None;
            return stageOptions;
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
            if (compression == COMPRESSION_ADOBE_DEFLATE) {
                const int quality = std::clamp(options.deflateQuality, 1, 9);
                TIFFSetField(tiffFile, TIFFTAG_ZIPQUALITY, quality);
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

        bool copyBlocks(PyramidalTiffSessionClass& session, TiledTiffWriterClass& writer,
                        const cv::Rect& region, std::string& errorMessage) {
            for (int top = 0; top < region.height; top += DataNs::BLOCK_SIZE) {
                std::vector<cv::Point> origins;
                std::vector<cv::Mat> blocks;
                for (int left = 0; left < region.width; left += DataNs::BLOCK_SIZE) {
                    const cv::Rect blockInRegion(left, top, std::min(DataNs::BLOCK_SIZE, region.width - left),
                                                 std::min(DataNs::BLOCK_SIZE, region.height - top));
                    cv::Mat block;
                    if (!session.readRegion(0, blockInRegion + region.tl(), block, errorMessage)) return false;
                    origins.push_back(blockInRegion.tl());
                    blocks.push_back(std::move(block));
                }
                if (!writer.writeBlocksBatch(origins, blocks, errorMessage)) return false;
            }
            session.close();
            return writer.close(errorMessage);
        }

        struct RgbAndAlphaMask {
            const cv::Mat& rgb;
            const cv::Mat& mask;
        };

        cv::Mat attachSixteenBitAlpha(const RgbAndAlphaMask& input) {
            constexpr unsigned int ALPHA_8_TO_16_SCALE = 257U;
            cv::Mat rgba(input.rgb.size(), CV_16UC4);
            const int width = input.rgb.cols;
            for (int row = 0; row < input.rgb.rows; ++row) {
                const auto* src = input.rgb.ptr<std::uint16_t>(row);
                const auto* alphaMask = input.mask.ptr<std::uint8_t>(row);
                auto* dst = rgba.ptr<std::uint16_t>(row);
                for (int col = 0; col < width; ++col) {
                    const int srcBase = col * 3;
                    const int dstBase = col * 4;
                    dst[dstBase] = src[srcBase];
                    dst[dstBase + 1] = src[srcBase + 1];
                    dst[dstBase + 2] = src[srcBase + 2];
                    dst[dstBase + 3] = static_cast<std::uint16_t>(
                        static_cast<unsigned int>(alphaMask[col]) * ALPHA_8_TO_16_SCALE);
                }
            }
            return rgba;
        }

        // NOLINTNEXTLINE(readability-function-size) -- Prémultiplication alpha 16 bits + INTER_AREA + démuliplication.
        cv::Mat downsampleBlock(const cv::Mat& sourceBlock, cv::Size targetSize) {
            cv::Mat reducedBlock;
            if (sourceBlock.channels() != 4) {
                cv::resize(sourceBlock, reducedBlock, targetSize, 0.0, 0.0, cv::INTER_AREA);
                return reducedBlock;
            }
            cv::Mat normalized;
            sourceBlock.convertTo(normalized, CV_32FC4, 1.0 / MAX_16_BIT_CHANNEL_VALUE);
            for (int row = 0; row < normalized.rows; ++row) {
                auto* pixels = normalized.ptr<float>(row);
                for (int col = 0; col < normalized.cols; ++col) {
                    const int base = col * 4;
                    const float alpha = pixels[base + 3];
                    pixels[base] *= alpha;
                    pixels[base + 1] *= alpha;
                    pixels[base + 2] *= alpha;
                }
            }
            cv::Mat reducedFloat;
            cv::resize(normalized, reducedFloat, targetSize, 0.0, 0.0, cv::INTER_AREA);
            for (int row = 0; row < reducedFloat.rows; ++row) {
                auto* pixels = reducedFloat.ptr<float>(row);
                for (int col = 0; col < reducedFloat.cols; ++col) {
                    const int base = col * 4;
                    const float alpha = pixels[base + 3];
                    if (alpha > 0.0F) {
                        const float invAlpha = 1.0F / alpha;
                        pixels[base] *= invAlpha;
                        pixels[base + 1] *= invAlpha;
                        pixels[base + 2] *= invAlpha;
                    } else {
                        pixels[base] = 0.0F;
                        pixels[base + 1] = 0.0F;
                        pixels[base + 2] = 0.0F;
                    }
                }
            }
            reducedFloat.convertTo(reducedBlock, CV_16UC4, MAX_16_BIT_CHANNEL_VALUE);
            return reducedBlock;
        }

        // Vérifie si le niveau 0 de sourcePath peut être recopié en tuiles brutes (zéro décompression/recompression).
        // NOLINTNEXTLINE(readability-function-size) -- Contrôle complet de compatibilité des tags TIFF source/cible.
        bool canCopyRawLevelZero(TIFF* sourceTiff, const TiledTiffOptions& options, cv::Size expectedSize,
                                 std::uint16_t& sourceCompression) {
            constexpr std::uint16_t BITS_PER_SAMPLE_16 = 16U;
            if (!sourceTiff || TIFFIsTiled(sourceTiff) == 0 || TIFFIsByteSwapped(sourceTiff) != 0)
                return false;
            std::uint32_t width = 0, height = 0, tileW = 0, tileH = 0;
            std::uint16_t samples = 0, bits = 0, planar = 0, orient = ORIENTATION_TOPLEFT;
            std::uint16_t compression = COMPRESSION_NONE, predictor = PREDICTOR_NONE;
            std::uint16_t fillOrder = FILLORDER_MSB2LSB;
            if (!TIFFGetField(sourceTiff, TIFFTAG_IMAGEWIDTH, &width) ||
                !TIFFGetField(sourceTiff, TIFFTAG_IMAGELENGTH, &height) ||
                !TIFFGetField(sourceTiff, TIFFTAG_TILEWIDTH, &tileW) ||
                !TIFFGetField(sourceTiff, TIFFTAG_TILELENGTH, &tileH)) {
                return false;
            }
            TIFFGetFieldDefaulted(sourceTiff, TIFFTAG_SAMPLESPERPIXEL, &samples);
            TIFFGetFieldDefaulted(sourceTiff, TIFFTAG_BITSPERSAMPLE, &bits);
            TIFFGetFieldDefaulted(sourceTiff, TIFFTAG_PLANARCONFIG, &planar);
            TIFFGetFieldDefaulted(sourceTiff, TIFFTAG_ORIENTATION, &orient);
            TIFFGetFieldDefaulted(sourceTiff, TIFFTAG_COMPRESSION, &compression);
            TIFFGetFieldDefaulted(sourceTiff, TIFFTAG_PREDICTOR, &predictor);
            TIFFGetFieldDefaulted(sourceTiff, TIFFTAG_FILLORDER, &fillOrder);

            std::uint16_t targetCompression = COMPRESSION_ADOBE_DEFLATE;
            switch (options.compression) {
                case TiffCompression::None: targetCompression = COMPRESSION_NONE; break;
                case TiffCompression::Lzw: targetCompression = COMPRESSION_LZW; break;
                case TiffCompression::Deflate: targetCompression = COMPRESSION_ADOBE_DEFLATE; break;
#ifdef COMPRESSION_ZSTD
                case TiffCompression::Zstd: targetCompression = COMPRESSION_ZSTD; break;
#else
                case TiffCompression::Zstd: return false;
#endif
            }
            const std::uint16_t targetPredictor =
                (targetCompression == COMPRESSION_NONE) ? PREDICTOR_NONE : PREDICTOR_HORIZONTAL;
            const std::uint32_t expectedTiles = static_cast<std::uint32_t>(blockCountAlong(expectedSize.width)) *
                                                static_cast<std::uint32_t>(blockCountAlong(expectedSize.height));
            if (static_cast<int>(width) != expectedSize.width || static_cast<int>(height) != expectedSize.height ||
                tileW != static_cast<std::uint32_t>(DataNs::BLOCK_SIZE) ||
                tileH != static_cast<std::uint32_t>(DataNs::BLOCK_SIZE) ||
                samples != 3 || bits != BITS_PER_SAMPLE_16 || planar != PLANARCONFIG_CONTIG ||
                orient != ORIENTATION_TOPLEFT || fillOrder != FILLORDER_MSB2LSB ||
                compression != targetCompression || predictor != targetPredictor ||
                TIFFNumberOfTiles(sourceTiff) != expectedTiles) {
                return false;
            }
            sourceCompression = compression;
            return true;
        }

        struct RawTileRowSpec {
            int blockRow = 0;
            int columnCount = 0;
        };

        // Lit une rangée complète de tuiles brutes (compressées) depuis `sourceTiff` à la ligne de bloc `blockRow`.
        // NOLINTNEXTLINE(readability-function-size) -- Lecture séquentielle des tuiles brutes d'une rangée TIFF.
        bool readRawTileRow(TIFF* sourceTiff, const RawTileRowSpec& rowSpec, const toff_t* tileByteCounts,
                            std::vector<std::vector<std::uint8_t>>& rawRow, std::string& errorMessage) {
            rawRow.resize(static_cast<std::size_t>(rowSpec.columnCount));
            const int pixelY = rowSpec.blockRow * DataNs::BLOCK_SIZE;
            for (int col = 0; col < rowSpec.columnCount; ++col) {
                const int pixelX = col * DataNs::BLOCK_SIZE;
                const ttile_t tileIndex = TIFFComputeTile(sourceTiff, static_cast<std::uint32_t>(pixelX),
                                                          static_cast<std::uint32_t>(pixelY), 0, 0);
                const toff_t rawSize = tileByteCounts ? tileByteCounts[tileIndex] : 0;
                if (rawSize == 0) {
                    errorMessage = "source TIFF contains an empty raw tile";
                    return false;
                }
                auto& buffer = rawRow[static_cast<std::size_t>(col)];
                buffer.resize(static_cast<std::size_t>(rawSize));
                const tmsize_t readBytes = TIFFReadRawTile(sourceTiff, tileIndex, buffer.data(),
                                                           static_cast<tmsize_t>(rawSize));
                if (readBytes != static_cast<tmsize_t>(rawSize)) {
                    errorMessage = "cannot read raw TIFF tile from source mosaic";
                    return false;
                }
            }
            return true;
        }

        // Assemble et réduit en 2x2 un bloc de niveau 1 à partir de 1 à 4 tuiles DEFLATE brutes du niveau 0.
        // NOLINTNEXTLINE(readability-function-size) -- Décodage de 1 à 4 tuiles voisines + réduction 2x2.
        bool decodeAndDownsampleLevel1Block(const std::vector<std::vector<std::uint8_t>>& rawRow0,
                                            const std::vector<std::vector<std::uint8_t>>* rawRow1,
                                            int col1, const cv::Rect& outputRect, cv::Size fullSize,
                                            cv::Mat& reducedOut) {
            const int srcX = outputRect.x * 2;
            const int srcY = outputRect.y * 2;
            const int srcW = std::min(outputRect.width * 2, fullSize.width - srcX);
            const int srcH = std::min(outputRect.height * 2, fullSize.height - srcY);
            cv::Mat assembled(srcH, srcW, CV_16UC3);
            const cv::Size tileSize(DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE);

            const auto copySubTile = [&](const std::vector<std::uint8_t>& raw, int dstX, int dstY) -> bool {
                cv::Mat decoded;
                if (!decodeDeflateTileWithPredictor(raw.data(), raw.size(), tileSize, CV_16UC3, decoded))
                    return false;
                const int copyW = std::min(DataNs::BLOCK_SIZE, srcW - dstX);
                const int copyH = std::min(DataNs::BLOCK_SIZE, srcH - dstY);
                if (copyW <= 0 || copyH <= 0) return true;
                decoded(cv::Rect(0, 0, copyW, copyH)).copyTo(assembled(cv::Rect(dstX, dstY, copyW, copyH)));
                return true;
            };

            const int col0A = col1 * 2;
            const int col0B = col0A + 1;
            if (!copySubTile(rawRow0[static_cast<std::size_t>(col0A)], 0, 0)) return false;
            if (srcW > DataNs::BLOCK_SIZE && col0B < static_cast<int>(rawRow0.size())) {
                if (!copySubTile(rawRow0[static_cast<std::size_t>(col0B)], DataNs::BLOCK_SIZE, 0)) return false;
            }
            if (rawRow1 != nullptr && srcH > DataNs::BLOCK_SIZE) {
                if (!copySubTile((*rawRow1)[static_cast<std::size_t>(col0A)], 0, DataNs::BLOCK_SIZE)) return false;
                if (srcW > DataNs::BLOCK_SIZE && col0B < static_cast<int>(rawRow1->size())) {
                    if (!copySubTile((*rawRow1)[static_cast<std::size_t>(col0B)], DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE))
                        return false;
                }
            }
            reducedOut = downsampleBlock(assembled, outputRect.size());
            return true;
        }

        struct RawLevelZeroContext {
            const FsNs::path& sourcePath;
            const std::vector<cv::Size>& dimensions;
            const TiledTiffOptions& outputOptions;
            const TiledTiffOptions& stageOptions;
            const FsNs::path& level1StagePath;
        };

        // Chemin rapide : copie brute zéro-CPU du niveau 0 + génération parallèle du niveau 1 en une seule lecture.
        // NOLINTNEXTLINE(readability-function-size) -- Copie brute niveau 0 et génération parallèle niveau 1 en une passe.
        bool writeLevelZeroRawAndStageLevel1(const RawLevelZeroContext& ctx, TiledTiffWriterClass& outputWriter,
                                             bool& stagedLevel1, std::string& errorMessage) {
            stagedLevel1 = false;
            const std::unique_ptr<TIFF, decltype(&TIFFClose)> rawSrc(openTiff(ctx.sourcePath, "r"), &TIFFClose);
            std::uint16_t srcCompression = COMPRESSION_NONE;
            if (!canCopyRawLevelZero(rawSrc.get(), ctx.outputOptions, ctx.dimensions[0], srcCompression))
                return false;

            toff_t* tileByteCounts = nullptr;
            if (!TIFFGetField(rawSrc.get(), TIFFTAG_TILEBYTECOUNTS, &tileByteCounts) || tileByteCounts == nullptr)
                return false;

            const cv::Size fullSize = ctx.dimensions[0];
            const int baseCols = blockCountAlong(fullSize.width);
            const int baseRows = blockCountAlong(fullSize.height);
            const bool buildLevel1InSamePass =
                ctx.dimensions.size() > 1 && srcCompression == COMPRESSION_ADOBE_DEFLATE && hasParallelDeflateCodec();

            TiledTiffWriterClass level1Writer;
            if (buildLevel1InSamePass) {
                level1Writer.setOptions(ctx.stageOptions);
                if (!level1Writer.open(ctx.level1StagePath, ctx.dimensions[1], CV_16UC3, errorMessage))
                    return false;
            }

            const int level1Cols = buildLevel1InSamePass ? blockCountAlong(ctx.dimensions[1].width) : 0;
            for (int row0 = 0; row0 < baseRows; row0 += 2) {
                std::vector<std::vector<std::uint8_t>> rawRowA;
                if (!readRawTileRow(rawSrc.get(), {row0, baseCols}, tileByteCounts, rawRowA, errorMessage))
                    return false;
                for (int col = 0; col < baseCols; ++col) {
                    if (!outputWriter.writeRawTile(cv::Point(col * DataNs::BLOCK_SIZE, row0 * DataNs::BLOCK_SIZE),
                                                   rawRowA[static_cast<std::size_t>(col)].data(),
                                                   rawRowA[static_cast<std::size_t>(col)].size(), errorMessage))
                        return false;
                }

                const bool hasSecondRow = (row0 + 1) < baseRows;
                std::vector<std::vector<std::uint8_t>> rawRowB;
                if (hasSecondRow) {
                    if (!readRawTileRow(rawSrc.get(), {row0 + 1, baseCols}, tileByteCounts, rawRowB, errorMessage))
                        return false;
                    for (int col = 0; col < baseCols; ++col) {
                        if (!outputWriter.writeRawTile(
                                cv::Point(col * DataNs::BLOCK_SIZE, (row0 + 1) * DataNs::BLOCK_SIZE),
                                rawRowB[static_cast<std::size_t>(col)].data(),
                                rawRowB[static_cast<std::size_t>(col)].size(), errorMessage))
                            return false;
                    }
                }

                if (buildLevel1InSamePass) {
                    const int top1 = (row0 / 2) * DataNs::BLOCK_SIZE;
                    const int blockH1 = std::min(DataNs::BLOCK_SIZE, ctx.dimensions[1].height - top1);
                    std::vector<cv::Point> origins1(static_cast<std::size_t>(level1Cols));
                    std::vector<cv::Mat> blocks1(static_cast<std::size_t>(level1Cols));
                    std::vector<std::uint8_t> decodeOk(static_cast<std::size_t>(level1Cols), 0);
                    cv::parallel_for_(cv::Range(0, level1Cols), [&](const cv::Range& range) {
                        for (int col1 = range.start; col1 < range.end; ++col1) {
                            const int left1 = col1 * DataNs::BLOCK_SIZE;
                            const cv::Rect outRect(left1, top1,
                                                   std::min(DataNs::BLOCK_SIZE, ctx.dimensions[1].width - left1),
                                                   blockH1);
                            origins1[static_cast<std::size_t>(col1)] = outRect.tl();
                            if (decodeAndDownsampleLevel1Block(rawRowA, hasSecondRow ? &rawRowB : nullptr, col1,
                                                               outRect, fullSize,
                                                               blocks1[static_cast<std::size_t>(col1)])) {
                                decodeOk[static_cast<std::size_t>(col1)] = 1;
                            }
                        }
                    });
                    for (int col1 = 0; col1 < level1Cols; ++col1) {
                        if (decodeOk[static_cast<std::size_t>(col1)] == 0) {
                            errorMessage = "cannot decode raw DEFLATE tile during pyramid generation";
                            return false;
                        }
                    }
                    if (!level1Writer.writeBlocksBatch(origins1, blocks1, errorMessage))
                        return false;
                }
            }

            if (buildLevel1InSamePass) {
                if (!level1Writer.close(errorMessage)) return false;
                stagedLevel1 = true;
            }
            return true;
        }

    } // namespace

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
        activeDirectoryCompression = options.compression;
        activeDirectoryDeflateQuality = options.deflateQuality;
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
        activeDirectoryCompression = options.compression;
        activeDirectoryDeflateQuality = options.deflateQuality;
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

    bool TiledTiffWriterClass::validateBlockOrigin(cv::Point blockOrigin, std::string& errorMessage) const {
        if (blockOrigin.x < 0 || blockOrigin.y < 0 || blockOrigin.x >= canvasSize.width ||
            blockOrigin.y >= canvasSize.height || blockOrigin.x % DataNs::BLOCK_SIZE != 0 ||
            blockOrigin.y % DataNs::BLOCK_SIZE != 0) {
            errorMessage = "block origin must lie inside the image and be aligned to the block grid";
            return false;
        }
        if (writtenBlocks[blockIndex(blockOrigin)]) {
            errorMessage = "block at (" + std::to_string(blockOrigin.x) + ", " + std::to_string(blockOrigin.y) +
                           ") was already written";
            return false;
        }
        return true;
    }

    bool TiledTiffWriterClass::validateBlock(cv::Point blockOrigin, const cv::Mat& block,
                                             std::string& errorMessage) const {
        if (!validateBlockOrigin(blockOrigin, errorMessage)) return false;
        const cv::Size expectedSize{std::min(DataNs::BLOCK_SIZE, canvasSize.width - blockOrigin.x),
                                    std::min(DataNs::BLOCK_SIZE, canvasSize.height - blockOrigin.y)};
        if (block.dims != 2 || block.type() != pixelType || block.size() != expectedSize) {
            errorMessage = "block has an unexpected type or size";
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

    bool TiledTiffWriterClass::writeRawTile(cv::Point blockOrigin, const std::uint8_t* rawData, std::size_t rawSize,
                                            std::string& errorMessage) {
        if (!tiffFile) {
            errorMessage = "TIFF writer is not open";
            return false;
        }
        if (!validateBlockOrigin(blockOrigin, errorMessage)) return false;
        if (rawData == nullptr || rawSize == 0) {
            errorMessage = "raw TIFF tile payload must be non-empty";
            return false;
        }
        const ttile_t tileIndex = TIFFComputeTile(tiffFile.get(), static_cast<std::uint32_t>(blockOrigin.x),
                                                  static_cast<std::uint32_t>(blockOrigin.y), 0, 0);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- API C libtiff prend void* non const.
        if (TIFFWriteRawTile(tiffFile.get(), tileIndex, const_cast<std::uint8_t*>(rawData),
                             static_cast<tmsize_t>(rawSize)) == -1) {
            errorMessage = "cannot write raw TIFF tile";
            return false;
        }
        writtenBlocks[blockIndex(blockOrigin)] = true;
        return true;
    }

    // NOLINTNEXTLINE(readability-function-size) -- Compression DEFLATE parallèle par lots puis écriture TIFF séquentielle.
    bool TiledTiffWriterClass::writeBlocksBatch(const std::vector<cv::Point>& origins,
                                                const std::vector<cv::Mat>& blocks,
                                                std::string& errorMessage) {
        if (origins.size() != blocks.size()) {
            errorMessage = "block origins and blocks count mismatch";
            return false;
        }
        if (blocks.empty()) return true;
        if (!tiffFile) {
            errorMessage = "TIFF writer is not open";
            return false;
        }
        const bool canParallelDeflate =
            hasParallelDeflateCodec() && activeDirectoryCompression == TiffCompression::Deflate &&
            blocks.size() > 1 && TIFFIsByteSwapped(tiffFile.get()) == 0;
        if (!canParallelDeflate) {
            for (std::size_t i = 0; i < blocks.size(); ++i) {
                if (!writeBlock(origins[i], blocks[i], errorMessage)) return false;
            }
            return true;
        }

        // Validation préalable de tous les blocs (y compris doublons au sein du lot).
        for (std::size_t i = 0; i < blocks.size(); ++i) {
            if (!validateBlock(origins[i], blocks[i], errorMessage)) return false;
            const std::size_t idx = blockIndex(origins[i]);
            for (std::size_t prev = 0; prev < i; ++prev) {
                if (blockIndex(origins[prev]) == idx) {
                    errorMessage = "duplicate block origin in batch";
                    return false;
                }
            }
        }

        std::vector<std::vector<std::uint8_t>> encoded(blocks.size());
        std::vector<std::uint8_t> ok(blocks.size(), 0);
        const int quality = activeDirectoryDeflateQuality;
        const int type = pixelType;
        cv::parallel_for_(cv::Range(0, static_cast<int>(blocks.size())), [&](const cv::Range& range) {
            cv::Mat localBuf;
            for (int i = range.start; i < range.end; ++i) {
                const cv::Mat& block = blocks[static_cast<std::size_t>(i)];
                const cv::Mat* source = &block;
                if (block.cols != DataNs::BLOCK_SIZE || block.rows != DataNs::BLOCK_SIZE || !block.isContinuous()) {
                    if (localBuf.empty())
                        localBuf.create(DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE, type);
                    if (block.cols != DataNs::BLOCK_SIZE || block.rows != DataNs::BLOCK_SIZE)
                        localBuf.setTo(cv::Scalar::all(0));
                    block.copyTo(localBuf(cv::Rect{0, 0, block.cols, block.rows}));
                    source = &localBuf;
                }
                if (encodeDeflateTileWithPredictor(*source, quality, encoded[static_cast<std::size_t>(i)]))
                    ok[static_cast<std::size_t>(i)] = 1;
            }
        });

        for (std::size_t i = 0; i < blocks.size(); ++i) {
            if (ok[i] != 0) {
                if (!writeRawTile(origins[i], encoded[i].data(), encoded[i].size(), errorMessage))
                    return false;
            } else if (!writeBlock(origins[i], blocks[i], errorMessage)) {
                return false;
            }
        }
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
        PyramidalTiffSessionClass session(sourcePath);
        if (!session.open(errorMessage)) return false;
        return copyBlocks(session, writer, region, errorMessage);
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

        const int baseType = includeAlpha ? CV_16UC4 : CV_16UC3;

        PyramidalTiffSessionClass sourceSession(sourcePath);
        if (!sourceSession.open(errorMessage)) return false;
        PyramidalTiffSessionClass maskSession(maskPath);
        if (includeAlpha && !maskSession.open(errorMessage)) return false;

        TiledTiffWriterClass outputWriter;
        outputWriter.setOptions(options);
        if (!outputWriter.open(destinationPath, fullSize, baseType, errorMessage)) return false;
        if (outputIsBigTiff) *outputIsBigTiff = outputWriter.isBigTiff();
        const TiledTiffOptions stageOptions = chooseStageOptions(destinationPath, dimensions, baseType, options);
        // Lorsque la pyramide est demandée sur la mosaïque entière sans alpha, on copie les tuiles compressées brutes
        // du niveau 0 sans décompression/recompression et on construit le niveau 1 en parallèle dans la même passe.
        const bool reuseSourceDirectly = !includeAlpha && region == fullCanvas;
        FsNs::path level1StagePath;
        bool hasPrebuiltLevel1 = false;
        bool wroteLevelZeroViaRawCopy = false;
        if (reuseSourceDirectly) {
            if (dimensions.size() > 1) {
                level1StagePath = makeTemporaryPath(destinationPath);
                temporaryFiles.paths.push_back(level1StagePath);
            }
            std::string rawError;
            const RawLevelZeroContext rawContext{sourcePath, dimensions, options, stageOptions, level1StagePath};
            if (writeLevelZeroRawAndStageLevel1(rawContext, outputWriter, hasPrebuiltLevel1, rawError)) {
                wroteLevelZeroViaRawCopy = true;
                const std::uint64_t baseBlocks = exportBlockCount(fullSize);
                for (std::uint64_t block = 0; block < baseBlocks; ++block)
                    exportProgress.advance(TiffExportPhase::BaseImage);
            } else if (!rawError.empty()) {
                // Un échec d'écriture sur outputWriter après un début de copie brute doit être remonté.
                errorMessage = rawError;
                return false;
            }
        }

        const bool stageBase = !wroteLevelZeroViaRawCopy && dimensions.size() > 1 && !reuseSourceDirectly;
        FsNs::path basePath;
        TiledTiffWriterClass baseWriter;
        if (!wroteLevelZeroViaRawCopy) {
            if (stageBase) {
                basePath = makeTemporaryPath(destinationPath);
                temporaryFiles.paths.push_back(basePath);
                baseWriter.setOptions(stageOptions);
                if (!baseWriter.open(basePath, fullSize, baseType, errorMessage)) return false;
            }

            const int baseColumnCount = blockCountAlong(fullSize.width);
            for (int top = 0; top < fullSize.height; top += DataNs::BLOCK_SIZE) {
                const int blockHeight = std::min(DataNs::BLOCK_SIZE, fullSize.height - top);
                std::vector<cv::Point> origins(static_cast<std::size_t>(baseColumnCount));
                std::vector<cv::Mat> rgbBlocks(static_cast<std::size_t>(baseColumnCount));
                std::vector<cv::Mat> maskBlocks(static_cast<std::size_t>(includeAlpha ? baseColumnCount : 0));
                for (int col = 0; col < baseColumnCount; ++col) {
                    const int left = col * DataNs::BLOCK_SIZE;
                    const cv::Rect blockRect(left, top, std::min(DataNs::BLOCK_SIZE, fullSize.width - left), blockHeight);
                    origins[static_cast<std::size_t>(col)] = blockRect.tl();
                    if (!sourceSession.readRegion(0, blockRect + region.tl(), rgbBlocks[static_cast<std::size_t>(col)],
                                                  errorMessage))
                        return false;
                    if (includeAlpha &&
                        !maskSession.readRegion(0, blockRect + region.tl(), maskBlocks[static_cast<std::size_t>(col)],
                                                errorMessage))
                        return false;
                }
                if (includeAlpha) {
                    for (int col = 0; col < baseColumnCount; ++col) {
                        const cv::Mat& rgb = rgbBlocks[static_cast<std::size_t>(col)];
                        const cv::Mat& mask = maskBlocks[static_cast<std::size_t>(col)];
                        if (rgb.type() != CV_16UC3 || mask.type() != CV_8UC1 || rgb.size() != mask.size()) {
                            errorMessage =
                                "alpha export requires a 16-bit RGB source and an 8-bit single-channel mask";
                            return false;
                        }
                    }
                    std::vector<cv::Mat> rgbaBlocks(static_cast<std::size_t>(baseColumnCount));
                    cv::parallel_for_(cv::Range(0, baseColumnCount), [&](const cv::Range& range) {
                        for (int col = range.start; col < range.end; ++col) {
                            rgbaBlocks[static_cast<std::size_t>(col)] =
                                attachSixteenBitAlpha({rgbBlocks[static_cast<std::size_t>(col)],
                                                       maskBlocks[static_cast<std::size_t>(col)]});
                        }
                    });
                    rgbBlocks = std::move(rgbaBlocks);
                }
                if (!outputWriter.writeBlocksBatch(origins, rgbBlocks, errorMessage)) return false;
                if (stageBase && !baseWriter.writeBlocksBatch(origins, rgbBlocks, errorMessage)) return false;
                for (int col = 0; col < baseColumnCount; ++col)
                    exportProgress.advance(TiffExportPhase::BaseImage);
            }
            if (stageBase && !baseWriter.close(errorMessage)) return false;
        }
        maskSession.close();

        if (dimensions.size() == 1) {
            sourceSession.close();
            return outputWriter.close(errorMessage);
        }

        FsNs::path previousPath = reuseSourceDirectly ? sourcePath : basePath;
        bool previousIsTemporary = stageBase;
        std::size_t startLevel = 1;
        if (hasPrebuiltLevel1) {
            // Le niveau 1 a déjà été généré en parallèle pendant la copie brute du niveau 0 : il suffit de
            // l'écrire en DEFLATE multi-thread dans outputWriter (et de le réutiliser comme entrée du niveau 2).
            sourceSession.close();
            if (!outputWriter.nextDirectory(dimensions[1], baseType, errorMessage)) return false;
            PyramidalTiffSessionClass level1Session(level1StagePath);
            if (!level1Session.open(errorMessage)) return false;
            const int level1Cols = blockCountAlong(dimensions[1].width);
            for (int top = 0; top < dimensions[1].height; top += DataNs::BLOCK_SIZE) {
                const int blockH = std::min(DataNs::BLOCK_SIZE, dimensions[1].height - top);
                std::vector<cv::Point> origins(static_cast<std::size_t>(level1Cols));
                std::vector<cv::Mat> blocks(static_cast<std::size_t>(level1Cols));
                for (int col = 0; col < level1Cols; ++col) {
                    const int left = col * DataNs::BLOCK_SIZE;
                    const cv::Rect rect(left, top, std::min(DataNs::BLOCK_SIZE, dimensions[1].width - left), blockH);
                    origins[static_cast<std::size_t>(col)] = rect.tl();
                    if (!level1Session.readRegion(0, rect, blocks[static_cast<std::size_t>(col)], errorMessage))
                        return false;
                }
                if (!outputWriter.writeBlocksBatch(origins, blocks, errorMessage)) return false;
                for (int col = 0; col < level1Cols; ++col)
                    exportProgress.advance(TiffExportPhase::Pyramid);
            }
            level1Session.close();
            previousPath = level1StagePath;
            previousIsTemporary = true;
            startLevel = 2;
        } else if (!reuseSourceDirectly) {
            sourceSession.close();
        }

        for (std::size_t level = startLevel; level < dimensions.size(); ++level) {
            const cv::Size levelSize = dimensions[level];
            const cv::Size previousSize = dimensions[level - 1];
            if (!outputWriter.nextDirectory(levelSize, baseType, errorMessage)) return false;

            const bool needNextLevel = (level + 1) < dimensions.size();
            FsNs::path levelPath;
            TiledTiffWriterClass levelWriter;
            if (needNextLevel) {
                levelPath = makeTemporaryPath(destinationPath);
                temporaryFiles.paths.push_back(levelPath);
                levelWriter.setOptions(stageOptions);
                if (!levelWriter.open(levelPath, levelSize, baseType, errorMessage)) return false;
            }

            PyramidalTiffSessionClass ownedPreviousSession(previousPath);
            PyramidalTiffSessionClass* activeSession = nullptr;
            if (level == 1 && reuseSourceDirectly) {
                activeSession = &sourceSession;
            } else {
                if (!ownedPreviousSession.open(errorMessage)) return false;
                activeSession = &ownedPreviousSession;
            }

            const int levelColumnCount = blockCountAlong(levelSize.width);
            for (int top = 0; top < levelSize.height; top += DataNs::BLOCK_SIZE) {
                const int blockHeight = std::min(DataNs::BLOCK_SIZE, levelSize.height - top);
                std::vector<cv::Rect> outputRects(static_cast<std::size_t>(levelColumnCount));
                std::vector<cv::Point> origins(static_cast<std::size_t>(levelColumnCount));
                std::vector<cv::Mat> sourceBlocks(static_cast<std::size_t>(levelColumnCount));
                for (int col = 0; col < levelColumnCount; ++col) {
                    const int left = col * DataNs::BLOCK_SIZE;
                    const cv::Rect outputRect(left, top, std::min(DataNs::BLOCK_SIZE, levelSize.width - left),
                                              blockHeight);
                    outputRects[static_cast<std::size_t>(col)] = outputRect;
                    origins[static_cast<std::size_t>(col)] = outputRect.tl();
                    const int sourceX = left * 2;
                    const int sourceY = top * 2;
                    const cv::Rect sourceRect(sourceX, sourceY,
                                              std::min(outputRect.width * 2, previousSize.width - sourceX),
                                              std::min(outputRect.height * 2, previousSize.height - sourceY));
                    if (!activeSession->readRegion(0, sourceRect, sourceBlocks[static_cast<std::size_t>(col)],
                                                   errorMessage))
                        return false;
                }
                std::vector<cv::Mat> reducedBlocks(static_cast<std::size_t>(levelColumnCount));
                cv::parallel_for_(cv::Range(0, levelColumnCount), [&](const cv::Range& range) {
                    for (int col = range.start; col < range.end; ++col) {
                        reducedBlocks[static_cast<std::size_t>(col)] =
                            downsampleBlock(sourceBlocks[static_cast<std::size_t>(col)],
                                            outputRects[static_cast<std::size_t>(col)].size());
                    }
                });
                if (!outputWriter.writeBlocksBatch(origins, reducedBlocks, errorMessage)) return false;
                if (needNextLevel && !levelWriter.writeBlocksBatch(origins, reducedBlocks, errorMessage)) return false;
                for (int col = 0; col < levelColumnCount; ++col)
                    exportProgress.advance(TiffExportPhase::Pyramid);
            }

            if (level == 1 && reuseSourceDirectly) sourceSession.close();
            else ownedPreviousSession.close();
            if (previousIsTemporary) {
                std::error_code ignored;
                FsNs::remove(previousPath, ignored);
            }
            if (needNextLevel) {
                if (!levelWriter.close(errorMessage)) return false;
                previousPath = levelPath;
                previousIsTemporary = true;
            }
        }
        return outputWriter.close(errorMessage);
    }

}
