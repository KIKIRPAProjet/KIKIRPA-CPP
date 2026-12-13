// include/frontend/image_layer_loader.h
#pragma once

#include "core/data/tile.h"
#include "core/data/algorithm_types.h"
#include "image_layer.h"

#include <QVector>

#include <functional>
#include <vector>

namespace DataNs {
struct TilePositionData;
}

// shrink, dans ]0, 1] : réduction des pixels lus, appliquée avant leur conversion en QImage pour ne jamais garder en
// mémoire l'image à la taille du niveau. worldRect, lui, ne dépend pas de shrink.
ImageLayer loadLowResolutionLayer(const DataNs::TileClass& tile,
                                  const DataNs::TilePositionData& position,
                                  int level = 3,
                                  double shrink = 1.0,
                                  double gain = 1.0,
                                  double fieldStrength = 0.0,
                                  bool applyCorrection = false);

// stopRequested, s'il est donné, est consulté avant chaque tuile : dès qu'il renvoie vrai, le chargement s'arrête et
// aucun calque n'est rendu (bounds vide).
QVector<ImageLayer> buildImageLayers(const DataNs::TileList& tiles,
                                     const std::vector<DataNs::TilePositionData>& positions,
                                     int level = 3,
                                     QRectF* bounds = nullptr,
                                     const std::function<bool()>& stopRequested = {},
                                     const DataNs::IntensityCorrection* correction = nullptr);
