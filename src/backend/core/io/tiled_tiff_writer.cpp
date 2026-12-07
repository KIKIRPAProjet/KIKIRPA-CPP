// src/backend/core/io/tiled_tiff_writer.cpp
#include "core/io/tiled_tiff_writer.h"

#include "core/data/tile.h"
#include "core/io/file_replacement.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"

#include <opencv2/core/cvdef.h>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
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
#include <vector>

namespace IONs {

    namespace fs = std::filesystem;

    namespace {

        constexpr int BITS_PER_BYTE = 8;
        // Estimation prudente de la taille du fichier, pour choisir BigTIFF avant d'écrire : la compression peut
        // ne rien gagner sur une image bruitée, chaque bloc a ses entrées dans les tables d'offsets, plus une
        // marge pour l'en-tête. Le Deflate avec prédicteur mesure 0,83 sur de vraies tuiles : la marge de 1,5 est
        // large, mais la surévaluer ne coûte rien (elle ne sert qu'à choisir BigTIFF), alors que la sous-évaluer
        // casserait l'écriture à 4 Gio.
        constexpr long double WORST_CASE_COMPRESSION_RATIO = 1.5L;
        constexpr long double BYTES_PER_BLOCK_ENTRY = 256.0L;
        constexpr long double HEADER_MARGIN_BYTES = 1024.0L * 1024.0L;

        bool isSupportedType(int imageType) {
            const int depth = CV_MAT_DEPTH(imageType);
            const int channelCount = CV_MAT_CN(imageType);
            return (depth == CV_8U || depth == CV_16U) && (channelCount == 1 || channelCount == 3);
        }

        // Nombre de blocs nécessaires pour couvrir `length` pixels (le dernier peut être incomplet).
        int blockCountAlong(int length) { return 1 + (length - 1) / DataNs::BLOCK_SIZE; }

        // Un TIFF classique est limité à 4 Gio (offsets sur 32 bits).
        bool shouldUseBigTiff(cv::Size imageSize, std::size_t bytesPerPixel) {
            const long double pixelCount = static_cast<long double>(imageSize.width) * imageSize.height;
            const long double blockCount =
                static_cast<long double>(blockCountAlong(imageSize.width)) * blockCountAlong(imageSize.height);
            const long double estimatedFileSize = pixelCount * static_cast<long double>(bytesPerPixel) *
                                                  WORST_CASE_COMPRESSION_RATIO +
                                                  blockCount * BYTES_PER_BLOCK_ENTRY + HEADER_MARGIN_BYTES;
            return estimatedFileSize >= std::numeric_limits<std::uint32_t>::max();
        }

        // Dimensions, canaux, bits par canal, origine en haut à gauche, canaux entrelacés (RGBRGB), modèle
        // colorimétrique, compression Deflate avec prédicteur horizontal (posé après la compression : c'est un
        // champ du codec) et taille des blocs.
        bool configureTiff(TIFF* tiffFile, cv::Size imageSize, int imageType, std::string& errorMessage) {
            const auto channelCount = static_cast<std::uint16_t>(CV_MAT_CN(imageType));
            const auto bitsPerSample = static_cast<std::uint16_t>(CV_ELEM_SIZE1(imageType) * BITS_PER_BYTE);
            const std::uint16_t photometric = channelCount == 1 ? PHOTOMETRIC_MINISBLACK : PHOTOMETRIC_RGB;
            const auto blockSize = static_cast<std::uint32_t>(DataNs::BLOCK_SIZE);
            if (!TIFFSetField(tiffFile, TIFFTAG_IMAGEWIDTH, static_cast<std::uint32_t>(imageSize.width)) ||
                !TIFFSetField(tiffFile, TIFFTAG_IMAGELENGTH, static_cast<std::uint32_t>(imageSize.height)) ||
                !TIFFSetField(tiffFile, TIFFTAG_SAMPLESPERPIXEL, channelCount) ||
                !TIFFSetField(tiffFile, TIFFTAG_BITSPERSAMPLE, bitsPerSample) ||
                !TIFFSetField(tiffFile, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT) ||
                !TIFFSetField(tiffFile, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT) ||
                !TIFFSetField(tiffFile, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG) ||
                !TIFFSetField(tiffFile, TIFFTAG_PHOTOMETRIC, photometric) ||
                !TIFFSetField(tiffFile, TIFFTAG_COMPRESSION, COMPRESSION_ADOBE_DEFLATE) ||
                !TIFFSetField(tiffFile, TIFFTAG_PREDICTOR, PREDICTOR_HORIZONTAL) ||
                !TIFFSetField(tiffFile, TIFFTAG_TILEWIDTH, blockSize) ||
                !TIFFSetField(tiffFile, TIFFTAG_TILELENGTH, blockSize)) {
                errorMessage = "cannot configure TIFF image";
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
                errorMessage = "only CV_8U/CV_16U images with 1 or 3 channels are supported";
                return false;
            }
            return true;
        }

