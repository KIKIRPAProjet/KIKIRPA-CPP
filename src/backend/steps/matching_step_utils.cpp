// src/backend/steps/matching_step_utils.cpp
#include "steps/matching_step_utils.h"

#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/preparation.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/unicode_path.h"
#include "core/step/data_store.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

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

        constexpr float MEDIAN_PAIR_DIVISOR = 2.0f;

        void validateImageFormat(const cv::Mat& image) {
            if (image.dims != 2 || (image.depth() != CV_8U && image.depth() != CV_16U) ||
                (image.channels() != 1 && image.channels() != 3 && image.channels() != 4)) {
                throw std::invalid_argument("expected a 2D 8/16-bit image with 1, 3 or 4 channels");
            }
        }

        std::optional<IONs::TilePixelReaderClass> makeRegionReader(const DataNs::TileClass& tile) {
            if (!tile.getTiff().empty()) return IONs::TilePixelReaderClass(tile.getSource(), tile.getTiff());
            if (!IONs::probeSource(tile.getSource()).servesRegionsCheaply) return std::nullopt;
            return IONs::TilePixelReaderClass(tile.getSource(), {}, true);
        }

        bool tryReadRegionDirect(const DataNs::TileClass& tile, const cv::Rect& region, cv::Mat& pixels) {
            const auto reader = makeRegionReader(tile);
            std::string error;
            return reader && reader->readRegion(0, region, pixels, error) && !pixels.empty();
        }

        bool isValidPoint(cv::Point2f point, cv::Size imageSize) {
            return std::isfinite(point.x) && std::isfinite(point.y) && point.x >= 0.f && point.y >= 0.f &&
                   point.x < static_cast<float>(imageSize.width) && point.y < static_cast<float>(imageSize.height);
        }

        bool isValidConfidence(float score) {
            return std::isfinite(score) && score >= 0.f && score <= 1.f;
        }

        float computeMedian(std::vector<float>& values) {
            const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
            std::nth_element(values.begin(), middle, values.end());
            if (values.size() % 2 == 0) {
                const float upper = *middle;
                const auto lower = std::max_element(values.begin(), middle);
                return (*lower + upper) / MEDIAN_PAIR_DIVISOR;
            }
            return *middle;
        }

        void recomputeMedianTranslation(DataNs::Matches& matches) {
            std::vector<float> translationsX;
            std::vector<float> translationsY;
            translationsX.reserve(matches.pointsInA.size());
            translationsY.reserve(matches.pointsInA.size());
            for (std::size_t index = 0; index < matches.pointsInA.size(); ++index) {
                translationsX.push_back(matches.pointsInA[index].x - matches.pointsInB[index].x);
                translationsY.push_back(matches.pointsInA[index].y - matches.pointsInB[index].y);
            }
            matches.translationX = computeMedian(translationsX);
            matches.translationY = computeMedian(translationsY);
        }

        cv::Size levelZeroSize(const DataNs::TileClass& tile) {
            const DataNs::Level& fullResolution = tile.getLevel(0);
            return {fullResolution.width, fullResolution.height};
        }

        cv::Mat readCachedFullTile(const DataNs::TileClass& tile, FullTileCache& cache) {
            if (cache.tileId != tile.getId()) {
                cache.pixels = readImage(tile);
                cache.tileId = tile.getId();
            }
            return cache.pixels;
        }

        struct CommonRegions {
            cv::Size sizeA;
            cv::Size sizeB;
            cv::Rect rectA;
            cv::Rect rectB;
            cv::Mat pixelsA;
            cv::Mat pixelsB;
            std::string error;
            bool usedDirectRead = false;
        };

        CommonRegions loadFromFullTiles(const NeighborPair& pair, const MatchingCrop& crop, MatchingReadCache& cache) {
            const cv::Mat fullA = readCachedFullTile(*pair.tileA, cache.first);
            const cv::Mat fullB = readCachedFullTile(*pair.tileB, cache.second);
            const auto [rectA, rectB] = computeMatchingAreas(fullA.size(), fullB.size(), crop);
            if (rectA.empty() || rectB.empty()) return {{}, {}, {}, {}, {}, {}, "tiles have no common region", false};
            return {fullA.size(), fullB.size(), rectA, rectB, fullA(rectA), fullB(rectB), {}, false};
        }

        CommonRegions completeWithFullB(const NeighborPair& pair, const MatchingCrop& crop, cv::Mat& regionA,
                                        MatchingReadCache& cache) {
            const cv::Size sizeA = levelZeroSize(*pair.tileA);
            const cv::Mat fullB = readCachedFullTile(*pair.tileB, cache.second);
            const auto [rectA, rectB] =
                computeMatchingAreas(sizeA, fullB.size(), crop);
            if (rectA.empty() || rectB.empty()) return {{}, {}, {}, {}, {}, {}, "tiles have no common region", false};

            const auto [expectedRectA, expectedRectB] = computeMatchingAreas(sizeA, levelZeroSize(*pair.tileB), crop);
            (void)expectedRectB;
            if (rectA == expectedRectA) {
                validateImageFormat(regionA);
                return {sizeA, fullB.size(), rectA, rectB, std::move(regionA), fullB(rectB), {}, false};
            }
            regionA.release();
            if (tryReadRegionDirect(*pair.tileA, rectA, regionA)) {
                validateImageFormat(regionA);
                return {sizeA, fullB.size(), rectA, rectB, std::move(regionA), fullB(rectB), {}, false};
            }
            return loadFromFullTiles(pair, crop, cache);
        }

        CommonRegions completeWithFullA(const NeighborPair& pair, const MatchingCrop& crop, cv::Mat& regionB,
                                        MatchingReadCache& cache) {
            const cv::Size sizeB = levelZeroSize(*pair.tileB);
            const cv::Mat fullA = readCachedFullTile(*pair.tileA, cache.first);
            const auto [rectA, rectB] =
                computeMatchingAreas(fullA.size(), sizeB, crop);
            if (rectA.empty() || rectB.empty()) return {{}, {}, {}, {}, {}, {}, "tiles have no common region", false};

            const auto [expectedRectA, expectedRectB] = computeMatchingAreas(levelZeroSize(*pair.tileA), sizeB, crop);
            (void)expectedRectA;
            if (rectB == expectedRectB) {
                validateImageFormat(regionB);
                return {fullA.size(), sizeB, rectA, rectB, fullA(rectA), std::move(regionB), {}, false};
            }
            regionB.release();
            if (tryReadRegionDirect(*pair.tileB, rectB, regionB)) {
                validateImageFormat(regionB);
                return {fullA.size(), sizeB, rectA, rectB, fullA(rectA), std::move(regionB), {}, false};
            }
            return loadFromFullTiles(pair, crop, cache);
        }

        CommonRegions loadFromEstimatedTranslation(const NeighborPair& pair, const MatchingCrop& crop,
                                                   MatchingReadCache& cache) {
            const cv::Size sizeA = levelZeroSize(*pair.tileA);
            const cv::Size sizeB = levelZeroSize(*pair.tileB);
            const auto [rectA, rectB] =
                computeMatchingAreas(sizeA, sizeB, crop);
            if (rectA.empty() || rectB.empty()) return {{}, {}, {}, {}, {}, {}, "tiles have no common region", false};

            cv::Mat regionA;
            cv::Mat regionB;
            const bool directA = tryReadRegionDirect(*pair.tileA, rectA, regionA);
            const bool directB = tryReadRegionDirect(*pair.tileB, rectB, regionB);
            if (directA && directB) {
                validateImageFormat(regionA);
                validateImageFormat(regionB);
                return {sizeA, sizeB, rectA, rectB, std::move(regionA), std::move(regionB), {}, true};
            }
            if (directA) return completeWithFullB(pair, crop, regionA, cache);
            if (directB) return completeWithFullA(pair, crop, regionB, cache);
            return loadFromFullTiles(pair, crop, cache);
        }

        CommonRegions loadCommonRegions(const NeighborPair& pair, const DataNs::PairContext& pairContext,
                                        const PairMatchingContext& context, MatchingReadCache& cache) {
            const cv::Size sizeA = levelZeroSize(*pair.tileA);
            const double margin = context.estimator.searchMargin(sizeA, pair.direction);
            if (const auto translation =
                    findEstimatedTranslation(context.overlapEstimates, pair.tileA->getId(), pair.tileB->getId())) {
                return loadFromEstimatedTranslation(pair, {*translation, margin}, cache);
            }
            const auto estimate = estimateMatchingOverlap(pair, pairContext, context.estimator, cache);
            const MatchingCrop crop = estimate
                ? MatchingCrop{estimate->translationBInA, margin}
                : computeNominalFallbackCrop({pair.direction, sizeA, pairContext.overlapFraction, margin});
            if (cache.first.tileId == pair.tileA->getId() && cache.second.tileId == pair.tileB->getId())
                return loadFromFullTiles(pair, crop, cache);
            return loadFromEstimatedTranslation(pair, crop, cache);
        }

        PairMeasurement finalizeMatches(DataNs::PairMatches& pairOutput, const CommonRegions& regions, int minMatches) {
            std::size_t removedCount =
                filterInvalidMatches(pairOutput.featureMatches, regions.rectA.size(), regions.rectB.size());
            std::string error = checkMatchesSufficiency(pairOutput.featureMatches, minMatches);
            if (!error.empty()) return {std::nullopt, std::move(error), removedCount, regions.usedDirectRead};

            restoreCoordinates(pairOutput.featureMatches, regions.rectA, regions.rectB);
            removedCount += filterInvalidMatches(pairOutput.featureMatches, regions.sizeA, regions.sizeB);
            error = checkMatchesSufficiency(pairOutput.featureMatches, minMatches);
            if (!error.empty()) return {std::nullopt, std::move(error), removedCount, regions.usedDirectRead};

            return {std::move(pairOutput), {}, removedCount, regions.usedDirectRead};
        }

        PairMeasurement measurePairWithCache(const NeighborPair& pair, const PairMatchingContext& context,
                                             MatchingReadCache& cache) {
            const float overlap =
                overlapForDirection(pair.direction, context.config.overlap, context.config.verticalOverlap);
            const DataNs::PairContext pairContext{pair.direction, overlap, std::nullopt};
            const CommonRegions regions = loadCommonRegions(pair, pairContext, context, cache);
            if (!regions.error.empty()) return {std::nullopt, regions.error, 0, regions.usedDirectRead};

            DataNs::PairMatches pairOutput{pair.tileA->getId(), pair.tileB->getId(), pair.direction, {}};
            if (!context.matcher.match(regions.pixelsA, regions.pixelsB, pairContext, pairOutput.featureMatches))
                return {std::nullopt, context.config.matchFailureMessage, 0, regions.usedDirectRead};
            return finalizeMatches(pairOutput, regions, context.config.minMatches);
        }

        PairMeasurement tryMeasurePair(const NeighborPair& pair, const PairMatchingContext& context,
                                       MatchingReadCache& cache) {
            try {
                return measurePairWithCache(pair, context, cache);
            } catch (const std::exception& exception) {
                return {std::nullopt, exception.what(), 0, false};
            }
        }

    }

    std::vector<NeighborPair> collectPairs(const DataNs::TileList& tiles) {
        if (tiles.size() < 2) throw std::invalid_argument("at least two tiles are required");
        std::set<const DataNs::TileClass*> members;
        std::set<int> ids;
        for (const auto& tile : tiles) {
            if (!tile) throw std::invalid_argument("null tile");
            if (!members.insert(tile.get()).second || !ids.insert(tile->getId()).second)
                throw std::invalid_argument("duplicate tile or tile id");
            if (tile->getId() < 0) throw std::invalid_argument("negative tile id");
        }
        std::vector<NeighborPair> pairs;
        std::set<std::pair<int, int>> seen;
        for (const auto& tile : tiles) {
            const std::pair<const DataNs::TileClass*, DataNs::Direction> neighbors[] = {
                {tile->getRight(), DataNs::Direction::Right}, {tile->getBottom(), DataNs::Direction::Bottom}
            };
            for (const auto& neighbor : neighbors) {
                if (!neighbor.first) continue;
                if (neighbor.first == tile.get() || !members.count(neighbor.first))
                    throw std::invalid_argument("neighbor must be a distinct tile from the input DataNs::TileList");
                const auto edge = std::minmax({tile->getId(), neighbor.first->getId()});
                if (!seen.emplace(edge.first, edge.second).second)
                    throw std::invalid_argument("duplicate or cyclic neighbor pair");
                pairs.push_back({tile.get(), neighbor.first, neighbor.second});
            }
        }
        if (pairs.empty()) throw std::invalid_argument("no right or bottom neighbor pairs");
        return pairs;
    }

    cv::Mat readImage(const DataNs::TileClass& tile) {
        // Par le cache quand celui-ci contient le niveau demandé, sinon par l'image de l'œuvre (c'est le cas du
        // niveau 0 dès que le cache est réduit), et toujours en RGB : voir core/io/tile_pixel_reader.h.
        auto image = IONs::readTileLevel(tile.getSource(), tile.getTiff(), 0);
        if (image.empty()) throw std::runtime_error("cannot read " + IONs::pathToUtf8(tile.getSource()));
        validateImageFormat(image);
        return image;
    }

    MatchingCrop computeNominalFallbackCrop(const NominalFallbackSpec& spec) {
        const bool isVertical = spec.direction == DataNs::Direction::Top || spec.direction == DataNs::Direction::Bottom;
        const double axisLength = static_cast<double>(isVertical ? spec.sizeA.height : spec.sizeA.width);
        const double maxSeedShift = std::max(0.0, axisLength - 1.0);
        const double nominalShift = std::clamp(axisLength * (1.0 - static_cast<double>(spec.overlap)), 0.0, maxSeedShift);
        const cv::Point2d nominalTranslation = isVertical ? cv::Point2d(0.0, nominalShift) : cv::Point2d(nominalShift, 0.0);
        const double fallbackMargin = std::max(spec.baseMargin, NOMINAL_FALLBACK_MARGIN_FRACTION * axisLength);
        return {nominalTranslation, fallbackMargin};
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) : tailles de A puis de B, ordre fixé par l'API des paires
    std::pair<cv::Rect, cv::Rect> computeMatchingAreas(cv::Size sizeA, cv::Size sizeB, const MatchingCrop& crop) {
        const auto [commonA, commonB] = OverlapEstimationNs::OverlapEstimatorClass::computeCommonAreas(
            sizeA, sizeB, crop.translation);
        if (commonA.empty() || commonB.empty()) return {};

        const auto grow = [margin = crop.margin](const cv::Rect& region, cv::Size size) {
            const int dx = static_cast<int>(std::ceil(std::clamp(margin, 0.0, static_cast<double>(size.width))));
            const int dy = static_cast<int>(std::ceil(std::clamp(margin, 0.0, static_cast<double>(size.height))));
            const cv::Point begin(region.x - std::min(region.x, dx), region.y - std::min(region.y, dy));
            const cv::Point end(region.br().x + std::min(size.width - region.br().x, dx),
                                region.br().y + std::min(size.height - region.br().y, dy));
            return cv::Rect(begin, end);
        };
        const cv::Rect expandedA = grow(commonA, sizeA);
        const cv::Rect expandedB = grow(commonB, sizeB);
        const cv::Size equalSize(std::min(expandedA.width, expandedB.width), std::min(expandedA.height, expandedB.height));
        const auto fit = [equalSize](const cv::Rect& common, const cv::Rect& expanded) {
            return cv::Rect(cv::Point(std::max(expanded.x, common.br().x - equalSize.width),
                                      std::max(expanded.y, common.br().y - equalSize.height)), equalSize);
        };
        return {fit(commonA, expandedA), fit(commonB, expandedB)};
    }

    std::optional<DataNs::OverlapEstimate> estimateMatchingOverlap(
        const NeighborPair& pair, const DataNs::PairContext& context,
        OverlapEstimationNs::OverlapEstimatorClass& estimator, MatchingReadCache& cache) {
        const cv::Size sizeA = levelZeroSize(*pair.tileA);
        const cv::Size sizeB = levelZeroSize(*pair.tileB);
        if (sizeA == sizeB) {
            const auto rectangles = PhaseCorrelationNs::PreparationClass::nominalBandRects(
                context.direction, sizeA, context.overlapFraction, estimator.searchMargin(sizeA, context.direction));
            cv::Mat bandA;
            cv::Mat bandB;
            if (!rectangles.readA.empty() && !rectangles.readB.empty() &&
                tryReadRegionDirect(*pair.tileA, rectangles.readA, bandA) &&
                tryReadRegionDirect(*pair.tileB, rectangles.readB, bandB)) {
                validateImageFormat(bandA);
                validateImageFormat(bandB);
                const auto estimate = estimator.estimateBands({bandA, bandB, sizeA, rectangles}, context);
                if (!estimator.requiresFullTiles()) return estimate;
            }
        }
        const cv::Mat fullA = readCachedFullTile(*pair.tileA, cache.first);
        const cv::Mat fullB = readCachedFullTile(*pair.tileB, cache.second);
        return estimator.estimate(fullA, fullB, context);
    }

    cv::Size readMatchingTileSize(const DataNs::TileClass& tile, FullTileCache& cache) {
        if (cache.tileId != tile.getId()) {
            const auto reader = makeRegionReader(tile);
            cv::Size size;
            std::string error;
            if (reader && reader->getLevelDimensions(0, size.width, size.height, error) && !size.empty()) return size;
        }
        return readCachedFullTile(tile, cache).size();
    }

    cv::Mat readMatchingRegion(const DataNs::TileClass& tile, const cv::Rect& region, FullTileCache& cache) {
        if (cache.tileId != tile.getId()) {
            cv::Mat pixels;
            if (tryReadRegionDirect(tile, region, pixels)) {
                validateImageFormat(pixels);
                return pixels;
            }
        }
        const cv::Mat image = readCachedFullTile(tile, cache);
        if ((region & cv::Rect(cv::Point(), image.size())) != region)
            throw std::out_of_range("requested tile region is outside the image");
        return image(region);
    }

    std::string checkMatchesSufficiency(const DataNs::Matches& matches, int minMatches) {
        if (matches.pointsInA.size() < static_cast<std::size_t>(minMatches))
            return "insufficient valid correspondences";
        if (!std::isfinite(matches.translationX) || !std::isfinite(matches.translationY))
            return "non-finite translation";
        return {};
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) : tailles de A puis de B, ordre fixé par l'API des paires
    std::size_t filterInvalidMatches(DataNs::Matches& matches, cv::Size imageSizeA, cv::Size imageSizeB) {
        const std::size_t matchCount = matches.pointsInA.size();
        if (matchCount != matches.pointsInB.size() || matchCount != matches.confidenceScores.size())
            throw std::runtime_error("inconsistent correspondence vectors");

        std::size_t kept = 0;
        for (std::size_t index = 0; index < matchCount; ++index) {
            if (!isValidPoint(matches.pointsInA[index], imageSizeA) ||
                !isValidPoint(matches.pointsInB[index], imageSizeB) ||
                !isValidConfidence(matches.confidenceScores[index])) {
                continue;
            }
            if (kept != index) {
                matches.pointsInA[kept] = matches.pointsInA[index];
                matches.pointsInB[kept] = matches.pointsInB[index];
                matches.confidenceScores[kept] = matches.confidenceScores[index];
            }
            ++kept;
        }

        const std::size_t removedCount = matchCount - kept;
        if (removedCount > 0) {
            matches.pointsInA.resize(kept);
            matches.pointsInB.resize(kept);
            matches.confidenceScores.resize(kept);
            if (kept > 0) recomputeMedianTranslation(matches);
        }
        return removedCount;
    }

    void restoreCoordinates(DataNs::Matches& matches, const cv::Rect& regionA, const cv::Rect& regionB) {
        for (auto& point : matches.pointsInA) {
            point.x += static_cast<float>(regionA.x);
            point.y += static_cast<float>(regionA.y);
        }
        for (auto& point : matches.pointsInB) {
            point.x += static_cast<float>(regionB.x);
            point.y += static_cast<float>(regionB.y);
        }
        matches.translationX += static_cast<float>(regionA.x - regionB.x);
        matches.translationY += static_cast<float>(regionA.y - regionB.y);
    }

    PairMeasurement measurePair(const NeighborPair& pair, const PairMatchingContext& context) {
        MatchingReadCache cache;
        return measurePairWithCache(pair, context, cache);
    }

    void measurePairs(const std::vector<NeighborPair>& pairs, const PairMatchingContext& context,
                      std::vector<DataNs::PairMatches>& output, nlohmann::json& result) {
        MatchingReadCache fullTileCache;
        std::size_t totalRemoved = 0;
        for (const auto& pair : pairs) {
            // Libère le cache dès qu'on change de tuile A pour ne jamais garder une tuile pleine résolue inutilement.
            if (fullTileCache.first.tileId != pair.tileA->getId()) fullTileCache.first = {};
            fullTileCache.second = {};
            PairMeasurement measurement = tryMeasurePair(pair, context, fullTileCache);
            totalRemoved += measurement.removedMatches;
            if (measurement.value) {
                output.push_back(std::move(*measurement.value));
            } else {
                result["failures"].push_back({{"idA", pair.tileA->getId()}, {"idB", pair.tileB->getId()},
                                              {"reason", measurement.error}});
            }
        }
        result["removedMatches"] = totalRemoved;
    }

    const DataNs::OverlapEstimates* findOverlapEstimates(const StepNs::DataStoreClass& dataStore) {
        return dataStore.has("overlapEstimates") ? &dataStore.get<DataNs::OverlapEstimates>("overlapEstimates") : nullptr;
    }

    std::optional<cv::Point2d> findEstimatedTranslation(const DataNs::OverlapEstimates* estimates, int tileIdA, int tileIdB) {
        if (estimates == nullptr) return std::nullopt;
        for (const DataNs::PairOverlapEstimate& pairEstimate : *estimates)
            if (pairEstimate.tileIdA == tileIdA && pairEstimate.tileIdB == tileIdB) return pairEstimate.estimate.translationBInA;
        return std::nullopt;
    }

    float overlapForDirection(DataNs::Direction direction, float overlap, float verticalOverlap) {
        const bool isVertical = direction == DataNs::Direction::Top || direction == DataNs::Direction::Bottom;
        return isVertical && verticalOverlap > 0.f ? verticalOverlap : overlap;
    }

    std::string checkOverlaps(float overlap, float verticalOverlap) {
        if (!std::isfinite(overlap) || !(overlap > 0.f && overlap < 1.f))
            return "overlap must be in ]0, 1[, got " + std::to_string(overlap);
        if (!std::isfinite(verticalOverlap) || verticalOverlap < 0.f || verticalOverlap >= 1.f)
            return "verticalOverlap must be 0 (same as overlap) or in ]0, 1[, got " + std::to_string(verticalOverlap);
        return {};
    }

    double measuredOverlapFraction(DataNs::Direction direction, cv::Size tileSize, cv::Point2d translation) {
        const bool isVertical = direction == DataNs::Direction::Top || direction == DataNs::Direction::Bottom;
        const double tileLength = isVertical ? tileSize.height : tileSize.width;
        const double shift = isVertical ? translation.y : translation.x;
        return (tileLength - std::abs(shift)) / tileLength;
    }

    std::optional<double> calibrateOverlap(const std::vector<OverlapObservation>& observations, DataNs::Direction direction) {
        const auto isSameAxis = [direction](DataNs::Direction other) {
            const auto isVertical = [](DataNs::Direction value) {
                return value == DataNs::Direction::Top || value == DataNs::Direction::Bottom;
            };
            return isVertical(other) == isVertical(direction);
        };
        std::vector<double> fractions;
        bool hasOutOfMarginPeak = false;
        for (const OverlapObservation& observation : observations) {
            if (!isSameAxis(observation.direction) || !std::isfinite(observation.overlapFraction)) continue;
            fractions.push_back(observation.overlapFraction);
            hasOutOfMarginPeak = hasOutOfMarginPeak || observation.isOutOfMargin;
        }
        if (!hasOutOfMarginPeak || fractions.size() < static_cast<std::size_t>(MINIMUM_AGREEING_OBSERVATIONS))
            return std::nullopt;

        std::vector<double> sorted = fractions;
        std::sort(sorted.begin(), sorted.end());
        const std::size_t middle = sorted.size() / 2;
        const double median = sorted.size() % 2 == 1 ? sorted[middle] : (sorted[middle - 1] + sorted[middle]) / 2;
        const auto agreeing = std::count_if(fractions.begin(), fractions.end(), [median](double fraction) {
            return std::abs(fraction - median) <= OVERLAP_AGREEMENT_TOLERANCE;
        });
        if (agreeing < MINIMUM_AGREEING_OBSERVATIONS || 2 * static_cast<std::size_t>(agreeing) <= fractions.size())
            return std::nullopt;
        if (!(median > 0 && median < 1)) return std::nullopt;
        return median;
    }

    nlohmann::json serializeOutput(const std::string& key, const std::vector<DataNs::PairMatches>& value, const std::string& type) {
        nlohmann::json json;
        nlohmann::json pairs = nlohmann::json::array();
        for (const auto& pair : value) {
            if (pair.direction != DataNs::Direction::Right && pair.direction != DataNs::Direction::Bottom)
                throw std::invalid_argument("matching output expects right or bottom pairs");
            nlohmann::json pointsInAJson = nlohmann::json::array(), pointsInBJson = nlohmann::json::array();
            for (const auto& point : pair.featureMatches.pointsInA) pointsInAJson.push_back({point.x, point.y});
            for (const auto& point : pair.featureMatches.pointsInB) pointsInBJson.push_back({point.x, point.y});
            pairs.push_back({{"tileIdA", pair.tileIdA}, {"tileIdB", pair.tileIdB},
                             {"direction", pair.direction == DataNs::Direction::Right ? "right" : "bottom"},
                             {"matches", {{"pointsInA", std::move(pointsInAJson)}, {"pointsInB", std::move(pointsInBJson)},
                                          {"confidenceScores", pair.featureMatches.confidenceScores}, {"translationX", pair.featureMatches.translationX}, {"translationY", pair.featureMatches.translationY}}}});
        }
        json = {{"key", key}, {"value", std::move(pairs)}, {"type", type}};
        return json;
    }

}
