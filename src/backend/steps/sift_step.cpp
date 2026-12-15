// src/backend/steps/sift_step.cpp
#include "steps/sift_step.h"

#include "algorithms/stitching/match_refinement.h"
#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "algorithms/stitching/sift/sift_matcher.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/unicode_path.h"
#include "steps/matching_step_utils.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace StepsNs {

    namespace {

        constexpr int MINIMUM_SIFT_MATCH_COUNT = 4;
        constexpr int MAX_DETECTION_LEVEL = 2;
        constexpr int MIN_REDUCED_SIDE = 128;
        constexpr int REFINEMENT_HALF_WINDOW = StitchingNs::REFINEMENT_WINDOW_SIZE / 2;
        constexpr int REFINEMENT_RADIUS_MULTIPLIER = 2;
        constexpr double PIXEL_CENTER_OFFSET = 0.5;
        constexpr double COORDINATE_EPSILON = 1e-3;

        struct PairProcessingContext {
            const SiftInput& input;
            SiftNs::SiftMatcherClass& matcher;
            OverlapEstimationNs::OverlapEstimatorClass& estimator;
            const DataNs::OverlapEstimates* overlapEstimates = nullptr;   // sortie de overlap-estimation, si présente
        };

        struct ScaleMapping {
            cv::Rect reducedRegion;
            double scaleX = 1.0;
            double scaleY = 1.0;
            cv::Size fullSize;
        };

        cv::Mat readTileAtLevel(const DataNs::TileClass& tile, int level) {
            if (level == 0) return readImage(tile);
            cv::Mat image = IONs::readTileLevel(tile.getSource(), tile.getTiff(), level);
            if (image.empty()) throw std::runtime_error("cannot read " + IONs::pathToUtf8(tile.getSource()));
            if (image.dims != 2 || (image.depth() != CV_8U && image.depth() != CV_16U) ||
                (image.channels() != 1 && image.channels() != 3 && image.channels() != 4)) {
                throw std::invalid_argument("expected a 2D 8/16-bit image with 1, 3 or 4 channels");
            }
            return image;
        }

        // Choisit le niveau pyramidal (0, 1 ou 2) le plus rapide qui garde chaque côté de la bande commune >= 128 px.
        int chooseDetectionLevel(cv::Size commonAreaSize) {
            const int maxLevel = std::min(MAX_DETECTION_LEVEL, DataNs::LEVEL_COUNT - 1);
            for (int level = maxLevel; level > 0; --level) {
                const int factor = 1 << level;
                if (commonAreaSize.width / factor >= MIN_REDUCED_SIDE &&
                    commonAreaSize.height / factor >= MIN_REDUCED_SIDE) {
                    return level;
                }
            }
            return 0;
        }

        cv::Rect scaleRegionToLevel(const cv::Rect& fullRegion, double scaleX, double scaleY, cv::Size reducedSize) {
            const int x0 = std::clamp(static_cast<int>(std::floor(fullRegion.x / scaleX)), 0, reducedSize.width);
            const int y0 = std::clamp(static_cast<int>(std::floor(fullRegion.y / scaleY)), 0, reducedSize.height);
            const int x1 = std::clamp(static_cast<int>(std::ceil((fullRegion.x + fullRegion.width) / scaleX)),
                                      x0, reducedSize.width);
            const int y1 = std::clamp(static_cast<int>(std::ceil((fullRegion.y + fullRegion.height) / scaleY)),
                                      y0, reducedSize.height);
            return {x0, y0, x1 - x0, y1 - y0};
        }

        void mapPointsToFullResolution(std::vector<cv::Point2f>& points, const ScaleMapping& mapping) {
            const double maxX = std::max(0.0, static_cast<double>(mapping.fullSize.width) - COORDINATE_EPSILON);
            const double maxY = std::max(0.0, static_cast<double>(mapping.fullSize.height) - COORDINATE_EPSILON);
            for (auto& point : points) {
                const double fullX = (static_cast<double>(point.x) + mapping.reducedRegion.x + PIXEL_CENTER_OFFSET)
                                     * mapping.scaleX - PIXEL_CENTER_OFFSET;
                const double fullY = (static_cast<double>(point.y) + mapping.reducedRegion.y + PIXEL_CENTER_OFFSET)
                                     * mapping.scaleY - PIXEL_CENTER_OFFSET;
                point.x = static_cast<float>(std::clamp(fullX, 0.0, maxX));
                point.y = static_cast<float>(std::clamp(fullY, 0.0, maxY));
            }
        }

        void recomputeMedianTranslation(DataNs::Matches& matches) {
            if (matches.pointsInA.empty()) return;
            std::vector<float> deltasX;
            std::vector<float> deltasY;
            deltasX.reserve(matches.pointsInA.size());
            deltasY.reserve(matches.pointsInA.size());
            for (std::size_t index = 0; index < matches.pointsInA.size(); ++index) {
                deltasX.push_back(matches.pointsInA[index].x - matches.pointsInB[index].x);
                deltasY.push_back(matches.pointsInA[index].y - matches.pointsInB[index].y);
            }
            const auto medianOf = [](std::vector<float>& values) {
                const auto mid = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
                std::nth_element(values.begin(), mid, values.end());
                return *mid;
            };
            matches.translationX = medianOf(deltasX);
            matches.translationY = medianOf(deltasY);
        }

        cv::Rect computePaddedBoundingRect(const std::vector<cv::Point2f>& points, int padding, cv::Size imageSize) {
            int minX = imageSize.width;
            int minY = imageSize.height;
            int maxX = 0;
            int maxY = 0;
            for (const auto& point : points) {
                const int px = static_cast<int>(std::lround(point.x));
                const int py = static_cast<int>(std::lround(point.y));
                minX = std::min(minX, px - padding);
                minY = std::min(minY, py - padding);
                maxX = std::max(maxX, px + padding + 1);
                maxY = std::max(maxY, py + padding + 1);
            }
            const cv::Rect raw(minX, minY, std::max(0, maxX - minX), std::max(0, maxY - minY));
            return raw & cv::Rect(0, 0, imageSize.width, imageSize.height);
        }

        struct FullResPairData {
            cv::Size sizeA;
            cv::Size sizeB;
            MatchingCrop crop;
            MatchingReadCache& cache;
        };

        void refinePairInFullResolution(const NeighborPair& pair, const FullResPairData& fullData,
                                        int detectionLevel, DataNs::Matches& matches) {
            const int searchRadius = REFINEMENT_RADIUS_MULTIPLIER * (1 << detectionLevel);
            const cv::Rect boundsA = computePaddedBoundingRect(
                matches.pointsInA, REFINEMENT_HALF_WINDOW + 1, fullData.sizeA);
            const cv::Rect boundsB = computePaddedBoundingRect(
                matches.pointsInB, REFINEMENT_HALF_WINDOW + searchRadius + 1, fullData.sizeB);
            if (boundsA.empty() || boundsB.empty()) return;

            const StitchingNs::RefinementRegion regionA{
                readMatchingRegion(*pair.tileA, boundsA, fullData.cache.first), boundsA.tl()};
            const StitchingNs::RefinementRegion regionB{
                readMatchingRegion(*pair.tileB, boundsB, fullData.cache.second), boundsB.tl()};
            StitchingNs::refineMatchesInRegions(regionA, regionB, searchRadius, matches);
        }

        ScaleMapping buildScaleMapping(const cv::Rect& fullRegion, cv::Size fullSize, cv::Size reducedSize) {
            const double scaleX = static_cast<double>(fullSize.width) / static_cast<double>(reducedSize.width);
            const double scaleY = static_cast<double>(fullSize.height) / static_cast<double>(reducedSize.height);
            return {scaleRegionToLevel(fullRegion, scaleX, scaleY, reducedSize), scaleX, scaleY, fullSize};
        }

        struct DetectionScale {
            ScaleMapping mapA;
            ScaleMapping mapB;
            int level = 0;
        };

        void restoreAndRefineMatches(const NeighborPair& pair, const FullResPairData& fullData,
                                     const DetectionScale& detection, DataNs::Matches& matches) {
            if (detection.level == 0) {
                restoreCoordinates(matches, detection.mapA.reducedRegion, detection.mapB.reducedRegion);
                return;
            }
            mapPointsToFullResolution(matches.pointsInA, detection.mapA);
            mapPointsToFullResolution(matches.pointsInB, detection.mapB);
            recomputeMedianTranslation(matches);
            refinePairInFullResolution(pair, fullData, detection.level, matches);
        }

        struct DetectionRegion {
            cv::Mat pixels;
            ScaleMapping mapping;
            bool readDirectly = false;
        };

        struct DetectionCrop {
            cv::Rect region;
            cv::Size fullSize;
            int level;
        };

        // Au niveau réduit, lire la zone depuis le cache quand il existe. La géométrie réelle du niveau
        // conserve la conversion des centres de pixels même pour les dimensions impaires.
        DetectionRegion loadDetectionRegion(const DataNs::TileClass& tile, const DetectionCrop& crop,
                                             FullTileCache& cache) {
            const auto& [fullRegion, size, level] = crop;
            if (level == 0) {
                cv::Mat pixels = readMatchingRegion(tile, fullRegion, cache);
                return {std::move(pixels), {fullRegion, 1.0, 1.0, size}, cache.pixels.empty()};
            }
            if (!tile.getTiff().empty()) {
                const IONs::TilePixelReaderClass reader(tile.getSource(), tile.getTiff());
                cv::Size reducedSize;
                std::string error;
                if (reader.getLevelDimensions(level, reducedSize.width, reducedSize.height, error) && !reducedSize.empty()) {
                    auto mapping = buildScaleMapping(fullRegion, size, reducedSize);
                    cv::Mat pixels;
                    if (!mapping.reducedRegion.empty() && reader.readRegion(level, mapping.reducedRegion, pixels, error) &&
                        !pixels.empty()) return {std::move(pixels), mapping, true};
                }
            }
            const cv::Mat reduced = readTileAtLevel(tile, level);
            const auto mapping = buildScaleMapping(fullRegion, size, reduced.size());
            return {reduced(mapping.reducedRegion), mapping};
        }

        PairMeasurement matchAtLevel(const NeighborPair& pair, const FullResPairData& fullData,
                                     const PairProcessingContext& context) {
            const auto fullRegions = computeMatchingAreas(fullData.sizeA, fullData.sizeB, fullData.crop);
            if (fullRegions.first.empty() || fullRegions.second.empty()) return {std::nullopt, "tiles have no common region"};

            const int level = chooseDetectionLevel(fullRegions.first.size());
            const auto regionA = loadDetectionRegion(*pair.tileA, {fullRegions.first, fullData.sizeA, level}, fullData.cache.first);
            const auto regionB = loadDetectionRegion(*pair.tileB, {fullRegions.second, fullData.sizeB, level}, fullData.cache.second);

            const float overlap = overlapForDirection(pair.direction, context.input.overlap, context.input.verticalOverlap);
            DataNs::PairMatches pairOutput{pair.tileA->getId(), pair.tileB->getId(), pair.direction, {}};
            auto& matches = pairOutput.featureMatches;
            if (!context.matcher.match(regionA.pixels, regionB.pixels, {pair.direction, overlap, std::nullopt}, matches)) {
                return {std::nullopt, "SIFT found fewer than four correspondences"};
            }
            std::size_t removed = filterInvalidMatches(matches, regionA.pixels.size(), regionB.pixels.size());
            std::string error = checkMatchesSufficiency(matches, context.input.minMatches);
            if (!error.empty()) return {std::nullopt, std::move(error), removed};

            restoreAndRefineMatches(pair, fullData, {regionA.mapping, regionB.mapping, level}, matches);
            removed += filterInvalidMatches(matches, fullData.sizeA, fullData.sizeB);
            error = checkMatchesSufficiency(matches, context.input.minMatches);
            if (!error.empty()) return {std::nullopt, std::move(error), removed};
            const bool readDirectly = regionA.readDirectly && regionB.readDirectly &&
                                      fullData.cache.first.pixels.empty() && fullData.cache.second.pixels.empty();
            return {std::move(pairOutput), {}, removed, readDirectly};
        }

        PairMeasurement measurePairImpl(const NeighborPair& pair, const PairProcessingContext& context,
                                        MatchingReadCache& cache) {
            const auto estimated = findEstimatedTranslation(context.overlapEstimates, pair.tileA->getId(), pair.tileB->getId());
            if (estimated) {
                const cv::Size sizeA = readMatchingTileSize(*pair.tileA, cache.first);
                const cv::Size sizeB = readMatchingTileSize(*pair.tileB, cache.second);
                const double margin = context.estimator.searchMargin(sizeA, pair.direction);
                return matchAtLevel(pair, {sizeA, sizeB, {*estimated, margin}, cache}, context);
            }
            const float overlap = overlapForDirection(pair.direction, context.input.overlap, context.input.verticalOverlap);
            const auto estimate = estimateMatchingOverlap(pair, {pair.direction, overlap, std::nullopt}, context.estimator, cache);
            const cv::Size sizeA = readMatchingTileSize(*pair.tileA, cache.first);
            const cv::Size sizeB = readMatchingTileSize(*pair.tileB, cache.second);
            const double margin = context.estimator.searchMargin(sizeA, pair.direction);
            const MatchingCrop crop = estimate
                ? MatchingCrop{estimate->translationBInA, margin}
                : computeNominalFallbackCrop({pair.direction, sizeA, overlap, margin});
            return matchAtLevel(pair, {sizeA, sizeB, crop, cache}, context);
        }

        PairMeasurement tryMeasurePair(const NeighborPair& pair, const PairProcessingContext& context,
                                       MatchingReadCache& cache) {
            try {
                return measurePairImpl(pair, context, cache);
            } catch (const std::exception& exception) {
                return {std::nullopt, exception.what()};
            }
        }

        constexpr std::size_t MAX_SIFT_WORKERS = 4;

        // NOLINTNEXTLINE(readability-function-size) -- Mesure parallèle SIFT par paires avec cache de lecture par worker.
        void measurePairs(const std::vector<NeighborPair>& pairs, const PairProcessingContext& context,
                          SiftOutput& output, nlohmann::json& result) {
            std::vector<PairMeasurement> measurements(pairs.size());
            const unsigned int hw = std::thread::hardware_concurrency();
            const std::size_t maxWorkers = hw > 1 ? std::min<std::size_t>(hw, MAX_SIFT_WORKERS) : 1;
            const std::size_t workerCount = std::min(pairs.size(), maxWorkers);

            if (workerCount <= 1) {
                MatchingReadCache cache;
                for (std::size_t i = 0; i < pairs.size(); ++i) {
                    if (cache.first.tileId != pairs[i].tileA->getId()) cache.first = {};
                    cache.second = {};
                    measurements[i] = tryMeasurePair(pairs[i], context, cache);
                }
            } else {
                const nlohmann::json matcherParams{
                    {"max_features", context.input.maxFeatures},
                    {"lowe_ratio", context.input.loweRatio},
                    {"contrast_threshold", context.input.contrastThreshold},
                    {"clahe_clip_limit", context.input.claheClipLimit},
                };
                PhaseCorrelationNs::Parameters firstPassParameters;
                firstPassParameters.railMargin = context.input.railMargin;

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
                        try {
                            SiftNs::SiftMatcherClass localMatcher(matcherParams);
                            OverlapEstimationNs::OverlapEstimatorClass localEstimator(firstPassParameters);
                            const PairProcessingContext localContext{context.input, localMatcher, localEstimator,
                                                                     context.overlapEstimates};
                            MatchingReadCache cache;
                            while (true) {
                                const std::size_t i = nextIndex.fetch_add(1);
                                if (i >= pairs.size()) break;
                                if (cache.first.tileId != pairs[i].tileA->getId()) cache.first = {};
                                cache.second = {};
                                measurements[i] = tryMeasurePair(pairs[i], localContext, cache);
                            }
                        } catch (...) {
                            const std::lock_guard<std::mutex> lock(exceptionMutex);
                            if (!firstException) firstException = std::current_exception();
                            nextIndex.store(pairs.size());
                        }
                    });
                }
                for (std::thread& worker : workers) {
                    if (worker.joinable()) worker.join();
                }
                if (firstException) std::rethrow_exception(firstException);
            }

            std::size_t removed = 0;
            std::size_t directRegionPairs = 0;
            for (std::size_t i = 0; i < pairs.size(); ++i) {
                auto& measurement = measurements[i];
                removed += measurement.removedMatches;
                if (measurement.value) {
                    if (measurement.usedDirectRegionRead) ++directRegionPairs;
                    output.value.push_back(std::move(*measurement.value));
                } else {
                    result["failures"].push_back({{"idA", pairs[i].tileA->getId()}, {"idB", pairs[i].tileB->getId()},
                                                  {"reason", measurement.error}});
                }
            }
            result["removedMatches"] = removed;
            result["directRegionPairs"] = directRegionPairs;
        }


    }

    void to_json(nlohmann::json& json, const SiftOutput& output) {
        json = serializeOutput(output.key, output.value, output.type);
    }

    SiftStepClass::SiftStepClass(const SiftInput& input) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "sift";
        stepConfig.parameters = {{"float", "overlap", input.overlap}, {"int", "maxFeatures", input.maxFeatures},
                                 {"float", "loweRatio", input.loweRatio}, {"float", "contrastThreshold", input.contrastThreshold},
                                 {"float", "claheClipLimit", input.claheClipLimit}, {"int", "minMatches", input.minMatches},
                                 {"float", "verticalOverlap", input.verticalOverlap}, {"float", "railMargin", input.railMargin}};
        stepConfig.inputs = {{"Tiles", "tiles"}};
        stepConfig.outputs = {{output.type, output.key}};
        configJson = stepConfig;
    }

    SiftInput SiftStepClass::readInput() const {
        SiftInput input;
        // La structure, les noms et les types sont contrôlés par StepClass::importConfig().
        const auto readCount = [this](const char* name) {
            const auto value = getParameter(name);
            if (value < MINIMUM_SIFT_MATCH_COUNT || value > std::numeric_limits<int>::max())
                throw std::invalid_argument(std::string(name) + " must be in [4, INT_MAX]");
            return value.get<int>();
        };
        input.maxFeatures = readCount("maxFeatures");
        input.minMatches = readCount("minMatches");
        input.overlap = getParameter("overlap").get<float>();
        input.verticalOverlap = getParameter("verticalOverlap").get<float>();
        input.railMargin = getParameter("railMargin").get<double>();
        input.loweRatio = getParameter("loweRatio").get<float>();
        input.contrastThreshold = getParameter("contrastThreshold").get<double>();
        input.claheClipLimit = getParameter("claheClipLimit").get<double>();
        const std::string overlapError = checkOverlaps(input.overlap, input.verticalOverlap);
        if (!overlapError.empty()) throw std::invalid_argument(overlapError);
        if (!std::isfinite(input.railMargin) || input.railMargin < 0.0)
            throw std::invalid_argument("railMargin must be finite and nonnegative");
        if (!std::isfinite(input.loweRatio) || !(input.loweRatio > 0.f && input.loweRatio < 1.f))
            throw std::invalid_argument("loweRatio must be in (0, 1)");
        if (!std::isfinite(input.contrastThreshold) || input.contrastThreshold <= 0.0)
            throw std::invalid_argument("contrastThreshold must be finite and positive");
        if (!std::isfinite(input.claheClipLimit) || input.claheClipLimit < 0.0)
            throw std::invalid_argument("claheClipLimit must be finite and nonnegative");
        if (input.minMatches > input.maxFeatures)
            throw std::invalid_argument("minMatches cannot exceed maxFeatures");
        return input;
    }

    bool SiftStepClass::execute() {
        output = {};
        result = {{"pairs", 0}, {"removedMatches", 0}, {"directRegionPairs", 0}, {"failures", nlohmann::json::array()}};
        try {
            if (!dataStore) throw std::runtime_error("DataStore is not attached");
            dataStore->replace(output.key, std::vector<DataNs::PairMatches>{});
            const auto input = readInput();
            const auto pairs = collectPairs(dataStore->get<DataNs::TileList>("tiles"));
            // L'API de l'algorithme conserve ses paramètres internes en snake_case.
            SiftNs::SiftMatcherClass matcher(nlohmann::json{{"max_features", input.maxFeatures}, {"lowe_ratio", input.loweRatio},
                                                         {"contrast_threshold", input.contrastThreshold},
                                                         {"clahe_clip_limit", input.claheClipLimit}});
            PhaseCorrelationNs::Parameters firstPassParameters;
            firstPassParameters.railMargin = input.railMargin;
            OverlapEstimationNs::OverlapEstimatorClass estimator(firstPassParameters);
            const PairProcessingContext context{input, matcher, estimator, findOverlapEstimates(*dataStore)};
            measurePairs(pairs, context, output, result);
            result["pairs"] = output.value.size();
            // Aucune paire mesurée : on continue (liste vide) seulement si manual-matches fournit des paires.
            if (output.value.empty() && !allowsEmptyMatches()) {
                result["error"] = NO_PAIR_MEASURED;
                return false;
            }
            dataStore->replace(output.key, output.value);
            return true;
        } catch (const std::exception& exception) {
            output = {};
            result["error"] = exception.what();
            return false;
        }
    }

}
