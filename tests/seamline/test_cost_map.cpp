#include "algorithms/seamline/dynamic_programming_dijkstra/cost_map.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <cmath>
#include <stdexcept>

using DynamicProgrammingDijkstraNs::CostMapParameters;
using DynamicProgrammingDijkstraNs::CostMaps;
using DynamicProgrammingDijkstraNs::Gradients;
using DynamicProgrammingDijkstraNs::computeCostMaps;
using DynamicProgrammingDijkstraNs::computeGradients;
using DynamicProgrammingDijkstraNs::computeMedianAbsoluteDeviation;
using DynamicProgrammingDijkstraNs::convertToRawGrey;
using DynamicProgrammingDijkstraNs::normalizeByPercentile;
using DynamicProgrammingDijkstraNs::normalizeMinMax;

namespace {

    constexpr int CONSTANT_IMAGE_SIZE = 20;
    constexpr double CONSTANT_IMAGE_VALUE = 7.0;
    constexpr int RAMP_IMAGE_SIZE = 10;
    constexpr int PERCENTILE_SAMPLE_COUNT = 101;
    constexpr int PERCENTILE_MAX_VALUE = 100;
    constexpr int RAW_GREY_IMAGE_SIZE = 4;
    constexpr int TEXTURE_IMAGE_SIZE = 40;
    constexpr int TEXTURE_BAND_START = 15;
    constexpr int TEXTURE_BAND_END = 25;
    constexpr int TEXTURE_ROW_SCALE = 100;
    constexpr int RANDOM_TEXTURE_HEIGHT = 40;
    constexpr int RANDOM_TEXTURE_WIDTH = 12;
    constexpr int RECALL_IMAGE_HEIGHT = 10;
    constexpr int RECALL_IMAGE_WIDTH = 21;
    constexpr double RECALL_TEST_WEIGHT = 0.05;
    constexpr double UNIFORM_TEST_PIXEL_VALUE = 100.0;
    constexpr int OPTION_MATRIX_HEIGHT = 30;
    constexpr int OPTION_MATRIX_WIDTH = 15;
    constexpr int SIGMOID_MATRIX_HEIGHT = 30;
    constexpr int SIGMOID_MATRIX_WIDTH = 20;
    constexpr int UINT16_PIXEL_MAX = 65535;
    constexpr int UINT8_PIXEL_MAX = 255;

}

TEST(CostMap, GradientOfConstantImageIsZero) {
    const cv::Mat img(CONSTANT_IMAGE_SIZE, CONSTANT_IMAGE_SIZE, CV_32F,
        cv::Scalar(CONSTANT_IMAGE_VALUE));
    const Gradients g = computeGradients(img);
    EXPECT_EQ(g.gradientX.type(), CV_32F);
    EXPECT_EQ(cv::countNonZero(g.magnitude), 0);
}

TEST(CostMap, SobelOfHorizontalRampIsEight) {
    cv::Mat img(RAMP_IMAGE_SIZE, RAMP_IMAGE_SIZE, CV_32F);
    for (int y = 0; y < RAMP_IMAGE_SIZE; ++y)
        for (int x = 0; x < RAMP_IMAGE_SIZE; ++x) img.at<float>(y, x) = float(x);   // pente de 1 par pixel
    const Gradients g = computeGradients(img);
    // Noyau de Sobel non normalisé : 1 + 2 + 1 lignes × écart de 2 pixels = 8, à l'intérieur de l'image.
    EXPECT_FLOAT_EQ(g.gradientX.at<float>(5, 5), 8.0f);
    EXPECT_FLOAT_EQ(g.gradientY.at<float>(5, 5), 0.0f);
    EXPECT_FLOAT_EQ(g.magnitude.at<float>(5, 5), 8.0f);
}

TEST(CostMap, MinmaxMapsToUnitIntervalAndConstantToZero) {
    const cv::Mat x = (cv::Mat_<float>(1, 3) << 2.f, 4.f, 6.f);
    const cv::Mat n = normalizeMinMax(x);
    EXPECT_FLOAT_EQ(n.at<float>(0, 0), 0.f);
    EXPECT_FLOAT_EQ(n.at<float>(0, 1), 0.5f);
    EXPECT_FLOAT_EQ(n.at<float>(0, 2), 1.f);
    EXPECT_EQ(cv::countNonZero(normalizeMinMax(cv::Mat(3, 3, CV_32F, cv::Scalar(5.0)))), 0);
}

TEST(CostMap, MadIsRobustToOutlier) {
    // médiane = 3 ; écarts = 2, 1, 0, 1, 97 ; médiane des écarts = 1
    const cv::Mat x = (cv::Mat_<double>(1, 5) << 1, 2, 3, 4, 100);
    EXPECT_DOUBLE_EQ(computeMedianAbsoluteDeviation(x), 1.0);
}

