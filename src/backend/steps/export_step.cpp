// src/backend/steps/export_step.cpp
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "steps/export_step.h"

#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/file_fingerprint.h"
#include "core/io/file_replacement.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tiled_tiff_writer.h"
#include "core/io/unicode_path.h"

#include <nlohmann/json.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>
#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// clang-format off
#include <jpeglib.h>
// clang-format on

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#endif

namespace StepsNs {

    namespace fs = std::filesystem;

    namespace {

        // Format attendu de l'image de la mosaïque : RGB, 16 bits par canal, tuilée.
        constexpr std::uint16_t EXPECTED_SAMPLES_PER_PIXEL = 3;
        constexpr std::uint16_t EXPECTED_BITS_PER_SAMPLE = 16;
        constexpr int JPEG_MAX_SIDE = 65500;
        constexpr int JPEG_BASELINE_QUALITY = 85;
        constexpr int RGB_CHANNELS = 3;
        constexpr double SIXTEEN_TO_EIGHT_BIT_DIVISOR = 257.0;

        // Ce que l'en-tête du TIFF de la mosaïque dit de l'image, lu sans décoder de pixel.
        struct TiffHeader {
            std::uint32_t width = 0;
            std::uint32_t height = 0;
            std::uint16_t samplesPerPixel = 0;
            std::uint16_t bitsPerSample = 0;
            bool isTiled = false;
            bool isBigTiff = false;
        };

        fs::path downloadsDirectory() {
#ifdef _WIN32
            PWSTR knownFolderPath = nullptr;
            const HRESULT result = SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr, &knownFolderPath);
            if (SUCCEEDED(result) && knownFolderPath) {
                const fs::path path(knownFolderPath);
                CoTaskMemFree(knownFolderPath);
                return path;
            }
            if (knownFolderPath) CoTaskMemFree(knownFolderPath);
            const wchar_t* profilePath = _wgetenv(L"USERPROFILE");
            if (profilePath && *profilePath) return fs::path(profilePath) / L"Downloads";
#else
            const char* homePath = std::getenv("HOME");
            if (homePath && *homePath) return fs::path(homePath) / "Downloads";
#endif
            throw std::runtime_error("cannot resolve the current user's Downloads directory");
        }

        fs::path configuredOutputDirectory(const Json& configJson) {
            if (!configJson.contains("parameters") || !configJson["parameters"].is_array()) {
                return downloadsDirectory();
            }
            for (const Json& parameter : configJson.at("parameters")) {
                if (parameter.value("name", "") == "outputDirectory" && parameter.contains("value") &&
                    parameter["value"].is_string()) {
                    const std::string directory = parameter["value"].get<std::string>();
                    return directory.empty() ? downloadsDirectory() : IONs::pathFromUtf8(directory);
                }
            }
            return downloadsDirectory();
        }

        std::string sanitizeFilename(const std::string& filename) {
            if (filename.empty()) {
                return "mosaic.tif";
            }
            const fs::path filenamePath = IONs::pathFromUtf8(filename).filename();
            std::string cleanName = IONs::pathToUtf8(filenamePath);
            if (filenamePath.extension().empty()) {
                cleanName += ".tif";
            }
            return cleanName.empty() ? "mosaic.tif" : cleanName;
        }

        // Lecture défensive, comme les autres paramètres : une configuration incomplète garde le défaut.
        bool configuredRemoveMosaicCache(const Json& configJson) {
            if (!configJson.contains("parameters") || !configJson["parameters"].is_array()) return false;
            for (const Json& parameter : configJson.at("parameters")) {
                if (parameter.value("name", "") == "removeMosaicCache" && parameter.contains("value") &&
                    parameter["value"].is_boolean())
                    return parameter["value"].get<bool>();
            }
            return false;
        }

        bool configuredBool(const Json& configJson, const std::string& name, bool fallback) {
            if (!configJson.contains("parameters") || !configJson.at("parameters").is_array()) return fallback;
            for (const Json& parameter : configJson.at("parameters")) {
                if (parameter.value("name", "") == name && parameter.contains("value") &&
                    parameter["value"].is_boolean()) return parameter["value"].get<bool>();
            }
            return fallback;
        }

        IONs::TiffCompression configuredCompression(const Json& configJson) {  // NOLINT(readability-function-size)
            std::string compression = "deflate";
            if (configJson.contains("parameters") && configJson.at("parameters").is_array()) {
                for (const Json& parameter : configJson.at("parameters")) {
                    if (parameter.value("name", "") == "compression" && parameter.contains("value") &&
                        parameter["value"].is_string()) {
                        compression = parameter["value"].get<std::string>();
                        break;
                    }
                }
            }
            if (compression == "none") return IONs::TiffCompression::None;
            if (compression == "lzw") return IONs::TiffCompression::Lzw;
            if (compression == "deflate") return IONs::TiffCompression::Deflate;
            if (compression == "zstd") return IONs::TiffCompression::Zstd;
            throw std::runtime_error("unsupported TIFF compression: " + compression);
        }

