#include "algorithms/seamline/dynamic_programming_dijkstra/cost_catalog.h"
#include "algorithms/seamline/dynamic_programming_dijkstra/cost_map.h"
#include "algorithms/seamline/sharpness.h"

#include <gtest/gtest.h>
#include <opencv2/core/base.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <cstdint>
#include <stdexcept>

using DynamicProgrammingDijkstraNs::CostFunction;
using DynamicProgrammingDijkstraNs::CostMapParameters;
using DynamicProgrammingDijkstraNs::CostMaps;
using DynamicProgrammingDijkstraNs::computeCost;
using DynamicProgrammingDijkstraNs::computeCostMaps;
using DynamicProgrammingDijkstraNs::getAllCostFunctions;
using DynamicProgrammingDijkstraNs::getCostFunctionName;
using DynamicProgrammingDijkstraNs::parseCostFunctionName;

namespace {

    constexpr int RANDOM_IMAGE_HEIGHT = 40;
    constexpr int RANDOM_IMAGE_WIDTH = 21;
    constexpr int SMALL_IMAGE_HEIGHT = 10;
    constexpr int RANDOM_VALUE_MINIMUM = 10000;
    constexpr int RANDOM_VALUE_MAXIMUM = 50000;
    constexpr double UNUSED_COLOR_WEIGHT = 0.3;
    constexpr double GRAY_PIXEL_VALUE = 100.0;
    constexpr std::uint8_t SATURATED_PIXEL_VALUE = 255;

    void randomPair(cv::Mat& a, cv::Mat& b,
                    int height = RANDOM_IMAGE_HEIGHT, int width = RANDOM_IMAGE_WIDTH) {
        a.create(height, width, CV_16UC3);
        b.create(height, width, CV_16UC3);
        cv::randu(a, cv::Scalar::all(RANDOM_VALUE_MINIMUM), cv::Scalar::all(RANDOM_VALUE_MAXIMUM));
        cv::randu(b, cv::Scalar::all(RANDOM_VALUE_MINIMUM), cv::Scalar::all(RANDOM_VALUE_MAXIMUM));
    }

    double maxAbsDiff(const cv::Mat& x, const cv::Mat& y) {
        return cv::norm(x, y, cv::NORM_INF);
    }

}  // namespace

TEST(CostCatalog, EveryFunctionRunsWithEveryMode) {
    cv::Mat a, b;
    randomPair(a, b);
    for (CostFunction fn : getAllCostFunctions())
        for (const char* n : { "noise", "percentile" })
            for (const char* c : { "manhattan", "euclidian" })
                for (const char* t : { "sigmoid", "linear", "squared", "caped" })
                    for (bool r : {false, true}) {
                        CostMapParameters p;
                        p.normalization = n;
                        p.colorNorm = c;
                        p.treatment = t;
                        p.recall = r;
                        const CostMaps m = computeCost(a, b, fn, p);
                        EXPECT_EQ(m.treated.type(), CV_32F);
                        EXPECT_EQ(m.treated.size(), a.size());
                        EXPECT_TRUE(cv::checkRange(m.treated)) << getCostFunctionName(fn) << " " << n << " " << c;
                    }
}

TEST(CostCatalog, ExampleNoiseEuclidianSigmoidRecall) {
    cv::Mat a, b;
    randomPair(a, b);
    CostMapParameters p;
    p.normalization = "noise";
    p.colorNorm = "euclidian";
    p.treatment = "sigmoid";
    p.recall = true;
    const CostMaps m = computeCost(a, b, CostFunction::ColorGradient, p);
    EXPECT_EQ(maxAbsDiff(m.treated, computeCostMaps(a, b, p).treated), 0.0);
}

TEST(CostCatalog, GrainRobustPreserves16BitNoiseScale) {
    const cv::Mat a(11, 11, CV_16UC1, cv::Scalar::all(30000));
    const cv::Mat b(11, 11, CV_16UC1, cv::Scalar::all(30257));
    CostMapParameters parameters;
    parameters.colorWeight = 1.0;
    parameters.treatment = "linear";

    const cv::Mat cost = computeCost(a, b, CostFunction::GrainRobust, parameters).treated;

    double maximum = 0.0;
    cv::minMaxLoc(cost, nullptr, &maximum);
    EXPECT_NEAR(maximum, 1.0, 1e-5);
}

TEST(CostCatalog, ColorOnlyAndGradientOnlyFixTheWeight) {
    cv::Mat a, b;
    randomPair(a, b);
    CostMapParameters p;
    p.colorWeight = UNUSED_COLOR_WEIGHT;   // doit être ignoré
    CostMapParameters p1 = p, p0 = p;
    p1.colorWeight = 1.0;
    p0.colorWeight = 0.0;
    EXPECT_EQ(maxAbsDiff(computeCost(a, b, CostFunction::ColorOnly, p).treated, computeCostMaps(a, b, p1).treated), 0.0);
    EXPECT_EQ(maxAbsDiff(computeCost(a, b, CostFunction::GradientOnly, p).treated, computeCostMaps(a, b, p0).treated), 0.0);
}