        bool createParentDirectory(const fs::path& outputPath, std::string& errorMessage) {
            const fs::path parentDirectory = outputPath.parent_path();
            if (parentDirectory.empty()) return true;
            std::error_code directoryError;
            fs::create_directories(parentDirectory, directoryError);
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

    TiffResolution readTiffResolution(const fs::path& path) {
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

    TiffResolution readDecodedTiffResolution(const fs::path& path) {
        auto resolution = readTiffResolution(path);
        if (resolution.orientation >= ORIENTATION_LEFTTOP && resolution.orientation <= ORIENTATION_LEFTBOT)
            std::swap(resolution.horizontal, resolution.vertical);
        resolution.orientation = ORIENTATION_TOPLEFT;
        return resolution;
    }

    TiledTiffWriterClass::~TiledTiffWriterClass() { abandon(); }

    bool TiledTiffWriterClass::open(const fs::path& outputPath, cv::Size imageSize, int imageType,
                                    std::string& errorMessage) {
        if (tiffFile) {
            errorMessage = "TIFF writer is already open";
            return false;
        }
        if (!validateImageFormat(imageSize, imageType, errorMessage) ||
            !createParentDirectory(outputPath, errorMessage))
            return false;

        bigTiff = shouldUseBigTiff(imageSize, CV_ELEM_SIZE(imageType));
        temporaryPath = makeTemporaryPath(outputPath);
        tiffFile.reset(IONs::openTiff(temporaryPath, bigTiff ? "w8" : "w"));
        if (!tiffFile) {
            errorMessage = "cannot open output TIFF '" + IONs::pathToUtf8(temporaryPath) + "'";
            abandon();
            return false;
        }
        if (!configureTiff(tiffFile.get(), imageSize, imageType, errorMessage) ||
            !embedIccProfile(tiffFile.get(), iccProfile, errorMessage) ||
            !embedResolution(tiffFile.get(), resolution, errorMessage)) {
            abandon();
            return false;
        }
        destinationPath = outputPath;
        canvasSize = imageSize;
        pixelType = imageType;
        columnCount = blockCountAlong(canvasSize.width);
        tileBuffer = cv::Mat::zeros(DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE, pixelType);
        writtenBlocks.assign(static_cast<std::size_t>(columnCount) * blockCountAlong(canvasSize.height), false);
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
        const auto missingBlockCount = std::count(writtenBlocks.begin(), writtenBlocks.end(), false);
        if (missingBlockCount > 0) {
            errorMessage = std::to_string(missingBlockCount) + " block(s) of the grid were not written";
            abandon();
            return false;
        }
        if (!TIFFWriteDirectory(tiffFile.get())) {
            errorMessage = "cannot finalize TIFF directory";
            abandon();
            return false;
        }
        tiffFile.reset();   // fermé avant le renommage : Windows ne renomme pas un fichier ouvert
        if (!replaceFile(temporaryPath, destinationPath, errorMessage)) {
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
        if (temporaryPath.empty()) return;
        std::error_code ignoredError;   // rien à faire de plus si le temporaire ne peut pas être supprimé
        fs::remove(temporaryPath, ignoredError);
        temporaryPath.clear();
    }

    // Parcours de la grille de blocs de la destination ; le dernier bloc d'une ligne ou d'une colonne est
    // incomplet, et writeBlock l'accepte tel quel.
    bool copyRegionToTiledTiff(const fs::path& sourcePath, cv::Rect region, const fs::path& destinationPath,
                               std::string& errorMessage) {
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
        writer.setIccProfile(iccProfile);
        writer.setResolution(readTiffResolution(sourcePath));
        if (!writer.open(destinationPath, region.size(), firstPixel.type(), errorMessage)) return false;
        return copyBlocks(reader, writer, region, errorMessage);
    }

}
