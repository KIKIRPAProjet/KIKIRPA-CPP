// src/backend/algorithms/brightness_equalization/brightness_equalizer.cpp
#include "algorithms/brightness_equalization/brightness_equalizer.h"

#include "algorithms/brightness_equalization/algorithm.h"
#include "algorithms/brightness_equalization/brightness_equalization_types.h"
#include "algorithms/brightness_equalization/output.h"
#include "algorithms/brightness_equalization/preparation.h"

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/core/utility.hpp>

#include <cmath>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

namespace BrightnessEqualizationNs {

    namespace {

        // NOLINTNEXTLINE(readability-function-size) -- graph traversal is kept as one component computation.
        std::vector<std::vector<int>> findDisconnectedComponents(const std::vector<PairSamples>& pairSamples, int tileCount) {
            std::vector<std::vector<int>> neighbours(static_cast<std::size_t>(tileCount));
            for (const PairSamples& samples : pairSamples) {
                if (samples.logDifferences.empty()) continue;

                neighbours[static_cast<std::size_t>(samples.tileIndexA)]
                    .push_back(samples.tileIndexB);
                neighbours[static_cast<std::size_t>(samples.tileIndexB)]
                    .push_back(samples.tileIndexA);
            }

        std::vector<bool> visited(static_cast<std::size_t>(tileCount), false);
        std::vector<std::vector<int>> components;
        components.reserve(static_cast<std::size_t>(tileCount));
            for (int startTileIndex = 0; startTileIndex < tileCount; ++startTileIndex) {
                if (visited[static_cast<std::size_t>(startTileIndex)]) continue;
                std::vector<int> component;
                std::vector<int> pendingTileIndices{startTileIndex};
                visited[static_cast<std::size_t>(startTileIndex)] = true;
                for (std::size_t pendingIndex = 0; pendingIndex < pendingTileIndices.size(); ++pendingIndex) {
                    const int tileIndex = pendingTileIndices[pendingIndex];
                    component.push_back(tileIndex);
                    for (int neighbourTileIndex : neighbours[static_cast<std::size_t>(tileIndex)]) {
                        if (visited[static_cast<std::size_t>(neighbourTileIndex)]) continue;
                        visited[static_cast<std::size_t>(neighbourTileIndex)] = true;
                        pendingTileIndices.push_back(neighbourTileIndex);
                    }
                }
                if (component.size() > 1) components.push_back(std::move(component));
            }
            // Les tuiles isolées sont déjà signalées dans isolatedTiles.
            // Il faut au moins deux groupes non triviaux pour signaler une déconnexion.
            if (components.size() < 2)
                components.clear();
            return components;
        }

    }

    BrightnessEqualizerClass::BrightnessEqualizerClass(const Parameters& initialParameters) : parameters(initialParameters) {
        PreparationClass::validateParameters(parameters);
    }

    ReducedTile BrightnessEqualizerClass::reduceTile(const cv::Mat& tile) const {
        return PreparationClass::reduceTile(tile, parameters);
    }

    ReducedTile BrightnessEqualizerClass::reduceTile(const cv::Mat& reducedImage, cv::Size fullSize) const {
        return PreparationClass::prepareReducedTile(reducedImage, fullSize, parameters);
    }