        std::string configuredFilename(const Json& configJson) {
            if (!configJson.contains("parameters") || !configJson["parameters"].is_array()) {
                return "mosaic.tif";
            }
            for (const Json& parameter : configJson.at("parameters")) {
                if (parameter.value("name", "") == "filename" && parameter.contains("value") &&
                    parameter["value"].is_string()) {
                    return sanitizeFilename(parameter["value"].get<std::string>());
                }
            }
            return "mosaic.tif";
        }

        // Copies numérotées d'un même export : <nom><ext> est le rang 0, « <nom> (1)<ext> » le rang 1, etc. Un nouvel
        // export prend le rang qui suit le plus élevé présent : le dernier export est toujours celui de rang maximal,
        // même si l'utilisateur a supprimé des copies intermédiaires.
        struct ExportName {
            fs::path directory;
            std::string stem;
            std::string extension;
        };

        constexpr std::size_t MAXIMUM_RANK_DIGITS = 18;   // tient dans un std::uint64_t

        ExportName splitExportName(const fs::path& directory, const std::string& filename) {
            const fs::path target = directory / IONs::pathFromUtf8(filename);
            return {directory, IONs::pathToUtf8(target.stem()), IONs::pathToUtf8(target.extension())};
        }

        fs::path exportPath(const ExportName& name, std::uint64_t rank) {
            if (rank == 0) return name.directory / IONs::pathFromUtf8(name.stem + name.extension);
            return name.directory / IONs::pathFromUtf8(name.stem + " (" + std::to_string(rank) + ")" + name.extension);
        }

        // Rang d'une copie numérotée « <nom> (<rang>)<ext> », ou rien si le fichier n'en est pas une.
        std::optional<std::uint64_t> parseRank(const std::string& fileName, const ExportName& name) {
            const std::string prefix = name.stem + " (";
            const std::string suffix = ")" + name.extension;
            if (fileName.size() <= prefix.size() + suffix.size() || fileName.compare(0, prefix.size(), prefix) != 0 ||
                fileName.compare(fileName.size() - suffix.size(), suffix.size(), suffix) != 0)
                return std::nullopt;
            const std::string digits = fileName.substr(prefix.size(), fileName.size() - prefix.size() - suffix.size());
            const bool isNumber = std::all_of(digits.begin(), digits.end(), [](char character) {
                return std::isdigit(static_cast<unsigned char>(character)) != 0;
            });
            if (!isNumber || digits.size() > MAXIMUM_RANK_DIGITS) return std::nullopt;
            return std::stoull(digits);
        }

        // Rang le plus élevé déjà présent dans le dossier, ou rien si aucun export de ce nom n'existe.
        std::optional<std::uint64_t> latestExportRank(const ExportName& name) {
            std::optional<std::uint64_t> latest;
            std::error_code errorCode;
            if (fs::exists(exportPath(name, 0), errorCode)) latest = 0;
            if (!fs::is_directory(name.directory, errorCode)) return latest;
            for (const fs::directory_entry& entry : fs::directory_iterator(name.directory)) {
                const auto rank = parseRank(IONs::pathToUtf8(entry.path().filename()), name);
                if (rank && (!latest || *rank > *latest)) latest = rank;
            }
            return latest;
        }

        // Fichier du prochain export : <nom><ext> s'il n'existe aucun export de ce nom, sinon le rang suivant.
        fs::path nextExportPath(const fs::path& directory, const std::string& filename, bool reservePreview = false) {
            const ExportName name = splitExportName(directory, filename);
            const auto latest = latestExportRank(name);
            std::uint64_t rank = latest ? *latest + 1 : 0;
            while (true) {
                const fs::path candidate = exportPath(name, rank);
                if (!isExportPathOccupied(candidate, reservePreview)) return candidate;
                if (rank == std::numeric_limits<std::uint64_t>::max())
                    throw std::runtime_error("no unused export filename is available");
                ++rank;
            }
        }

