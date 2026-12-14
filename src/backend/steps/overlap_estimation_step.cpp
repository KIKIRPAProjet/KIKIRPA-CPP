// src/backend/steps/overlap_estimation_step.cpp
#include "steps/overlap_estimation_step.h"

#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/output.h"
#include "algorithms/stitching/phase_correlation/preparation.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/tile_pixel_reader.h"
#include "steps/manual_pairs_aware.h"
#include "steps/matching_step_utils.h"
#include "steps/phase_correlation_step.h"

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <exception>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace StepsNs {

    namespace {

        using Json = nlohmann::json;

        struct NeighbourPair {
            DataNs::TileClass* tileA;
            DataNs::TileClass* tileB;
            DataNs::Direction direction;
        };

        std::vector<NeighbourPair> findNeighbourPairs(const DataNs::TileList& tiles) {
            std::vector<NeighbourPair> pairs;
            std::set<std::pair<int, int>> visitedPairs;
            for (const auto& tile : tiles) {
                if (!tile) throw std::invalid_argument("overlap-estimation: tile list contains a null tile");
                for (const auto& neighbour : {std::pair{tile->getRight(), DataNs::Direction::Right},
                                               std::pair{tile->getBottom(), DataNs::Direction::Bottom}}) {
                    DataNs::TileClass* tileB = neighbour.first;
                    if (!tileB) continue;
                    const int firstTileId = tile->getId();
                    const int secondTileId = tileB->getId();
                    const std::pair<int, int> orderedPair{std::min(firstTileId, secondTileId),
                                                          std::max(firstTileId, secondTileId)};
                    if (visitedPairs.insert(orderedPair).second)
                        pairs.push_back({tile.get(), tileB, neighbour.second});
                }
            }
            return pairs;
        }

        constexpr double JSON_ROUNDING = 1000.0;   // recouvrement recalé arrondi au millième dans le résultat

        // Résultat d'une paire : l'estimation, ou la raison de l'échec ; et le recouvrement vu par la mesure.
        struct PairResult {
            std::optional<DataNs::PairOverlapEstimate> estimate;
            std::string failureReason;
            std::optional<OverlapObservation> observation;
        };

        cv::Size levelZeroSize(const DataNs::TileClass& tile) {
            return {tile.getLevel(0).width, tile.getLevel(0).height};
        }

        cv::Mat readFullTile(const DataNs::TileClass& tile) {
            const cv::Mat image = PhaseCorrelationStepClass::readPixels(tile, 0);
            if (image.empty()) throw std::runtime_error("overlap-estimation: cannot read tile image");
            return image;
        }

        // Pixels de `region` (niveau 0) : lecture ciblée dans le cache TIFF, sinon découpe de la tuile entière.
        cv::Mat readBand(const DataNs::TileClass& tile, const cv::Rect& region) {
            // Les tuiles construites sans cache (tests) n'ont pas forcément une source lisible par régions.
            if (tile.getTiff().empty()) return readFullTile(tile)(region).clone();

            cv::Mat pixels;
            std::string errorMessage;
            const IONs::TilePixelReaderClass reader(tile.getSource(), tile.getTiff());
            if (reader.readRegion(0, region, pixels, errorMessage)) return pixels;
            const cv::Mat image = PhaseCorrelationStepClass::readPixels(tile, 0);
            if (image.empty()) throw std::runtime_error("overlap-estimation: cannot read tile region: " + errorMessage);
            return image(region).clone();
        }

        PairResult failedPairResult(const NeighbourPair& pair,
                                    const OverlapEstimationNs::OverlapEstimatorClass& estimator) {
            PairResult failure{std::nullopt, estimator.getFailureReason(), std::nullopt};
            const auto& peak = estimator.getOutOfMarginPeak();
            if (peak.has_value())
                failure.observation = OverlapObservation{pair.direction, peak->overlapFraction, true};
            return failure;
        }

        PairResult estimatedPairResult(const NeighbourPair& pair, const DataNs::OverlapEstimate& estimate,
                                       cv::Size sizeA, cv::Size sizeB) {
            const auto commonAreas = OverlapEstimationNs::OverlapEstimatorClass::computeCommonAreas(
                sizeA, sizeB, estimate.translationBInA);
            if (commonAreas.first.empty() || commonAreas.second.empty())
                return {std::nullopt, "estimated tiles have no common area", std::nullopt};
            return {DataNs::PairOverlapEstimate{pair.tileA->getId(), pair.tileB->getId(), pair.direction, estimate,
                                                commonAreas.first, commonAreas.second},
                    {}, OverlapObservation{pair.direction, estimate.overlapFraction, false}};
        }

        // Mesure sur les bandes lues ; sur les tuiles entières si les bandes ne suffisent pas à délimiter le hors-œuvre.
        std::optional<DataNs::OverlapEstimate> measurePair(const NeighbourPair& pair,
                                                           const OverlapEstimationNs::TileBands& bands,
                                                           const DataNs::PairContext& context,
                                                           OverlapEstimationNs::OverlapEstimatorClass& estimator) {
            const auto estimate = estimator.estimateBands(bands, context);
            if (estimate.has_value() || !estimator.requiresFullTiles()) return estimate;
            return estimator.estimate(readFullTile(*pair.tileA), readFullTile(*pair.tileB), context);
        }

        // Une paire non mesurable ne fait pas échouer le step : sa raison est gardée, et la paire est simplement absente
        // du résultat. Les tuiles de tailles différentes sont mesurées sur les images entières.
        PairResult estimatePair(const NeighbourPair& pair, float overlap,
                                OverlapEstimationNs::OverlapEstimatorClass& estimator,
                                const PhaseCorrelationNs::Parameters& parameters) {
            const DataNs::PairContext context{pair.direction, overlap, std::nullopt};
            const cv::Size tileSize = levelZeroSize(*pair.tileA);
            const cv::Size tileBSize = levelZeroSize(*pair.tileB);
            if (tileSize != tileBSize) {
                const auto estimate = estimator.estimate(readFullTile(*pair.tileA), readFullTile(*pair.tileB), context);
                if (estimate) return estimatedPairResult(pair, *estimate, tileSize, tileBSize);
                return failedPairResult(pair, estimator);
            }

            const double margin = PhaseCorrelationNs::PreparationClass::computeRailMargin(tileSize, pair.direction, parameters);
            const PhaseCorrelationNs::NominalBandRects rectangles =
                PhaseCorrelationNs::PreparationClass::nominalBandRects(pair.direction, tileSize, overlap, margin);
            if (rectangles.readA.empty() || rectangles.readB.empty())
                return {std::nullopt, PhaseCorrelationNs::OutputClass::describeStripsFailure(context, parameters),
                        std::nullopt};

            const OverlapEstimationNs::TileBands bands{readBand(*pair.tileA, rectangles.readA),
                                                       readBand(*pair.tileB, rectangles.readB), tileSize, rectangles};
            const auto estimate = measurePair(pair, bands, context, estimator);
            if (estimate.has_value()) return estimatedPairResult(pair, estimate.value(), tileSize, tileBSize);
            return failedPairResult(pair, estimator);
        }

        const char* directionName(DataNs::Direction direction) {
            return direction == DataNs::Direction::Bottom ? "Bottom" : "Right";
        }

        struct CalibrationRetryContext {
            const std::vector<NeighbourPair>& pairs;
            OverlapEstimationNs::OverlapEstimatorClass& estimator;
            const PhaseCorrelationNs::Parameters& parameters;
            std::vector<PairResult>& results;
        };

        constexpr std::size_t MAX_PAIR_WORKERS = 4;

        std::size_t choosePairWorkerCount(std::size_t taskCount) {
            if (taskCount <= 1) return 1;
            const unsigned int hw = std::thread::hardware_concurrency();
            const std::size_t limit = hw > 1 ? std::min<std::size_t>(hw, MAX_PAIR_WORKERS) : 1;
            return std::min(taskCount, limit);
        }

        // NOLINTNEXTLINE(readability-function-size) -- Reprise parallèle des paires en échec après recalibration.
        int retryPairsForDirection(CalibrationRetryContext& context, DataNs::Direction direction, double calibrated) {
            std::vector<std::size_t> retryIndices;
            for (std::size_t index = 0; index < context.pairs.size(); ++index) {
                if (context.pairs[index].direction == direction && !context.results[index].estimate)
                    retryIndices.push_back(index);
            }
            if (retryIndices.empty()) return 0;

            std::vector<PairResult> retryResults(retryIndices.size());
            const std::size_t workerCount = choosePairWorkerCount(retryIndices.size());
            if (workerCount <= 1) {
                for (std::size_t i = 0; i < retryIndices.size(); ++i) {
                    retryResults[i] = estimatePair(context.pairs[retryIndices[i]], static_cast<float>(calibrated),
                                                   context.estimator, context.parameters);
                }
            } else {
                std::atomic<std::size_t> nextIndex{0};
                std::mutex exceptionMutex;
                std::exception_ptr firstException;
                std::vector<std::thread> workers;
                workers.reserve(workerCount);
                struct WorkerJoinGuard {
                    std::atomic<std::size_t>& next;
                    std::size_t stopValue;
                    std::vector<std::thread>& threads;
                    ~WorkerJoinGuard() {
                        next.store(stopValue);
                        for (std::thread& thread : threads) {
                            if (thread.joinable()) thread.join();
                        }
                    }
                } joinGuard{nextIndex, retryIndices.size(), workers};
                for (std::size_t w = 0; w < workerCount; ++w) {
                    workers.emplace_back([&]() {
                        OverlapEstimationNs::OverlapEstimatorClass localEstimator(context.parameters);
                        while (true) {
                            const std::size_t slot = nextIndex.fetch_add(1);
                            if (slot >= retryIndices.size()) break;
                            try {
                                retryResults[slot] = estimatePair(context.pairs[retryIndices[slot]],
                                                                  static_cast<float>(calibrated),
                                                                  localEstimator, context.parameters);
                            } catch (...) {
                                const std::lock_guard<std::mutex> lock(exceptionMutex);
                                if (!firstException) firstException = std::current_exception();
                                nextIndex.store(retryIndices.size());
                                break;
                            }
                        }
                    });
                }
                for (std::thread& worker : workers) worker.join();
                if (firstException) std::rethrow_exception(firstException);
            }

            int recoveredCount = 0;
            for (std::size_t i = 0; i < retryIndices.size(); ++i) {
                if (retryResults[i].estimate.has_value()) {
                    context.results[retryIndices[i]] = std::move(retryResults[i]);
                    ++recoveredCount;
                }
            }
            return recoveredCount;
        }

        Json calibrationRecord(const OverlapEstimationInput& input, DataNs::Direction direction, double calibrated,
                              int recoveredCount) {
            return {{"dir", directionName(direction)},
                    {"nominal", std::round(overlapForDirection(direction, input.overlap, input.verticalOverlap) *
                                           JSON_ROUNDING) /
                                    JSON_ROUNDING},
                    {"calibrated", std::round(calibrated * JSON_ROUNDING) / JSON_ROUNDING},
                    {"recoveredPairs", recoveredCount}};
        }

        // Recalage du recouvrement nominal (voir calibrateOverlap) : pour chaque direction recalée, les paires refusées
        // sont estimées une seconde fois au recouvrement recalé. Le détail va dans result["overlapCalibration"].
        void retryWithCalibratedOverlaps(CalibrationRetryContext& retryContext, const OverlapEstimationInput& input,
                                         Json& result) {
            std::vector<OverlapObservation> observations;
            for (const PairResult& pairResult : retryContext.results)
                if (pairResult.observation) observations.push_back(*pairResult.observation);

            for (const DataNs::Direction direction : {DataNs::Direction::Right, DataNs::Direction::Bottom}) {
                const std::optional<double> calibrated = calibrateOverlap(observations, direction);
                if (!calibrated.has_value()) continue;
                const int recoveredCount = retryPairsForDirection(retryContext, direction, calibrated.value());
                result["overlapCalibration"].push_back(calibrationRecord(input, direction, calibrated.value(), recoveredCount));
            }
        }

        // Estimations réussies dans `estimates`, raisons des échecs dans result["failures"].
        void collectResults(const std::vector<NeighbourPair>& pairs, const std::vector<PairResult>& results,
                            DataNs::OverlapEstimates& estimates, Json& result) {
            for (std::size_t index = 0; index < pairs.size(); ++index) {
                const std::optional<DataNs::PairOverlapEstimate>& estimate = results[index].estimate;
                if (estimate.has_value()) {
                    estimates.push_back(*estimate);
                } else {
                    result["failures"].push_back({{"idA", pairs[index].tileA->getId()},
                                                  {"idB", pairs[index].tileB->getId()},
                                                  {"dir", directionName(pairs[index].direction)},
                                                  {"reason", results[index].failureReason}});
                }
            }
        }

        // Paire sans recouvrement trouvé, lue dans result["failures"] : à la fin d'une mesure comme à la reprise.
        struct MissingPair {
            int idA = 0;
            int idB = 0;
            DataNs::Direction direction = DataNs::Direction::Right;
        };

        // Liste des paires `direction` de `pairs`, au format "1-2, 3-4" ; vide s'il n'y en a pas.
        std::string pairListFor(const std::vector<MissingPair>& pairs, DataNs::Direction direction) {
            std::string pairList;
            for (const MissingPair& pair : pairs) {
                if (pair.direction != direction) continue;
                if (!pairList.empty()) pairList += ", ";
                pairList += std::to_string(pair.idA) + "-" + std::to_string(pair.idB);
            }
            return pairList;
        }

        // Message d'arrêt : les paires en cause (`blocking`), par direction, et le recouvrement à augmenter. Les raisons
        // détaillées restent dans result["failures"].
        std::string describeMissingOverlaps(const std::vector<MissingPair>& blocking, std::size_t pairCount,
                                            const OverlapEstimationInput& input) {
            std::string message = "overlap-estimation : le recouvrement n'a pas été trouvé pour certaines paires de tuiles.";
            for (const DataNs::Direction direction : {DataNs::Direction::Right, DataNs::Direction::Bottom}) {
                const std::string pairList = pairListFor(blocking, direction);
                if (pairList.empty()) continue;
                const bool horizontal = direction == DataNs::Direction::Right;
                const long percent = std::lround(
                    static_cast<double>(overlapForDirection(direction, input.overlap, input.verticalOverlap)) * 100.0);
                message += std::string("\n- Paires ") + (horizontal ? "horizontales" : "verticales") + " (" + pairList +
                           ") : augmentez le recouvrement " + (horizontal ? "horizontal" : "vertical") +
                           " (actuellement " + std::to_string(percent) + " %).";
            }
            message += "\n" + std::to_string(blocking.size()) + " paire(s) sur " + std::to_string(pairCount) +
                       " sans recouvrement ni points d'alignement saisis. Augmentez le recouvrement dans l'onglet Grille, ou "
                       "saisissez les points d'alignement de ces paires, puis relancez l'assemblage.";
            return message;
        }

        std::vector<MissingPair> readMissingPairs(const Json& result) {
            std::vector<MissingPair> missing;
            if (!result.is_object() || !result.contains("failures") || !result.at("failures").is_array()) return missing;
            for (const Json& failure : result.at("failures")) {
                const DataNs::Direction direction =
                    failure.value("dir", std::string()) == "Bottom" ? DataNs::Direction::Bottom : DataNs::Direction::Right;
                missing.push_back({failure.value("idA", 0), failure.value("idB", 0), direction});
            }
            return missing;
        }

        // Une seule paire sans recouvrement trouvé (même après recalage) arrête l'exécution, sauf si l'utilisateur a
        // saisi ses points d'alignement : manual-matches la relie alors, l'appariement partant du recouvrement nominal.
        // Ces paires-là sont citées dans result["manualPairs"] (recalculé à chaque appel). Renvoie le message d'arrêt,
        // vide si aucune paire n'arrête le step. Sert à la fin d'une mesure et à la reprise (checkRestoredResult).
        std::string checkMissingPairs(const OverlapEstimationInput& input, const ManualPairsAwareClass& manualPairs,
                                      Json& result) {
            const std::vector<MissingPair> missing = readMissingPairs(result);
            std::vector<MissingPair> blocking;
            Json coveredPairs = Json::array();
            for (const MissingPair& pair : missing) {
                if (manualPairs.isManuallyCorrected(pair.idA, pair.idB))
                    coveredPairs.push_back({{"idA", pair.idA}, {"idB", pair.idB}});
                else
                    blocking.push_back(pair);
            }
            result.erase("manualPairs");
            if (!coveredPairs.empty()) result["manualPairs"] = coveredPairs;
            if (input.allowMissingOverlaps || blocking.empty()) return {};
            return describeMissingOverlaps(blocking, result.value("pairs", std::size_t{0}) + missing.size(), input);
        }

    }

    OverlapEstimationStepClass::OverlapEstimationStepClass(const OverlapEstimationInput& input) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "overlap-estimation";
        stepConfig.parameters = {{"float", "overlap", input.overlap},
                                 {"float", "verticalOverlap", input.verticalOverlap},
                                 {"bool", "overlapCalibration", input.overlapCalibration},
                                 {"bool", "allowMissingOverlaps", input.allowMissingOverlaps},
                                 {"float", "smoothingSigma", input.parameters.smoothingSigma},
                                 {"float", "minimumPeakRatio", input.parameters.minimumPeakRatio},
                                 {"float", "railMargin", input.parameters.railMargin},
                                 {"float", "minimumValidFraction", input.parameters.minimumValidFraction}};
        stepConfig.inputs = {{"Tiles", "tiles"}};
        stepConfig.outputs = {{output.type, output.key}};
        configJson = stepConfig;
    }

    OverlapEstimationInput OverlapEstimationStepClass::readInput() const {
        OverlapEstimationInput input;
        input.overlap = getParameter("overlap").get<float>();
        input.verticalOverlap = getParameter("verticalOverlap").get<float>();
        input.overlapCalibration = getParameter("overlapCalibration").get<bool>();
        try {
            input.allowMissingOverlaps = getParameter("allowMissingOverlaps").get<bool>();
        } catch (const std::out_of_range&) {   // NOLINT(bugprone-empty-catch) : paramètre absent dans un ancien script
            input.allowMissingOverlaps = false;
        }
        input.parameters.smoothingSigma = getParameter("smoothingSigma").get<double>();
        input.parameters.minimumPeakRatio = getParameter("minimumPeakRatio").get<double>();
        input.parameters.railMargin = getParameter("railMargin").get<double>();
        input.parameters.minimumValidFraction = getParameter("minimumValidFraction").get<double>();
        return input;
    }

    bool OverlapEstimationStepClass::execute() {
        output.value.clear();
        result = {{"pairs", 0}, {"failures", Json::array()}};
        try {
            if (!dataStore) throw std::invalid_argument("overlap-estimation: DataStore is not attached");
            dataStore->replace(output.key, DataNs::OverlapEstimates{});

            const OverlapEstimationInput input = readInput();
            const std::string overlapError = checkOverlaps(input.overlap, input.verticalOverlap);
            if (!overlapError.empty()) throw std::invalid_argument("overlap-estimation: " + overlapError);
            return estimatePairs(input);
        } catch (const std::exception& exception) {
            result["error"] = exception.what();
            return false;
        }
    }

    std::string OverlapEstimationStepClass::checkRestoredResult() {
        const std::string error = checkMissingPairs(readInput(), *this, result);
        if (!error.empty()) result["error"] = error;
        return error;
    }

    // NOLINTNEXTLINE(readability-function-size) -- Estimation parallèle de toutes les paires et reprise calibrée.
    bool OverlapEstimationStepClass::estimatePairs(const OverlapEstimationInput& input) {
        // Première passe grossière (au pixel près) : une marge automatique plus large que celle de la corrélation de
        // phase, pour absorber un recouvrement réel éloigné du nominal ; les steps d'appariement affinent ensuite.
        PhaseCorrelationNs::Parameters parameters = input.parameters;
        parameters.automaticRailMarginFraction = OVERLAP_ESTIMATION_MARGIN_FRACTION;
        OverlapEstimationNs::OverlapEstimatorClass estimator(parameters);
        const auto pairs = findNeighbourPairs(dataStore->get<DataNs::TileList>("tiles"));
        if (pairs.empty()) throw std::runtime_error("overlap-estimation: no neighboring tile pairs");

        std::vector<PairResult> results(pairs.size());
        const std::size_t workerCount = choosePairWorkerCount(pairs.size());
        if (workerCount <= 1) {
            for (std::size_t i = 0; i < pairs.size(); ++i) {
                results[i] = estimatePair(pairs[i], overlapForDirection(pairs[i].direction, input.overlap, input.verticalOverlap),
                                          estimator, parameters);
            }
        } else {
            std::atomic<std::size_t> nextIndex{0};
            std::mutex exceptionMutex;
            std::exception_ptr firstException;
            std::vector<std::thread> workers;
            workers.reserve(workerCount);
            struct WorkerJoinGuard {
                std::atomic<std::size_t>& next;
                std::size_t stopValue;
                std::vector<std::thread>& threads;
                ~WorkerJoinGuard() {
                    next.store(stopValue);
                    for (std::thread& thread : threads) {
                        if (thread.joinable()) thread.join();
                    }
                }
            } joinGuard{nextIndex, pairs.size(), workers};
            for (std::size_t w = 0; w < workerCount; ++w) {
                workers.emplace_back([&]() {
                    OverlapEstimationNs::OverlapEstimatorClass localEstimator(parameters);
                    while (true) {
                        const std::size_t i = nextIndex.fetch_add(1);
                        if (i >= pairs.size()) break;
                        try {
                            results[i] = estimatePair(
                                pairs[i], overlapForDirection(pairs[i].direction, input.overlap, input.verticalOverlap),
                                localEstimator, parameters);
                        } catch (...) {
                            const std::lock_guard<std::mutex> lock(exceptionMutex);
                            if (!firstException) firstException = std::current_exception();
                            nextIndex.store(pairs.size());
                            break;
                        }
                    }
                });
            }
            for (std::thread& worker : workers) worker.join();
            if (firstException) std::rethrow_exception(firstException);
        }
        if (input.overlapCalibration) {
            CalibrationRetryContext retryContext{pairs, estimator, parameters, results};
            retryWithCalibratedOverlaps(retryContext, input, result);
        }

        collectResults(pairs, results, output.value, result);
        result["pairs"] = output.value.size();
        const std::string missingError = checkMissingPairs(input, *this, result);
        if (!missingError.empty()) throw std::runtime_error(missingError);
        dataStore->replace(output.key, output.value);
        return true;
    }

}
