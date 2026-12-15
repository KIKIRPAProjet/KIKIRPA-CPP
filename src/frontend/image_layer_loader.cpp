// src/frontend/image_layer_loader.cpp
#include "image_layer_loader.h"

#include "algorithms/brightness_equalization/output.h"
#include "core/data/algorithm_types.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/unicode_path.h"
#include "frontendutils.h"

#include <QDebug>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
// Mémoire gardée par les calques (comme le cache d'images du canvas) : la pyramide s'arrête au niveau 3, donc au-delà
// chaque image lue est réduite. Le dessin la remet à la taille de son worldRect, qui ne change pas.
constexpr double MAX_LAYER_BYTES = 256.0 * 1024 * 1024;
constexpr double BYTES_PER_PIXEL = 8.0;   // images originales et corrigées ; le pire cas de matToQImage est RGBA8888

// Facteur de réduction (1 : aucune) pour que toutes les tuiles lues au niveau tiennent dans MAX_LAYER_BYTES.
double layerShrinkFactor(const DataNs::TileList& tiles, int level)
{
    double pixels = 0.0;
    for (const auto& tile : tiles)
        pixels += static_cast<double>(tile->getLevel(level).width) * tile->getLevel(level).height;
    if (pixels <= 0.0)
        return 1.0;
    return std::min(1.0, std::sqrt(MAX_LAYER_BYTES / (pixels * BYTES_PER_PIXEL)));
}

QRectF layerWorldRect(const DataNs::TileClass& tile, const DataNs::TilePositionData& position, int level)
{
    const double scale = std::ldexp(1.0, level);
    return {position.position.x / scale, position.position.y / scale,
            tile.getLevel(0).width / scale, tile.getLevel(0).height / scale};
}
}

ImageLayer loadLowResolutionLayer(const DataNs::TileClass& tile,
                                  const DataNs::TilePositionData& position,
                                  int level,
                                  double shrink,
                                  double gain,
                                  double fieldStrength,
                                  bool applyCorrection)
{
    const int tileId = tile.getId();
    const std::string context = "Tile ID " + std::to_string(tileId) +
                                ", TIFF level " + std::to_string(level);
    if (level < 0 || level >= DataNs::LEVEL_COUNT)
        throw std::invalid_argument(context + ": invalid pyramid level");
    if (!(shrink > 0.0 && shrink <= 1.0))
        throw std::invalid_argument(context + ": shrink factor must be in ]0, 1]");
    if (position.tileId != tileId)
        throw std::invalid_argument(context + ": position belongs to tile ID " +
                                    std::to_string(position.tileId));

    if (position.rotationRadians != 0.0) {
        qWarning().noquote() << "Skipping image layer for tile ID" << tileId
                             << "because its rotation is unsupported (radians):"
                             << position.rotationRadians;
        return {};
    }

    cv::Mat pixels;
    std::string errorMessage;
    const IONs::TilePixelReaderClass reader(tile.getSource(), tile.getTiff());
    if (!reader.readLevel(level, pixels, errorMessage))
        throw std::runtime_error(context + ": cannot read '" +
                                 IONs::pathToUtf8(tile.getTiff()) + "': " + errorMessage);
    // Réduction sur les pixels lus (16 bits compris) : la QImage n'existe jamais à la taille du niveau.
    if (shrink < 1.0) {
        const cv::Size reduced(std::max(1, cvRound(pixels.cols * shrink)), std::max(1, cvRound(pixels.rows * shrink)));
        cv::resize(pixels, pixels, reduced, 0.0, 0.0, cv::INTER_AREA);
    }

    cv::Mat correctedPixels;
    if (applyCorrection)
        correctedPixels = BrightnessEqualizationNs::OutputClass::correctTile(pixels, gain, fieldStrength);
    const QImage preview = FrontendUtils::matToQImage(pixels);
    if (preview.isNull())
        throw std::runtime_error(context + ": cannot convert TIFF pixels to a preview");

    ImageLayer layer;
    layer.id = QString::number(tileId);
    layer.name = QString::fromStdString(IONs::pathToUtf8(tile.getSource().filename()));
    layer.image = preview;
    if (applyCorrection) {
        layer.correctedImage = FrontendUtils::matToQImage(correctedPixels);
        if (layer.correctedImage.isNull())
            throw std::runtime_error(context + ": cannot convert the corrected TIFF pixels to a preview");
    }
    layer.worldRect = layerWorldRect(tile, position, level);
    return layer;
}

