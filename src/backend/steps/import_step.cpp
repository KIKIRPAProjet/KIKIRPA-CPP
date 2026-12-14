// src/backend/steps/import_step.cpp
#include "steps/import_step.h"

#include "core/config/pipeline_config.h"
#include "core/data/tile.h"
#include "core/io/pyramid_cache.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"
#include "core/memory/import_memory.h"
#include "core/step/step.h"

#include <nlohmann/json.hpp>
#include <opencv2/core/check.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace StepsNs {

    namespace fs = std::filesystem;

    namespace {

        // Identifiant de phase transmis à StepClass::reportProgress pendant la création des pyramides.
        constexpr const char* PYRAMID_PROGRESS_PHASE = "pyramids";

        // D'où vient la case d'une tuile.
        enum class CellSource : std::uint8_t {
            List,        // la liste `tiles`
            FileName,    // le nom du fichier, lu avec `format`
            NameOrder    // l'ordre des noms, rangés ligne par ligne sur `columns` colonnes
        };

        const char* cellSourceName(CellSource cellSource) {
            switch (cellSource) {
                case CellSource::List: return "list";
                case CellSource::FileName: return "fileName";
                case CellSource::NameOrder: return "nameOrder";
            }
            return "";
        }

        // Une image retenue et sa case dans la grille.
        struct ImageFile {
            fs::path filePath;
            int row = 0;
            int column = 0;
            CellSource cellSource = CellSource::FileName;
            IONs::TileHeader header;

            // Absence : hérite du paramètre global.
            // Valeur 0 : profondeur explicitement inconnue.
            std::optional<int> effectiveBitDepth;

            // Présent uniquement lorsqu'un cache a déjà été validé.
            std::optional<IONs::PyramidCacheEntry> cachedPyramid;
        };

        // Paramètres du step, relus dans la configuration.
        struct ImportParameters {
            fs::path directory;
            fs::path cacheDirectory;
            std::string format;
            int columns = 0;
            Json tiles;
            int effectiveBitDepth = 0;
            MemoryNs::ImportMemoryLimits memoryLimits;
        };

        // Paramètres relus dans la configuration : un JSON chargé après la construction remplace les valeurs par
        // défaut. importConfig garantit que chaque paramètre déclaré existe et a le bon type. `parameter` est
        // StepClass::getParameter, protégé : le step le passe sous forme de lambda.
        template <typename ParameterReader>
        ImportParameters readImportParameters(const ParameterReader& parameter) {
            ImportParameters parameters;
            parameters.directory =
                IONs::pathFromUtf8(parameter("path").template get<std::string>());
            parameters.cacheDirectory =
                IONs::pathFromUtf8(
                    parameter("cacheDirectory").template get<std::string>());
            parameters.format = parameter("format").template get<std::string>();
            parameters.columns = parameter("columns").template get<int>();
            parameters.tiles = parameter("tiles");
            parameters.effectiveBitDepth =
                parameter("effectiveBitDepth").template get<int>();
            parameters.memoryLimits.maximumWorkers =
                parameter("maximumWorkers").template get<int>();
            parameters.memoryLimits.memoryBudgetMiB =
                parameter("memoryBudgetMiB").template get<int>();
            return parameters;
        }

        // Dossier des pyramides : <cacheDirectory>/pyramids, ou celui du cache par défaut du dossier de travail si
        // cacheDirectory est vide (jamais à côté des images). Le même pour l'écriture (execute) et pour l'empreinte
        // (présence de la pyramide).
        fs::path pyramidDirectory(const ImportParameters& parameters) {
            return IONs::pyramidCacheDirectory(parameters.cacheDirectory.empty() ? IONs::defaultCacheDirectory()
                                                                                 : parameters.cacheDirectory);
        }

        bool isTiff(const fs::path& path) {
            std::string extension = IONs::pathToUtf8(path.extension());
            std::transform(extension.begin(), extension.end(), extension.begin(),
                           [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
            return extension == ".tif" || extension == ".tiff";
        }

        // Sans liste, quand aucun nom ne donne sa case : les TIFF du dossier, triés par nom, remplissent la grille ligne par
        // ligne sur `columns` colonnes (le même ordre que l'interface quand les noms ne donnent pas les cases).
        std::vector<ImageFile> listFilesByNameOrder(const fs::path& directory, const std::string& format, int columns) {
            std::vector<fs::path> filePaths;
            for (const auto& entry : fs::directory_iterator(directory))
                if (entry.is_regular_file() && isTiff(entry.path())) filePaths.push_back(entry.path());
            if (filePaths.empty()) throw std::invalid_argument("no TIFF image (.tif or .tiff) in " + IONs::pathToUtf8(directory));
            if (columns <= 0)
                throw std::invalid_argument("no file name in " + IONs::pathToUtf8(directory) + " gives its grid cell with format '" +
                                            format + "': give the number of columns (parameter 'columns') or the list 'tiles'");
            std::sort(filePaths.begin(), filePaths.end());
            std::vector<ImageFile> imageFiles;
            for (std::size_t index = 0; index < filePaths.size(); ++index) {
                const int rank = static_cast<int>(index);
                imageFiles.push_back({
                        filePaths[index],
                        rank / columns,
                        rank % columns,
                        CellSource::NameOrder,
                        {},
                        std::nullopt,
                        std::nullopt
                    });
            }
            return imageFiles;
        }

        int parseCoordinate(
            const std::string& text,
            const fs::path& filePath,
            const char* coordinateName) {
            int value = 0;
            const char* end = text.data() + text.size();
            const auto parsed =
                std::from_chars(text.data(), end, value);

            // Garde de la place pour les recherches de voisines row + 1 / column + 1.
            if (parsed.ec != std::errc{} || parsed.ptr != end ||
                value < 0 || value == std::numeric_limits<int>::max())
                throw std::invalid_argument(
                    "invalid " + std::string(coordinateName) +
                    " in file " + IONs::pathToUtf8(filePath) +
                    ": '" + text + "'");

            return value;
        }

        // Sans liste : les fichiers du dossier dont le nom correspond à `format` (groupe 1 = colonne, groupe 2 = ligne) ;
        // les autres sont ignorés. Si aucun nom ne correspond, les cases suivent l'ordre des noms (listFilesByNameOrder).
        std::vector<ImageFile> listFilesWithoutList(const fs::path& directory, const std::string& format, int columns) {
            std::regex filenamePattern;
            try {
                filenamePattern = std::regex(format, std::regex::icase);   // .tif et .TIF
            } catch (const std::regex_error& exception) {
                throw std::invalid_argument("invalid format '" + format + "': " + exception.what());
            }
            if (filenamePattern.mark_count() < 2)
                throw std::invalid_argument("format '" + format + "' needs 2 groups: (column) and (row)");
            std::vector<ImageFile> imageFiles;
            for (const auto& entry : fs::directory_iterator(directory)) {
                const std::string fileName = IONs::pathToUtf8(entry.path().filename());
                std::smatch nameMatch;
                if (!entry.is_regular_file() || !std::regex_match(fileName, nameMatch, filenamePattern)) continue;
                const int row =
                    parseCoordinate(nameMatch[2].str(), entry.path(), "row");
                const int column =
                    parseCoordinate(nameMatch[1].str(), entry.path(), "column");
                imageFiles.push_back({
                        entry.path(),
                        row,
                        column,
                        CellSource::FileName,
                        {},
                        std::nullopt,
                        std::nullopt
                                        });
            }
            return imageFiles.empty() ? listFilesByNameOrder(directory, format, columns) : imageFiles;
        }

        bool hasIntegerField(const Json& entry, const char* name) {
            return entry.contains(name) && entry.at(name).is_number_integer();
        }

        // Mode liste : une entrée { "file", "row", "column" }. Un fichier relatif est cherché dans `directory`.
        // L'identifiant n'est pas dans la liste : import le calcule à partir de la case (voir sortAndCheckGrid).
        // NOLINTNEXTLINE(readability-function-size) -- Validation d'une entrée de liste avec diagnostics contextualisés.
        ImageFile readListedTile(
            const fs::path& directory,
            const Json& entry,
            std::size_t entryIndex) {
            const std::string where =
                "tiles[" + std::to_string(entryIndex) + "]";

            if (!entry.is_object() ||
                !entry.contains("file") ||
                !entry.at("file").is_string() ||
                !hasIntegerField(entry, "row") ||
                !hasIntegerField(entry, "column"))
                throw std::invalid_argument(
                    where +
                    " must be an object { file, row, column } "
                    "(file: string, row and column: integers)");

            const fs::path listedPath =
                IONs::pathFromUtf8(entry.at("file").get<std::string>());
            const fs::path filePath =
                listedPath.is_absolute() ? listedPath : directory / listedPath;

            const int row =
                parseCoordinate(entry.at("row").dump(), filePath, "row");
            const int column =
                parseCoordinate(entry.at("column").dump(), filePath, "column");

            if (!fs::is_regular_file(filePath))
                throw std::invalid_argument(
                    where + ": missing file " + IONs::pathToUtf8(filePath));

            std::optional<int> effectiveBitDepth;
            if (entry.contains("effectiveBitDepth")) {
                if (!entry.at("effectiveBitDepth").is_number_integer())
                    throw std::invalid_argument(
                        where + ": effectiveBitDepth must be an integer");

                effectiveBitDepth = parseCoordinate(
                    entry.at("effectiveBitDepth").dump(),
                    filePath,
                    "effectiveBitDepth");
            }

            return {
                     filePath,
                     row,
                     column,
                     CellSource::List,
                     {},
                     effectiveBitDepth,
                     std::nullopt
                            };
        }

        std::vector<ImageFile> listFilesFromList(const fs::path& directory, const Json& tilesJson) {
            std::vector<ImageFile> imageFiles;
            std::set<fs::path> filePaths;
            for (std::size_t entryIndex = 0; entryIndex < tilesJson.size(); ++entryIndex) {
                imageFiles.push_back(readListedTile(directory, tilesJson.at(entryIndex), entryIndex));
                if (!filePaths.insert(fs::absolute(imageFiles.back().filePath).lexically_normal()).second)
                    throw std::invalid_argument("tiles: file listed twice: " + IONs::pathToUtf8(imageFiles.back().filePath));
            }
            return imageFiles;
        }

        // Images à importer : la liste `tiles` si elle n'est pas vide, sinon les fichiers du dossier (listFilesWithoutList).
        std::vector<ImageFile> listImageFiles(const ImportParameters& parameters) {
            if (!parameters.tiles.is_array()) throw std::invalid_argument("parameter 'tiles' must be an array");
            if (parameters.columns < 0) throw std::invalid_argument("parameter 'columns' must be non-negative");
            return parameters.tiles.empty() ? listFilesWithoutList(parameters.directory, parameters.format, parameters.columns)
                                            : listFilesFromList(parameters.directory, parameters.tiles);
        }

        // Ordre fixe, indépendant de celui du disque ou de la liste : ligne par ligne, puis colonne par colonne.
        // L'identifiant d'une tuile est sa position dans cet ordre (voir execute). Deux tuiles ne peuvent pas occuper
        // la même case.
        void sortAndCheckGrid(std::vector<ImageFile>& imageFiles) {
            std::sort(imageFiles.begin(), imageFiles.end(), [](const ImageFile& first, const ImageFile& second) {
                return first.row != second.row ? first.row < second.row : first.column < second.column;
            });
            for (std::size_t tileIndex = 1; tileIndex < imageFiles.size(); ++tileIndex) {
                const ImageFile& previous = imageFiles[tileIndex - 1];
                const ImageFile& imageFile = imageFiles[tileIndex];
                if (previous.row == imageFile.row && previous.column == imageFile.column)
                    throw std::invalid_argument("two tiles share the grid cell (row " + std::to_string(imageFile.row) + ", column " +
                                                std::to_string(imageFile.column) + "): " + IONs::pathToUtf8(previous.filePath) +
                                                " and " + IONs::pathToUtf8(imageFile.filePath));
            }
        }

        // Dossier des TIFF pyramidaux : créé s'il n'existe pas, puis vérifié (le deuxième appel renvoie false sans
        // erreur si le dossier existe déjà ; une erreur est signalée par errorCode).
        fs::path prepareOutputDirectory(const fs::path& outputDirectory) {
            std::error_code errorCode;
            if (!fs::create_directories(outputDirectory, errorCode) && errorCode)
                throw std::runtime_error("cannot create output directory " + IONs::pathToUtf8(outputDirectory) + ": " + errorCode.message());
            return outputDirectory;
        }

        // Pyramides à générer : leur nombre, et la tuile dont la génération demande le plus de mémoire.
        struct PendingPyramidWork {
            std::size_t taskCount = 0;
            std::uint64_t largestTaskBytes = 0;
            std::string largestFileName;
        };

        // Retient dans chaque ImageFile sa pyramide réutilisable, et résume le travail des autres.
        PendingPyramidWork findPendingPyramids(
            std::vector<ImageFile>& imageFiles,
            const fs::path& outputDirectory) {
            PendingPyramidWork work;
            for (ImageFile& imageFile : imageFiles) {
                IONs::PyramidCacheEntry pyramid;
                std::string errorMessage;
                if (IONs::tryReusePyramidCache(
                    imageFile.filePath, outputDirectory, pyramid, errorMessage)) {
                    imageFile.cachedPyramid = std::move(pyramid);
                    continue;
                }

                imageFile.cachedPyramid.reset();
                ++work.taskCount;
                const std::uint64_t taskBytes = MemoryNs::estimatePyramidMemory(
                    imageFile.header.width,
                    imageFile.header.height,
                    imageFile.header.type);
                if (taskBytes > work.largestTaskBytes) {
                    work.largestTaskBytes = taskBytes;
                    work.largestFileName = IONs::pathToUtf8(imageFile.filePath);
                }
            }
            return work;
        }

        // Choisit la concurrence pour générer les pyramides. Une RAM disponible trop faible ajoute un avertissement ;
        // un budget explicite trop petit lève une erreur qui nomme la tuile.
        std::size_t planPyramidWork(
            const PendingPyramidWork& work,
            const MemoryNs::ImportMemoryLimits& limits,
            Json& warnings) {
            try {
                const MemoryNs::ImportWorkerPlan plan = MemoryNs::chooseImportWorkerCount(
                    work.largestTaskBytes, work.taskCount, limits, MemoryNs::availableMemoryBytes());
                if (plan.memoryIsLow)
                    warnings.push_back({
                        {"file", work.largestFileName},
                        {"reason", "low available memory: pyramids are generated one at a time"}
                        });
                return plan.workerCount;
            }
            catch (const std::runtime_error& exception) {
                throw std::runtime_error(work.largestFileName + ": " + exception.what());
            }
        }

        // NOLINTNEXTLINE(readability-function-size) -- Assemble et valide une fiche depuis un cache réutilisé ou une génération autorisée.
        std::shared_ptr<DataNs::TileClass> createTile(
            const ImageFile& imageFile,
            int tileId,
            const fs::path& outputDirectory) {
            IONs::PyramidCacheEntry pyramid;
            if (imageFile.cachedPyramid) {
                pyramid = *imageFile.cachedPyramid;
            }
            else {
                std::string errorMessage;
                if (!IONs::preparePyramidCache(
                    imageFile.filePath, outputDirectory, pyramid, errorMessage))
                    throw std::runtime_error(
                        "cannot create the pyramid of " +
                        IONs::pathToUtf8(imageFile.filePath) + ": " + errorMessage);
            }

            if (pyramid.width != imageFile.header.width ||
                pyramid.height != imageFile.header.height ||
                pyramid.type != imageFile.header.type)
                throw std::runtime_error(
                    "image properties changed during import: " +
                    IONs::pathToUtf8(imageFile.filePath));

            auto tile = std::make_shared<DataNs::TileClass>(
                tileId, imageFile.filePath, pyramid.pyramidPath,
                pyramid.width, pyramid.height, pyramid.type);
            tile->setGridPosition(imageFile.row, imageFile.column);

            try {
                tile->setIntensityMetadata(
                    pyramid.observedMaximum,
                    imageFile.effectiveBitDepth.value_or(0));
            }
            catch (const std::exception& exception) {
                throw std::runtime_error(
                    IONs::pathToUtf8(imageFile.filePath) + ": " + exception.what());
            }
            return tile;
        }

        // Construit les fiches de toutes les tuiles et remonte l'avancement après chacune. Les tuiles déjà en cache sont
        // traitées d'abord, sur le thread appelant : les lots ne contiennent que des pyramides à générer.
        template <typename ProgressReporter>
        // NOLINTNEXTLINE(readability-function-size) -- Lots bornés, collecte déterministe et progression sur le thread appelant.
        DataNs::TileList createTiles(
            const std::vector<ImageFile>& imageFiles,
            const fs::path& outputDirectory,
            std::size_t workerCount,
            const ProgressReporter& report) {
            const int totalTiles = static_cast<int>(imageFiles.size());
            report({ 0, totalTiles, PYRAMID_PROGRESS_PHASE });

            DataNs::TileList tiles(imageFiles.size());
            std::vector<std::size_t> pendingIndices;
            int completedCount = 0;

            for (std::size_t index = 0; index < imageFiles.size(); ++index) {
                if (!imageFiles[index].cachedPyramid) {
                    pendingIndices.push_back(index);
                    continue;
                }
                tiles[index] = createTile(
                    imageFiles[index], static_cast<int>(index), outputDirectory);
                report({ ++completedCount, totalTiles, PYRAMID_PROGRESS_PHASE });
            }

            if (pendingIndices.empty()) return tiles;

            const std::size_t activeWorkers = std::max<std::size_t>(
                1, std::min(workerCount, pendingIndices.size()));
            if (activeWorkers == 1) {
                for (const std::size_t index : pendingIndices) {
                    tiles[index] = createTile(imageFiles[index], static_cast<int>(index), outputDirectory);
                    report({ ++completedCount, totalTiles, PYRAMID_PROGRESS_PHASE });
                }
                return tiles;
            }

            struct TileCompletion {
                std::size_t index = 0;
                std::shared_ptr<DataNs::TileClass> tile;
                std::exception_ptr error;
            };

            std::atomic<std::size_t> nextPosition{0};
            std::atomic<bool> stopRequested{false};
            std::mutex completionMutex;
            std::condition_variable completionCv;
            std::deque<TileCompletion> completions;
            std::size_t finishedWorkers = 0;

            std::vector<std::thread> workers;
            workers.reserve(activeWorkers);
            struct WorkerJoinGuard {
                std::atomic<bool>& stop;
                std::vector<std::thread>& threads;
                ~WorkerJoinGuard() {
                    stop.store(true, std::memory_order_release);
                    for (std::thread& thread : threads) {
                        if (thread.joinable()) thread.join();
                    }
                }
            } joinGuard{stopRequested, workers};
            for (std::size_t worker = 0; worker < activeWorkers; ++worker) {
                workers.emplace_back([&]() {
                    while (!stopRequested.load(std::memory_order_acquire)) {
                        const std::size_t position = nextPosition.fetch_add(1, std::memory_order_relaxed);
                        if (position >= pendingIndices.size()) break;
                        const std::size_t index = pendingIndices[position];
                        TileCompletion result;
                        result.index = index;
                        try {
                            result.tile = createTile(imageFiles[index], static_cast<int>(index), outputDirectory);
                        } catch (...) {
                            result.error = std::current_exception();
                            stopRequested.store(true, std::memory_order_release);
                        }
                        {
                            std::lock_guard<std::mutex> lock(completionMutex);
                            completions.push_back(std::move(result));
                        }
                        completionCv.notify_one();
                    }
                    {
                        std::lock_guard<std::mutex> lock(completionMutex);
                        ++finishedWorkers;
                    }
                    completionCv.notify_one();
                });
            }

            std::exception_ptr firstError;
            while (true) {
                TileCompletion result;
                bool hasResult = false;
                {
                    std::unique_lock<std::mutex> lock(completionMutex);
                    completionCv.wait(lock, [&]() {
                        return !completions.empty() || finishedWorkers == activeWorkers;
                    });
                    if (!completions.empty()) {
                        result = std::move(completions.front());
                        completions.pop_front();
                        hasResult = true;
                    }
                }
                if (!hasResult) break;
                if (result.error) {
                    if (!firstError) firstError = result.error;
                    continue;
                }
                tiles[result.index] = std::move(result.tile);
                if (!firstError) report({ ++completedCount, totalTiles, PYRAMID_PROGRESS_PHASE });
            }

            for (std::thread& worker : workers) {
                if (worker.joinable()) worker.join();
            }
            if (firstError) std::rethrow_exception(firstError);

            return tiles;
        }

        // Voisines : la tuile voisine existe si la grille contient la colonne ou la ligne adjacente, sinon nullptr
        // (grille incomplète ou bord de la mosaïque).
        void linkNeighbours(const DataNs::TileList& tiles) {
            std::map<std::pair<int, int>, DataNs::TileClass*> tileByGridPosition;   // (ligne, colonne) -> tuile
            for (const auto& tile : tiles) tileByGridPosition[{tile->getGridRow(), tile->getGridColumn()}] = tile.get();
            const auto neighbourAt = [&](int row, int column) -> DataNs::TileClass* {
                const auto entry = tileByGridPosition.find({row, column});
                return entry == tileByGridPosition.end() ? nullptr : entry->second;
            };
            for (const auto& tile : tiles) {
                const int row = tile->getGridRow();
                const int column = tile->getGridColumn();
                tile->setNeighbours(neighbourAt(row, column - 1), neighbourAt(row, column + 1), neighbourAt(row - 1, column), neighbourAt(row + 1, column));
            }
        }

        void validateImageHeader(ImageFile& imageFile) {
            const std::string fileName = IONs::pathToUtf8(imageFile.filePath);
            std::string errorMessage;
            if (!IONs::PyramidalTiffReaderClass(imageFile.filePath).readHeader(
                imageFile.header, errorMessage)) {
                std::string message = "invalid TIFF ";
                message.append(fileName).append(": ").append(errorMessage);
                throw std::invalid_argument(message);
            }

            constexpr int MINIMUM_SIDE = 1 << (DataNs::LEVEL_COUNT - 1);
            if (imageFile.header.width < MINIMUM_SIDE ||
                imageFile.header.height < MINIMUM_SIDE)
                throw std::invalid_argument(
                    "TIFF too small for the pyramid: " + fileName);
        }

        void validateDeclaredDepth(ImageFile& imageFile, int defaultBitDepth) {
            if (!imageFile.effectiveBitDepth.has_value())
                imageFile.effectiveBitDepth = defaultBitDepth;

            DataNs::TileClass validationTile(
                0, imageFile.filePath, {},
                imageFile.header.width, imageFile.header.height,
                imageFile.header.type);

            try {
                validationTile.setIntensityMetadata(
                    -1.0, imageFile.effectiveBitDepth.value());
            }
            catch (const std::exception& exception) {
                throw std::invalid_argument(
                    IONs::pathToUtf8(imageFile.filePath) + ": " + exception.what());
            }
        }

        // Valeur la plus fréquente de la table (valeur -> nombre de tuiles), supposée non vide.
        template <typename Value>
        Value mostFrequentValue(const std::map<Value, int>& countByValue) {
            return std::max_element(
                countByValue.begin(), countByValue.end(),
                [](const auto& first, const auto& second) { return first.second < second.second; })->first;
        }

        std::string describeDimensions(const std::pair<int, int>& dimensions) {
            return std::to_string(dimensions.first) + "x" + std::to_string(dimensions.second);
        }

        // Tuiles dont le type ou les dimensions s'écartent de ceux de la majorité, avec la valeur trouvée et l'attendue.
        Json collectTileDifferences(const std::vector<ImageFile>& imageFiles) {
            std::map<int, int> countByType;
            std::map<std::pair<int, int>, int> countByDimensions;
            for (const ImageFile& imageFile : imageFiles) {
                ++countByType[imageFile.header.type];
                ++countByDimensions[{imageFile.header.width, imageFile.header.height}];
            }
            const int expectedType = mostFrequentValue(countByType);
            const std::pair<int, int> expectedDimensions = mostFrequentValue(countByDimensions);

            Json warnings = Json::array();
            for (const ImageFile& imageFile : imageFiles) {
                const std::string fileName = IONs::pathToUtf8(imageFile.filePath);
                const std::pair<int, int> dimensions{imageFile.header.width, imageFile.header.height};
                if (imageFile.header.type != expectedType)
                    warnings.push_back({
                        {"file", fileName},
                        {"reason", "pixel type differs from most tiles"},
                        {"found", cv::typeToString(imageFile.header.type)},
                        {"expected", cv::typeToString(expectedType)}
                        });
                if (dimensions != expectedDimensions)
                    warnings.push_back({
                        {"file", fileName},
                        {"reason", "dimensions differ from most tiles"},
                        {"found", describeDimensions(dimensions)},
                        {"expected", describeDimensions(expectedDimensions)}
                        });
            }
            return warnings;
        }

        // Lève std::invalid_argument à la première tuile refusée ; renvoie les différences entre tuiles acceptées.
        Json validateImageFiles(
            std::vector<ImageFile>& imageFiles,
            int defaultBitDepth) {
            if (imageFiles.empty())
                throw std::invalid_argument("no image to import");
            if (imageFiles.size() >
                static_cast<std::size_t>(std::numeric_limits<int>::max()))
                throw std::invalid_argument("too many tiles");

            std::set<fs::path> canonicalPaths;
            for (ImageFile& imageFile : imageFiles) {
                const std::string fileName = IONs::pathToUtf8(imageFile.filePath);
                if (!canonicalPaths.insert(fs::canonical(imageFile.filePath)).second)
                    throw std::invalid_argument(
                        "same source file imported more than once: " + fileName);

                validateImageHeader(imageFile);
                validateDeclaredDepth(imageFile, defaultBitDepth);
            }
            return collectTileDifferences(imageFiles);
        }

    }

    // Déclare l'identité du step : son nom, ses paramètres (valeurs par défaut = celles de l'entrée) et la donnée
    // qu'il produit. Il n'a pas d'entrée : il lit directement le disque.
    ImportStepClass::ImportStepClass(const ImportInput& initialInput) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "import";
        stepConfig.parameters = {{"string", "path", initialInput.path}, {"string", "format", initialInput.format},
                                 {"int", "columns", initialInput.columns}, {"json", "tiles", initialInput.tiles},
                                 {"int", "cacheMaxAgeDays", initialInput.cacheMaxAgeDays},
                                 {"string", "cacheDirectory", initialInput.cacheDirectory},
                                 {"int", "effectiveBitDepth", initialInput.effectiveBitDepth},
                                 {"int", "maximumWorkers", initialInput.memoryLimits.maximumWorkers},
                                 {"int", "memoryBudgetMiB", initialInput.memoryLimits.memoryBudgetMiB}};
        stepConfig.outputs = {{"Tiles", "tiles"}};
        configJson = stepConfig;
    }

    // Les images lues sont des données extérieures au pipeline : si l'une change, le checkpoint de ce step n'est plus
    // valable. L'empreinte liste, pour chaque fichier retenu, son nom (son chemin complet en mode liste), sa taille, sa
    // date de modification et la présence de sa pyramide. Elle est triée par nom, car l'ordre de parcours d'un dossier
    // n'est pas garanti. Paramètres invalides ou aucune image : JSON nul (execute() échouera de toute façon).
    //
    // Seule la PRÉSENCE de la pyramide entre dans l'empreinte, jamais sa taille ni sa date : la tâche de fond de
    // l'interface réécrit les pyramides à l'identique avec une date neuve, et le checkpoint serait périmé à chaque
    // passage. Avec la présence seule, un cache supprimé fait rejouer l'import — qui le reconstruit — et un cache
    // réécrit ne change rien.
    Json ImportStepClass::externalInputsFingerprint() const {
        try {
            const ImportParameters parameters = readImportParameters([this](const std::string& name) { return getParameter(name); });
            const fs::path cacheDirectory = pyramidDirectory(parameters);
            std::map<std::string, Json> filesByName;
            for (const ImageFile& imageFile : listImageFiles(parameters)) {
                const bool listed = imageFile.cellSource == CellSource::List;
                const std::string fileName = IONs::pathToUtf8(listed ? imageFile.filePath : imageFile.filePath.filename());
                std::error_code errorCode;
                const bool hasPyramid =
                    fs::exists(IONs::pyramidCachePath(cacheDirectory, imageFile.filePath), errorCode);
                filesByName[fileName] = {static_cast<long long>(fs::file_size(imageFile.filePath)),
                                         static_cast<long long>(fs::last_write_time(imageFile.filePath).time_since_epoch().count()),
                                         hasPyramid};
            }
            Json fingerprint = Json::array();
            for (const auto& [fileName, fileState] : filesByName)
                fingerprint.push_back({fileName, fileState[0], fileState[1], fileState[2]});
            return Json{
                    {"importMetadataVersion", 1},
                    {"files", fingerprint}};
        } catch (const std::exception&) {
            return Json();
        }
    }

    // Étapes : 1. lire les paramètres ; 2. lister et trier les images ; 3. préparer le dossier de sortie ; 4. pour
    // chaque image, créer son TIFF pyramidal et sa fiche ; 5. relier les voisines ; 6. publier les tuiles.
    // NOLINTNEXTLINE(readability-function-size) -- Orchestration de l'import, publication des résultats et gestion de l'échec.
    bool ImportStepClass::execute() {
        result = Json::object();
        output.tiles.clear();
        try {
            const ImportParameters parameters = readImportParameters([this](const std::string& name) { return getParameter(name); });
            if (!fs::is_directory(parameters.directory))
                throw std::invalid_argument("not a directory: " + IONs::pathToUtf8(parameters.directory));
            std::vector<ImageFile> imageFiles = listImageFiles(parameters);
            sortAndCheckGrid(imageFiles);
            result["warnings"] =
                validateImageFiles(imageFiles, parameters.effectiveBitDepth);

            const fs::path outputDirectory = pyramidDirectory(parameters);
            const std::size_t workerCount =
                planPyramidWork(findPendingPyramids(imageFiles, outputDirectory), parameters.memoryLimits, result["warnings"]);

            result["workerCount"] = workerCount;
            result["placement"] = cellSourceName(imageFiles.front().cellSource);

            prepareOutputDirectory(outputDirectory);

            // Aucun worker de génération si tout est en cache.
            // Un lot séquentiel suffit alors pour construire les fiches.
            const std::size_t batchSize =
                std::max(std::size_t{ 1 }, workerCount);

            DataNs::TileList tiles = createTiles(
                imageFiles, outputDirectory, batchSize,
                [this](const StepNs::Progress& progress) {
                    reportProgress(progress);
                });
            linkNeighbours(tiles);
            output.tiles = std::move(tiles);
            // Ménage à la fin, et pas au début : les pyramides de ce run viennent d'avoir un dernier emploi neuf,
            // donc aucune n'est périmée et il n'y a aucune liste d'exclusion à passer. Au début, une pyramide de
            // plus de cacheMaxAgeDays jours aurait été supprimée puis reconstruite aussitôt. Les deux fonctions ne
            // lèvent pas : un cache qu'on n'arrive pas à nettoyer ne doit pas faire échouer un import.
            result["removedCachedFiles"] =
                IONs::removeOrphanPyramids(outputDirectory) +
                IONs::removeStalePyramids(outputDirectory, getParameter("cacheMaxAgeDays").get<int>());
        } catch (const std::exception& exception) {
            result["error"] = exception.what();
            return false;
        }
        result["tiles"] = output.tiles.size();
        if (dataStore) dataStore->replace("tiles", output.tiles);   // copie légère : les TileClass sont des shared_ptr
        return true;
    }

}
