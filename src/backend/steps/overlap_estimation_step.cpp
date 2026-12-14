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
#include "steps/matching_step_utils.h"
#include "steps/phase_correlation_step.h"

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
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

        int retryPairsForDirection(CalibrationRetryContext& context, DataNs::Direction direction, double calibrated) {
            int recoveredCount = 0;
            for (std::size_t index = 0; index < context.pairs.size(); ++index) {
                if (context.pairs[index].direction != direction || context.results[index].estimate) continue;
                PairResult retry =
                    estimatePair(context.pairs[index], static_cast<float>(calibrated), context.estimator, context.parameters);
                if (retry.estimate.has_value()) {
                    context.results[index] = std::move(retry);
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
                                                  {"reason", results[index].failureReason}});
                }
            }
        }

        // Message d'arrêt quand des paires restent sans recouvrement trouvé : les paires en cause, par direction, et le
        // recouvrement à augmenter. Les raisons détaillées restent dans result["failures"].
        // `isBlocking(index)` : la paire manquante arrête le step (elle n'a pas de points saisis à la main).
        template <typename IsBlocking>
        std::string describeMissingOverlaps(const std::vector<NeighbourPair>& pairs, const std::vector<PairResult>& results,
                                            const OverlapEstimationInput& input, IsBlocking isBlocking) {
            std::string message = "overlap-estimation : le recouvrement n'a pas été trouvé pour certaines paires de tuiles.";
            std::size_t missingCount = 0;
            for (const DataNs::Direction direction : {DataNs::Direction::Right, DataNs::Direction::Bottom}) {
                std::string pairList;
                for (std::size_t index = 0; index < pairs.size(); ++index) {
                    if (pairs[index].direction != direction || results[index].estimate.has_value() || !isBlocking(index))
                        continue;
                    if (!pairList.empty()) pairList += ", ";
                    pairList += std::to_string(pairs[index].tileA->getId()) + "-" + std::to_string(pairs[index].tileB->getId());
                    ++missingCount;
                }
                if (pairList.empty()) continue;
                const bool horizontal = direction == DataNs::Direction::Right;
                const long percent = std::lround(
                    static_cast<double>(overlapForDirection(direction, input.overlap, input.verticalOverlap)) * 100.0);
                message += std::string("\n- Paires ") + (horizontal ? "horizontales" : "verticales") + " (" + pairList +
                           ") : augmentez le recouvrement " + (horizontal ? "horizontal" : "vertical") +
                           " (actuellement " + std::to_string(percent) + " %).";
            }
            message += "\n" + std::to_string(missingCount) + " paire(s) sur " + std::to_string(pairs.size()) +
                       " sans recouvrement ni points d'alignement saisis. Augmentez le recouvrement dans l'onglet Grille, ou "
                       "saisissez les points d'alignement de ces paires, puis relancez l'assemblage.";
            return message;
        }

    }

    OverlapEstimationStepClass::OverlapEstimationStepClass(const OverlapEstimationInput& input) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "overlap-estimation";
        stepConfig.parameters = {{"float", "overlap", input.overlap},
                                 {"float", "verticalOverlap", input.verticalOverlap},
                                 {"bool", "overlapCalibration", input.overlapCalibration},
                                 {"float", "smoothingSigma", input.parameters.smoothingSigma},
                                 {"float", "minimumPeakRatio", input.parameters.minimumPeakRatio},
                                 {"float", "railMargin", input.parameters.railMargin},
                                 {"float", "minimumValidFraction", input.parameters.minimumValidFraction}};
        stepConfig.inputs = {{"Tiles", "tiles"}};
        stepConfig.outputs = {{output.type, output.key}};
        configJson = stepConfig;
    }

    bool OverlapEstimationStepClass::execute() {
        output.value.clear();
        result = {{"pairs", 0}, {"failures", Json::array()}};
        try {
            if (!dataStore) throw std::invalid_argument("overlap-estimation: DataStore is not attached");
            dataStore->replace(output.key, DataNs::OverlapEstimates{});

            OverlapEstimationInput input;
            input.overlap = getParameter("overlap").get<float>();
            input.verticalOverlap = getParameter("verticalOverlap").get<float>();
            input.overlapCalibration = getParameter("overlapCalibration").get<bool>();
            const std::string overlapError = checkOverlaps(input.overlap, input.verticalOverlap);
            if (!overlapError.empty()) throw std::invalid_argument("overlap-estimation: " + overlapError);

            input.parameters.smoothingSigma = getParameter("smoothingSigma").get<double>();
            input.parameters.minimumPeakRatio = getParameter("minimumPeakRatio").get<double>();
            input.parameters.railMargin = getParameter("railMargin").get<double>();
            input.parameters.minimumValidFraction = getParameter("minimumValidFraction").get<double>();
            return estimatePairs(input);
        } catch (const std::exception& exception) {
            result["error"] = exception.what();
            return false;
        }
    }

    void OverlapEstimationStepClass::setManuallyCorrectedPairs(std::set<std::pair<int, int>> pairs) {
        manuallyCorrectedPairs.clear();
        for (const auto& [firstId, secondId] : pairs)
            manuallyCorrectedPairs.emplace(std::min(firstId, secondId), std::max(firstId, secondId));
    }

    bool OverlapEstimationStepClass::isManuallyCorrected(int tileIdA, int tileIdB) const {
        return manuallyCorrectedPairs.count({std::min(tileIdA, tileIdB), std::max(tileIdA, tileIdB)}) != 0;
    }

    bool OverlapEstimationStepClass::estimatePairs(const OverlapEstimationInput& input) {
        // Première passe grossière (au pixel près) : une marge automatique plus large que celle de la corrélation de
        // phase, pour absorber un recouvrement réel éloigné du nominal ; les steps d'appariement affinent ensuite.
        PhaseCorrelationNs::Parameters parameters = input.parameters;
        parameters.automaticRailMarginFraction = OVERLAP_ESTIMATION_MARGIN_FRACTION;
        OverlapEstimationNs::OverlapEstimatorClass estimator(parameters);
        const auto pairs = findNeighbourPairs(dataStore->get<DataNs::TileList>("tiles"));
        if (pairs.empty()) throw std::runtime_error("overlap-estimation: no neighboring tile pairs");

        std::vector<PairResult> results;
        results.reserve(pairs.size());
        for (const NeighbourPair& pair : pairs)
            results.push_back(estimatePair(pair, overlapForDirection(pair.direction, input.overlap, input.verticalOverlap),
                                           estimator, parameters));
        if (input.overlapCalibration) {
            CalibrationRetryContext retryContext{pairs, estimator, parameters, results};
            retryWithCalibratedOverlaps(retryContext, input, result);
        }

        collectResults(pairs, results, output.value, result);
        result["pairs"] = output.value.size();
        // Une seule paire sans recouvrement trouvé (même après recalage) arrête l'exécution, sauf si l'utilisateur a
        // saisi ses points d'alignement : manual-matches la relie alors, l'appariement partant du recouvrement nominal.
        const auto isBlocking = [&](std::size_t index) {
            return !isManuallyCorrected(pairs[index].tileA->getId(), pairs[index].tileB->getId());
        };
        bool hasBlockingPair = false;
        for (std::size_t index = 0; index < pairs.size(); ++index) {
            if (results[index].estimate.has_value()) continue;
            if (isBlocking(index)) {
                hasBlockingPair = true;
            } else {
                result["manualPairs"].push_back({{"idA", pairs[index].tileA->getId()}, {"idB", pairs[index].tileB->getId()}});
            }
        }
        if (hasBlockingPair) throw std::runtime_error(describeMissingOverlaps(pairs, results, input, isBlocking));
        dataStore->replace(output.key, output.value);
        return true;
    }

}