        bool readTiffHeader(const fs::path& path, TiffHeader& header, std::string& errorMessage) {
            TIFF* rawTiffFile = IONs::openTiff(path, "r");
            if (!rawTiffFile) {
                errorMessage = "cannot open mosaic image '" + IONs::pathToUtf8(path) + "'";
                return false;
            }
            const std::unique_ptr<TIFF, decltype(&TIFFClose)> tiffFile(rawTiffFile, &TIFFClose);
            if (!TIFFGetField(tiffFile.get(), TIFFTAG_IMAGEWIDTH, &header.width) ||
                !TIFFGetField(tiffFile.get(), TIFFTAG_IMAGELENGTH, &header.height) ||
                !TIFFGetFieldDefaulted(tiffFile.get(), TIFFTAG_SAMPLESPERPIXEL, &header.samplesPerPixel) ||
                !TIFFGetFieldDefaulted(tiffFile.get(), TIFFTAG_BITSPERSAMPLE, &header.bitsPerSample)) {
                errorMessage = "cannot read the header of mosaic image '" + IONs::pathToUtf8(path) + "'";
                return false;
            }
            header.isTiled = TIFFIsTiled(tiffFile.get()) != 0;
            header.isBigTiff = TIFFIsBigTIFF(tiffFile.get()) != 0;
            return true;
        }

        // Contrôle que le fichier annoncé par l'assemblage est bien l'image décrite (dimensions et format), avant
        // de le publier.
        bool validateMosaicImage(const DataNs::Mosaic& mosaic, TiffHeader& header, std::string& errorMessage) {
            if (mosaic.canvasSize.width <= 0 || mosaic.canvasSize.height <= 0) {
                errorMessage = "mosaic canvas size must be positive";
                return false;
            }
            if (!readTiffHeader(mosaic.imagePath, header, errorMessage)) return false;
            if (header.width != static_cast<std::uint32_t>(mosaic.canvasSize.width) ||
                header.height != static_cast<std::uint32_t>(mosaic.canvasSize.height)) {
                errorMessage = "mosaic image dimensions do not match the mosaic canvas size";
                return false;
            }
            if (header.samplesPerPixel != EXPECTED_SAMPLES_PER_PIXEL ||
                header.bitsPerSample != EXPECTED_BITS_PER_SAMPLE || !header.isTiled) {
                errorMessage = "mosaic image must be a tiled 16-bit RGB TIFF";
                return false;
            }
            return true;
        }

        bool prepareOutputDirectory(const Json& config, fs::path& directory, Json& result) {
            directory = configuredOutputDirectory(config);
            std::error_code directoryError;
            fs::create_directories(directory, directoryError);
            if (!directoryError) return true;
            result["error"] =
                "cannot create output directory '" + IONs::pathToUtf8(directory) + "': " + directoryError.message();
            return false;
        }

