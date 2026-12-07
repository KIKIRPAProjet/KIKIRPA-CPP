// src/backend/steps/fusion_renderer.cpp
#include "steps/fusion_renderer.h"

#include "algorithms/brightness_equalization/output.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/cached_tiff_reader.h"
#include "core/io/icc_transform.h"
#include "steps/fusion_step.h"

#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/cvdef.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace StepsNs {

    namespace {

        constexpr int VALID_PIXEL = 255;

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

        cv::Mat artworkMask(const PlacedTile& tile, const cv::Rect& area) {
            cv::Mat mask(area.size(), CV_8UC1, cv::Scalar(VALID_PIXEL));
            if (tile.artworkMask.empty()) return mask;
            const auto& reduced = tile.artworkMask;
            for (int row = 0; row < area.height; ++row) {
                const int sourceY = static_cast<int>(static_cast<std::int64_t>(area.y + row - tile.mosaicRect.y) *
                                                     reduced.rows / tile.mosaicRect.height);
                auto* destination = mask.ptr<unsigned char>(row);
                for (int column = 0; column < area.width; ++column) {
                    const int sourceX = static_cast<int>(static_cast<std::int64_t>(area.x + column - tile.mosaicRect.x) *
                                                         reduced.cols / tile.mosaicRect.width);
                    destination[column] = reduced.at<unsigned char>(sourceY, sourceX);
                }
            }
            return mask;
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

        struct ReaderEntry {
            std::unique_ptr<IONs::CachedTiffReaderClass> reader;
            std::unique_ptr<IONs::IccTransformClass> transform;
            std::list<std::size_t>::iterator recency;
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
        std::list<std::size_t> recency;
        std::map<std::size_t, ReaderEntry> readers;
        FusionRenderStatistics statistics;

        Implementation(const FusionContext& initialContext, const FusionReaderOptions& initialOptions)
            : context(initialContext), options(initialOptions) {
            if (context.canvasSize.width <= 0 || context.canvasSize.height <= 0 ||
                !options.maximumOpenReaders || !options.cacheBytesPerReader)
                throw std::invalid_argument("fusion: invalid canvas or reader cache limits");
            blockColumns = (context.canvasSize.width - 1) / DataNs::BLOCK_SIZE + 1;
            const auto rows = (static_cast<std::size_t>(context.canvasSize.height) - 1) / DataNs::BLOCK_SIZE + 1;
            tilesPerBlock.resize(rows * static_cast<std::size_t>(blockColumns));
            for (std::size_t index = 0; index < context.tiles.size(); ++index) indexTile(index);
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

        ReaderEntry& getReader(std::size_t index) {
            const auto found = readers.find(index);
            if (found != readers.end()) {
                recency.splice(recency.begin(), recency, found->second.recency);
                return found->second;
            }
            if (readers.size() == options.maximumOpenReaders) {
                const auto oldest = recency.back();
                addReads(statistics, readers.at(oldest).reader->getStatistics());
                readers.erase(oldest);
                recency.pop_back();
            }
            auto entry = openReader(index);
            recency.push_front(index);
            entry.recency = recency.begin();
            auto& inserted = readers.emplace(index, std::move(entry)).first->second;
            statistics.peakOpenReaders = std::max(statistics.peakOpenReaders, readers.size());
            return inserted;
        }

        ReaderEntry openReader(std::size_t index) const {
            const auto& tile = context.tiles.at(index);
            // Un cache sans niveau 0 ne peut pas remplacer la source : les bandes sont alors réutilisées en RAM.
            const auto& path = tile.levelZeroInSource ? tile.sourcePath : tile.tiffPath;
            ReaderEntry entry;
            entry.reader = std::make_unique<IONs::CachedTiffReaderClass>(path, options.cacheBytesPerReader);
            std::string error;
            if (!entry.reader->open(error) || entry.reader->getSize() != tile.mosaicRect.size() ||
                (!tile.levelZeroInSource && entry.reader->getLevelCount() != DataNs::LEVEL_COUNT))
                throw std::runtime_error("fusion: invalid full-resolution reader for tile " + std::to_string(tile.tileId) + ": " + error);
            const int imageChannels = CV_MAT_CN(entry.reader->getType());
            if (!tile.iccProfile.empty() && IONs::getIccChannelCount(tile.iccProfile, error) !=
                                           (imageChannels == 4 ? 3 : imageChannels))
                throw std::runtime_error("fusion: ICC channel count differs from tile " + std::to_string(tile.tileId));
            if (!tile.iccProfile.empty() && (tile.iccProfile != context.iccProfile ||
                                            IONs::getIccChannelCount(tile.iccProfile, error) == 1)) {
                entry.transform = std::make_unique<IONs::IccTransformClass>();
                if (!entry.transform->initialize(tile.iccProfile, context.iccProfile, error))
                    throw std::runtime_error("fusion: tile " + std::to_string(tile.tileId) + ": " + error);
            }
            return entry;
        }

        BrightnessEqualizationNs::CorrectedRegion readPixels(std::size_t index, const cv::Rect& area) {
            const auto& tile = context.tiles[index];
            auto& entry = getReader(index);
            const cv::Rect local(area.tl() - tile.mosaicRect.tl(), area.size());
            cv::Mat pixels;
            std::string error;
            if (!entry.reader->readRegion(local, pixels, error))
                throw std::runtime_error("fusion: cannot read tile " + std::to_string(tile.tileId) + ": " + error);
            auto corrected = BrightnessEqualizationNs::OutputClass::correctRegionWithClipping(
                pixels, {local.tl(), tile.mosaicRect.size()}, tile.gain, tile.fieldStrength);
            if (entry.transform) {
                if (corrected.pixels.channels() == 4) corrected.pixels = rgbChannels(corrected.pixels);
                cv::Mat converted;
                if (!entry.transform->apply(corrected.pixels, converted, error)) throw std::runtime_error("fusion: " + error);
                corrected.pixels = std::move(converted);
            } else corrected.pixels = rgbChannels(corrected.pixels);
            std::size_t currentBytes = 0;
            for (const auto& live : readers) currentBytes += live.second.reader->getStatistics().cacheBytes;
            statistics.peakCacheBytes = std::max(statistics.peakCacheBytes, currentBytes);
            return corrected;
        }

        void copyPixels(std::size_t index, const cv::Rect& area, const cv::Mat& selected, RenderedBlock& rendered) {
            if (!cv::countNonZero(selected)) return;
            const auto corrected = readPixels(index, area);
            const cv::Rect target(area.tl() - rendered.block.blockRect.tl(), area.size());
            corrected.pixels.copyTo(rendered.block.imageRgb(target), selected);
            corrected.clippedMask.copyTo(rendered.clipped(target), selected);
            rendered.block.provenance(target).setTo(cv::Scalar(context.tiles[index].tileId), selected);
            rendered.block.mask(target).setTo(VALID_PIXEL, selected);
        }

        void renderOwner(std::size_t index, RenderedBlock& rendered) {
            const auto& tile = context.tiles[index];
            const auto area = tile.mosaicRect & rendered.block.blockRect;
            if (area.empty()) return;
            const auto territory = territoryMask(tile, area);
            const cv::Rect target(area.tl() - rendered.block.blockRect.tl(), area.size());
            rendered.claimed(target) |= territory;
            copyPixels(index, area, territory & artworkMask(tile, area), rendered);
        }

        void renderFallback(std::size_t index, RenderedBlock& rendered) {
            const auto& tile = context.tiles[index];
            const auto area = tile.mosaicRect & rendered.block.blockRect;
            if (area.empty()) return;
            const cv::Rect target(area.tl() - rendered.block.blockRect.tl(), area.size());
            // Ne remplit que le territoire d'un propriétaire hors œuvre, pas les trous sans territoire.
            const cv::Mat selected = rendered.claimed(target) & ~rendered.block.mask(target) & artworkMask(tile, area);
            copyPixels(index, area, selected, rendered);
        }

        DataNs::CompositeBlock render(const cv::Rect& rectangle) {
            if (rectangle.empty() || (rectangle & cv::Rect(cv::Point(), context.canvasSize)) != rectangle)
                throw std::invalid_argument("fusion: block is outside the mosaic");
            RenderedBlock rendered{{cv::Mat::zeros(rectangle.size(), CV_16UC3), cv::Mat::zeros(rectangle.size(), CV_16UC1),
                                    cv::Mat::zeros(rectangle.size(), CV_8UC1), rectangle},
                                   cv::Mat::zeros(rectangle.size(), CV_8UC1), cv::Mat::zeros(rectangle.size(), CV_8UC1)};
            const auto indices = candidates(rectangle);
            statistics.tileVisitCount += indices.size();
            for (const auto index : indices) renderOwner(index, rendered);
            if (cv::countNonZero(cv::Mat(rendered.claimed & ~rendered.block.mask)))
                for (const auto index : indices) renderFallback(index, rendered);
            statistics.validPixelCount += cv::countNonZero(rendered.block.mask);
            statistics.clippedPixelCount += cv::countNonZero(rendered.clipped);
            return rendered.block;
        }

        FusionRenderStatistics getStatistics() const {
            auto total = statistics;
            for (const auto& live : readers) addReads(total, live.second.reader->getStatistics());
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
