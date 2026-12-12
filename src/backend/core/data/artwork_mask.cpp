// src/backend/core/data/artwork_mask.cpp
#include "core/data/artwork_mask.h"

#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <cstdint>
#include <limits>

namespace DataNs {

    namespace {

        constexpr unsigned char BLACK_PIXEL = 255;
        constexpr unsigned char OUTSIDE_PIXEL = 128;   // pixel noir relié au bord (marque provisoire)
        constexpr int FLOOD_CONNECTIVITY = 4;

        // Plus grande valeur du type des pixels : au-delà, cv::inRange déborderait sur les entiers.
        double maximumAlpha(int depth) {
            if (depth == CV_8U) return std::numeric_limits<std::uint8_t>::max();
            if (depth == CV_16U) return std::numeric_limits<std::uint16_t>::max();
            return std::numeric_limits<float>::max();
        }

        void markOutside(cv::Mat& blackMask, cv::Point seed) {
            if (blackMask.at<unsigned char>(seed) == BLACK_PIXEL)
                cv::floodFill(blackMask, seed, cv::Scalar(OUTSIDE_PIXEL), nullptr, cv::Scalar(), cv::Scalar(),
                              FLOOD_CONNECTIVITY);
        }

    }

    cv::Mat computeBlackMask(const cv::Mat& image) {
        if (image.empty()) return {};
        cv::Mat blackMask;
        cv::inRange(image, cv::Scalar::all(0), cv::Scalar(0, 0, 0, maximumAlpha(image.depth())), blackMask);
        return blackMask;
    }

    cv::Mat computeArtworkMask(const cv::Mat& image) {
        if (image.empty()) return {};
        // La connexité est évaluée sur l'image entière : une zone extérieure peut entrer dans une bande ou un bloc
        // par l'intérieur de la tuile.
        cv::Mat blackMask = computeBlackMask(image);
        for (int column = 0; column < image.cols; ++column) {
            markOutside(blackMask, cv::Point(column, 0));
            markOutside(blackMask, cv::Point(column, image.rows - 1));
        }
        for (int row = 0; row < image.rows; ++row) {
            markOutside(blackMask, cv::Point(0, row));
            markOutside(blackMask, cv::Point(image.cols - 1, row));
        }
        return blackMask != OUTSIDE_PIXEL;
    }

}