        bool hasJpegExtension(const fs::path& path) {
            std::string extension = IONs::pathToUtf8(path.extension());
            std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char character) {
                return static_cast<char>(std::tolower(character));
            });
            return extension == ".jpg" || extension == ".jpeg";
        }

        struct JpegErrorContext {
            jpeg_error_mgr pub{};
            std::jmp_buf jumpBuffer{};
            char message[JMSG_LENGTH_MAX]{};
        };

        void handleJpegErrorExit(j_common_ptr cinfo) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            auto* errorContext = reinterpret_cast<JpegErrorContext*>(cinfo->err);
            (*cinfo->err->format_message)(cinfo, errorContext->message);
            std::longjmp(errorContext->jumpBuffer, 1);
        }

        // Chaque appel libjpeg susceptible de faire longjmp tourne sous son propre setjmp :
        // aucun objet C++ non trivial (cv::Mat) ni cinfo/errorContext n'appartient à cette frame.
        template <typename Action>
        bool runJpegCall(JpegErrorContext& errorContext, std::string& errorMessage, Action&& action) {
            if (setjmp(errorContext.jumpBuffer) != 0) {
                errorMessage = std::string("JPEG encoding failed: ") + errorContext.message;
                return false;
            }
            action();
            return true;
        }

        struct JpegCompressor {
            jpeg_compress_struct cinfo{};
            JpegErrorContext errorContext;
            bool created = false;

            JpegCompressor() {
                cinfo.err = jpeg_std_error(&errorContext.pub);
                errorContext.pub.error_exit = &handleJpegErrorExit;
            }

            ~JpegCompressor() {
                if (!created) return;
                if (setjmp(errorContext.jumpBuffer) == 0) jpeg_destroy_compress(&cinfo);
            }

            JpegCompressor(const JpegCompressor&) = delete;
            JpegCompressor& operator=(const JpegCompressor&) = delete;
        };

        std::FILE* openBinaryOutput(const fs::path& path) {
#ifdef _WIN32
            return _wfopen(path.c_str(), L"wb");
#else
            return std::fopen(path.c_str(), "wb");
#endif
        }

        struct JpegStreamPlan {
            cv::Rect region;
            cv::Size outputSize;
            double scale = 1.0;
            std::vector<std::uint8_t> iccProfile;
        };

        bool buildJpegStreamPlan(const IONs::PyramidalTiffReaderClass& reader, const cv::Rect& requestedRegion,  // NOLINT(readability-function-size)
                                 JpegStreamPlan& plan, std::string& errorMessage, int maximumSide) {
            int fullWidth = 0;
            int fullHeight = 0;
            if (!reader.getLevelDimensions(0, fullWidth, fullHeight, errorMessage)) return false;

            const cv::Rect fullCanvas(0, 0, fullWidth, fullHeight);
            plan.region = requestedRegion.empty() ? fullCanvas : (requestedRegion & fullCanvas);
            if (plan.region.empty()) {
                errorMessage = "the export region is empty";
                return false;
            }
            const int maxSide = std::max(plan.region.width, plan.region.height);
            const int outputMaximumSide = std::max(1, maximumSide);
            plan.scale = maxSide > outputMaximumSide ? static_cast<double>(outputMaximumSide) / maxSide : 1.0;
            plan.outputSize = {std::max(1, static_cast<int>(std::round(plan.region.width * plan.scale))),
                               std::max(1, static_cast<int>(std::round(plan.region.height * plan.scale)))};
            double scaleX = 1.0;
            double scaleY = 1.0;
            return reader.readMetadata(plan.iccProfile, scaleX, scaleY, errorMessage);
        }

        bool convertBlockToRgb8(const cv::Mat& block, cv::Mat& output, std::string& errorMessage) {
            cv::Mat rgb = block;
            if (block.channels() == 4) cv::cvtColor(block, rgb, cv::COLOR_RGBA2RGB);
            if (rgb.channels() != RGB_CHANNELS) {
                errorMessage = "TIFF image must have 3 RGB channels or 4 RGBA channels for JPEG export";
                return false;
            }
            if (rgb.depth() == CV_16U) {
                rgb.convertTo(output, CV_8UC3, 1.0 / SIXTEEN_TO_EIGHT_BIT_DIVISOR);
                return true;
            }
            if (rgb.depth() == CV_8U) {
                output = rgb;
                return true;
            }
            errorMessage = "TIFF image depth must be 8-bit or 16-bit for JPEG export";
            return false;
        }

        struct StripTarget {
            int sourceY = 0;
            int sourceHeight = 0;
            cv::Mat buffer;
        };

        bool fillStripBuffer(const IONs::PyramidalTiffReaderClass& reader, const JpegStreamPlan& plan,
                             StripTarget& strip, std::string& errorMessage) {
            for (int offsetX = 0; offsetX < plan.region.width; offsetX += DataNs::BLOCK_SIZE) {
                const int blockWidth = std::min(DataNs::BLOCK_SIZE, plan.region.width - offsetX);
                const cv::Rect sourceRect(plan.region.x + offsetX, plan.region.y + strip.sourceY, blockWidth,
                                          strip.sourceHeight);
                cv::Mat blockRaw;
                cv::Mat block8;
                if (!reader.readRegion(0, sourceRect, blockRaw, errorMessage) ||
                    !convertBlockToRgb8(blockRaw, block8, errorMessage)) {
                    return false;
                }
                const int destX0 = static_cast<int>(std::round(offsetX * plan.scale));
                const int destX1 = (offsetX + blockWidth == plan.region.width)
                                       ? plan.outputSize.width
                                       : static_cast<int>(std::round((offsetX + blockWidth) * plan.scale));
                if (destX1 <= destX0) continue;
                const cv::Rect destRect(destX0, 0, destX1 - destX0, strip.buffer.rows);
                if (destRect.size() == block8.size()) {
                    block8.copyTo(strip.buffer(destRect));
                } else {
                    cv::resize(block8, strip.buffer(destRect), destRect.size(), 0.0, 0.0, cv::INTER_AREA);
                }
            }
            return true;
        }

        void writeStripScanlines(jpeg_compress_struct& cinfo, const cv::Mat& stripRgb8) {
            for (int row = 0; row < stripRgb8.rows; ++row) {
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
                JSAMPROW rowPointer = const_cast<JSAMPROW>(stripRgb8.ptr<JSAMPLE>(row));
                jpeg_write_scanlines(&cinfo, &rowPointer, 1);
            }
        }

        bool encodeJpegStrips(const IONs::PyramidalTiffReaderClass& reader, const JpegStreamPlan& plan,
                              JpegCompressor& compressor, std::string& errorMessage) {
            for (int offsetY = 0; offsetY < plan.region.height; offsetY += DataNs::BLOCK_SIZE) {
                const int sourceHeight = std::min(DataNs::BLOCK_SIZE, plan.region.height - offsetY);
                const int destY0 = static_cast<int>(std::round(offsetY * plan.scale));
                const int destY1 = (offsetY + sourceHeight == plan.region.height)
                                       ? plan.outputSize.height
                                       : static_cast<int>(std::round((offsetY + sourceHeight) * plan.scale));
                const int destHeight = destY1 - destY0;
                if (destHeight <= 0) continue;

                StripTarget strip{offsetY, sourceHeight, cv::Mat(destHeight, plan.outputSize.width, CV_8UC3)};
                if (!fillStripBuffer(reader, plan, strip, errorMessage)) return false;
                if (!runJpegCall(compressor.errorContext, errorMessage,
                                 [&]() { writeStripScanlines(compressor.cinfo, strip.buffer); }))
                    return false;
            }
            return true;
        }

        void startBaselineJpeg(JpegCompressor& compressor, std::FILE* outputFile, const JpegStreamPlan& plan) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast)
            jpeg_create_compress(&compressor.cinfo);
            compressor.created = true;
            jpeg_stdio_dest(&compressor.cinfo, outputFile);
            compressor.cinfo.image_width = static_cast<JDIMENSION>(plan.outputSize.width);
            compressor.cinfo.image_height = static_cast<JDIMENSION>(plan.outputSize.height);
            compressor.cinfo.input_components = RGB_CHANNELS;
            compressor.cinfo.in_color_space = JCS_RGB;
            jpeg_set_defaults(&compressor.cinfo);
            jpeg_set_quality(&compressor.cinfo, JPEG_BASELINE_QUALITY, TRUE);
            jpeg_start_compress(&compressor.cinfo, TRUE);
            if (!plan.iccProfile.empty()) {
                jpeg_write_icc_profile(&compressor.cinfo, plan.iccProfile.data(),
                                       static_cast<unsigned int>(plan.iccProfile.size()));
            }
        }

        bool streamTiffToJpegFile(const IONs::PyramidalTiffReaderClass& reader, const JpegStreamPlan& plan,
                                  const fs::path& temporaryPath, std::string& errorMessage) {
            std::unique_ptr<std::FILE, decltype(&std::fclose)> outputFile(openBinaryOutput(temporaryPath), &std::fclose);
            if (!outputFile) {
                errorMessage = "cannot open temporary JPEG file '" + IONs::pathToUtf8(temporaryPath) + "'";
                return false;
            }
            {
                JpegCompressor compressor;
                if (!runJpegCall(compressor.errorContext, errorMessage,
                                 [&]() { startBaselineJpeg(compressor, outputFile.get(), plan); })) {
                    return false;
                }
                if (!encodeJpegStrips(reader, plan, compressor, errorMessage)) return false;
                if (!runJpegCall(compressor.errorContext, errorMessage,
                                 [&]() { jpeg_finish_compress(&compressor.cinfo); })) {
                    return false;
                }
            }
            if (std::fclose(outputFile.release()) != 0) {
                errorMessage = "cannot close temporary JPEG file '" + IONs::pathToUtf8(temporaryPath) + "'";
                return false;
            }
            return true;
        }

        struct JpegExportRequest {
            fs::path tiffPath;
            cv::Rect region;
            fs::path outputPath;
            int maximumSide = JPEG_MAX_SIDE;
        };

        bool ensureParentDirectory(const fs::path& outputPath, std::string& errorMessage) {
            const fs::path parentDirectory = outputPath.parent_path();
            if (parentDirectory.empty()) return true;
            std::error_code directoryError;
            fs::create_directories(parentDirectory, directoryError);
            if (!directoryError) return true;
            errorMessage = "cannot create output directory '" + IONs::pathToUtf8(parentDirectory) +
                           "': " + directoryError.message();
            return false;
        }

        bool runJpegExport(const JpegExportRequest& request, cv::Size& exportedSize, std::string& errorMessage) {
            const IONs::PyramidalTiffReaderClass reader(request.tiffPath);
            JpegStreamPlan plan;
            if (!buildJpegStreamPlan(reader, request.region, plan, errorMessage, request.maximumSide) ||
                !ensureParentDirectory(request.outputPath, errorMessage)) {
                return false;
            }

            const fs::path temporaryPath = IONs::makeTemporaryPath(request.outputPath);
            try {
                if (!streamTiffToJpegFile(reader, plan, temporaryPath, errorMessage) ||
                    !IONs::replaceFile(temporaryPath, request.outputPath, errorMessage)) {
                    std::error_code removeError;
                    fs::remove(temporaryPath, removeError);
                    return false;
                }
            } catch (...) {
                std::error_code removeError;
                fs::remove(temporaryPath, removeError);
                throw;
            }
            exportedSize = plan.outputSize;
            return true;
        }

        bool exportTiffRegionToBaselineJpegImpl(const JpegExportRequest& request, cv::Size& exportedSize,
                                                std::string& errorMessage) {
            try {
                return runJpegExport(request, exportedSize, errorMessage);
            } catch (const std::exception& exception) {
                errorMessage = exception.what();
                return false;
            }
        }

        // Les trois TIFF du cache de la mosaïque, et leur dossier s'il ne reste rien dedans. Jamais le fichier
        // qui vient d'être publié : avec un dossier de sortie qui tombe sur le cache, la destination peut être
        // l'un des trois, et copyFileReplacing n'a alors rien copié — le supprimer détruirait l'export lui-même.
        // Ne lève pas : un cache qu'on n'arrive pas à supprimer ne doit pas faire échouer un export réussi.
        // Un fichier n'est un cache que si `fusion` l'a dit : son dossier porte DataNs::MOSAIC_CACHE_MARKER, déposé
        // par fusion là où il écrit. Le nom du dossier ne suffit pas : une mosaïque venue d'ailleurs (checkpoint
        // d'une version qui écrivait dans un dossier choisi par l'utilisateur, même nommé « mosaic ») n'a pas ce
        // marqueur, et elle n'est jamais supprimée.
        bool isInMosaicCache(const fs::path& path) {
            std::error_code errorCode;
            return !path.empty() && fs::is_regular_file(path.parent_path() / DataNs::MOSAIC_CACHE_MARKER, errorCode);
        }

        std::size_t removeMosaicCacheFiles(const DataNs::Mosaic& mosaic, const fs::path& exportedPath) {
            std::size_t removedCount = 0;
            std::error_code errorCode;
            for (const fs::path& path : {mosaic.imagePath, mosaic.provenancePath, mosaic.maskPath}) {
                if (path.empty() || !isInMosaicCache(path) || fs::equivalent(path, exportedPath, errorCode))
                    continue;
                if (fs::remove(path, errorCode)) ++removedCount;
            }
            // Le marqueur ne part qu'une fois les trois fichiers partis (il doit continuer à les désigner sinon),
            // puis le dossier, que fs::remove ne supprime que s'il est vide : il peut contenir autre chose.
            const bool allGone = !fs::exists(mosaic.imagePath, errorCode) &&
                                 !fs::exists(mosaic.provenancePath, errorCode) && !fs::exists(mosaic.maskPath, errorCode);
            if (removedCount > 0 && allGone) {
                const fs::path directory = mosaic.imagePath.parent_path();
                fs::remove(directory / DataNs::MOSAIC_CACHE_MARKER, errorCode);
                fs::remove(directory, errorCode);
            }
            return removedCount;
        }

        bool publishJpegMosaic(const fs::path& sourcePath, const fs::path& imagePath, ExportOutput& output,  // NOLINT(readability-function-size)
                               std::string& errorMessage, int maximumSide = JPEG_MAX_SIDE) {
            cv::Size exportedSize;
            const JpegExportRequest request{sourcePath, cv::Rect(), imagePath, maximumSide};
            if (!exportTiffRegionToBaselineJpegImpl(request, exportedSize, errorMessage)) return false;
            output = {imagePath, exportedSize, false};
            return true;
        }

        bool exportMosaic(const DataNs::Mosaic& mosaic, const Json& config, ExportOutput& output, Json& result) {  // NOLINT(readability-function-size)
            TiffHeader header;
            std::string errorMessage;
            if (!validateMosaicImage(mosaic, header, errorMessage)) {
                result["error"] = errorMessage;
                return false;
            }
            fs::path directory;
            if (!prepareOutputDirectory(config, directory, result)) return false;
            const bool wantsPreview = configuredBool(config, "preview", true);
            const fs::path imagePath = nextExportPath(directory, configuredFilename(config), wantsPreview);
            const bool isJpeg = hasJpegExtension(imagePath);
            bool published = false;
            if (isJpeg) {
                published = publishJpegMosaic(mosaic.imagePath, imagePath, output, errorMessage);
            } else {
                IONs::TiledTiffOptions writerOptions;
                writerOptions.compression = configuredCompression(config);
                bool outputIsBigTiff = false;
                published = IONs::createPyramidalTiledTiffFromTiff(
                    mosaic.imagePath, mosaic.maskPath, imagePath,
                    configuredBool(config, "alpha", false), configuredBool(config, "pyramid", true),
                    writerOptions, errorMessage, {}, &outputIsBigTiff);
                if (published) {
                    output = {imagePath, mosaic.canvasSize, outputIsBigTiff};
                    if (wantsPreview) {
                        const fs::path previewPath = imagePath.parent_path() /
                            IONs::pathFromUtf8(IONs::pathToUtf8(imagePath.stem()) + "_preview.jpg");
                        const JpegExportRequest previewRequest{imagePath, cv::Rect(), previewPath, 4000};
                        cv::Size previewSize;
                        if (!exportTiffRegionToBaselineJpegImpl(previewRequest, previewSize, errorMessage)) {
                            std::error_code ignored;
                            fs::remove(imagePath, ignored);
                            published = false;
                        } else {
                            result["preview"] = {{"path", IONs::pathToUtf8(previewPath)},
                                                 {"canvasSize", {previewSize.width, previewSize.height}}};
                        }
                    }
                }
            }
            if (!published) {
                result["error"] = errorMessage;
                return false;
            }
            result["image"] = {{"path", IONs::pathToUtf8(imagePath)}, {"bigTiff", output.isBigTiff}};
            result["canvasSize"] = {output.canvasSize.width, output.canvasSize.height};
            // Après une copie TIFF seulement : un JPEG 8 bits avec perte ne remplace pas la mosaïque 16 bits.
            if (!isJpeg && configuredRemoveMosaicCache(config))
                result["removedMosaicCacheFiles"] = removeMosaicCacheFiles(mosaic, imagePath);
            return true;
        }

    }

    bool isExportPathOccupied(const std::filesystem::path& imagePath, bool reservePreview) {
        std::error_code errorCode;
        if (fs::exists(imagePath, errorCode)) return true;
        if (!reservePreview) return false;
        const fs::path previewPath = imagePath.parent_path() /
            IONs::pathFromUtf8(IONs::pathToUtf8(imagePath.stem()) + "_preview.jpg");
        return fs::exists(previewPath, errorCode);
    }

    bool exportTiffRegionToBaselineJpeg(const std::filesystem::path& tiffPath,  // NOLINT(readability-function-size)
                                        const cv::Rect& region,
                                        const std::filesystem::path& outputPath,
                                        std::string& errorMessage,
                                        int maximumSide) {
        cv::Size exportedSize;
        const JpegExportRequest request{tiffPath, region, outputPath, maximumSide};
        return exportTiffRegionToBaselineJpegImpl(request, exportedSize, errorMessage);
    }

    bool pathsReferToSameFile(const fs::path& firstPath, const fs::path& secondPath) {
        std::error_code resolvedError;
        const fs::path resolvedFirst = fs::weakly_canonical(firstPath, resolvedError);
        if (resolvedError) return false;

        resolvedError.clear();
        const fs::path resolvedSecond = fs::weakly_canonical(secondPath, resolvedError);
        if (!resolvedError && resolvedFirst == resolvedSecond) return true;

        resolvedError.clear();
        const bool equivalent = fs::equivalent(firstPath, secondPath, resolvedError);
        return !resolvedError && equivalent;
    }

    bool getEightBitExportRegion(const IONs::PyramidalTiffReaderClass& reader, const cv::Rect& requestedRegion,
                                 cv::Rect& exportRegion, std::string& errorMessage) {
        int imageWidth = 0;
        int imageHeight = 0;
        if (!reader.getLevelDimensions(0, imageWidth, imageHeight, errorMessage)) return false;

        const cv::Rect fullImage(0, 0, imageWidth, imageHeight);
        exportRegion = requestedRegion.empty() ? fullImage : requestedRegion;
        if (exportRegion.width <= 0 || exportRegion.height <= 0 || exportRegion.x < 0 ||
            exportRegion.y < 0 || exportRegion.x > imageWidth - exportRegion.width ||
            exportRegion.y > imageHeight - exportRegion.height) {
            errorMessage = "region to export must be non-empty and inside the image";
            return false;
        }
        return true;
    }

    bool readEightBitTiffBlock(const IONs::PyramidalTiffReaderClass& reader, const cv::Rect& sourceRegion,
                               cv::Mat& outputBlock, std::string& errorMessage) {
        cv::Mat sourceBlock;
        if (!reader.readRegion(0, sourceRegion, sourceBlock, errorMessage)) return false;
        if (sourceBlock.type() != CV_16UC3) {
            errorMessage = "source image must contain 16-bit RGB pixels";
            return false;
        }

        sourceBlock.convertTo(outputBlock, CV_8UC3, 1.0 / SIXTEEN_TO_EIGHT_BIT_DIVISOR);
        return true;
    }

    bool writeEightBitTiffRegion(const IONs::PyramidalTiffReaderClass& reader, const cv::Rect& exportRegion,
                                 IONs::TiledTiffWriterClass& writer, std::string& errorMessage) {
        for (int offsetY = 0; offsetY < exportRegion.height; offsetY += DataNs::BLOCK_SIZE) {
            for (int offsetX = 0; offsetX < exportRegion.width; offsetX += DataNs::BLOCK_SIZE) {
                const cv::Rect blockInExport(offsetX, offsetY,
                                             std::min(DataNs::BLOCK_SIZE, exportRegion.width - offsetX),
                                             std::min(DataNs::BLOCK_SIZE, exportRegion.height - offsetY));
                cv::Mat outputBlock;
                if (!readEightBitTiffBlock(reader, blockInExport + exportRegion.tl(), outputBlock, errorMessage) ||
                    !writer.writeBlock(blockInExport.tl(), outputBlock, errorMessage))
                    return false;
            }
        }
        return true;
    }

    bool exportTiffRegionToEightBitTiff(const std::filesystem::path& tiffPath,
                                        const cv::Rect& region,
                                        const std::filesystem::path& outputPath,
                                        std::string& errorMessage) {
        errorMessage.clear();
        try {
            if (pathsReferToSameFile(tiffPath, outputPath)) {
                errorMessage = "output TIFF must not be the source TIFF";
                return false;
            }

            const IONs::PyramidalTiffReaderClass reader(tiffPath);
            cv::Rect exportRegion;
            if (!getEightBitExportRegion(reader, region, exportRegion, errorMessage)) return false;

            std::vector<std::uint8_t> iccProfile;
            double scaleX = 1.0;
            double scaleY = 1.0;
            if (!reader.readMetadata(iccProfile, scaleX, scaleY, errorMessage)) return false;

            IONs::TiledTiffWriterClass writer;
            writer.setIccProfile(std::move(iccProfile));
            if (!writer.open(outputPath, exportRegion.size(), CV_8UC3, errorMessage)) return false;

            if (!writeEightBitTiffRegion(reader, exportRegion, writer, errorMessage)) return false;
            return writer.close(errorMessage);
        } catch (const std::exception& exception) {
            errorMessage = exception.what();
            return false;
        }
    }

    ExportStepClass::ExportStepClass(const ExportInput& initialInput) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "export";
        stepConfig.parameters = {{"string", "outputDirectory", initialInput.outputDirectory},
                                 {"string", "filename", initialInput.filename},
                                 {"bool", "removeMosaicCache", initialInput.removeMosaicCache},
                                 {"bool", "pyramid", initialInput.pyramid},
                                 {"bool", "alpha", initialInput.alpha},
                                 {"bool", "preview", initialInput.preview},
                                 {"string", "compression", initialInput.compression}};
        stepConfig.inputs = {{"Mosaic", "mosaic"}};
        configJson = stepConfig;
    }

    // Le checkpoint de l'export reste valable tant que le dernier fichier exporté (celui de rang maximal, voir
    // nextExportPath) est là, inchangé. Après execute(), c'est le fichier qui vient d'être écrit ; avant (reprise d'un
    // run), on le retrouve sur le disque d'après les paramètres. Les deux coïncident tant que personne ne touche au
    // dossier : la reprise ne refait pas une copie de plus. Fichier supprimé ou modifié : l'export est refait.
    Json ExportStepClass::externalInputsFingerprint() const {
        try {
            fs::path imagePath = output.imagePath;
            if (imagePath.empty()) {
                const ExportName name = splitExportName(configuredOutputDirectory(configJson), configuredFilename(configJson));
                const auto latest = latestExportRank(name);
                if (!latest) return Json();
                imagePath = exportPath(name, *latest);
            }
            Json imageFingerprint = IONs::computeFileFingerprint(imagePath);
            if (!hasJpegExtension(imagePath) && configuredBool(configJson, "preview", true)) {
                const fs::path previewPath = imagePath.parent_path() /
                    IONs::pathFromUtf8(IONs::pathToUtf8(imagePath.stem()) + "_preview.jpg");
                return {{"image", imageFingerprint},
                        {"preview", fs::exists(previewPath) ? IONs::computeFileFingerprint(previewPath) : Json()}};
            }
            return imageFingerprint;
        } catch (const std::exception&) {
            return Json();   // dossier introuvable ou illisible : checkpoint périmé, execute() dira pourquoi
        }
    }

    bool ExportStepClass::execute() {
        result = Json::object();
        output = {};

        try {
            if (!dataStore) throw std::runtime_error("data store is not available");
            const auto& mosaic = dataStore->get<DataNs::Mosaic>("mosaic");
            return exportMosaic(mosaic, configJson, output, result);
        } catch (const std::exception& exception) {
            result["error"] = exception.what();
            return false;
        }
    }

}