TEST(CostCatalog, CenterPriorIsZeroAtCenterAndWeightAtBorders) {
    cv::Mat a, b;
    randomPair(a, b, SMALL_IMAGE_HEIGHT, RANDOM_IMAGE_WIDTH);
    CostMapParameters p;
    p.treatment = "linear";
    const cv::Mat base = computeCostMaps(a, b, p).treated;
    const cv::Mat with = computeCost(a, b, CostFunction::CenterPrior, p).treated;
    EXPECT_NEAR(with.at<float>(3, 10) - base.at<float>(3, 10), 0.0, 1e-5);
    EXPECT_NEAR(with.at<float>(3, 0) - base.at<float>(3, 0), DynamicProgrammingDijkstraNs::DEFAULT_CENTER_PRIOR_WEIGHT, 1e-5);
    EXPECT_NEAR(with.at<float>(3, 20) - base.at<float>(3, 20), DynamicProgrammingDijkstraNs::DEFAULT_CENTER_PRIOR_WEIGHT, 1e-5);
}

TEST(CostCatalog, HighlightPenaltyAddsWeightOnSaturatedPixels) {
    cv::Mat a(SMALL_IMAGE_HEIGHT, SMALL_IMAGE_HEIGHT, CV_8UC3,
              cv::Scalar::all(GRAY_PIXEL_VALUE)), b = a.clone();
    b.at<cv::Vec3b>(4, 4) = cv::Vec3b(SATURATED_PIXEL_VALUE, SATURATED_PIXEL_VALUE, SATURATED_PIXEL_VALUE);
    CostMapParameters p;
    p.treatment = "linear";
    const cv::Mat base = computeCostMaps(a, b, p).treated;
    const cv::Mat with = computeCost(a, b, CostFunction::HighlightPenalty, p).treated;
    EXPECT_NEAR(with.at<float>(4, 4) - base.at<float>(4, 4), 1.0, 1e-5);
    EXPECT_NEAR(with.at<float>(0, 0) - base.at<float>(0, 0), 0.0, 1e-7);
}

TEST(CostCatalog, LocalNormalizationIgnoresAlphaWhenComputingSharpness) {
    cv::Mat a, b;
    randomPair(a, b);
    cv::Mat rgbaA, rgbaB;
    cv::cvtColor(a, rgbaA, cv::COLOR_RGB2RGBA);
    cv::cvtColor(b, rgbaB, cv::COLOR_RGB2RGBA);
    cv::Mat alpha(a.size(), CV_16U);
    cv::randu(alpha, RANDOM_VALUE_MINIMUM, RANDOM_VALUE_MAXIMUM);
    cv::insertChannel(alpha, rgbaA, 3);

    const CostMapParameters parameters;
    const auto rgb = computeCost(a, b, CostFunction::LocalNormalization, parameters);
    const auto rgba = computeCost(rgbaA, rgbaB, CostFunction::LocalNormalization, parameters);
    EXPECT_EQ(maxAbsDiff(rgb.treated, rgba.treated), 0.0);
}

TEST(CostCatalog, LocalNormIgnoresTreatmentAndAddsSharpnessPriority) {
    cv::Mat a, b;
    randomPair(a, b);
    CostMapParameters s, l;
    s.treatment = "sigmoid";
    l.treatment = "linear";
    const cv::Mat ms = computeCost(a, b, CostFunction::LocalNormalization, s).treated;
    EXPECT_EQ(maxAbsDiff(ms, computeCost(a, b, CostFunction::LocalNormalization, l).treated), 0.0);
    double lo = 0.0, hi = 0.0;
    cv::minMaxLoc(ms, &lo, &hi);
    EXPECT_GE(lo, 0.0);
    EXPECT_LE(hi, 1.0 + SeamlineSharpnessNs::DEFAULT_SHARPNESS_TERRITORY_WEIGHT + 1e-6);
}

TEST(CostCatalog, LocalNormSharpnessPriorityReversesWithImageOrder) {
    cv::Mat a, b;
    randomPair(a, b);
    CostMapParameters parameters;
    parameters.treatment = "linear";

    const cv::Mat forward = computeCost(a, b, CostFunction::LocalNormalization, parameters).treated;
    const cv::Mat reverse = computeCost(b, a, CostFunction::LocalNormalization, parameters).treated;
    EXPECT_GT(maxAbsDiff(forward, reverse), 1e-6);
}

TEST(CostCatalog, NamesMatchTheNotebook) {
    EXPECT_EQ(getAllCostFunctions().size(), 7u);
    for (CostFunction fn : getAllCostFunctions()) EXPECT_EQ(parseCostFunctionName(getCostFunctionName(fn)), fn);
    EXPECT_EQ(parseCostFunctionName("local_norm"), CostFunction::LocalNormalization);
    EXPECT_THROW(parseCostFunctionName("gradient_diff"), std::invalid_argument);
}
