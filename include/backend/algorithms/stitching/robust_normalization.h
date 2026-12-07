// include/backend/algorithms/stitching/robust_normalization.h
#pragma once

#include <opencv2/core/mat.hpp>

namespace StitchingNs {

    // Masque des pixels de l'œuvre (CV_8UC1 : 255 = œuvre, 0 = fond noir à 0 sur tous les canaux relié aux bords).
    // Une ombre noire (tous les canaux à 0) enfermée dans l'œuvre reste marquée à 255.
    cv::Mat computeArtworkMask(const cv::Mat& image);

    // Convertit une image 8 ou 16 bits (1, 3 ou 4 canaux) en CV_8U en étirant sa dynamique entre les percentiles
    // 0,5 % et 99,5 %, calculés uniquement sur les pixels où `mask` est non nul (ou sur toute l'image si `mask`
    // est vide). Les pixels hors plage sont écrêtés dans [0, 255].
    cv::Mat robustTo8Bit(const cv::Mat& image, const cv::Mat& mask = cv::Mat());

}
