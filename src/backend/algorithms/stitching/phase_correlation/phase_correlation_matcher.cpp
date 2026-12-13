// src/backend/algorithms/stitching/phase_correlation/phase_correlation_matcher.cpp
#include "algorithms/stitching/phase_correlation/phase_correlation_matcher.h"

#include "algorithms/stitching/phase_correlation/algorithm.h"
#include "algorithms/stitching/phase_correlation/output.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "algorithms/stitching/phase_correlation/preparation.h"
#include "core/data/algorithm_types.h"

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <optional>
#include <utility>
#include <vector>

namespace PhaseCorrelationNs {

    PhaseCorrelationMatcherClass::PhaseCorrelationMatcherClass(const Parameters& initialParameters)
        : parameters(initialParameters), overlapEstimator(initialParameters) {
        PreparationClass::validateParameters(parameters);
    }

    bool PhaseCorrelationMatcherClass::match(const cv::Mat& imageA, const cv::Mat& imageB, const DataNs::PairContext& context,
                                             DataNs::Matches& matches) {
        matches = {};
        failureReason.clear();
        outOfMarginPeak.reset();
        ambiguityTestSkipped = false;

        // 1. Première passe : position de B au pixel près sur les bandes nominales, sauf si le pipeline l'a faite
        const std::optional<cv::Point2d> translation = measureFirstPass(imageA, imageB, context);
        if (!translation) return false;

        // 2. Deuxième passe : translation au sous-pixel sur la zone commune réelle (échec : raison dans failureReason)
        const auto pair = PreparationClass::orientPair(imageA, imageB, context);
        if (!pair) {
            failureReason = OutputClass::describePairFailure(imageA, imageB, context);
            return false;
        }
        const auto measurement = measureSecondPass(*pair, *translation);
        if (!measurement) return false;
        ambiguityTestSkipped = measurement->ambiguityTestSkipped;

        // 3. Points raffinés localement dans la zone commune réelle (absents si elle est trop étroite)
        const auto overlap = PreparationClass::extractOverlap(*pair, *measurement, parameters);
        std::vector<Correspondence> points;
        if (overlap && parameters.maximumPointCount > 0)
            points = AlgorithmClass::measureLocalPoints(*overlap, *measurement, parameters);

        // 4. Mise en forme dans le repère des tuiles d'origine
        matches = OutputClass::buildMatches(*pair, *measurement, overlap ? overlap->originInA : cv::Point(), std::move(points),
                                            parameters.maximumPointCount);
        return true;
    }

    std::optional<cv::Point2d> PhaseCorrelationMatcherClass::measureFirstPass(const cv::Mat& imageA, const cv::Mat& imageB,
                                                                              const DataNs::PairContext& context) {
        if (context.estimatedTranslation) return context.estimatedTranslation;
        const auto overlapEstimate = overlapEstimator.estimate(imageA, imageB, context);
        if (!overlapEstimate) {
            failureReason = overlapEstimator.getFailureReason();
            outOfMarginPeak = overlapEstimator.getOutOfMarginPeak();
            return std::nullopt;
        }
        return overlapEstimate->translationBInA;
    }

    std::optional<Measurement> PhaseCorrelationMatcherClass::measureSecondPass(const OrientedPair& pair, cv::Point2d translation) {
        const auto commonArea = PreparationClass::extractCommonArea(pair, PreparationClass::orientTranslation(pair, translation),
                                                                    parameters);
        if (!commonArea) {
            failureReason = OutputClass::describeCommonAreaFailure(translation, parameters);
            return std::nullopt;
        }
        const auto measurement = AlgorithmClass::refineGlobalTranslation(*commonArea, parameters);
        if (!measurement) {
            failureReason = OutputClass::describeRefinementFailure(translation, *commonArea);
            return std::nullopt;
        }
        // Même contrôle du second pic qu'à la première passe, qui a pu être faite ailleurs (overlap-estimation)
        if (measurement->peakRatio < parameters.minimumPeakRatio) {
            failureReason = OutputClass::describeAmbiguousRefinement(measurement->peakRatio, parameters);
            return std::nullopt;
        }
        return measurement;
    }

}
