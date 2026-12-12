// include/backend/core/data/artwork_mask.h
#pragma once

#include <opencv2/core/mat.hpp>

namespace DataNs {

    // 255 = pixel noir : tous ses canaux de couleur valent 0. L'alpha (4e canal) est ignoré : un fond noir opaque
    // (0, 0, 0, 65535) est aussi noir. Image vide : masque vide.
    cv::Mat computeBlackMask(const cv::Mat& image);

    // 255 = œuvre, 0 = hors œuvre : pixel noir relié au bord de l'image. Un noir intérieur reste de l'œuvre.
    // Seule définition de cette règle, partagée par l'appariement (corrélation de phase, SIFT, LightGlue),
    // graphcut et fusion. Limite : une peinture noire qui atteint le bord est prise pour le fond.
    cv::Mat computeArtworkMask(const cv::Mat& image);

}
