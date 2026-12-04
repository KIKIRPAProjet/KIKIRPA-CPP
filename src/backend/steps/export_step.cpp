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
#include "core/io/psd_writer.h"
#include "core/io/unicode_path.h"

#include <nlohmann/json.hpp>
#include <opencv2/core/types.hpp>
#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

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

        std::string configuredFormat(const Json& configJson) {
            if (!configJson.contains("parameters") || !configJson["parameters"].is_array()) return "tiff";
            for (const Json& parameter : configJson.at("parameters")) {
                if (parameter.value("name", "") == "format" && parameter.contains("value") &&
                    parameter["value"].is_string())
                    return parameter["value"].get<std::string>();
            }
            return "tiff";
        }

        std::string sanitizeFilename(const std::string& filename, const std::string& format) {
            const std::string extension = format == "psb" ? ".psb" : format == "psd" ? ".psd" : ".tif";
            if (filename.empty()) {
                return "mosaic" + extension;
            }
            const fs::path filenamePath = IONs::pathFromUtf8(filename).filename();
            std::string cleanName = IONs::pathToUtf8(filenamePath);
            if (format == "psd" || format == "psb") {
                cleanName = IONs::pathToUtf8(filenamePath.stem()) + extension;
            } else if (filenamePath.extension().empty()) {
                cleanName += extension;
            }
            return cleanName.empty() ? "mosaic" + extension : cleanName;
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

        bool configuredSplitLayers(const Json& configJson) {
            if (!configJson.contains("parameters") || !configJson["parameters"].is_array()) return true;
            for (const Json& parameter : configJson.at("parameters")) {
                if (parameter.value("name", "") == "splitLayers" && parameter.contains("value") &&
                    parameter["value"].is_boolean())
                    return parameter["value"].get<bool>();
            }
            return true;
        }

        std::string configuredFilename(const Json& configJson) {
            const std::string format = configuredFormat(configJson);
            if (!configJson.contains("parameters") || !configJson["parameters"].is_array()) {
                return format == "psb" ? "mosaic.psb" : format == "psd" ? "mosaic.psd" : "mosaic.tif";
            }
            for (const Json& parameter : configJson.at("parameters")) {
                if (parameter.value("name", "") == "filename" && parameter.contains("value") &&
                    parameter["value"].is_string()) {
                    return sanitizeFilename(parameter["value"].get<std::string>(), format);
                }
            }
            return format == "psb" ? "mosaic.psb" : format == "psd" ? "mosaic.psd" : "mosaic.tif";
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
        fs::path nextExportPath(const fs::path& directory, const std::string& filename) {
            const ExportName name = splitExportName(directory, filename);
            const auto latest = latestExportRank(name);
            return exportPath(name, latest ? *latest + 1 : 0);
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

        bool exportMosaic(const DataNs::Mosaic& mosaic, const DataNs::TileList* tiles, const Json& config,
                          ExportOutput& output, Json& result) {
            const std::string format = configuredFormat(config);
            if (format != "tiff" && format != "psd" && format != "psb") {
                result["error"] = "unsupported export format '" + format + "'";
                return false;
            }
            TiffHeader header;
            std::string errorMessage;
            if (!validateMosaicImage(mosaic, header, errorMessage)) {
                result["error"] = errorMessage;
                return false;
            }
            fs::path directory;
            if (!prepareOutputDirectory(config, directory, result)) return false;
            const std::string filename = configuredFilename(config);
            const fs::path imagePath = nextExportPath(directory, filename);
            const cv::Rect imageRegion({0, 0}, mosaic.canvasSize);
            const bool isTiff = format == "tiff";
            const bool splitLayers = configuredSplitLayers(config);
            bool exported = false;
            if (isTiff) {
                exported = IONs::copyFileReplacing(mosaic.imagePath, imagePath, errorMessage);
            } else if (!splitLayers) {
                exported = format == "psb"
                               ? IONs::writeFlattenedPsb(mosaic.imagePath, imageRegion, imagePath, errorMessage)
                               : IONs::writeFlattenedPsd(mosaic.imagePath, imageRegion, imagePath, errorMessage);
            } else {
                if (!tiles) {
                    result["error"] = "Photoshop export requires the source tile list";
                    return false;
                }
                std::vector<IONs::PhotoshopLayer> layers;
                layers.reserve(tiles->size());
                for (const auto& tile : *tiles) {
                    if (!tile) {
                        result["error"] = "Photoshop export received a null source tile";
                        return false;
                    }
                    layers.push_back({tile->getId(), IONs::pathToUtf8(tile->getSource().filename())});
                }
                exported = format == "psb"
                               ? IONs::writePsb(mosaic.imagePath, imageRegion, mosaic.provenancePath,
                                                mosaic.maskPath, layers, imagePath, errorMessage)
                               : IONs::writePsd(mosaic.imagePath, imageRegion, mosaic.provenancePath,
                                                mosaic.maskPath, layers, imagePath, errorMessage);
            }
            if (!exported) {
                result["error"] = errorMessage;
                return false;
            }
            output = {imagePath, mosaic.canvasSize, isTiff ? header.isBigTiff : false};
            result["image"] = {
                {"path", IONs::pathToUtf8(imagePath)},
                {"bigTiff", output.isBigTiff},
                {"format", format}
            };
            result["canvasSize"] = {output.canvasSize.width, output.canvasSize.height};
            // Après la copie seulement : la mosaïque n'est jetable que lorsqu'elle est publiée ailleurs.
            if (configuredRemoveMosaicCache(config))
                result["removedMosaicCacheFiles"] = removeMosaicCacheFiles(mosaic, imagePath);
            return true;
        }

    }

    ExportStepClass::ExportStepClass(const ExportInput& initialInput) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "export";
        stepConfig.parameters = {{"string", "outputDirectory", initialInput.outputDirectory},
                                 {"string", "filename", initialInput.filename},
                                 {"bool", "removeMosaicCache", initialInput.removeMosaicCache},
                                 {"string", "format", initialInput.format},
                                 {"bool", "splitLayers", initialInput.splitLayers}};
        stepConfig.inputs = {{"Mosaic", "mosaic"}, {"Tiles", "tiles"}};
        configJson = stepConfig;
    }

    // Le checkpoint de l'export reste valable tant que le dernier fichier exporté (celui de rang maximal, voir
    // nextExportPath) est là, inchangé. Après execute(), c'est le fichier qui vient d'être écrit ; avant (reprise d'un
    // run), on le retrouve sur le disque d'après les paramètres. Les deux coïncident tant que personne ne touche au
    // dossier : la reprise ne refait pas une copie de plus. Fichier supprimé ou modifié : l'export est refait.
    Json ExportStepClass::externalInputsFingerprint() const {
        try {
            if (!output.imagePath.empty()) return IONs::computeFileFingerprint(output.imagePath);
            const ExportName name = splitExportName(configuredOutputDirectory(configJson), configuredFilename(configJson));
            const auto latest = latestExportRank(name);
            return latest ? IONs::computeFileFingerprint(exportPath(name, *latest)) : Json();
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
            const DataNs::TileList* tiles =
                dataStore->has("tiles") ? &dataStore->get<DataNs::TileList>("tiles") : nullptr;
            return exportMosaic(mosaic, tiles, configJson, output, result);
        } catch (const std::exception& exception) {
            result["error"] = exception.what();
            return false;
        }
    }

}
