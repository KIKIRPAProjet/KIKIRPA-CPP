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
#include <cmath>
#include <cstddef>
#include <exception>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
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
        constexpr int NO_CACHED_TILE = -1;   // collectPairs refuse les identifiants négatifs

        struct PairProcessingContext {
            const SiftInput& input;
            SiftNs::SiftMatcherClass& matcher;
            OverlapEstimationNs::OverlapEstimatorClass& estimator;
            const DataNs::OverlapEstimates* overlapEstimates = nullptr;   // sortie de overlap-estimation, si présente
        };

        struct PairMeasurement {
            std::optional<DataNs::PairMatches> value;
            std::string error;
        };

        // Le cache retient l'identifiant et le niveau de la tuile A (souvent partagée par ses voisines droite et bas).
        struct ImageCache {
            cv::Mat pixels;
            int tileId = NO_CACHED_TILE;
            int level = -1;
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

        const cv::Mat& readCachedTileA(const DataNs::TileClass& tile, int level, ImageCache& cache) {
            if (cache.tileId != tile.getId() || cache.level != level) {
                cache.pixels = readTileAtLevel(tile, level);
                cache.tileId = tile.getId();
                cache.level = level;
            }
            return cache.pixels;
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

        StitchingNs::RefinementRegion loadFullResRegion(const DataNs::TileClass& tile, const cv::Rect& bounds,
                                                        const cv::Mat* preloadedFullImage) {
            if (bounds.empty()) return {};
            if (preloadedFullImage != nullptr && !preloadedFullImage->empty()) {
                return {(*preloadedFullImage)(bounds), bounds.tl()};
            }
            if (!tile.getTiff().empty() || IONs::probeSource(tile.getSource()).servesRegionsCheaply) {
                cv::Mat regionPixels;
                std::string errorMessage;
                const IONs::TilePixelReaderClass reader(tile.getSource(), tile.getTiff());
                if (reader.readRegion(0, bounds, regionPixels, errorMessage) && !regionPixels.empty()) {
                    return {regionPixels, bounds.tl()};
                }
            }
            const cv::Mat fullImage = readImage(tile);
            return {fullImage(bounds).clone(), bounds.tl()};
        }

        struct FullResPairData {
            cv::Size sizeA;
            cv::Size sizeB;
            cv::Point2d translation;
            const cv::Mat* preloadedA = nullptr;
            const cv::Mat* preloadedB = nullptr;
        };

        void refinePairInFullResolution(const NeighborPair& pair, const FullResPairData& fullData,
                                        int detectionLevel, DataNs::Matches& matches) {
            const int searchRadius = REFINEMENT_RADIUS_MULTIPLIER * (1 << detectionLevel);
            const cv::Rect boundsA = computePaddedBoundingRect(
                matches.pointsInA, REFINEMENT_HALF_WINDOW + 1, fullData.sizeA);
            const cv::Rect boundsB = computePaddedBoundingRect(
                matches.pointsInB, REFINEMENT_HALF_WINDOW + searchRadius + 1, fullData.sizeB);
            if (boundsA.empty() || boundsB.empty()) return;

            const StitchingNs::RefinementRegion regionA = loadFullResRegion(*pair.tileA, boundsA, fullData.preloadedA);
            const StitchingNs::RefinementRegion regionB = loadFullResRegion(*pair.tileB, boundsB, fullData.preloadedB);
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

        std::optional<cv::Point2d> estimateFirstPass(const NeighborPair& pair, const cv::Mat& fullA,
                                                     const cv::Mat& fullB, const PairProcessingContext& context) {
            const float overlap = overlapForDirection(pair.direction, context.input.overlap, context.input.verticalOverlap);
            const DataNs::PairContext pairContext{pair.direction, overlap, std::nullopt};
            const auto estimate = context.estimator.estimate(fullA, fullB, pairContext);
            return estimate ? std::optional<cv::Point2d>{estimate->translationBInA} : std::nullopt;
        }

        PairMeasurement matchAtLevel(const NeighborPair& pair, const FullResPairData& fullData,
                                     const PairProcessingContext& context, ImageCache& cache) {
            const auto fullRegions = OverlapEstimationNs::OverlapEstimatorClass::computeCommonAreas(
                fullData.sizeA, fullData.sizeB, fullData.translation);
            if (fullRegions.first.empty() || fullRegions.second.empty()) return {std::nullopt, "tiles have no common region"};

            const int level = chooseDetectionLevel(fullRegions.first.size());
            const cv::Mat imageA = (level == 0 && fullData.preloadedA != nullptr)
                ? *fullData.preloadedA : readCachedTileA(*pair.tileA, level, cache);
            const cv::Mat imageB = (level == 0 && fullData.preloadedB != nullptr)
                ? *fullData.preloadedB : readTileAtLevel(*pair.tileB, level);
            const DetectionScale detection{buildScaleMapping(fullRegions.first, fullData.sizeA, imageA.size()),
                                           buildScaleMapping(fullRegions.second, fullData.sizeB, imageB.size()), level};
            if (detection.mapA.reducedRegion.empty() || detection.mapB.reducedRegion.empty())
                return {std::nullopt, "tiles have no common region"};

            const float overlap = overlapForDirection(pair.direction, context.input.overlap, context.input.verticalOverlap);
            DataNs::PairMatches pairOutput{pair.tileA->getId(), pair.tileB->getId(), pair.direction, {}};
            if (!context.matcher.match(imageA(detection.mapA.reducedRegion), imageB(detection.mapB.reducedRegion),
                                       {pair.direction, overlap, std::nullopt}, pairOutput.featureMatches)) {
                return {std::nullopt, "SIFT found fewer than four correspondences"};
            }
            validateMatches(pairOutput.featureMatches, detection.mapA.reducedRegion.size(),
                            detection.mapB.reducedRegion.size(), context.input.minMatches);
            restoreAndRefineMatches(pair, fullData, detection, pairOutput.featureMatches);
            validateMatches(pairOutput.featureMatches, fullData.sizeA, fullData.sizeB, context.input.minMatches);
            return {std::move(pairOutput), {}};
        }

        PairMeasurement measurePairImpl(const NeighborPair& pair, const PairProcessingContext& context,
                                        ImageCache& cache) {
            const auto estimated = findEstimatedTranslation(
                context.overlapEstimates, pair.tileA->getId(), pair.tileB->getId());
            if (estimated) {
                const cv::Size sizeA(pair.tileA->getLevel(0).width, pair.tileA->getLevel(0).height);
                const cv::Size sizeB(pair.tileB->getLevel(0).width, pair.tileB->getLevel(0).height);
                if (sizeA.width > 0 && sizeA.height > 0 && sizeB.width > 0 && sizeB.height > 0) {
                    return matchAtLevel(pair, {sizeA, sizeB, *estimated, nullptr, nullptr}, context, cache);
                }
            }
            // Copie d'en-tête cv::Mat (sans dupliquer les pixels) pour rester valide si cache change de niveau.
            const cv::Mat fullA = readCachedTileA(*pair.tileA, 0, cache);
            const cv::Mat fullB = readImage(*pair.tileB);
            const auto firstPass = estimated ? estimated : estimateFirstPass(pair, fullA, fullB, context);
            if (!firstPass) {
                return {std::nullopt, "overlap estimation failed: " + context.estimator.getFailureReason()};
            }
            return matchAtLevel(pair, {fullA.size(), fullB.size(), *firstPass, &fullA, &fullB}, context, cache);
        }

        PairMeasurement tryMeasurePair(const NeighborPair& pair, const PairProcessingContext& context,
                                       ImageCache& cache) {
            try {
                return measurePairImpl(pair, context, cache);
            } catch (const std::exception& exception) {
                return {std::nullopt, exception.what()};
            }
        }

        void measurePairs(const std::vector<NeighborPair>& pairs, const PairProcessingContext& context,
                          SiftOutput& output, nlohmann::json& result) {
            ImageCache cache;
            for (const auto& pair : pairs) {
                auto measurement = tryMeasurePair(pair, context, cache);
                if (measurement.value) {
                    output.value.push_back(std::move(*measurement.value));
                } else {
                    result["failures"].push_back({{"idA", pair.tileA->getId()}, {"idB", pair.tileB->getId()},
                                                  {"reason", measurement.error}});
                }
            }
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
        result = {{"pairs", 0}, {"failures", nlohmann::json::array()}};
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
            if (output.value.empty()) {
                result["error"] = "no pair could be measured";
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
