// src/backend/steps/export_step.cpp
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "steps/export_step.h"

#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/exported_image.h"
#include "core/data/tile.h"
#include "core/io/file_fingerprint.h"
#include "core/io/file_replacement.h"
#include "core/io/psd_writer.h"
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
#include <windows.h> // IWYU pragma: keep
#include <combaseapi.h>
#include <corecrt_wstdio.h>
#include <corecrt_wstdlib.h>
#include <knownfolders.h>
#include <shlobj_core.h>
#include <winerror.h>
#include <winnt.h>
#endif

namespace StepsNs {

    namespace FsNs = std::filesystem;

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
        };

        FsNs::path downloadsDirectory() {
#ifdef _WIN32
            PWSTR knownFolderPath = nullptr;
            const HRESULT result = SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr, &knownFolderPath);
            if (SUCCEEDED(result) && knownFolderPath) {
                const FsNs::path path(knownFolderPath);
                CoTaskMemFree(knownFolderPath);
                return path;
            }
            if (knownFolderPath) CoTaskMemFree(knownFolderPath);
            wchar_t* profilePath = nullptr;
            const auto profileError = _wdupenv_s(&profilePath, nullptr, L"USERPROFILE");
            const std::unique_ptr<wchar_t, decltype(&std::free)> profile(profilePath, &std::free);
            if (profileError == 0 && profile && *profile.get()) return FsNs::path(profile.get()) / L"Downloads";
#else
            const char* homePath = std::getenv("HOME");
            if (homePath && *homePath) return FsNs::path(homePath) / "Downloads";
