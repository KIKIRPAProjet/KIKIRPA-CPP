// src/backend/algorithms/stitching/sift/sift_matcher.cpp
#include "algorithms/stitching/sift/sift_matcher.h"

#include "algorithms/stitching/sift/sift_matcher_algorithm.h"
#include "core/data/algorithm_types.h"

#include <opencv2/core/mat.hpp>

namespace SiftNs {

    SiftMatcherClass::SiftMatcherClass(const Json& initialParameters)
        : parameters(initialParameters.is_null() ? Json::object() : initialParameters) {}

    bool SiftMatcherClass::match(const cv::Mat& imageA, const cv::Mat& imageB, const DataNs::PairContext& context,
                                 DataNs::Matches& matches) {
        // Les images transmises sont déjà les bandes de recouvrement prédécoupées.
        (void)context;
        return runSiftMatching(imageA, imageB, parameters, matches);
    }

}
