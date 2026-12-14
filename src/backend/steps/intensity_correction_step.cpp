// src/backend/steps/intensity_correction_step.cpp
#include "steps/intensity_correction_step.h"

#include "algorithms/brightness_equalization/brightness_equalization_types.h"
#include "algorithms/brightness_equalization/brightness_equalizer.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/unicode_path.h"
#include "core/step/data_store.h"
#include "algorithms/brightness_equalization/preparation.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tile_pixel_reader.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace StepsNs {

    using Json = nlohmann::json;
    using BrightnessEqualizationNs::BrightnessEqualizerClass;
    using BrightnessEqualizationNs::CorrectionMethod;
    using BrightnessEqualizationNs::EqualizationResult;
    using BrightnessEqualizationNs::NeighbourPair;
    using BrightnessEqualizationNs::ReducedTile;

    namespace {

        // Niveau de pyramide lu pour l'estimation : 1/8 de la résolution. Le modèle n'a que (tuiles + 1) inconnues,
        // une image réduite suffit, et une seule image pleine résolution est en mémoire à la fois.
        constexpr int ANALYSIS_LEVEL = 3;
        constexpr int DEFAULT_EFFECTIVE_BIT_DEPTH = 16;

        // Valeurs possibles du paramètre "method".
        constexpr const char* GAIN_METHOD = "gain";
        constexpr const char* GAIN_AND_FIELD_METHOD = "gain-and-field";

        // Convertit le nom de la méthode en méthode de l'algorithme. Vide si le nom est inconnu.
        std::optional<CorrectionMethod> parseMethod(const std::string& methodName) {
            if (methodName == GAIN_METHOD) return CorrectionMethod::GlobalGain;
            if (methodName == GAIN_AND_FIELD_METHOD) return CorrectionMethod::GainAndField;
            return std::nullopt;
        }

        ReducedTile reduceFromSource(const DataNs::TileClass& tile,
                                     const BrightnessEqualizationNs::Parameters& parameters) {
            const cv::Mat pixels = IONs::readTileLevel(tile.getSource(), {}, 0);
            if (pixels.empty())
                throw std::runtime_error("cannot read source image");
            return BrightnessEqualizationNs::PreparationClass::reduceTile(pixels, parameters);
        }

        ReducedTile reduceFromCache(const DataNs::TileClass& tile,
                                    const BrightnessEqualizationNs::Parameters& parameters) {
            const DataNs::Level& fullResolution = tile.getLevel(0);
            const IONs::TilePixelReaderClass reader(tile.getSource(), tile.getTiff());
            // Session persistante sur le fichier contenant le niveau 0 : 1 seule ouverture TIFF par tuile.
            const std::filesystem::path& levelZeroPath =
                reader.readsLevelZeroFromSource() ? tile.getSource() : tile.getTiff();
            IONs::PyramidalTiffSessionClass session(levelZeroPath);
            std::string openError;
            bool sessionReady = session.open(openError);
            if (sessionReady && !reader.readsLevelZeroFromSource()) {
                std::vector<cv::Size> dimensions;
                if (!session.readPyramidDimensions(dimensions, openError) ||
                    static_cast<int>(dimensions.size()) != DataNs::LEVEL_COUNT) {
                    session.close();
                    sessionReady = false;
                }
            }
            const BrightnessEqualizationNs::RegionReader readRegion =
                [&reader, &session, sessionReady](const cv::Rect& region) -> cv::Mat {
                cv::Mat pixels;
                std::string readError;
                if (sessionReady && session.readRegion(0, region, pixels, readError)) return pixels;
                if (!reader.readRegion(0, region, pixels, readError))
                    throw std::runtime_error(readError);
                return pixels;
            };
            return BrightnessEqualizationNs::PreparationClass::reduceTile(
                cv::Size(fullResolution.width, fullResolution.height), readRegion, parameters);
        }

        ReducedTile reduceTile(const DataNs::TileClass& tile,
                               BrightnessEqualizationNs::Parameters parameters) {
            const int importedDepth = tile.getEffectiveBitDepth();
            parameters.effectiveBitDepth = importedDepth == 0 ? DEFAULT_EFFECTIVE_BIT_DEPTH : importedDepth;
            if (!tile.getTiff().empty()) {
                try {
                    return reduceFromCache(tile, parameters);
                } catch (const std::runtime_error&) {
                    // Repartir de la source pour toute la tuile : la réduction partielle du cache est abandonnée.
                    return reduceFromSource(tile, parameters);
                }
            }
            return reduceFromSource(tile, parameters);
        }

        // NOLINTNEXTLINE(readability-function-size) -- Réduction parallèle par tuile avec propagation déterministe d'erreur.
        std::vector<ReducedTile> reduceTiles(const DataNs::TileList& tiles,
                                            const BrightnessEqualizationNs::Parameters& parameters,
                                            std::string& errorMessage) {
            const std::size_t tileCount = tiles.size();
            std::vector<ReducedTile> reducedTiles(tileCount);
            const std::size_t workerCount = std::min<std::size_t>(
                tileCount, std::max<std::size_t>(1, std::thread::hardware_concurrency()));

            if (workerCount <= 1) {
                for (std::size_t index = 0; index < tileCount; ++index) {
                    try {
                        reducedTiles[index] = reduceTile(*tiles[index], parameters);
                    } catch (const std::exception& exception) {
                        errorMessage = "cannot prepare " + IONs::pathToUtf8(tiles[index]->getSource()) +
                                       ": " + exception.what();
                        return {};
                    }
                }
                return reducedTiles;
            }

            std::atomic<std::size_t> nextIndex{0};
            std::atomic<bool> failed{false};
            std::mutex errorMutex;
            std::vector<std::thread> workers;
            workers.reserve(workerCount);
            struct WorkerJoinGuard {
                std::atomic<bool>& stop;
                std::vector<std::thread>& threads;
                ~WorkerJoinGuard() {
                    stop.store(true, std::memory_order_release);
                    for (std::thread& thread : threads) {
                        if (thread.joinable()) thread.join();
                    }
                }
            } joinGuard{failed, workers};
            for (std::size_t worker = 0; worker < workerCount; ++worker) {
                workers.emplace_back([&]() {
                    while (!failed.load(std::memory_order_acquire)) {
                        const std::size_t index = nextIndex.fetch_add(1, std::memory_order_relaxed);
                        if (index >= tileCount) break;
                        try {
                            reducedTiles[index] = reduceTile(*tiles[index], parameters);
                        } catch (const std::exception& exception) {
                            std::lock_guard<std::mutex> lock(errorMutex);
                            if (errorMessage.empty()) {
                                errorMessage = "cannot prepare " + IONs::pathToUtf8(tiles[index]->getSource()) +
                                               ": " + exception.what();
                            }
                            failed.store(true, std::memory_order_release);
                            return;
                        }
                    }
                });
            }
            for (std::thread& worker : workers) {
                if (worker.joinable()) worker.join();
            }
            if (!errorMessage.empty()) return {};
            return reducedTiles;
        }

        // Convertit les appariements en paires de tuiles voisines : les identifiants de tuiles deviennent des indices
        // dans la liste des tuiles. La translation est calculée depuis les positions globales ajustées.
        // Un identifiant inconnu est une erreur de données : la cause est écrite dans errorMessage.
        std::vector<NeighbourPair> buildNeighbourPairs(const DataNs::TileList& tiles,
                                                        const std::vector<DataNs::PairMatches>& pairMatches,
                                                        const std::vector<DataNs::TilePositionData>& positions,
                                                        std::string& errorMessage) {
            std::map<int, int> tileIndexById;
            for (size_t tileIndex = 0; tileIndex < tiles.size(); ++tileIndex)
                tileIndexById[tiles[tileIndex]->getId()] = static_cast<int>(tileIndex);
            std::map<int, cv::Point2d> positionByTileId;
            for (const DataNs::TilePositionData& position : positions)
                positionByTileId[position.tileId] = position.position;

            std::vector<NeighbourPair> neighbourPairs;
            for (const DataNs::PairMatches& pair : pairMatches) {
                const auto tileA = tileIndexById.find(pair.tileIdA);
                const auto tileB = tileIndexById.find(pair.tileIdB);
                if (tileA == tileIndexById.end() || tileB == tileIndexById.end()) {
                    const int unknownId = tileA == tileIndexById.end() ? pair.tileIdA : pair.tileIdB;
                    errorMessage = "matches refer to unknown tile id " + std::to_string(unknownId);
                    return {};
                }
                const auto positionA = positionByTileId.find(pair.tileIdA);
                const auto positionB = positionByTileId.find(pair.tileIdB);
                if (positionA == positionByTileId.end() || positionB == positionByTileId.end()) {
                    errorMessage = "positions are missing for matched tiles " + std::to_string(pair.tileIdA) + " and " +
                                   std::to_string(pair.tileIdB);
                    return {};
                }
                const cv::Point2d translation = positionB->second - positionA->second;
                neighbourPairs.push_back({ tileA->second, tileB->second, translation });
            }
            return neighbourPairs;
        }

        double usefulFractionOfStorage(const DataNs::TileClass& tile) {
            if (tile.getEffectiveBitDepth() == 0) return 1.0;
            return DataNs::effectiveMaximumOf(tile) / DataNs::storageMaximumOf(tile.getType());
        }

        // L'estimation divise chaque tuile par son maximum utile, mais les consommateurs divisent
        // les pixels bruts par le gain. Ramener tous les gains à l'échelle utile la plus large
        // préserve la luminosité de sortie lorsque toutes les tuiles ont la même échelle.
        void convertGainsToStorageScale(DataNs::IntensityCorrection& correction, const DataNs::TileList& tiles) {
            double referenceFraction = 0.0;
            for (const auto& tile : tiles)
                referenceFraction = std::max(referenceFraction, usefulFractionOfStorage(*tile));
            for (std::size_t index = 0; index < tiles.size(); ++index)
                correction.tileGains[index] *= usefulFractionOfStorage(*tiles[index]) / referenceFraction;
            for (const int index : correction.isolatedTileIndices)
                correction.tileGains[static_cast<std::size_t>(index)] = 1.0;
        }

        DataNs::IntensityCorrection toCorrection(const EqualizationResult& estimation, CorrectionMethod method,
                                                  const DataNs::TileList& tiles) {
            DataNs::IntensityCorrection correction;
            correction.tileGains = method == CorrectionMethod::GlobalGain ? estimation.gainsA : estimation.gainsB;
            correction.fieldStrength = estimation.getFieldStrength(method);
            correction.isolatedTileIndices = estimation.isolatedTiles;
            correction.disconnectedComponents = estimation.disconnectedComponents;
            convertGainsToStorageScale(correction, tiles);
            return correction;
        }

        // Contrôle la méthode puis la présence des entrées. Renvoie la cause de l'échec, vide si tout est en ordre.
        std::string checkInputs(const std::string& methodName, StepNs::DataStoreClass* dataStore) {
            if (!parseMethod(methodName))
                return "method must be '" + std::string(GAIN_METHOD) + "' or '" + GAIN_AND_FIELD_METHOD + "', got '" + methodName + "'";
            if (dataStore == nullptr || !dataStore->has("tiles") || !dataStore->has("matches") || !dataStore->has("positions"))
                return "no tiles, matches or positions: run the import, matching and absolute-pos steps first";
            return {};
        }

        // Étapes : 1. créer l'algorithme ; 2. lire et réduire les tuiles ; 3. convertir les appariements en paires ;
        // 4. estimer. Vide, avec la cause dans errorMessage, au premier échec.
        // NOLINTNEXTLINE(readability-function-size) -- the step keeps its ordered pipeline stages together.
        std::optional<DataNs::IntensityCorrection> estimateCorrection(IntensityCorrectionInput input, StepNs::DataStoreClass& dataStore,
            std::string& errorMessage) {
            const std::optional<CorrectionMethod> method = parseMethod(input.method);
            if (!method) {
                errorMessage = "unknown method '" + input.method + "'";
                return std::nullopt;
            }
            // L'estimation reste à l'échelle 1/8 ; la source est lue par bandes
// au niveau 0 pour détecter les saturations avant réduction.
            input.parameters.reductionFactor = 1 << ANALYSIS_LEVEL;
            // L'algorithme valide ses réglages à la construction (std::invalid_argument si l'un est incohérent).
            std::optional<BrightnessEqualizerClass> equalizer;
            try {
                equalizer.emplace(input.parameters);
            }
            catch (const std::invalid_argument& exception) {
                errorMessage = std::string("invalid parameters: ") + exception.what();
                return std::nullopt;
            }
            const auto& tiles = dataStore.get<DataNs::TileList>("tiles");
            const std::vector<ReducedTile> reducedTiles =
                reduceTiles(tiles, input.parameters, errorMessage);
            if (!errorMessage.empty()) return std::nullopt;
            const std::vector<NeighbourPair> neighbourPairs =
                buildNeighbourPairs(tiles, dataStore.get<std::vector<DataNs::PairMatches>>("matches"),
                                    dataStore.get<std::vector<DataNs::TilePositionData>>("positions"), errorMessage);
            if (!errorMessage.empty()) return std::nullopt;

            const std::optional<EqualizationResult> estimation =
                equalizer->estimate(reducedTiles, neighbourPairs, /*computeQualityReports=*/false);
            if (!estimation) {
                errorMessage = equalizer->getFailureReason();
                return std::nullopt;
            }
            return toCorrection(*estimation, *method, tiles);
        }

    }

    // Déclare l'identité du step : son nom, ses 8 paramètres (valeurs par défaut = celles de l'entrée), les données
    // qu'il lit (tuiles et appariements) et celle qu'il produit (correction). Le pipeline s'en sert pour vérifier
    // l'enchaînement. Le paramètre reduction de l'algorithme n'est pas exposé : il est imposé par ANALYSIS_LEVEL.
    IntensityCorrectionStepClass::IntensityCorrectionStepClass(const IntensityCorrectionInput& initialInput) {
        const auto& algorithmParameters = initialInput.parameters;
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "intensity-correction";
        stepConfig.parameters = { {"string", "method", initialInput.method},
                         {"float", "blurSigma", algorithmParameters.blurSigma},
                         {"int", "borderMargin", algorithmParameters.borderMargin},
                         {"float", "lowThreshold", algorithmParameters.lowThreshold},
                         {"float", "highThreshold", algorithmParameters.highThreshold},
                         {"int", "iterationCount", algorithmParameters.iterationCount},
                         {"float", "huberThreshold", algorithmParameters.huberThreshold},
                         {"float", "gaugeWeight", algorithmParameters.gaugeWeight} };
        stepConfig.inputs = { {"Tiles", "tiles"}, {"PairMatches", "matches"}, {"Positions", "positions"} };
        stepConfig.outputs = { {"IntensityCorrection", "intensityCorrection"} };
        configJson = stepConfig;
    }

    // Paramètres relus dans la configuration : un JSON chargé après la construction remplace les valeurs par défaut.
    // Un paramètre absent (JSON écrit avant son ajout) garde la valeur par défaut de IntensityCorrectionInput.
    bool IntensityCorrectionStepClass::readInput(IntensityCorrectionInput& input) {
        auto readParameter = [this](const char* parameterName, auto& value) {
            value = getParameter(parameterName).get<std::decay_t<decltype(value)>>();
        };
        try {
            auto& algorithmParameters = input.parameters;
            readParameter("method", input.method);
            readParameter("blurSigma", algorithmParameters.blurSigma);
            readParameter("borderMargin", algorithmParameters.borderMargin);
            readParameter("lowThreshold", algorithmParameters.lowThreshold);
            readParameter("highThreshold", algorithmParameters.highThreshold);
            readParameter("iterationCount", algorithmParameters.iterationCount);
            readParameter("huberThreshold", algorithmParameters.huberThreshold);
            readParameter("gaugeWeight", algorithmParameters.gaugeWeight);
        }
        catch (const std::exception& exception) {   // mauvais type (Json::exception) ou paramètre absent (out_of_range)
            result["error"] = std::string("invalid option: ") + exception.what();
            return false;
        }
        return true;
    }

    // Étapes : 1. lire et contrôler les paramètres et les entrées ; 2. estimer la correction ; 3. la publier.
    bool IntensityCorrectionStepClass::execute() {
        output = {};
        result = Json::object();

        IntensityCorrectionInput input;
        if (!readInput(input)) return false;
        const std::string inputError = checkInputs(input.method, dataStore);
        if (!inputError.empty()) {
            result["error"] = inputError;
            return false;
        }

        std::string errorMessage;
        const std::optional<DataNs::IntensityCorrection> correction = estimateCorrection(input, *dataStore, errorMessage);
        if (!correction) {
            result["error"] = errorMessage;
            return false;
        }

        output.correction = *correction;
        result["method"] = input.method;
        result["tileCount"] = dataStore->get<DataNs::TileList>("tiles").size();
        result["pairCount"] = dataStore->get<std::vector<DataNs::PairMatches>>("matches").size();
        result["isolatedTiles"] = output.correction.isolatedTileIndices;
        result["disconnectedComponents"] = output.correction.disconnectedComponents;
        dataStore->replace("intensityCorrection", output.correction);   // pour l'assemblage final
        return true;
    }

}
