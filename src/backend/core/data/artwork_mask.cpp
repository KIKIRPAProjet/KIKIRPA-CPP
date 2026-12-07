// src/backend/core/data/artwork_mask.cpp
#include "core/data/artwork_mask.h"

#include <opencv2/core.hpp>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

namespace DataNs {

    namespace {

        constexpr unsigned char EMPTY_PIXEL = 255;
        constexpr unsigned char OUTSIDE_PIXEL = 128;

        void markOutside(cv::Mat& emptyMask, cv::Point seed) {
            if (emptyMask.at<unsigned char>(seed) == EMPTY_PIXEL)
                cv::floodFill(emptyMask, seed, cv::Scalar(OUTSIDE_PIXEL), nullptr, cv::Scalar(), cv::Scalar(), 4);
        }

    }

    cv::Mat computeArtworkMask(const cv::Mat& image) {
        if (image.empty()) return {};
        cv::Mat emptyMask;
        cv::inRange(image, cv::Scalar::all(0), cv::Scalar::all(0), emptyMask);
        // La connexité est évaluée sur la tuile entière, jamais séparément sur les blocs de fusion.
        for (int column = 0; column < image.cols; ++column) {
            markOutside(emptyMask, cv::Point(column, 0));
            markOutside(emptyMask, cv::Point(column, image.rows - 1));
        }
        for (int row = 0; row < image.rows; ++row) {
            markOutside(emptyMask, cv::Point(0, row));
            markOutside(emptyMask, cv::Point(image.cols - 1, row));
        }
        return emptyMask != OUTSIDE_PIXEL;
    }

}