    // NOLINTNEXTLINE(readability-function-size) -- orchestration des estimations A/B et de leur bilan.
    std::optional<EqualizationResult> BrightnessEqualizerClass::estimate(const std::vector<ReducedTile>& tiles,
                                                                         const std::vector<NeighbourPair>& pairs,
                                                                         bool computeQualityReports) {
        failureReason = PreparationClass::validateInputs(tiles, pairs);
        if (!failureReason.empty()) return std::nullopt;

        // 1. Échantillons de chaque paire : écarts log dans les recouvrements (parallélisé par paire)
        EqualizationResult result;
        std::vector<PairSamples> collected(pairs.size());
        cv::parallel_for_(cv::Range(0, static_cast<int>(pairs.size())), [&](const cv::Range& range) {
            for (int pairIndex = range.start; pairIndex < range.end; ++pairIndex) {
                const auto idx = static_cast<std::size_t>(pairIndex);
                collected[idx] = AlgorithmClass::collectSamples(
                    tiles[pairs[idx].tileIndexA], tiles[pairs[idx].tileIndexB], pairs[idx], parameters);
            }
        });
        std::vector<PairSamples> pairSamples;
        pairSamples.reserve(pairs.size());
        for (std::size_t pairIndex = 0; pairIndex < pairs.size(); ++pairIndex) {
            if (collected[pairIndex].logDifferences.empty()) {
                result.emptyPairs.push_back(static_cast<int>(pairIndex));
                continue;
            }
            result.sampleCount += collected[pairIndex].logDifferences.size();
            pairSamples.push_back(std::move(collected[pairIndex]));
        }
        if (pairSamples.empty()) {
            failureReason = OutputClass::describeNoSampleFailure(pairs.size());
            return std::nullopt;
        }

        // 2. Moindres carrés robustes : A (gains seuls) puis B (gains + champ)
        const int tileCount = static_cast<int>(tiles.size());
        const std::optional<Solution> solutionA = AlgorithmClass::solveGains(pairSamples, tileCount, false, parameters);
        const std::optional<Solution> solutionB = AlgorithmClass::solveGains(pairSamples, tileCount, true, parameters);
        if (!solutionA || !solutionB) {
            failureReason = "brightness equalization: unable to solve the gain system";
            return std::nullopt;
        }
        const Solution& solvedA = solutionA.value();
        const Solution& solvedB = solutionB.value();
        result.gainsA.reserve(tiles.size());
        result.gainsB.reserve(tiles.size());
        for (int tileIndex = 0; tileIndex < tileCount; ++tileIndex) {
            result.gainsA.push_back(std::exp(solvedA.logGains[tileIndex]));
            result.gainsB.push_back(std::exp(solvedB.logGains[tileIndex]));
        }
        result.fieldStrength = solvedB.fieldStrength;
        std::vector<bool> isLinked(tileCount, false);
        for (const auto& samples : pairSamples) isLinked[samples.tileIndexA] = isLinked[samples.tileIndexB] = true;
        for (int tileIndex = 0; tileIndex < tileCount; ++tileIndex)
            if (!isLinked[tileIndex]) result.isolatedTiles.push_back(tileIndex);
        result.disconnectedComponents = findDisconnectedComponents(pairSamples, tileCount);

        // 3. Bilan avant / A / B (optionnel : évite 6× warpAffine + GaussianBlur 51×51 dans le step pipeline)
        if (computeQualityReports) {
            AlgorithmClass::computeResiduals(pairSamples, {}, result.before);
            AlgorithmClass::computeResiduals(pairSamples, solvedA, result.afterA);
            AlgorithmClass::computeResiduals(pairSamples, solvedB, result.afterB);
            AlgorithmClass::measureOverlaps(tiles, pairs, {}, result.before);
            AlgorithmClass::measureOverlaps(tiles, pairs, solvedA, result.afterA);
            AlgorithmClass::measureOverlaps(tiles, pairs, solvedB, result.afterB);
        }
        return result;
    }

    cv::Mat BrightnessEqualizerClass::correctTile(const cv::Mat& tile, const EqualizationResult& result, int tileIndex,
                                                  CorrectionMethod method) {
        return OutputClass::correctTile(tile, result.getGain(tileIndex, method), result.getFieldStrength(method));
    }

    std::vector<NeighbourPair> BrightnessEqualizerClass::buildPairsFromPositions(
        const std::vector<cv::Point2d>& positions, const std::vector<std::pair<int, int>>& neighbours) {
        std::vector<NeighbourPair> pairs;
        pairs.reserve(neighbours.size());
        for (const auto& [tileIndexA, tileIndexB] : neighbours)
            pairs.push_back({tileIndexA, tileIndexB, positions.at(tileIndexB) - positions.at(tileIndexA)});
        return pairs;
    }

}
