// src/backend/algorithms/stitching/overlap_estimation/overlap_estimator.cpp
#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"

#include "algorithms/stitching/phase_correlation/algorithm.h"
#include "algorithms/stitching/phase_correlation/output.h"
#include "algorithms/stitching/phase_correlation/preparation.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "core/data/algorithm_types.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

namespace OverlapEstimationNs {

    using PhaseCorrelationNs::AlgorithmClass;
    using PhaseCorrelationNs::OutputClass;
    using PhaseCorrelationNs::PreparationClass;

    namespace {

        constexpr int PIXEL_PRECISION_FACTOR = 1;   // upsamplingFactor de la première passe : pic entier, sans sous-pixel

        // Translation et recouvrement réel dans le repère des tuiles d'origine, à partir de la mesure faite
        // sur la paire orientée (B en bas ou à droite).
        DataNs::OverlapEstimate toTileFrame(const PhaseCorrelationNs::OrientedPair& pair,
                                            const PhaseCorrelationNs::Measurement& measurement) {
            // Paire orientée : B est en bas ou à droite, son coin est à (tuile − recouvrement) dans le sens du déplacement
            const bool isBottom = pair.direction == DataNs::Direction::Bottom;
            const double tileLength = isBottom ? pair.tileSize.height : pair.tileSize.width;
            const cv::Point2d translationInOrientedTiles(
                measurement.translationX + pair.originA.x - pair.originB.x,
                measurement.translationY + pair.originA.y - pair.originB.y);
            const double startOfB = isBottom ? translationInOrientedTiles.y : translationInOrientedTiles.x;

            DataNs::OverlapEstimate overlapEstimate;
            overlapEstimate.translationBInA = PreparationClass::orientTranslation(pair, translationInOrientedTiles);
            overlapEstimate.overlapFraction = static_cast<float>((tileLength - startOfB) / tileLength);
            overlapEstimate.peakRatio = measurement.peakRatio;
            return overlapEstimate;
        }

        // Bandes nominales dans le repère des régions lues, A et B échangées comme dans la paire orientée.
        PhaseCorrelationNs::NominalBandRects orientRectangles(const PhaseCorrelationNs::OrientedPair& pair,
                                                              const PhaseCorrelationNs::NominalBandRects& rectangles) {
            cv::Rect stripA = rectangles.stripA - rectangles.readA.tl();
            cv::Rect stripB = rectangles.stripB - rectangles.readB.tl();
            if (pair.isSwapped) std::swap(stripA, stripB);
            return {rectangles.readA, rectangles.readB, stripA, stripB, stripA.tl() - stripB.tl()};
        }

    }

    OverlapEstimatorClass::OverlapEstimatorClass(const PhaseCorrelationNs::Parameters& initialParameters)
        : parameters(initialParameters) {
        PreparationClass::validateParameters(parameters);
        // Le pixel suffit pour découper la zone commune réelle ; le sous-pixel, le plus coûteux, n'est calculé
        // qu'une fois, sur cette zone (deuxième passe)
        parameters.upsamplingFactor = PIXEL_PRECISION_FACTOR;
    }

    double OverlapEstimatorClass::searchMargin(cv::Size tileSize, DataNs::Direction direction) const {
        return PreparationClass::computeRailMargin(tileSize, direction, parameters);
    }

    std::optional<DataNs::OverlapEstimate> OverlapEstimatorClass::estimate(const cv::Mat& imageA, const cv::Mat& imageB,
                                                                           const DataNs::PairContext& context) {
        failureReason.clear();
        outOfMarginPeak.reset();
        isFullTileReadRequired = false;
        const auto pair = PreparationClass::orientPair(imageA, imageB, context);
        if (!pair) {
            failureReason = OutputClass::describePairFailure(imageA, imageB, context);
            return std::nullopt;
        }
        const auto strips = PreparationClass::extractNominalStrips(*pair, context.overlapFraction, parameters);
        return estimatePreparedPair(*pair, strips, context);
    }

    std::optional<DataNs::OverlapEstimate> OverlapEstimatorClass::estimatePreparedPair(
        const PhaseCorrelationNs::OrientedPair& pair, const std::optional<PhaseCorrelationNs::Strips>& strips,
        const DataNs::PairContext& context) {
        if (!strips) {
            failureReason = OutputClass::describeStripsFailure(context, parameters);
            return std::nullopt;
        }
        const auto measurement = AlgorithmClass::measureGlobalTranslation(*strips, parameters);
        if (!measurement) {
            const auto diagnostic = AlgorithmClass::diagnoseGlobalTranslation(*strips, parameters);
            failureReason = OutputClass::describeGlobalFailure({diagnostic, pair, *strips}, context, parameters);
            outOfMarginPeak = OutputClass::findOutOfMarginPeak(diagnostic, pair, *strips, parameters);
            return std::nullopt;
        }
        return toTileFrame(pair, *measurement);
    }

    std::optional<DataNs::OverlapEstimate> OverlapEstimatorClass::estimateBands(const TileBands& bands,
                                                                                const DataNs::PairContext& context) {
        failureReason.clear();
        outOfMarginPeak.reset();
        isFullTileReadRequired = false;

        const PhaseCorrelationNs::NominalBandRects& rectangles = bands.rectangles;
        const auto pair = PreparationClass::orientPair(bands.bandA, bands.bandB, context,
                                                       {bands.tileSize, rectangles.readA.tl(), rectangles.readB.tl()});
        if (!pair) {
            failureReason = OutputClass::describePairFailure(bands.bandA, bands.bandB, context);
            return std::nullopt;
        }
        if (!pair->isOutsideMaskComplete) {
            isFullTileReadRequired = true;
            failureReason = "black area on a cut edge of the overlap bands: the full tiles are needed to tell "
                            "whether it is outside the artwork";
            return std::nullopt;
        }
        if (!pair->isClippingCeilingComplete) {
            isFullTileReadRequired = true;
            failureReason = "bright area in the overlap bands: the full tiles are needed to determine saturation";
            return std::nullopt;
        }
        const auto strips = PreparationClass::extractNominalStrips(*pair, orientRectangles(*pair, rectangles), parameters);
        return estimatePreparedPair(*pair, strips, context);
    }

    std::pair<cv::Rect, cv::Rect> OverlapEstimatorClass::computeCommonAreas(cv::Size sizeA, cv::Size sizeB,
                                                                            cv::Point2d translation) {
        // Arrondi au pixel : les deux rectangles ont alors exactement la même taille, et ce qui reste du décalage
        // (moins d'un demi-pixel, plus l'erreur de la première passe) est mesuré par la méthode d'appariement
        const cv::Point roundedTranslation(static_cast<int>(std::lround(translation.x)),
                                           static_cast<int>(std::lround(translation.y)));
        const int left = std::max(0, roundedTranslation.x), right = std::min(sizeA.width, roundedTranslation.x + sizeB.width);
        const int top = std::max(0, roundedTranslation.y), bottom = std::min(sizeA.height, roundedTranslation.y + sizeB.height);
        if (right <= left || bottom <= top) return {};
        const cv::Rect areaA(left, top, right - left, bottom - top);
        return {areaA, areaA - roundedTranslation};
    }

}
