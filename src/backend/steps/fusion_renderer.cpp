// src/backend/steps/fusion_renderer.cpp
#include "steps/fusion_renderer.h"

#include "algorithms/brightness_equalization/output.h"
#include "core/data/algorithm_types.h"
#include "core/data/artwork_mask.h"
#include "core/data/tile.h"
#include "core/io/cached_tiff_reader.h"
#include "steps/fusion_step.h"

#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/saturate.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace StepsNs {

    namespace {

        constexpr int VALID_PIXEL = 255;
        constexpr int SEAM_BLEND_RADIUS = 24;
        constexpr double SEAM_LUMINANCE_SIGMA = 8.0;
        constexpr int SEAM_BLUR_RADIUS = 24;
        constexpr int SEAM_WORKING_MARGIN = SEAM_BLEND_RADIUS + SEAM_BLUR_RADIUS;
        constexpr float SEAM_BLEND_HALF = 0.5F;

        struct SeamPairBuffers {
            int tileIdA = 0;
            int tileIdB = 0;
            cv::Rect overlap;
            cv::Rect area;
            cv::Point localOrigin;
            cv::Mat labels;
            cv::Mat validityMask;
            cv::Mat overlapDistance;
            cv::Mat distanceA;
            cv::Mat distanceB;
            cv::Mat lowFrequencyA;
            cv::Mat lowFrequencyB;
        };

        struct SeamBlendAccumulator {
            cv::Mat correctionSum;
            cv::Mat normalizationWeightSum;
        };

        struct SeamMaskPair {
            const cv::Mat& own;
            const cv::Mat& adjacent;
        };

        bool computeSeamDistance(const SeamMaskPair& masks, cv::Mat& distance) {
            static const cv::Mat neighbors = cv::getStructuringElement(cv::MORPH_CROSS, cv::Size(3, 3));
            cv::Mat adjacentPixels;
            cv::dilate(masks.adjacent, adjacentPixels, neighbors);
            cv::Mat seamPixels;
            cv::bitwise_and(masks.own, adjacentPixels, seamPixels);
            if (cv::countNonZero(seamPixels) == 0) return false;

            cv::Mat distanceInput(masks.own.size(), CV_8UC1, cv::Scalar(VALID_PIXEL));
            distanceInput.setTo(cv::Scalar(0), seamPixels);
            cv::distanceTransform(distanceInput, distance, cv::DIST_L2, cv::DIST_MASK_PRECISE);
            return true;
        }

        float availableOverlapWeight(const SeamPairBuffers& pair, cv::Point localPosition) {
            const int x = pair.area.x + localPosition.x;
            const int y = pair.area.y + localPosition.y;
            const int distanceToBoundary =
                std::min({x - pair.overlap.x, pair.overlap.x + pair.overlap.width - 1 - x, y - pair.overlap.y,
                          pair.overlap.y + pair.overlap.height - 1 - y});
            const float usableDistance = std::min(static_cast<float>(distanceToBoundary),
                                                  pair.overlapDistance.at<float>(localPosition) - 1.0F);
            return std::clamp(usableDistance / static_cast<float>(SEAM_BLEND_RADIUS), 0.0F, 1.0F);
        }

        void accumulateSeamRow(const SeamPairBuffers& pair, int row, SeamBlendAccumulator& accumulator) {
            const auto* labels = pair.labels.ptr<std::uint16_t>(row);
            const auto* validityMask = pair.validityMask.ptr<std::uint8_t>(row);
            const auto* distanceA = pair.distanceA.ptr<float>(row);
            const auto* distanceB = pair.distanceB.ptr<float>(row);
            const auto* lowFrequencyA = pair.lowFrequencyA.ptr<float>(row);
            const auto* lowFrequencyB = pair.lowFrequencyB.ptr<float>(row);
            auto* correctionSum = accumulator.correctionSum.ptr<float>(pair.localOrigin.y + row);
            auto* normalizationWeightSum =
                accumulator.normalizationWeightSum.ptr<float>(pair.localOrigin.y + row);
            for (int column = 0; column < pair.area.width; ++column) {
                if (validityMask[column] == 0) continue;
                float seamWeight = 0.0F;
                float luminanceDifference = 0.0F;
                if (labels[column] == pair.tileIdA && distanceA[column] <= SEAM_BLEND_RADIUS) {
                    seamWeight =
                        SEAM_BLEND_HALF * (1.0F - distanceA[column] / static_cast<float>(SEAM_BLEND_RADIUS));
                    luminanceDifference = lowFrequencyB[column] - lowFrequencyA[column];
                } else if (labels[column] == pair.tileIdB && distanceB[column] <= SEAM_BLEND_RADIUS) {
                    seamWeight =
                        SEAM_BLEND_HALF * (1.0F - distanceB[column] / static_cast<float>(SEAM_BLEND_RADIUS));
                    luminanceDifference = lowFrequencyA[column] - lowFrequencyB[column];
                } else {
                    continue;
                }
                const float normalizationWeight = seamWeight * availableOverlapWeight(pair, {column, row});
                if (normalizationWeight <= 0.0F) continue;
                correctionSum[pair.localOrigin.x + column] += normalizationWeight * luminanceDifference;
                normalizationWeightSum[pair.localOrigin.x + column] += normalizationWeight;
            }
        }

        void accumulateSeamPair(const SeamPairBuffers& pair, SeamBlendAccumulator& accumulator) {
            for (int row = 0; row < pair.area.height; ++row) accumulateSeamRow(pair, row, accumulator);
        }

        void applySeamCorrections(DataNs::CompositeBlock& block, const SeamBlendAccumulator& accumulator) {
            for (int row = 0; row < block.blockRect.height; ++row) {
                auto* pixels = block.imageRgb.ptr<cv::Vec<std::uint16_t, 3>>(row);
                const auto* correctionSum = accumulator.correctionSum.ptr<float>(row);
                const auto* normalizationWeightSum = accumulator.normalizationWeightSum.ptr<float>(row);
                for (int column = 0; column < block.blockRect.width; ++column) {
                    // Le noir intérieur est une donnée valide et reste noir après correction.
                    if (normalizationWeightSum[column] == 0.0F || pixels[column] == cv::Vec3w{}) continue;
                    const float normalizationWeight = std::max(normalizationWeightSum[column], 1.0F);
                    const float correction = correctionSum[column] / normalizationWeight;
                    for (int channel = 0; channel < cv::Vec3w::channels; ++channel)
                        pixels[column][channel] =
                            cv::saturate_cast<std::uint16_t>(static_cast<float>(pixels[column][channel]) + correction);
                }
            }
        }

        cv::Rect expandBlockRect(const cv::Rect& blockRect, cv::Size canvasSize) {
            const cv::Rect expanded(blockRect.x - SEAM_WORKING_MARGIN, blockRect.y - SEAM_WORKING_MARGIN,
                                    blockRect.width + 2 * SEAM_WORKING_MARGIN,
                                    blockRect.height + 2 * SEAM_WORKING_MARGIN);
            return expanded & cv::Rect({0, 0}, canvasSize);
        }

        DataNs::CompositeBlock cropCompositeBlock(const DataNs::CompositeBlock& block, const cv::Rect& cropRect) {
            const cv::Rect localCrop(cropRect.tl() - block.blockRect.tl(), cropRect.size());
            return {block.imageRgb(localCrop).clone(), block.provenance(localCrop).clone(), block.mask(localCrop).clone(),
                    cropRect};
        }

        cv::Mat territoryMask(const PlacedTile& tile, const cv::Rect& area) {
            cv::Mat mask = cv::Mat::zeros(area.size(), CV_8UC1);
            cv::Mat polygonMask(area.size(), CV_8UC1);
            for (const auto& polygon : tile.territory) {
                if ((polygon.boundingBox & area).empty()) continue;
                polygonMask.setTo(0);
                cv::drawContours(polygonMask, std::vector<std::vector<cv::Point>>{polygon.outline}, -1,
                                 cv::Scalar(VALID_PIXEL), cv::FILLED, cv::LINE_8, cv::noArray(),
                                 std::numeric_limits<int>::max(), -area.tl());
                if (!polygon.holes.empty()) {
                    cv::drawContours(polygonMask, polygon.holes, -1, cv::Scalar(0), cv::FILLED, cv::LINE_8,
                                     cv::noArray(), std::numeric_limits<int>::max(), -area.tl());
                    // Comme GraphCut : le contour du trou appartient au territoire qui le borde.
                    cv::drawContours(polygonMask, polygon.holes, -1, cv::Scalar(VALID_PIXEL), 1, cv::LINE_8,
                                     cv::noArray(), std::numeric_limits<int>::max(), -area.tl());
                }
                mask |= polygonMask;
            }
            return mask;
        }

        // Agrandit un masque réduit de la tuile (plus proche voisin) sur la zone `area` de la mosaïque.
        cv::Mat projectMask(const cv::Mat& reduced, const PlacedTile& tile, const cv::Rect& area) {
            cv::Mat mask(area.size(), CV_8UC1);
            std::vector<int> sourceCols(static_cast<std::size_t>(area.width));
            const auto reducedCols = static_cast<std::int64_t>(reduced.cols);
            const auto tileWidth = static_cast<std::int64_t>(tile.mosaicRect.width);
            for (int column = 0; column < area.width; ++column) {
                sourceCols[static_cast<std::size_t>(column)] = static_cast<int>(
                    static_cast<std::int64_t>(area.x + column - tile.mosaicRect.x) * reducedCols / tileWidth);
            }
            const auto reducedRows = static_cast<std::int64_t>(reduced.rows);
            const auto tileHeight = static_cast<std::int64_t>(tile.mosaicRect.height);
            for (int row = 0; row < area.height; ++row) {
                const int sourceY = static_cast<int>(
                    static_cast<std::int64_t>(area.y + row - tile.mosaicRect.y) * reducedRows / tileHeight);
                const auto* srcRow = reduced.ptr<unsigned char>(sourceY);
                auto* destination = mask.ptr<unsigned char>(row);
                for (int column = 0; column < area.width; ++column) {
                    destination[column] = srcRow[sourceCols[static_cast<std::size_t>(column)]];
                }
            }
            return mask;
        }

        cv::Mat artworkMask(const PlacedTile& tile, const cv::Rect& area) {
            if (tile.artworkMask.empty()) return {area.size(), CV_8UC1, cv::Scalar(VALID_PIXEL)};
            return projectMask(tile.artworkMask, tile, area);
        }

        // Pixels réduits hors œuvre, au bord de la tuile, ou voisins de l'un d'eux (255). Un pixel réduit est la
        // moyenne d'un carré : à cheval sur le contour de l'œuvre il n'est pas nul, donc compté comme valide alors
        // qu'il couvre encore du fond. Dans cette zone, la pleine résolution tranche (voir copyPixels). Elle retire
        // seulement des pixels : en ajouter ferait passer le bruit presque noir du fond devant la tuile voisine.
        cv::Mat computeOutlineMask(const cv::Mat& reducedArtworkMask) {
            if (reducedArtworkMask.empty()) return {};
            cv::Mat outlineMask;
            cv::dilate(reducedArtworkMask == 0, outlineMask, cv::Mat(), cv::Point(-1, -1), 1, cv::BORDER_CONSTANT,
                       cv::Scalar(VALID_PIXEL));
            return outlineMask;
        }

        cv::Mat rgbChannels(const cv::Mat& pixels) {
            if (pixels.channels() == 3) return pixels;
            cv::Mat rgb;
            if (pixels.channels() == 1) cv::cvtColor(pixels, rgb, cv::COLOR_GRAY2RGB);
            else if (pixels.channels() == 4) cv::cvtColor(pixels, rgb, cv::COLOR_RGBA2RGB);
            else throw std::runtime_error("fusion: unsupported channel count");
            return rgb;
        }

        void addReads(FusionRenderStatistics& total, const IONs::TiffReadStatistics& reads) {
            total.openCount += reads.openCount;
            total.tileDecodeCount += reads.tileDecodeCount;
            total.stripDecodeCount += reads.stripDecodeCount;
            total.cacheHitCount += reads.cacheHitCount;
        }

        struct TileReaderSlot {
            std::unique_ptr<IONs::CachedTiffReaderClass> reader;
            std::mutex mutex;
            std::atomic<std::size_t> cachedBytes{0};
        };

        struct ReaderEntry {
            std::shared_ptr<TileReaderSlot> slot;
            std::list<std::size_t>::iterator recency;
        };

        struct TileRegion {
            BrightnessEqualizationNs::CorrectedRegion corrected;   // RGB 16 bits, intensité corrigée
            cv::Mat blackMask;                                     // 255 = pixel noir dans le fichier
        };

        struct RenderedBlock {
            DataNs::CompositeBlock block;
            cv::Mat claimed;
            cv::Mat clipped;
        };

    }

    struct FusionRendererClass::Implementation {
        const FusionContext& context;
        FusionReaderOptions options;
        int blockColumns = 0;
        std::vector<std::vector<std::size_t>> tilesPerBlock;
        std::vector<cv::Mat> outlineMasks;   // computeOutlineMask de chaque tuile ; vide sans masque d'œuvre
        std::list<std::size_t> recency;
        std::map<std::size_t, ReaderEntry> readers;
        mutable std::mutex readersMutex;
        mutable std::mutex statsMutex;
        FusionRenderStatistics statistics;

        Implementation(const FusionContext& initialContext, const FusionReaderOptions& initialOptions)
            : context(initialContext), options(initialOptions) {
            if (context.canvasSize.width <= 0 || context.canvasSize.height <= 0 ||
                !options.maximumOpenReaders || !options.cacheBytesPerReader)
                throw std::invalid_argument("fusion: invalid canvas or reader cache limits");
            blockColumns = (context.canvasSize.width - 1) / DataNs::BLOCK_SIZE + 1;
            const auto rows = (static_cast<std::size_t>(context.canvasSize.height) - 1) / DataNs::BLOCK_SIZE + 1;
            tilesPerBlock.resize(rows * static_cast<std::size_t>(blockColumns));
            for (std::size_t index = 0; index < context.tiles.size(); ++index) {
                indexTile(index);
                outlineMasks.push_back(computeOutlineMask(context.tiles[index].artworkMask));
            }
        }

        void indexTile(std::size_t index) {
            const auto area = context.tiles[index].mosaicRect & cv::Rect(cv::Point(), context.canvasSize);
            if (area.empty()) return;
            for (int row = area.y / DataNs::BLOCK_SIZE; row <= (area.br().y - 1) / DataNs::BLOCK_SIZE; ++row)
                for (int column = area.x / DataNs::BLOCK_SIZE; column <= (area.br().x - 1) / DataNs::BLOCK_SIZE; ++column)
                    tilesPerBlock[static_cast<std::size_t>(row) * blockColumns + column].push_back(index);
        }

        std::vector<std::size_t> candidates(const cv::Rect& rectangle) const {
            std::vector<std::size_t> indices;
            for (int row = rectangle.y / DataNs::BLOCK_SIZE; row <= (rectangle.br().y - 1) / DataNs::BLOCK_SIZE; ++row)
                for (int column = rectangle.x / DataNs::BLOCK_SIZE; column <= (rectangle.br().x - 1) / DataNs::BLOCK_SIZE; ++column) {
                    const auto& entries = tilesPerBlock[static_cast<std::size_t>(row) * blockColumns + column];
                    indices.insert(indices.end(), entries.begin(), entries.end());
                }
            std::sort(indices.begin(), indices.end());
            indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
            return indices;
        }

        std::shared_ptr<TileReaderSlot> acquireReaderSlot(std::size_t index) {
            std::lock_guard<std::mutex> lock(readersMutex);
            const auto found = readers.find(index);
            if (found != readers.end()) {
                recency.splice(recency.begin(), recency, found->second.recency);
                return found->second.slot;
            }
            if (readers.size() == options.maximumOpenReaders) {
                const auto oldest = recency.back();
                const auto evictedSlot = readers.at(oldest).slot;
                readers.erase(oldest);
                recency.pop_back();
                std::lock_guard<std::mutex> slotLock(evictedSlot->mutex);
                std::lock_guard<std::mutex> statsLock(statsMutex);
                addReads(statistics, evictedSlot->reader->getStatistics());
            }
            auto entry = openReader(index);
            recency.push_front(index);
            entry.recency = recency.begin();
            auto& inserted = readers.emplace(index, std::move(entry)).first->second;
            {
                std::lock_guard<std::mutex> statsLock(statsMutex);
                statistics.peakOpenReaders = std::max(statistics.peakOpenReaders, readers.size());
            }
            return inserted.slot;
        }

        ReaderEntry openReader(std::size_t index) const {
            const auto& tile = context.tiles.at(index);
            // Un cache sans niveau 0 ne peut pas remplacer la source : les bandes sont alors réutilisées en RAM.
            const auto& path = tile.levelZeroInSource ? tile.sourcePath : tile.tiffPath;
            ReaderEntry entry;
            entry.slot = std::make_shared<TileReaderSlot>();
            entry.slot->reader = std::make_unique<IONs::CachedTiffReaderClass>(path, options.cacheBytesPerReader);
            std::string error;
            if (!entry.slot->reader->open(error) || entry.slot->reader->getSize() != tile.mosaicRect.size() ||
                (!tile.levelZeroInSource && entry.slot->reader->getLevelCount() != DataNs::LEVEL_COUNT))
                throw std::runtime_error("fusion: invalid full-resolution reader for tile " + std::to_string(tile.tileId) + ": " + error);
            entry.slot->reader->reserveForRows(DataNs::BLOCK_SIZE);
            return entry;
        }

        TileRegion readPixels(std::size_t index, const cv::Rect& area) {
            const auto& tile = context.tiles[index];
            const auto slot = acquireReaderSlot(index);
            const cv::Rect local(area.tl() - tile.mosaicRect.tl(), area.size());
            cv::Mat pixels;
            std::string error;
            {
                std::lock_guard<std::mutex> slotLock(slot->mutex);
                if (area.height > DataNs::BLOCK_SIZE) slot->reader->reserveForRows(area.height);
                if (!slot->reader->readRegion(local, pixels, error))
                    throw std::runtime_error("fusion: cannot read tile " + std::to_string(tile.tileId) + ": " + error);
                slot->cachedBytes.store(slot->reader->getStatistics().cacheBytes, std::memory_order_relaxed);
            }
            {
                std::size_t currentBytes = 0;
                {
                    std::lock_guard<std::mutex> lock(readersMutex);
                    for (const auto& live : readers)
                        currentBytes += live.second.slot->cachedBytes.load(std::memory_order_relaxed);
                }
                std::lock_guard<std::mutex> statsLock(statsMutex);
                statistics.peakCacheBytes = std::max(statistics.peakCacheBytes, currentBytes);
            }
            TileRegion region;
            region.blackMask = DataNs::computeBlackMask(pixels);
            region.corrected = BrightnessEqualizationNs::OutputClass::correctRegionWithClipping(
                pixels, {local.tl(), tile.mosaicRect.size()}, tile.gain, tile.fieldStrength);
            region.corrected.pixels = rgbChannels(region.corrected.pixels);
            return region;
        }

        cv::Mat validArtwork(std::size_t index, const cv::Rect& area, const cv::Mat& blackMask,
                             const cv::Mat* precomputedArtwork = nullptr) const {
            cv::Mat valid = precomputedArtwork ? precomputedArtwork->clone() : artworkMask(context.tiles[index], area);
            if (!outlineMasks[index].empty())
                valid &= ~(blackMask & projectMask(outlineMasks[index], context.tiles[index], area));
            return valid;
        }

        // NOLINTNEXTLINE(readability-function-size) -- Copie pixels, masque d'écrêtage, provenance et masque valide.
        void copyPixels(std::size_t index, const cv::Rect& area, const cv::Mat& selected, RenderedBlock& rendered,
                        const cv::Mat* precomputedArtwork = nullptr) {
            if (!cv::countNonZero(selected)) return;
            const TileRegion region = readPixels(index, area);
            const cv::Mat kept = selected & validArtwork(index, area, region.blackMask, precomputedArtwork);
            const cv::Rect target(area.tl() - rendered.block.blockRect.tl(), area.size());
            region.corrected.pixels.copyTo(rendered.block.imageRgb(target), kept);
            region.corrected.clippedMask.copyTo(rendered.clipped(target), kept);
            rendered.block.provenance(target).setTo(cv::Scalar(context.tiles[index].tileId), kept);
            rendered.block.mask(target).setTo(VALID_PIXEL, kept);
        }

        void renderOwner(std::size_t index, RenderedBlock& rendered) {
            const auto& tile = context.tiles[index];
            const auto area = tile.mosaicRect & rendered.block.blockRect;
            if (area.empty()) return;
            const auto territory = territoryMask(tile, area);
            const cv::Rect target(area.tl() - rendered.block.blockRect.tl(), area.size());
            rendered.claimed(target) |= territory;
            const cv::Mat artwork = artworkMask(tile, area);
            copyPixels(index, area, territory & artwork, rendered, &artwork);
        }

        void renderFallback(std::size_t index, RenderedBlock& rendered) {
            const auto& tile = context.tiles[index];
            const auto area = tile.mosaicRect & rendered.block.blockRect;
            if (area.empty()) return;
            const cv::Rect target(area.tl() - rendered.block.blockRect.tl(), area.size());
            // Ne remplit que le territoire d'un propriétaire hors œuvre, pas les trous sans territoire.
            const cv::Mat artwork = artworkMask(tile, area);
            const cv::Mat selected = rendered.claimed(target) & ~rendered.block.mask(target) & artwork;
            copyPixels(index, area, selected, rendered, &artwork);
        }

        struct SeamLuminance {
            cv::Rect area;
            cv::Mat values;
            cv::Mat valid;
        };

        SeamLuminance readLowFrequencyLuminance(std::size_t index, const cv::Rect& area) {
            const cv::Rect readArea = (area + cv::Size(2 * SEAM_BLUR_RADIUS, 2 * SEAM_BLUR_RADIUS) -
                cv::Point(SEAM_BLUR_RADIUS, SEAM_BLUR_RADIUS)) & context.tiles[index].mosaicRect;
            const auto pixels = readPixels(index, readArea);
            const cv::Mat valid = validArtwork(index, readArea, pixels.blackMask);
            cv::Mat rgbFloat, luminance, weights;
            pixels.corrected.pixels.convertTo(rgbFloat, CV_32FC3);
            cv::cvtColor(rgbFloat, luminance, cv::COLOR_RGB2GRAY);
            valid.convertTo(weights, CV_32FC1, 1.0 / VALID_PIXEL);
            cv::multiply(luminance, weights, luminance);
            // Le fond n'entre ni dans la somme ni dans le poids de la convolution.
            const cv::Size kernel(2 * SEAM_BLUR_RADIUS + 1, 2 * SEAM_BLUR_RADIUS + 1);
            cv::GaussianBlur(luminance, luminance, kernel, SEAM_LUMINANCE_SIGMA);
            cv::GaussianBlur(weights, weights, kernel, SEAM_LUMINANCE_SIGMA);
            cv::divide(luminance, weights, luminance);
            const cv::Rect crop(area.tl() - readArea.tl(), area.size());
            return {area, luminance(crop), valid(crop)};
        }

        // NOLINTNEXTLINE(readability-function-size) -- Recense les paires actives, met en cache les luminances et fond les coutures.
        void blendSeamLuminance(DataNs::CompositeBlock& block, const std::vector<std::size_t>& indices) {
            struct ActivePair {
                std::size_t indexA = 0;
                std::size_t indexB = 0;
                SeamPairBuffers pair;
            };
            std::vector<ActivePair> activePairs;
            std::map<std::size_t, cv::Rect> tileAreas;

            for (std::size_t first = 0; first < indices.size(); ++first) {
                for (std::size_t second = first + 1; second < indices.size(); ++second) {
                    const std::size_t indexA = indices[first];
                    const std::size_t indexB = indices[second];
                    const auto& tileA = context.tiles[indexA];
                    const auto& tileB = context.tiles[indexB];
                    SeamPairBuffers pair;
                    pair.overlap = tileA.mosaicRect & tileB.mosaicRect;
                    pair.area = block.blockRect & pair.overlap;
                    if (pair.area.empty()) continue;
                    pair.tileIdA = tileA.tileId;
                    pair.tileIdB = tileB.tileId;
                    const cv::Rect localArea(pair.area.tl() - block.blockRect.tl(), pair.area.size());
                    pair.localOrigin = localArea.tl();
                    pair.labels = block.provenance(localArea);
                    pair.validityMask = block.mask(localArea);
                    const cv::Mat ownerA = (pair.labels == pair.tileIdA) & pair.validityMask;
                    const cv::Mat ownerB = (pair.labels == pair.tileIdB) & pair.validityMask;
                    if (!computeSeamDistance({ownerA, ownerB}, pair.distanceA) ||
                        !computeSeamDistance({ownerB, ownerA}, pair.distanceB)) continue;
                    tileAreas[indexA] = tileAreas.count(indexA) ? (tileAreas[indexA] | pair.area) : pair.area;
                    tileAreas[indexB] = tileAreas.count(indexB) ? (tileAreas[indexB] | pair.area) : pair.area;
                    activePairs.push_back({indexA, indexB, std::move(pair)});
                }
            }
            if (activePairs.empty()) return;

            // Calcule la luminance basse fréquence une seule fois par tuile pour tout le bloc (évite 2-3x aux coins).
            std::map<std::size_t, SeamLuminance> cachedLuminance;
            for (const auto& [tileIndex, area] : tileAreas) {
                cachedLuminance.emplace(tileIndex, readLowFrequencyLuminance(tileIndex, area));
            }

            SeamBlendAccumulator accumulator{
                cv::Mat::zeros(block.blockRect.size(), CV_32FC1),
                cv::Mat::zeros(block.blockRect.size(), CV_32FC1),
            };
            for (auto& active : activePairs) {
                const auto& lumA = cachedLuminance.at(active.indexA);
                const auto& lumB = cachedLuminance.at(active.indexB);
                const cv::Rect cropA(active.pair.area.tl() - lumA.area.tl(), active.pair.area.size());
                const cv::Rect cropB(active.pair.area.tl() - lumB.area.tl(), active.pair.area.size());
                const cv::Mat common = lumA.valid(cropA) & lumB.valid(cropB);
                active.pair.validityMask = active.pair.validityMask & common;
                cv::distanceTransform(common, active.pair.overlapDistance, cv::DIST_L2, cv::DIST_MASK_PRECISE);
                active.pair.lowFrequencyA = lumA.values(cropA);
                active.pair.lowFrequencyB = lumB.values(cropB);
                accumulateSeamPair(active.pair, accumulator);
            }
            applySeamCorrections(block, accumulator);
        }

        RenderedBlock compose(const cv::Rect& rectangle, const std::vector<std::size_t>& indices) {
            RenderedBlock rendered{{cv::Mat::zeros(rectangle.size(), CV_16UC3), cv::Mat::zeros(rectangle.size(), CV_16UC1),
                                    cv::Mat::zeros(rectangle.size(), CV_8UC1), rectangle},
                                   cv::Mat::zeros(rectangle.size(), CV_8UC1), cv::Mat::zeros(rectangle.size(), CV_8UC1)};
            {
                std::lock_guard<std::mutex> statsLock(statsMutex);
                statistics.tileVisitCount += indices.size();
            }
            for (const auto index : indices) renderOwner(index, rendered);
            if (cv::countNonZero(cv::Mat(rendered.claimed & ~rendered.block.mask)))
                for (const auto index : indices) renderFallback(index, rendered);
            return rendered;
        }

        DataNs::CompositeBlock render(const cv::Rect& rectangle) {
            if (rectangle.empty() || (rectangle & cv::Rect(cv::Point(), context.canvasSize)) != rectangle)
                throw std::invalid_argument("fusion: block is outside the mosaic");
            const auto coreCandidates = candidates(rectangle);
            const cv::Rect working = coreCandidates.size() > 1 ? expandBlockRect(rectangle, context.canvasSize) : rectangle;
            const auto indices = working == rectangle ? coreCandidates : candidates(working);
            auto rendered = compose(working, indices);
            if (coreCandidates.size() > 1) blendSeamLuminance(rendered.block, indices);
            const cv::Rect core(rectangle.tl() - working.tl(), rectangle.size());
            const auto validCount = static_cast<std::uint64_t>(cv::countNonZero(rendered.block.mask(core)));
            const auto clippedCount = static_cast<std::uint64_t>(cv::countNonZero(rendered.clipped(core)));
            {
                std::lock_guard<std::mutex> statsLock(statsMutex);
                statistics.validPixelCount += validCount;
                statistics.clippedPixelCount += clippedCount;
            }
            return working == rectangle ? std::move(rendered.block) : cropCompositeBlock(rendered.block, rectangle);
        }

        FusionRenderStatistics getStatistics() const {
            FusionRenderStatistics total;
            {
                std::lock_guard<std::mutex> statsLock(statsMutex);
                total = statistics;
            }
            std::lock_guard<std::mutex> lock(readersMutex);
            for (const auto& live : readers) {
                std::lock_guard<std::mutex> slotLock(live.second.slot->mutex);
                addReads(total, live.second.slot->reader->getStatistics());
            }
            return total;
        }
    };

    FusionRendererClass::FusionRendererClass(const FusionContext& context, const FusionReaderOptions& options)
        : implementation(std::make_unique<Implementation>(context, options)) {}
    FusionRendererClass::~FusionRendererClass() = default;
    DataNs::CompositeBlock FusionRendererClass::render(const cv::Rect& rectangle) { return implementation->render(rectangle); }
    FusionRenderStatistics FusionRendererClass::getStatistics() const { return implementation->getStatistics(); }

    DataNs::CompositeBlock renderBlock(const cv::Rect& rectangle, const FusionContext& context) {
        FusionRendererClass renderer(context);
        return renderer.render(rectangle);
    }

}