#endif
            throw std::runtime_error("cannot resolve the current user's Downloads directory");
        }

        FsNs::path configuredOutputDirectory(const Json& configJson) {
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

        std::string lowercase(std::string text) {
            std::transform(text.begin(), text.end(), text.begin(), [](unsigned char character) {
                return static_cast<char>(std::tolower(character));
            });
            return text;
        }

        // Lecture défensive, comme les autres paramètres : une configuration incomplète garde le défaut.
        const Json* configuredParameter(const Json& configJson, const std::string& name) {
            if (!configJson.contains("parameters") || !configJson["parameters"].is_array()) return nullptr;
            for (const Json& parameter : configJson.at("parameters")) {
                if (parameter.value("name", "") == name && parameter.contains("value")) return &parameter["value"];
            }
            return nullptr;
        }

        std::string configuredString(const Json& configJson,
                                     const std::string& name,   // NOLINT(bugprone-easily-swappable-parameters)
                                     const std::string& fallback) {
            const Json* value = configuredParameter(configJson, name);
            return value && value->is_string() ? value->get<std::string>() : fallback;
        }

        IONs::TiffCompression configuredCompression(const Json& configJson) {  // NOLINT(readability-function-size)
            const std::string compression = configuredString(configJson, "compression", "deflate");
            if (compression == "none") return IONs::TiffCompression::None;
            if (compression == "lzw") return IONs::TiffCompression::Lzw;
            if (compression == "deflate") return IONs::TiffCompression::Deflate;
            if (compression == "zstd") return IONs::TiffCompression::Zstd;
            throw std::runtime_error("unsupported TIFF compression: " + compression);
        }

        bool configuredBool(const Json& configJson, const std::string& name, bool fallback) {
            const Json* value = configuredParameter(configJson, name);
            return value && value->is_boolean() ? value->get<bool>() : fallback;
        }

        bool configuredRemoveMosaicCache(const Json& configJson) {
            return configuredBool(configJson, "removeMosaicCache", false);
        }

        enum class ExportFormat : std::uint8_t { Tiff, Jpeg, Psd, Psb };

        // Format que désigne une extension (".tif", ".JPEG"...), ou rien.
        std::optional<ExportFormat> formatFromExtension(const std::string& extension) {
            const std::string lower = lowercase(extension);
            if (lower == ".tif" || lower == ".tiff") return ExportFormat::Tiff;
            if (lower == ".jpg" || lower == ".jpeg") return ExportFormat::Jpeg;
            if (lower == ".psd") return ExportFormat::Psd;
            if (lower == ".psb") return ExportFormat::Psb;
            return std::nullopt;
        }

        std::string canonicalExtension(ExportFormat format) {
            switch (format) {
                case ExportFormat::Jpeg: return ".jpg";
                case ExportFormat::Psd: return ".psd";
                case ExportFormat::Psb: return ".psb";
                case ExportFormat::Tiff: break;
            }
            return ".tif";
        }

        std::string formatName(ExportFormat format) {
            switch (format) {
                case ExportFormat::Jpeg: return "jpeg";
                case ExportFormat::Psd: return "psd";
                case ExportFormat::Psb: return "psb";
                case ExportFormat::Tiff: break;
            }
            return "tiff";
        }

        // Nom de fichier configuré, réduit à son dernier composant (pas de sous-dossier).
        FsNs::path configuredFilename(const Json& configJson) {
            return IONs::pathFromUtf8(configuredString(configJson, "filename", "")).filename();
        }

        bool isAutoFormat(const Json& configJson) {
            return lowercase(configuredString(configJson, "format", "auto")) == "auto";
        }

        // Format "auto" sans extension qui désigne un format : le choix dépend de la taille de la mosaïque.
        bool formatDependsOnSize(const Json& configJson) {
            return isAutoFormat(configJson) &&
                   !formatFromExtension(IONs::pathToUtf8(configuredFilename(configJson).extension()));
        }

        // Format écrit. "auto" suit l'extension du nom s'il en désigne un, sinon la taille (shouldExportAsPsb). Un
        // nom en .jpg avec "tiff" reste un JPEG : c'était la seule façon de demander un JPEG avant le paramètre.
        bool resolveFormat(const Json& configJson, cv::Size canvasSize, ExportFormat& format, std::string& errorMessage) {
            const std::string requested = configuredString(configJson, "format", "auto");
            const auto byExtension = formatFromExtension(IONs::pathToUtf8(configuredFilename(configJson).extension()));
            if (lowercase(requested) == "auto") {
                format = byExtension.value_or(shouldExportAsPsb(canvasSize) ? ExportFormat::Psb : ExportFormat::Tiff);
                return true;
            }
            const auto byName = requested.empty() ? std::nullopt : formatFromExtension("." + requested);
            if (!byName) {
                errorMessage = "unsupported export format '" + requested + "'";
                return false;
            }
            format = *byName == ExportFormat::Tiff && byExtension == ExportFormat::Jpeg ? ExportFormat::Jpeg : *byName;
            return true;
        }

        // Nom du fichier exporté : le nom configuré (vide : "mosaic") avec l'extension du format écrit. Une extension
        // qui désigne déjà ce format (.tiff, .jpeg...) est gardée ; celle d'un autre format est remplacée ; une
        // extension inconnue est gardée dans le nom, suivie de celle du format.
        std::string exportFilename(const Json& configJson, ExportFormat format) {
            const FsNs::path name = configuredFilename(configJson);
            if (name.empty() || name.stem().empty()) return "mosaic" + canonicalExtension(format);
            const auto current = formatFromExtension(IONs::pathToUtf8(name.extension()));
            if (current == format) return IONs::pathToUtf8(name);
            const FsNs::path base = current ? name.stem() : name;
            return IONs::pathToUtf8(base) + canonicalExtension(format);
        }

        // Copies numérotées d'un même export : <nom><ext> est le rang 0, « <nom> (1)<ext> » le rang 1, etc. Un nouvel
        // export prend le rang qui suit le plus élevé présent : le dernier export est toujours celui de rang maximal,
        // même si l'utilisateur a supprimé des copies intermédiaires.
        struct ExportName {
            FsNs::path directory;
            std::string stem;
            std::string extension;
        };

        constexpr std::size_t MAXIMUM_RANK_DIGITS = 18;   // tient dans un std::uint64_t

        ExportName splitExportName(const FsNs::path& directory, const std::string& filename) {
            const FsNs::path target = directory / IONs::pathFromUtf8(filename);
            return {directory, IONs::pathToUtf8(target.stem()), IONs::pathToUtf8(target.extension())};
        }

        FsNs::path exportPath(const ExportName& name, std::uint64_t rank) {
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
            if (FsNs::exists(exportPath(name, 0), errorCode)) latest = 0;
            if (!FsNs::is_directory(name.directory, errorCode)) return latest;
            for (const FsNs::directory_entry& entry : FsNs::directory_iterator(name.directory)) {
                const auto rank = parseRank(IONs::pathToUtf8(entry.path().filename()), name);
                if (rank && (!latest || *rank > *latest)) latest = rank;
            }
            return latest;
        }

        // Fichier du prochain export : <nom><ext> s'il n'existe aucun export de ce nom, sinon le rang suivant.
        FsNs::path nextExportPath(const FsNs::path& directory, const std::string& filename, bool reservePreview = false) {
            const ExportName name = splitExportName(directory, filename);
            const auto latest = latestExportRank(name);
            std::uint64_t rank = latest ? *latest + 1 : 0;
            while (true) {
                const FsNs::path candidate = exportPath(name, rank);
                if (!isExportPathOccupied(candidate, reservePreview)) return candidate;
                if (rank == std::numeric_limits<std::uint64_t>::max())
                    throw std::runtime_error("no unused export filename is available");
                ++rank;
            }
        }

        bool readTiffHeader(const FsNs::path& path, TiffHeader& header, std::string& errorMessage) {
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

        bool prepareOutputDirectory(const Json& config, FsNs::path& directory, Json& result) {
            directory = configuredOutputDirectory(config);
            std::error_code directoryError;
            FsNs::create_directories(directory, directoryError);
            if (!directoryError) return true;
            result["error"] =
                "cannot create output directory '" + IONs::pathToUtf8(directory) + "': " + directoryError.message();
            return false;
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

        std::FILE* openBinaryOutput(const FsNs::path& path) {
#ifdef _WIN32
            std::FILE* file = nullptr;
            return _wfopen_s(&file, path.c_str(), L"wb") == 0 ? file : nullptr;
#else
            return std::fopen(path.c_str(), "wb");
#endif
        }

        struct JpegStreamPlan {
            cv::Rect region;
            int sourceLevel = 0;
            cv::Rect sourceRegion;
            cv::Size outputSize;
            double scale = 1.0;
            double sourceScaleX = 1.0;
            double sourceScaleY = 1.0;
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

            plan.sourceLevel = 0;
            plan.sourceRegion = plan.region;
            plan.sourceScaleX = plan.scale;
            plan.sourceScaleY = plan.scale;

            double scaleX = 1.0;
            double scaleY = 1.0;
            if (!reader.readMetadata(plan.iccProfile, scaleX, scaleY, errorMessage)) return false;

            // Lorsque l'export couvre toute l'image avec réduction (notamment _preview.jpg), lire le niveau
            // pyramidal le plus grossier encore >= outputSize évite de décompresser tout le niveau 0. En cas
            // d'échec d'inspection des suréchantillons/niveaux réduits, on conserve le plan niveau 0.
            if (requestedRegion.empty() && plan.scale < 1.0) {
                std::vector<cv::Size> dimensions;
                std::string overviewError;
                if (reader.readPyramidDimensions(dimensions, overviewError) && dimensions.size() > 1) {
                    for (std::size_t level = dimensions.size() - 1; level > 0; --level) {
                        const cv::Size& levelSize = dimensions[level];
                        if (levelSize.width >= plan.outputSize.width && levelSize.height >= plan.outputSize.height) {
                            plan.sourceLevel = static_cast<int>(level);
                            plan.sourceRegion = cv::Rect(0, 0, levelSize.width, levelSize.height);
                            plan.sourceScaleX = static_cast<double>(plan.outputSize.width) / levelSize.width;
                            plan.sourceScaleY = static_cast<double>(plan.outputSize.height) / levelSize.height;
                            break;
                        }
                    }
                }
            }
            return true;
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

        bool fillStripBuffer(IONs::PyramidalTiffSessionClass& session, const JpegStreamPlan& plan,
                             StripTarget& strip, std::string& errorMessage) {
            for (int offsetX = 0; offsetX < plan.sourceRegion.width; offsetX += DataNs::BLOCK_SIZE) {
                const int blockWidth = std::min(DataNs::BLOCK_SIZE, plan.sourceRegion.width - offsetX);
                const cv::Rect sourceRect(plan.sourceRegion.x + offsetX, plan.sourceRegion.y + strip.sourceY, blockWidth,
                                          strip.sourceHeight);
                cv::Mat blockRaw;
                cv::Mat block8;
                if (!session.readRegion(plan.sourceLevel, sourceRect, blockRaw, errorMessage) ||
                    !convertBlockToRgb8(blockRaw, block8, errorMessage)) {
                    return false;
                }
                const int destX0 = static_cast<int>(std::round(offsetX * plan.sourceScaleX));
                const int destX1 = (offsetX + blockWidth == plan.sourceRegion.width)
                                       ? plan.outputSize.width
                                       : static_cast<int>(std::round((offsetX + blockWidth) * plan.sourceScaleX));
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

        bool encodeJpegStrips(IONs::PyramidalTiffSessionClass& session, const JpegStreamPlan& plan,
                              JpegCompressor& compressor, std::string& errorMessage) {
            for (int offsetY = 0; offsetY < plan.sourceRegion.height; offsetY += DataNs::BLOCK_SIZE) {
                const int sourceHeight = std::min(DataNs::BLOCK_SIZE, plan.sourceRegion.height - offsetY);
                const int destY0 = static_cast<int>(std::round(offsetY * plan.sourceScaleY));
                const int destY1 = (offsetY + sourceHeight == plan.sourceRegion.height)
                                       ? plan.outputSize.height
                                       : static_cast<int>(std::round((offsetY + sourceHeight) * plan.sourceScaleY));
                const int destHeight = destY1 - destY0;
                if (destHeight <= 0) continue;

                StripTarget strip{offsetY, sourceHeight, cv::Mat(destHeight, plan.outputSize.width, CV_8UC3)};
                if (!fillStripBuffer(session, plan, strip, errorMessage)) return false;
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

        bool streamTiffToJpegFile(const FsNs::path& tiffPath, const JpegStreamPlan& plan,
                                  const FsNs::path& temporaryPath, std::string& errorMessage) {
            IONs::PyramidalTiffSessionClass session(tiffPath);
            if (!session.open(errorMessage)) return false;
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
                if (!encodeJpegStrips(session, plan, compressor, errorMessage)) return false;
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
            FsNs::path tiffPath;
            cv::Rect region;
            FsNs::path outputPath;
            int maximumSide = JPEG_MAX_SIDE;
            bool replaceExisting = true;
        };

        bool ensureParentDirectory(const FsNs::path& outputPath, std::string& errorMessage) {
            const FsNs::path parentDirectory = outputPath.parent_path();
            if (parentDirectory.empty()) return true;
            std::error_code directoryError;
            FsNs::create_directories(parentDirectory, directoryError);
            if (!directoryError) return true;
            errorMessage = "cannot create output directory '" + IONs::pathToUtf8(parentDirectory) +
                           "': " + directoryError.message();
            return false;
        }

        bool streamTiffToJpegWithFallback(const FsNs::path& tiffPath, JpegStreamPlan& plan,
                                          const FsNs::path& temporaryPath, std::string& errorMessage) {
            if (streamTiffToJpegFile(tiffPath, plan, temporaryPath, errorMessage)) return true;
            if (plan.sourceLevel <= 0) return false;
            std::error_code removeError;
            FsNs::remove(temporaryPath, removeError);
            errorMessage.clear();
            plan.sourceLevel = 0;
            plan.sourceRegion = plan.region;
            plan.sourceScaleX = plan.scale;
            plan.sourceScaleY = plan.scale;
            return streamTiffToJpegFile(tiffPath, plan, temporaryPath, errorMessage);
        }

        bool runJpegExport(const JpegExportRequest& request, JpegExportGeometry& geometry, std::string& errorMessage) {
            const IONs::PyramidalTiffReaderClass reader(request.tiffPath);
            JpegStreamPlan plan;
            if (!buildJpegStreamPlan(reader, request.region, plan, errorMessage, request.maximumSide) ||
                !ensureParentDirectory(request.outputPath, errorMessage)) {
                return false;
            }
            const FsNs::path temporaryPath = IONs::makeTemporaryPath(request.outputPath);
            try {
                const auto publish = request.replaceExisting ? IONs::replaceFile : IONs::renameWithoutReplacing;
                if (!streamTiffToJpegWithFallback(request.tiffPath, plan, temporaryPath, errorMessage) ||
                    !publish(temporaryPath, request.outputPath, errorMessage)) {
                    std::error_code removeError;
                    FsNs::remove(temporaryPath, removeError);
                    return false;
                }
            } catch (...) {
                std::error_code removeError;
                FsNs::remove(temporaryPath, removeError);
                throw;
            }
            geometry = {plan.outputSize, plan.scale};
            return true;
        }

        bool exportTiffRegionToBaselineJpegImpl(const JpegExportRequest& request, JpegExportGeometry& geometry,
                                                std::string& errorMessage) {
            try {
                return runJpegExport(request, geometry, errorMessage);
            } catch (const std::exception& exception) {
                errorMessage = exception.what();
                return false;
            }
        }

        // Les trois TIFF du cache de la mosaïque, et leur dossier s'il ne reste rien dedans. Jamais le fichier
        // qui vient d'être publié : avec un dossier de sortie qui tombe sur le cache, la destination pourrait être
        // l'un des trois — le supprimer détruirait l'export lui-même.
        // Ne lève pas : un cache qu'on n'arrive pas à supprimer ne doit pas faire échouer un export réussi.
        // Un fichier n'est un cache que si `fusion` l'a dit : son dossier porte DataNs::MOSAIC_CACHE_MARKER, déposé
        // par fusion là où il écrit. Le nom du dossier ne suffit pas : une mosaïque venue d'ailleurs (checkpoint
        // d'une version qui écrivait dans un dossier choisi par l'utilisateur, même nommé « mosaic ») n'a pas ce
        // marqueur, et elle n'est jamais supprimée.
        bool isInMosaicCache(const FsNs::path& path) {
            std::error_code errorCode;
            return !path.empty() && FsNs::is_regular_file(path.parent_path() / DataNs::MOSAIC_CACHE_MARKER, errorCode);
        }

        std::size_t removeMosaicCacheFiles(const DataNs::Mosaic& mosaic, const FsNs::path& exportedPath) {
            std::size_t removedCount = 0;
            std::error_code errorCode;
            for (const FsNs::path& path : {mosaic.imagePath, mosaic.provenancePath, mosaic.maskPath}) {
                if (path.empty() || !isInMosaicCache(path) || FsNs::equivalent(path, exportedPath, errorCode))
                    continue;
                if (FsNs::remove(path, errorCode)) ++removedCount;
            }
            // Le marqueur ne part qu'une fois les trois fichiers partis (il doit continuer à les désigner sinon),
            // puis le dossier, que FsNs::remove ne supprime que s'il est vide : il peut contenir autre chose.
            const bool allGone = !FsNs::exists(mosaic.imagePath, errorCode) &&
                                 !FsNs::exists(mosaic.provenancePath, errorCode) && !FsNs::exists(mosaic.maskPath, errorCode);
            if (removedCount > 0 && allGone) {
                const FsNs::path directory = mosaic.imagePath.parent_path();
                FsNs::remove(directory / DataNs::MOSAIC_CACHE_MARKER, errorCode);
                FsNs::remove(directory, errorCode);
            }
            return removedCount;
        }

        bool publishJpegMosaic(const FsNs::path& sourcePath, const FsNs::path& imagePath, ExportOutput& output,  // NOLINT(readability-function-size)
                               std::string& errorMessage, bool replaceExisting = true, int maximumSide = JPEG_MAX_SIDE) {
            JpegExportGeometry geometry;
            const JpegExportRequest request{sourcePath, cv::Rect(), imagePath, maximumSide, replaceExisting};
            if (!exportTiffRegionToBaselineJpegImpl(request, geometry, errorMessage)) return false;
            output = {imagePath, geometry.writtenSize, false};
            return true;
        }

        struct ExportContext {
            const DataNs::Mosaic& mosaic;
            const DataNs::TileList* tiles;   // nul si le DataStore n'a pas de tuiles ; requis pour les calques
            const Json& config;
            ExportOutput& output;
            Json& result;
        };

        // Un calque par tuile : son identifiant est celui que `fusion` écrit dans la carte de provenance.
        bool collectLayers(const ExportContext& context, std::vector<IONs::PhotoshopLayer>& layers,
                           std::string& errorMessage) {
            if (!context.tiles) {
                errorMessage = "Photoshop layers require the source tile list (input \"tiles\")";
                return false;
            }
            layers.reserve(context.tiles->size());
            for (const auto& tile : *context.tiles) {
                if (!tile) {
                    errorMessage = "Photoshop export received a null source tile";
                    return false;
                }
                layers.push_back({tile->getId(), IONs::pathToUtf8(tile->getSource().filename())});
            }
            return true;
        }

        bool writePhotoshopMosaic(const ExportContext& context, const FsNs::path& imagePath, bool isLargeDocument,
                                  std::string& errorMessage) {
            IONs::PhotoshopExportRequest request;
            request.sourceTiffPath = context.mosaic.imagePath;
            request.region = cv::Rect({0, 0}, context.mosaic.canvasSize);
            request.destinationPath = imagePath;
            request.isLargeDocument = isLargeDocument;
            // Le nom vient d'être choisi libre ; un autre run qui le prendrait entre-temps n'est pas écrasé : la
            // collision est signalée (« destination already exists »).
            request.replaceExisting = configuredBool(context.config, "replaceExisting", false);
            request.splitLayers = configuredBool(context.config, "splitLayers", true);
            if (request.splitLayers) {
                request.provenanceTiffPath = context.mosaic.provenancePath;
                request.maskTiffPath = context.mosaic.maskPath;
                if (!collectLayers(context, request.layers, errorMessage)) return false;
            }
            return IONs::writePhotoshopDocument(request, errorMessage);
        }

        FsNs::path previewPathFor(const FsNs::path& imagePath) {
            return imagePath.parent_path() / IONs::pathFromUtf8(IONs::pathToUtf8(imagePath.stem()) + "_preview.jpg");
        }

        bool writeTiffMosaic(const ExportContext& context, const FsNs::path& imagePath, std::string& errorMessage) {
            const bool replaceExisting = configuredBool(context.config, "replaceExisting", false);
            IONs::TiledTiffOptions options;
            options.compression = configuredCompression(context.config);
            options.replaceExisting = replaceExisting;
            bool isBigTiff = false;
            if (!IONs::createPyramidalTiledTiffFromTiff(
                    context.mosaic.imagePath, context.mosaic.maskPath, imagePath,
                    configuredBool(context.config, "alpha", false), configuredBool(context.config, "pyramid", true),
                    options, errorMessage, {}, &isBigTiff)) return false;

            if (configuredBool(context.config, "preview", true)) {
                const FsNs::path previewPath = previewPathFor(imagePath);
                JpegExportGeometry preview;
                if (!exportTiffRegionToBaselineJpegImpl(
                        {imagePath, cv::Rect(), previewPath, TIFF_PREVIEW_MAXIMUM_SIDE, replaceExisting},
                        preview, errorMessage)) {
                    std::error_code ignored;
                    FsNs::remove(imagePath, ignored);
                    return false;
                }
                context.result["preview"] = {{"path", IONs::pathToUtf8(previewPath)},
                                             {"canvasSize", {preview.writtenSize.width, preview.writtenSize.height}}};
            }

            context.output = {imagePath, context.mosaic.canvasSize, isBigTiff};
            return true;
        }

        bool writeExport(const ExportContext& context, ExportFormat format, const FsNs::path& imagePath,
                         std::string& errorMessage) {
            switch (format) {
                case ExportFormat::Jpeg:
                    return publishJpegMosaic(context.mosaic.imagePath, imagePath, context.output, errorMessage,
                                             configuredBool(context.config, "replaceExisting", false));
                case ExportFormat::Psd: return writePhotoshopMosaic(context, imagePath, false, errorMessage);
                case ExportFormat::Psb: return writePhotoshopMosaic(context, imagePath, true, errorMessage);
                case ExportFormat::Tiff: break;
            }
            return writeTiffMosaic(context, imagePath, errorMessage);
        }

        void publishResult(const ExportContext& context, ExportFormat format, const FsNs::path& imagePath) {
            if (format == ExportFormat::Psd || format == ExportFormat::Psb)
                context.output = {imagePath, context.mosaic.canvasSize, false};
            context.result["image"] = {{"path", IONs::pathToUtf8(imagePath)},
                                       {"bigTiff", context.output.isBigTiff},
                                       {"format", formatName(format)}};
            context.result["canvasSize"] = {context.output.canvasSize.width, context.output.canvasSize.height};
            // Pas après un JPEG : 8 bits avec perte, il ne remplace pas la mosaïque 16 bits. TIFF, PSD et PSB gardent
            // tous les pixels 16 bits.
            if (format != ExportFormat::Jpeg && configuredRemoveMosaicCache(context.config))
                context.result["removedMosaicCacheFiles"] = removeMosaicCacheFiles(context.mosaic, imagePath);
        }

        bool exportMosaic(const ExportContext& context) {
            TiffHeader header;
            std::string errorMessage;
            ExportFormat format = ExportFormat::Tiff;
            if (!validateMosaicImage(context.mosaic, header, errorMessage) ||
                !resolveFormat(context.config, context.mosaic.canvasSize, format, errorMessage)) {
                context.result["error"] = errorMessage;
                return false;
            }
            FsNs::path directory;
            if (!prepareOutputDirectory(context.config, directory, context.result)) return false;
            const bool replaceExisting = configuredBool(context.config, "replaceExisting", false);
            const FsNs::path imagePath = replaceExisting
                ? (directory / IONs::pathFromUtf8(exportFilename(context.config, format)))
                : nextExportPath(directory, exportFilename(context.config, format),
                                 format == ExportFormat::Tiff && configuredBool(context.config, "preview", true));
            if (!writeExport(context, format, imagePath, errorMessage)) {
                context.result["error"] = errorMessage;
                return false;
            }
            publishResult(context, format, imagePath);
            return true;
        }

        // Formats que le dernier export a pu prendre. Sans la mosaïque (reprise dont l'entrée n'est pas encore
        // chargée), "auto" sans extension a pu écrire un TIFF ou un PSB.
        std::vector<ExportFormat> candidateFormats(const Json& configJson, const DataNs::Mosaic* mosaic) {
            ExportFormat format = ExportFormat::Tiff;
            std::string ignored;
            const cv::Size canvasSize = mosaic ? mosaic->canvasSize : cv::Size(1, 1);
            if (!resolveFormat(configJson, canvasSize, format, ignored)) return {};
            if (!mosaic && formatDependsOnSize(configJson)) return {ExportFormat::Tiff, ExportFormat::Psb};
            return {format};
        }

        // Dernier export présent sur le disque : celui de rang maximal, et le plus récent si deux formats sont
        // possibles.
        std::optional<FsNs::path> latestExistingExport(const Json& configJson, const DataNs::Mosaic* mosaic) {
            const bool replaceExisting = configuredBool(configJson, "replaceExisting", false);
            std::optional<FsNs::path> newest;
            FsNs::file_time_type newestTime{};
            for (const ExportFormat format : candidateFormats(configJson, mosaic)) {
                std::error_code errorCode;
                FsNs::path path;
                if (replaceExisting) {
                    path = configuredOutputDirectory(configJson) / IONs::pathFromUtf8(exportFilename(configJson, format));
                    if (!FsNs::exists(path, errorCode)) continue;
                } else {
                    const ExportName name = splitExportName(configuredOutputDirectory(configJson), exportFilename(configJson, format));
                    const auto rank = latestExportRank(name);
                    if (!rank) continue;
                    path = exportPath(name, *rank);
                }
                const FsNs::file_time_type time = FsNs::last_write_time(path, errorCode);
                if (errorCode || (newest && time <= newestTime)) continue;
                newest = path;
                newestTime = time;
            }
            return newest;
        }

    }

    bool shouldExportAsPsb(cv::Size canvasSize) {
        if (canvasSize.width <= 0 || canvasSize.height <= 0) return false;
        const auto rawBytes = static_cast<std::uint64_t>(canvasSize.width) * static_cast<std::uint64_t>(canvasSize.height) *
                              RGB_CHANNELS * sizeof(std::uint16_t);
        return rawBytes > PSB_THRESHOLD_BYTES;
    }

    bool isExportPathOccupied(const std::filesystem::path& imagePath, bool reservePreview) {
        std::error_code errorCode;
        if (FsNs::exists(imagePath, errorCode)) return true;
        if (!reservePreview) return false;
        return FsNs::exists(previewPathFor(imagePath), errorCode);
    }

    bool exportTiffRegionToBaselineJpeg(const std::filesystem::path& tiffPath,  // NOLINT(readability-function-size)
                                        const cv::Rect& region,
                                        const std::filesystem::path& outputPath,
                                        std::string& errorMessage,
                                        int maximumSide, bool replaceExisting, JpegExportGeometry *geometry) {
        JpegExportGeometry ignored;
        const JpegExportRequest request{tiffPath, region, outputPath, maximumSide, replaceExisting};
        return exportTiffRegionToBaselineJpegImpl(request, geometry ? *geometry : ignored, errorMessage);
    }

    bool pathsReferToSameFile(const FsNs::path& firstPath, const FsNs::path& secondPath) {
        std::error_code resolvedError;
        const FsNs::path resolvedFirst = FsNs::weakly_canonical(firstPath, resolvedError);
        if (resolvedError) return false;

        resolvedError.clear();
        const FsNs::path resolvedSecond = FsNs::weakly_canonical(secondPath, resolvedError);
        if (!resolvedError && resolvedFirst == resolvedSecond) return true;

        resolvedError.clear();
        const bool equivalent = FsNs::equivalent(firstPath, secondPath, resolvedError);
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

    bool readEightBitTiffBlock(IONs::PyramidalTiffSessionClass& session, const cv::Rect& sourceRegion,
                               cv::Mat& outputBlock, std::string& errorMessage) {
        cv::Mat sourceBlock;
        if (!session.readRegion(0, sourceRegion, sourceBlock, errorMessage)) return false;
        if (sourceBlock.type() != CV_16UC3) {
            errorMessage = "source image must contain 16-bit RGB pixels";
            return false;
        }

        sourceBlock.convertTo(outputBlock, CV_8UC3, 1.0 / SIXTEEN_TO_EIGHT_BIT_DIVISOR);
        return true;
    }

    bool writeEightBitTiffRegion(IONs::PyramidalTiffSessionClass& session, const cv::Rect& exportRegion,
                                 IONs::TiledTiffWriterClass& writer, std::string& errorMessage) {
        for (int offsetY = 0; offsetY < exportRegion.height; offsetY += DataNs::BLOCK_SIZE) {
            for (int offsetX = 0; offsetX < exportRegion.width; offsetX += DataNs::BLOCK_SIZE) {
                const cv::Rect blockInExport(offsetX, offsetY,
                                             std::min(DataNs::BLOCK_SIZE, exportRegion.width - offsetX),
                                             std::min(DataNs::BLOCK_SIZE, exportRegion.height - offsetY));
                cv::Mat outputBlock;
                if (!readEightBitTiffBlock(session, blockInExport + exportRegion.tl(), outputBlock, errorMessage) ||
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
            writer.setResolution(IONs::readTiffResolution(tiffPath));
            if (!writer.open(outputPath, exportRegion.size(), CV_8UC3, errorMessage)) return false;

            IONs::PyramidalTiffSessionClass session(tiffPath);
            if (!session.open(errorMessage)) return false;
            if (!writeEightBitTiffRegion(session, exportRegion, writer, errorMessage)) return false;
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
                                 {"string", "compression", initialInput.compression},
                                 {"string", "format", initialInput.format},
                                 {"bool", "splitLayers", initialInput.splitLayers},
                                 {"bool", "replaceExisting", initialInput.replaceExisting}};
        stepConfig.inputs = {{"Mosaic", "mosaic"}, {"Tiles", "tiles"}};
        stepConfig.outputs = {{"ExportedImage", EXPORTED_IMAGE_KEY}};
        configJson = stepConfig;
    }

    // Le checkpoint de l'export reste valable tant que le dernier fichier exporté (celui de rang maximal, voir
    // nextExportPath) est là, inchangé. Après execute(), c'est le fichier qui vient d'être écrit ; avant (reprise d'un
    // run), on le retrouve sur le disque d'après les paramètres. Les deux coïncident tant que personne ne touche au
    // dossier : la reprise ne refait pas une copie de plus. Fichier supprimé ou modifié : l'export est refait.
    Json ExportStepClass::externalInputsFingerprint() const {
        try {
            FsNs::path imagePath = output.imagePath;
            if (imagePath.empty()) {
                const DataNs::Mosaic* mosaic =
                    dataStore && dataStore->has("mosaic") ? &dataStore->get<DataNs::Mosaic>("mosaic") : nullptr;
                const auto latest = latestExistingExport(configJson, mosaic);
                if (!latest) return Json();
                imagePath = *latest;
            }
            Json imageFingerprint = IONs::computeFileFingerprint(imagePath);
            if (formatFromExtension(IONs::pathToUtf8(imagePath.extension())) == ExportFormat::Tiff &&
                configuredBool(configJson, "preview", true)) {
                const FsNs::path previewPath = previewPathFor(imagePath);
                return {{"image", imageFingerprint},
                        {"preview", FsNs::exists(previewPath) ? IONs::computeFileFingerprint(previewPath) : Json()}};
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
            // Après un échec, un step suivant ne doit pas relire le fichier d'un export précédent.
            dataStore->replace(EXPORTED_IMAGE_KEY, DataNs::ExportedImage{});
            const auto& mosaic = dataStore->get<DataNs::Mosaic>("mosaic");
            const std::string sourceFingerprint = IONs::computeFileFingerprint(mosaic.imagePath).dump();
            const DataNs::TileList* tiles =
                dataStore->has("tiles") ? &dataStore->get<DataNs::TileList>("tiles") : nullptr;
            if (!exportMosaic({mosaic, tiles, configJson, output, result})) return false;
            dataStore->replace(EXPORTED_IMAGE_KEY,
                               DataNs::ExportedImage{IONs::pathFromUtf8(result.at("image").at("path").get<std::string>()),
                                                     result.at("image").at("format").get<std::string>(),
                                                     sourceFingerprint});
            return true;
        } catch (const std::exception& exception) {
            result["error"] = exception.what();
            return false;
        }
    }

}