QVector<ImageLayer> buildImageLayers(const DataNs::TileList& tiles,
                                     const std::vector<DataNs::TilePositionData>& positions,
                                     int level,
                                     QRectF* bounds,
                                     const std::function<bool()>& stopRequested,
                                     const DataNs::IntensityCorrection* correction)
{
    if (correction && correction->tileGains.size() != tiles.size())
        throw std::invalid_argument("Intensity correction does not match the tile list");
    std::map<int, const DataNs::TilePositionData*> positionsById;
    for (const auto& position : positions) {
        if (!positionsById.emplace(position.tileId, &position).second)
            throw std::invalid_argument("Duplicate position for tile ID " +
                                        std::to_string(position.tileId));
    }

    std::set<int> tileIds;
    for (const auto& tile : tiles) {
        if (!tile)
            throw std::invalid_argument("Tile list contains a null tile");
        const int tileId = tile->getId();
        if (!tileIds.insert(tileId).second)
            throw std::invalid_argument("Duplicate tile ID " + std::to_string(tileId));
        if (positionsById.count(tileId) == 0)
            throw std::invalid_argument("Missing position for tile ID " + std::to_string(tileId));
    }
    for (const auto& position : positions) {
        if (tileIds.count(position.tileId) == 0)
            throw std::invalid_argument("Position has no matching tile for ID " +
                                        std::to_string(position.tileId));
    }

    // Niveau invalide : loadLowResolutionLayer le signale avec le contexte de la tuile.
    const double shrink = (level >= 0 && level < DataNs::LEVEL_COUNT) ? layerShrinkFactor(tiles, level) : 1.0;
    const std::size_t tileCount = tiles.size();
    std::vector<ImageLayer> loaded(tileCount);
    QRectF worldBounds;
    if (bounds) {
        for (std::size_t tileIndex = 0; tileIndex < tileCount; ++tileIndex) {
            const auto& tile = tiles[tileIndex];
            worldBounds = worldBounds.united(layerWorldRect(*tile, *positionsById.at(tile->getId()), level));
        }
    }

    const auto loadOne = [&](std::size_t tileIndex) {
        const auto& tile = tiles[tileIndex];
        const auto& position = *positionsById.at(tile->getId());
        const bool isolated = correction &&
            std::find(correction->isolatedTileIndices.begin(), correction->isolatedTileIndices.end(),
                      static_cast<int>(tileIndex)) != correction->isolatedTileIndices.end();
        const bool applyCorrection = correction && !isolated;
        loaded[tileIndex] = loadLowResolutionLayer(
            *tile, position, level, shrink, applyCorrection ? correction->tileGains[tileIndex] : 1.0,
            applyCorrection ? correction->fieldStrength : 0.0, applyCorrection);
    };

    const std::size_t workerCount = std::min<std::size_t>(
        tileCount, std::max<std::size_t>(1, std::thread::hardware_concurrency()));
    if (workerCount <= 1) {
        for (std::size_t tileIndex = 0; tileIndex < tileCount; ++tileIndex) {
            if (stopRequested && stopRequested()) {
                if (bounds) *bounds = QRectF();
                return {};
            }
            loadOne(tileIndex);
        }
    } else {
        std::size_t nextIndex = 0;
        std::atomic<bool> stopOrFailed{false};
        std::atomic<bool> stopped{false};
        std::mutex claimMutex;
        std::vector<std::exception_ptr> errors(workerCount);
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
        } joinGuard{stopOrFailed, workers};
        for (std::size_t worker = 0; worker < workerCount; ++worker) {
            workers.emplace_back([&, worker]() {
                while (!stopOrFailed.load(std::memory_order_acquire)) {
                    std::size_t tileIndex = tileCount;
                    {
                        std::lock_guard<std::mutex> lock(claimMutex);
                        if (stopOrFailed.load(std::memory_order_relaxed) || nextIndex >= tileCount) break;
                        if (stopRequested && stopRequested()) {
                            stopped.store(true, std::memory_order_release);
                            stopOrFailed.store(true, std::memory_order_release);
                            break;
                        }
                        tileIndex = nextIndex++;
                    }
                    try {
                        loadOne(tileIndex);
                    } catch (...) {
                        errors[worker] = std::current_exception();
                        stopOrFailed.store(true, std::memory_order_release);
                        return;
                    }
                }
            });
        }
        for (std::thread& worker : workers) {
            if (worker.joinable()) worker.join();
        }
        for (const std::exception_ptr& error : errors) {
            if (error) std::rethrow_exception(error);
        }
        if (stopped.load(std::memory_order_acquire)) {
            if (bounds) *bounds = QRectF();
            return {};
        }
    }

    QVector<ImageLayer> layers;
    layers.reserve(static_cast<qsizetype>(tileCount));
    for (ImageLayer& layer : loaded) {
        if (!layer.image.isNull())
            layers.push_back(std::move(layer));
    }
    if (bounds)
        *bounds = worldBounds;
    return layers;
}