TEST(CostMap, PercentileDividesByNthPercentileAndCaps) {
    cv::Mat x(1, PERCENTILE_SAMPLE_COUNT, CV_32F);
    for (int i = 0; i <= PERCENTILE_MAX_VALUE; ++i) x.at<float>(0, i) = float(i);   // 99e percentile = 99
    const cv::Mat p = normalizeByPercentile(x, 99);
    EXPECT_NEAR(p.at<float>(0, 50), 50.0 / 99.0, 1e-6);
    EXPECT_FLOAT_EQ(p.at<float>(0, 100), 1.f);                    // 100 est plafonné à 99
}

TEST(CostMap, GrayRawKeepsSignAndUnits) {
    const cv::Mat img(RAW_GREY_IMAGE_SIZE, RAW_GREY_IMAGE_SIZE, CV_32FC3,
        cv::Scalar(-1000.0, -1000.0, -1000.0));
    const cv::Mat g = convertToRawGrey(img);
    EXPECT_EQ(g.type(), CV_32F);
    EXPECT_NEAR(g.at<float>(0, 0), -1000.f, 1e-2);
}

TEST(CostMap, NoiseFloorScalesForNormalizedFloatPixels) {
    const cv::Mat a(8, 8, CV_32F, cv::Scalar(0.5f));
    const cv::Mat b(8, 8, CV_32F, cv::Scalar(0.501f));
    CostMapParameters parameters;
    parameters.treatment = "linear";
    const CostMaps maps = computeCostMaps(a, b, parameters);
    EXPECT_NEAR(maps.colorTerm.at<float>(4, 4), 0.001 / (1.0 / 255.0), 0.02);
}

TEST(CostMap, TextureFactorIncludesVerticalGradient) {
    cv::Mat a(TEXTURE_IMAGE_SIZE, TEXTURE_IMAGE_SIZE, CV_16U, cv::Scalar(0));
    for (int row = 0; row < a.rows; ++row)
        a.colRange(TEXTURE_BAND_START, TEXTURE_BAND_END).row(row).setTo(cv::Scalar(row * TEXTURE_ROW_SCALE));
    const cv::Mat b = a + 100;
    CostMapParameters parameters;
    parameters.treatment = "linear";
    const CostMaps maps = computeCostMaps(a, b, parameters);
    EXPECT_LT(maps.treated.at<float>(20, 20), maps.treated.at<float>(20, 5) * 0.8f);
}

TEST(CostMap, IdenticalOverlapsGiveFlatSigmoidCost) {
    cv::Mat a(RANDOM_TEXTURE_HEIGHT, RANDOM_TEXTURE_WIDTH, CV_16UC3);
    cv::randu(a, cv::Scalar::all(0), cv::Scalar::all(UINT16_PIXEL_MAX));
    const CostMaps m = computeCostMaps(a, a.clone());
    EXPECT_EQ(m.colorTerm.type(), CV_32F);
    EXPECT_EQ(m.gradientTerm.type(), CV_32F);
    EXPECT_EQ(m.treated.type(), CV_32F);
    EXPECT_EQ(m.treated.size(), a.size());
    // A = B : combined = 0, donc sigmoïde = 1 / (1 + e^12) partout.
    double lo = 0.0, hi = 0.0;
    cv::minMaxLoc(m.treated, &lo, &hi);
    EXPECT_NEAR(lo, 1.0 / (1.0 + std::exp(12.0)), 1e-9);
    EXPECT_NEAR(hi, 1.0 / (1.0 + std::exp(12.0)), 1e-9);
}

TEST(CostMap, RecallIsZeroAtCenterAndLamAtBorder) {
    cv::Mat a(RECALL_IMAGE_HEIGHT, RECALL_IMAGE_WIDTH, CV_8UC3,
        cv::Scalar(UNIFORM_TEST_PIXEL_VALUE, UNIFORM_TEST_PIXEL_VALUE, UNIFORM_TEST_PIXEL_VALUE));
    CostMapParameters p;
    p.treatment = "linear";
    p.recall = true;
    p.recallWeight = RECALL_TEST_WEIGHT;
    const CostMaps m = computeCostMaps(a, a.clone(), p);   // coût nul hors rappel
    EXPECT_NEAR(m.treated.at<float>(5, 10), 0.0, 1e-7);      // centre
    EXPECT_NEAR(m.treated.at<float>(5, 0), 0.05, 1e-7);      // bord gauche
    EXPECT_NEAR(m.treated.at<float>(5, 20), 0.05, 1e-7);     // bord droit
}

