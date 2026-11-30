// include/frontend/image_layer_loader.h
#pragma once

#include "core/data/tile.h"
#include "image_layer.h"

#include <QVector>

#include <vector>

namespace DataNs {
struct TilePositionData;
}

ImageLayer loadLowResolutionLayer(const DataNs::TileClass& tile,
                                  const DataNs::TilePositionData& position,
                                  int level = 3);

QVector<ImageLayer> buildImageLayers(const DataNs::TileList& tiles,
                                     const std::vector<DataNs::TilePositionData>& positions,
                                     int level = 3,
                                     QRectF* bounds = nullptr);
