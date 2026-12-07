// include/backend/core/data/artwork_mask.h
#pragma once

#include <opencv2/core/mat.hpp>

namespace DataNs {

    // 255 = contenu. Seuls les pixels nuls reliés au bord sont hors œuvre ; un noir intérieur reste valide.
    // Heuristique commune avec la corrélation : une peinture noire qui atteint le bord reste ambiguë.
    cv::Mat computeArtworkMask(const cv::Mat& image);

}