TEST(CostMap, AllOptionsRunAndInvalidOptionsThrow) {
    cv::Mat a(OPTION_MATRIX_HEIGHT, OPTION_MATRIX_WIDTH, CV_8UC3);
    cv::Mat b(OPTION_MATRIX_HEIGHT, OPTION_MATRIX_WIDTH, CV_8UC3);
    cv::randu(a, cv::Scalar::all(0), cv::Scalar::all(UINT8_PIXEL_MAX));
    cv::randu(b, cv::Scalar::all(0), cv::Scalar::all(UINT8_PIXEL_MAX));
    for (const char* n : { "noise", "percentile" })
        for (const char* c : { "manhattan", "euclidian" })
            for (const char* t : { "sigmoid", "linear", "squared", "caped" }) {
                CostMapParameters p;
                p.normalization = n;
                p.colorNorm = c;
                p.treatment = t;
                const CostMaps m = computeCostMaps(a, b, p);
                EXPECT_TRUE(cv::checkRange(m.treated)) << n << " " << c << " " << t;
            }
    CostMapParameters bad;
    bad.treatment = "cliped";
    EXPECT_THROW(computeCostMaps(a, b, bad), std::invalid_argument);
}

// La sigmoïde (tau = 3) est calibrée pour des unités de bruit : elle n'est appliquée
// qu'avec normalization = "noise". Avec "percentile", les valeurs sont dans [0, 1] et
// treatment = "sigmoid" se comporte comme "linear".
TEST(CostMap, SigmoidOnlyAppliesToNoiseNormalization) {
    cv::Mat a(SIGMOID_MATRIX_HEIGHT, SIGMOID_MATRIX_WIDTH, CV_8UC3);
    cv::Mat b(SIGMOID_MATRIX_HEIGHT, SIGMOID_MATRIX_WIDTH, CV_8UC3);
    cv::randu(a, cv::Scalar::all(0), cv::Scalar::all(UINT8_PIXEL_MAX));
    cv::randu(b, cv::Scalar::all(0), cv::Scalar::all(UINT8_PIXEL_MAX));

    CostMapParameters sig, lin;
    lin.treatment = "linear";

    sig.normalization = lin.normalization = "percentile";
    EXPECT_EQ(cv::norm(computeCostMaps(a, b, sig).treated, computeCostMaps(a, b, lin).treated, cv::NORM_INF), 0.0);

    sig.normalization = lin.normalization = "noise";
    const cv::Mat t = computeCostMaps(a, b, sig).treated;
    EXPECT_GT(cv::norm(t, computeCostMaps(a, b, lin).treated, cv::NORM_INF), 0.0);
    double lo = 0.0, hi = 0.0;
    cv::minMaxLoc(t, &lo, &hi);
    EXPECT_GE(lo, 0.0);
    EXPECT_LE(hi, 1.0);
}

TEST(CostMap, PercentileReturnsZerosWhenCeilingIsZero) {
    const cv::Mat zeros = cv::Mat::zeros(8, 8, CV_32F);
    const cv::Mat normalized = normalizeByPercentile(zeros, 99.0);
    EXPECT_TRUE(cv::checkRange(normalized));
    EXPECT_EQ(cv::countNonZero(normalized), 0);
}

TEST(CostMap, FourChannelRgbaOverlapsProduceFiniteCosts) {
    constexpr int TEST_SIDE = 32;
    constexpr double MIN_R = 100.0;
    constexpr double MIN_G = 200.0;
    constexpr double MIN_B = 300.0;
    constexpr double MAX_R = 5000.0;
    constexpr double MAX_G = 6000.0;
    constexpr double MAX_B = 7000.0;
    constexpr double OPAQUE_16BIT = 65535.0;
    constexpr double HALF_ALPHA_16BIT = 12345.0;
    cv::Mat rgbaA(TEST_SIDE, TEST_SIDE, CV_16UC4);
    cv::Mat rgbaB(TEST_SIDE, TEST_SIDE, CV_16UC4);
    cv::randu(rgbaA, cv::Scalar(MIN_R, MIN_G, MIN_B, OPAQUE_16BIT), cv::Scalar(MAX_R, MAX_G, MAX_B, OPAQUE_16BIT));
    cv::randu(rgbaB, cv::Scalar(MIN_R, MIN_G, MIN_B, HALF_ALPHA_16BIT),
              cv::Scalar(MAX_R, MAX_G, MAX_B, HALF_ALPHA_16BIT));
    cv::Mat rgbA;
    cv::Mat rgbB;
    cv::cvtColor(rgbaA, rgbA, cv::COLOR_RGBA2RGB);
    cv::cvtColor(rgbaB, rgbB, cv::COLOR_RGBA2RGB);
    const CostMaps rgbaMaps = computeCostMaps(rgbaA, rgbaB);
    const CostMaps rgbMaps = computeCostMaps(rgbA, rgbB);
    EXPECT_EQ(rgbaMaps.treated.size(), rgbaA.size());
    EXPECT_TRUE(cv::checkRange(rgbaMaps.treated));
    EXPECT_EQ(cv::countNonZero(rgbaMaps.treated != rgbMaps.treated), 0);
}
