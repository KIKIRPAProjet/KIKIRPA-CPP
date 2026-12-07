// src/backend/algorithms/stitching/positioning/position_solver.cpp
#include "algorithms/stitching/positioning/position_solver.h"

#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace PositioningNs {

    namespace {

        // Arrêt de l'IRLS : plus aucune position ne bouge de plus de ce déplacement entre deux résolutions, en pixels.
        constexpr double CONVERGENCE_PIXELS = 1e-6;

        // Graphe des mesures : une tuile par sommet, une mesure par arête. isKept dit quelles mesures servent encore.
        struct MeasurementGraph {
            const std::vector<RelativeTilePosition>& offsets;
            std::vector<std::vector<std::size_t>> offsetsByTile;   // indices des mesures touchant chaque tuile
            std::vector<bool> isKept;
        };

        void validateOffsets(std::size_t tileCount, const std::vector<RelativeTilePosition>& offsets) {
            if (tileCount > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
                offsets.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
                throw std::invalid_argument("position solver: too many tiles or constraints");
            for (const auto& offset : offsets) {
                if (offset.tileIndexA >= tileCount || offset.tileIndexB >= tileCount || offset.tileIndexA == offset.tileIndexB)
                    throw std::invalid_argument("position solver: invalid tile indices");
                if (!std::isfinite(offset.translation.x) || !std::isfinite(offset.translation.y))
                    throw std::invalid_argument("position solver: non-finite measurement");
                if (!std::isfinite(offset.weight) || offset.weight <= 0.0)
                    throw std::invalid_argument("position solver: weights must be finite and positive");
            }
        }

        void validateSettings(const RobustSolverSettings& settings) {
            if (settings.huberIterations < 0)
                throw std::invalid_argument("position solver: huberIterations must be zero or positive");
            if (!std::isfinite(settings.huberThresholdPixels) || settings.huberThresholdPixels <= 0.0)
                throw std::invalid_argument("position solver: huberThresholdPixels must be finite and positive");
            if (!std::isfinite(settings.rejectionThresholdPixels) || settings.rejectionThresholdPixels <= 0.0)
                throw std::invalid_argument("position solver: rejectionThresholdPixels must be finite and positive");
        }

        MeasurementGraph buildGraph(std::size_t tileCount, const std::vector<RelativeTilePosition>& offsets) {
            MeasurementGraph graph{offsets, std::vector<std::vector<std::size_t>>(tileCount), std::vector<bool>(offsets.size(), true)};
            for (std::size_t offsetIndex = 0; offsetIndex < offsets.size(); ++offsetIndex) {
                graph.offsetsByTile[offsets[offsetIndex].tileIndexA].push_back(offsetIndex);
                graph.offsetsByTile[offsets[offsetIndex].tileIndexB].push_back(offsetIndex);
            }
            return graph;
        }

        // Parcours depuis startIndex par les mesures gardées. isVisited (tuiles déjà atteintes, par ce parcours ou un
        // précédent) est complété en place ; visit(tuile) est appelé pour chaque tuile atteinte, startIndex compris, et
        // arrête le parcours en renvoyant true.
        template <typename Visitor>
        void traverse(const MeasurementGraph& graph, std::size_t startIndex, std::vector<bool>& isVisited, Visitor visit) {
            std::vector<std::size_t> pending{startIndex};
            isVisited[startIndex] = true;
            while (!pending.empty()) {
                const std::size_t tileIndex = pending.back();
                pending.pop_back();
                if (visit(tileIndex)) return;
                for (const std::size_t offsetIndex : graph.offsetsByTile[tileIndex]) {
                    const RelativeTilePosition& offset = graph.offsets[offsetIndex];
                    const std::size_t neighbourIndex = offset.tileIndexA == tileIndex ? offset.tileIndexB : offset.tileIndexA;
                    if (!graph.isKept[offsetIndex] || isVisited[neighbourIndex]) continue;
                    isVisited[neighbourIndex] = true;
                    pending.push_back(neighbourIndex);
                }
            }
        }

        // Composante 0 = celle de la référence ; les suivantes dans l'ordre de leur plus petit indice de tuile, qui en
        // devient l'ancre (placée en (0, 0)).
        std::vector<std::size_t> labelComponents(const MeasurementGraph& graph, std::size_t referenceIndex, std::vector<bool>& isAnchor) {
            const std::size_t tileCount = graph.offsetsByTile.size();
            std::vector<std::size_t> components(tileCount, 0);
            std::vector<bool> isVisited(tileCount, false);
            isAnchor.assign(tileCount, false);
            std::size_t componentCount = 0;
            const auto labelFrom = [&](std::size_t startIndex) {
                isAnchor[startIndex] = true;
                traverse(graph, startIndex, isVisited, [&](std::size_t tileIndex) {
                    components[tileIndex] = componentCount;
                    return false;
                });
                ++componentCount;
            };
            labelFrom(referenceIndex);
            for (std::size_t tileIndex = 0; tileIndex < tileCount; ++tileIndex)
                if (!isVisited[tileIndex]) labelFrom(tileIndex);
            return components;
        }

        // Vrai si les deux tuiles de la mesure restent reliées sans elle (ni les mesures déjà retirées).
        bool isRedundant(MeasurementGraph& graph, std::size_t offsetIndex) {
            graph.isKept[offsetIndex] = false;
            std::vector<bool> isVisited(graph.offsetsByTile.size(), false);
            const std::size_t targetIndex = graph.offsets[offsetIndex].tileIndexB;
            bool isReached = false;
            traverse(graph, graph.offsets[offsetIndex].tileIndexA, isVisited, [&](std::size_t tileIndex) {
                isReached = tileIndex == targetIndex;
                return isReached;
            });
            graph.isKept[offsetIndex] = true;
            return isReached;
        }

        // Vrai si l'écart de cette mesure la désigne, elle : elle ne coupe pas sa composante, et aucune autre mesure
        // rejetable ne devient indispensable sans elle. Sinon les deux (deux paires d'une boucle seule, les deux paires
        // d'une tuile de coin, deux mesures d'une même paire) ferment exactement les mêmes boucles : l'écart dit que
        // l'une est fausse, ou que les tuiles ne tiennent pas en simple translation, pas laquelle. Une mesure non
        // rejetable (saisie à la main) fait foi : face à elle, l'autre est désignée.
        bool isIdentifiable(MeasurementGraph& graph, std::size_t offsetIndex) {
            if (!isRedundant(graph, offsetIndex)) return false;
            bool hasTwin = false;
            for (std::size_t otherIndex = 0; otherIndex < graph.offsets.size() && !hasTwin; ++otherIndex) {
                if (otherIndex == offsetIndex || !graph.isKept[otherIndex] || !graph.offsets[otherIndex].isRejectable) continue;
                if (!isRedundant(graph, otherIndex)) continue;   // déjà indispensable avec elle : sans lien avec ses boucles
                graph.isKept[offsetIndex] = false;
                hasTwin = !isRedundant(graph, otherIndex);
                graph.isKept[offsetIndex] = true;
            }
            return !hasTwin;
        }

        // Une inconnue (x, y) par tuile, sauf les ancres de composante, fixées en (0, 0).
        struct Unknowns {
            std::vector<int> variableIndices;   // -1 pour une ancre
            int variableCount = 0;
        };

        Unknowns numberUnknowns(const std::vector<bool>& isAnchor) {
            Unknowns unknowns;
            unknowns.variableIndices.assign(isAnchor.size(), -1);
            for (std::size_t tileIndex = 0; tileIndex < isAnchor.size(); ++tileIndex)
                if (!isAnchor[tileIndex]) unknowns.variableIndices[tileIndex] = unknowns.variableCount++;
            return unknowns;
        }

        // Équations normales AᵀWA · p = AᵀW · t, une colonne de second membre pour x, une pour y.
        struct NormalEquations {
            cv::Mat normalMatrix;
            cv::Mat rightHandSide;
        };

        // Ajoute l'équation positionB − positionA = translation, de poids weight (variable −1 : ancre, fixée à 0).
        void addEquation(NormalEquations& equations, std::pair<int, int> variables, cv::Point2d translation, double weight) {
            const auto [variableA, variableB] = variables;
            if (variableA >= 0) {
                equations.normalMatrix.at<double>(variableA, variableA) += weight;
                equations.rightHandSide.at<double>(variableA, 0) -= weight * translation.x;
                equations.rightHandSide.at<double>(variableA, 1) -= weight * translation.y;
            }
            if (variableB >= 0) {
                equations.normalMatrix.at<double>(variableB, variableB) += weight;
                equations.rightHandSide.at<double>(variableB, 0) += weight * translation.x;
                equations.rightHandSide.at<double>(variableB, 1) += weight * translation.y;
            }
            if (variableA >= 0 && variableB >= 0) {
                equations.normalMatrix.at<double>(variableA, variableB) -= weight;
                equations.normalMatrix.at<double>(variableB, variableA) -= weight;
            }
        }

        // Moindres carrés pondérés par la matrice normale, la même pour x et y (un poids par paire) : symétrique définie
        // positive tant que chaque inconnue est reliée à une ancre, donc résolue par Cholesky. Les composantes sont
        // indépendantes : un seul système suffit.
        std::vector<cv::Point2d> solveWeighted(const MeasurementGraph& graph, const std::vector<double>& weights, const Unknowns& unknowns) {
            std::vector<cv::Point2d> positions(unknowns.variableIndices.size());
            if (unknowns.variableCount == 0) return positions;
            NormalEquations equations{cv::Mat::zeros(unknowns.variableCount, unknowns.variableCount, CV_64F),
                                      cv::Mat::zeros(unknowns.variableCount, 2, CV_64F)};
            for (std::size_t offsetIndex = 0; offsetIndex < graph.offsets.size(); ++offsetIndex) {
                if (!graph.isKept[offsetIndex]) continue;
                const RelativeTilePosition& offset = graph.offsets[offsetIndex];
                addEquation(equations, {unknowns.variableIndices[offset.tileIndexA], unknowns.variableIndices[offset.tileIndexB]},
                            offset.translation, weights[offsetIndex]);
            }
            cv::Mat values;
            if (!cv::solve(equations.normalMatrix, equations.rightHandSide, values, cv::DECOMP_CHOLESKY) || !cv::checkRange(values))
                throw std::runtime_error("position solver: least-squares solution failed");
            for (std::size_t tileIndex = 0; tileIndex < positions.size(); ++tileIndex) {
                const int variableIndex = unknowns.variableIndices[tileIndex];
                if (variableIndex >= 0) positions[tileIndex] = {values.at<double>(variableIndex, 0), values.at<double>(variableIndex, 1)};
            }
            return positions;
        }

        double residualNorm(const RelativeTilePosition& offset, const std::vector<cv::Point2d>& positions) {
            const cv::Point2d residual = offset.translation - (positions[offset.tileIndexB] - positions[offset.tileIndexA]);
            return std::hypot(residual.x, residual.y);
        }

        double largestMove(const std::vector<cv::Point2d>& before, const std::vector<cv::Point2d>& after) {
            double move = 0.0;
            for (std::size_t tileIndex = 0; tileIndex < before.size(); ++tileIndex)
                move = std::max(move, std::hypot(after[tileIndex].x - before[tileIndex].x, after[tileIndex].y - before[tileIndex].y));
            return move;
        }

        // IRLS de Huber : poids de la paire × min(1, seuil / résidu), recalculé après chaque résolution. Une paire
        // aberrante perd son influence au lieu d'être répartie sur toute la mosaïque. Une paire non rejetable (saisie à
        // la main) garde son poids : c'est elle qui fait foi.
        std::vector<cv::Point2d> solveRobust(const MeasurementGraph& graph, const Unknowns& unknowns, const RobustSolverSettings& settings) {
            std::vector<double> weights(graph.offsets.size());
            for (std::size_t offsetIndex = 0; offsetIndex < graph.offsets.size(); ++offsetIndex) weights[offsetIndex] = graph.offsets[offsetIndex].weight;
            std::vector<cv::Point2d> positions = solveWeighted(graph, weights, unknowns);
            for (int iteration = 0; iteration < settings.huberIterations; ++iteration) {
                for (std::size_t offsetIndex = 0; offsetIndex < graph.offsets.size(); ++offsetIndex) {
                    const double residual = residualNorm(graph.offsets[offsetIndex], positions);
                    const bool isDownweighted = graph.offsets[offsetIndex].isRejectable && residual > settings.huberThresholdPixels;
                    const double huberFactor = isDownweighted ? settings.huberThresholdPixels / residual : 1.0;
                    weights[offsetIndex] = graph.offsets[offsetIndex].weight * huberFactor;
                }
                std::vector<cv::Point2d> reweighted = solveWeighted(graph, weights, unknowns);
                const double move = largestMove(positions, reweighted);
                positions = std::move(reweighted);
                if (move < CONVERGENCE_PIXELS) break;
            }
            return positions;
        }

        // Paires gardées et rejetables dont le résidu dépasse le seuil, de la plus forte à la plus faible (à égalité,
        // ordre d'entrée).
        std::vector<std::size_t> findRejectionCandidates(const MeasurementGraph& graph, const std::vector<cv::Point2d>& positions,
                                                         double thresholdPixels) {
            std::vector<std::size_t> candidates;
            std::vector<double> residuals(graph.offsets.size(), 0.0);
            for (std::size_t offsetIndex = 0; offsetIndex < graph.offsets.size(); ++offsetIndex) {
                if (!graph.isKept[offsetIndex] || !graph.offsets[offsetIndex].isRejectable) continue;
                residuals[offsetIndex] = residualNorm(graph.offsets[offsetIndex], positions);
                if (residuals[offsetIndex] > thresholdPixels) candidates.push_back(offsetIndex);
            }
            std::stable_sort(candidates.begin(), candidates.end(),
                             [&residuals](std::size_t first, std::size_t second) { return residuals[first] > residuals[second]; });
            return candidates;
        }

        // Retire une seule paire, la première candidate que son écart désigne (isIdentifiable) : les résidus des autres
        // changent sans elle, ils sont recalculés avant d'en choisir une autre. Faux si aucune ne peut l'être.
        bool rejectWorstCandidate(MeasurementGraph& graph, const std::vector<std::size_t>& candidates, std::vector<bool>& rejected) {
            for (const std::size_t offsetIndex : candidates) {
                if (!isIdentifiable(graph, offsetIndex)) continue;
                graph.isKept[offsetIndex] = false;
                rejected[offsetIndex] = true;
                return true;
            }
            return false;
        }

        // Voisines de grille appartenant à une autre composante, vues depuis chaque composante : (tuile dedans, tuile
        // dehors). isPlaced : composantes déjà ramenées dans le repère commun.
        struct GridPlacement {
            PositionSolution& solution;
            const std::vector<cv::Point2d>& nominalPositions;
            std::vector<std::vector<std::pair<std::size_t, std::size_t>>> bordersByComponent;
            std::vector<bool> isPlaced;
        };

        GridPlacement prepareGridPlacement(PositionSolution& solution, const std::vector<cv::Point2d>& nominalPositions,
                                           const std::vector<std::pair<std::size_t, std::size_t>>& gridNeighbours) {
            const std::size_t tileCount = solution.positions.size();
            const std::size_t componentCount = *std::max_element(solution.components.begin(), solution.components.end()) + 1;
            if (componentCount > tileCount) throw std::invalid_argument("position solver: invalid component labels");
            GridPlacement placement{solution, nominalPositions, std::vector<std::vector<std::pair<std::size_t, std::size_t>>>(componentCount),
                                    std::vector<bool>(componentCount, false)};
            placement.isPlaced[0] = true;
            for (const auto& [firstIndex, secondIndex] : gridNeighbours) {
                if (firstIndex >= tileCount || secondIndex >= tileCount)
                    throw std::invalid_argument("position solver: invalid grid neighbour index");
                const std::size_t firstComponent = solution.components[firstIndex];
                const std::size_t secondComponent = solution.components[secondIndex];
                if (firstComponent == secondComponent) continue;
                placement.bordersByComponent[firstComponent].emplace_back(firstIndex, secondIndex);
                placement.bordersByComponent[secondComponent].emplace_back(secondIndex, firstIndex);
            }
            return placement;
        }

        void translateComponent(PositionSolution& solution, std::size_t component, cv::Point2d translation) {
            for (std::size_t tileIndex = 0; tileIndex < solution.positions.size(); ++tileIndex)
                if (solution.components[tileIndex] == component) solution.positions[tileIndex] += translation;
        }

        // Place la composante d'après ses voisines de grille déjà placées : chacune prédit la tuile voisine à l'écart
        // nominal, et la composante entière suit la moyenne des prédictions. Faux si aucune voisine n'est placée.
        bool placeFromNeighbours(GridPlacement& placement, std::size_t component) {
            const PositionSolution& solution = placement.solution;
            cv::Point2d translationSum;
            int predictionCount = 0;
            for (const auto& [insideIndex, outsideIndex] : placement.bordersByComponent[component]) {
                if (!placement.isPlaced[solution.components[outsideIndex]]) continue;
                translationSum += solution.positions[outsideIndex] +
                                  (placement.nominalPositions[insideIndex] - placement.nominalPositions[outsideIndex]) -
                                  solution.positions[insideIndex];
                ++predictionCount;
            }
            if (predictionCount == 0) return false;
            translateComponent(placement.solution, component, translationSum / predictionCount);
            placement.isPlaced[component] = true;
            return true;
        }

        // Une composante est placée dès qu'une de ses voisines de grille l'est, jusqu'à ce que plus aucune ne le soit.
        void propagateFromNeighbours(GridPlacement& placement) {
            for (bool hasProgressed = true; hasProgressed;) {
                hasProgressed = false;
                for (std::size_t component = 1; component < placement.isPlaced.size(); ++component)
                    if (!placement.isPlaced[component] && placeFromNeighbours(placement, component)) hasProgressed = true;
            }
        }

        // Sans voisine placée : alignée en moyenne sur la grille nominale, décalée comme la composante de référence.
        void alignOnShiftedGrid(GridPlacement& placement, std::size_t component) {
            const PositionSolution& solution = placement.solution;
            cv::Point2d referenceShift;
            cv::Point2d gridGap;
            int referenceCount = 0;
            int tileInComponentCount = 0;
            for (std::size_t tileIndex = 0; tileIndex < solution.positions.size(); ++tileIndex) {
                const cv::Point2d gap = placement.nominalPositions[tileIndex] - solution.positions[tileIndex];
                if (solution.components[tileIndex] == 0) {
                    referenceShift -= gap;   // position − nominale de la référence
                    ++referenceCount;
                } else if (solution.components[tileIndex] == component) {
                    gridGap += gap;
                    ++tileInComponentCount;
                }
            }
            translateComponent(placement.solution, component,
                               referenceShift / std::max(referenceCount, 1) + gridGap / std::max(tileInComponentCount, 1));
            placement.isPlaced[component] = true;
        }

    }

    PositionSolution solveRelativePositions(std::size_t tileCount, const std::vector<RelativeTilePosition>& offsets,
                                            std::size_t referenceIndex, const RobustSolverSettings& settings) {
        if (tileCount == 0 || referenceIndex >= tileCount)
            throw std::invalid_argument("position solver: invalid reference tile");
        validateOffsets(tileCount, offsets);
        validateSettings(settings);
        MeasurementGraph graph = buildGraph(tileCount, offsets);
        std::vector<bool> isAnchor;
        PositionSolution solution;
        solution.components = labelComponents(graph, referenceIndex, isAnchor);
        solution.connected.resize(tileCount);
        for (std::size_t tileIndex = 0; tileIndex < tileCount; ++tileIndex) solution.connected[tileIndex] = solution.components[tileIndex] == 0;
        const Unknowns unknowns = numberUnknowns(isAnchor);

        // Chaque tour retire une paire, ou s'arrête : au plus offsets.size() tours. Une paire seule à relier
        // deux parties a un résidu nul ; une paire que son écart ne désigne pas seule (boucle unique, tuile de coin,
        // deux mesures contradictoires seules à relier une tuile) est gardée : son écart reste réparti.
        solution.rejected.assign(offsets.size(), false);
        do {
            solution.positions = solveRobust(graph, unknowns, settings);
        } while (rejectWorstCandidate(graph, findRejectionCandidates(graph, solution.positions, settings.rejectionThresholdPixels),
                                      solution.rejected));
        return solution;
    }

    void placeComponentsOnGrid(PositionSolution& solution, const std::vector<cv::Point2d>& nominalPositions,
                               const std::vector<std::pair<std::size_t, std::size_t>>& gridNeighbours) {
        const std::size_t tileCount = solution.positions.size();
        if (solution.components.size() != tileCount || nominalPositions.size() != tileCount)
            throw std::invalid_argument("position solver: one nominal position and one component per tile are required");
        if (tileCount == 0) return;
        GridPlacement placement = prepareGridPlacement(solution, nominalPositions, gridNeighbours);
        const std::size_t componentCount = placement.isPlaced.size();
        // Propagation depuis la référence. Une composante restée sans voisine placée est alignée sur la grille, puis la
        // propagation reprend depuis elle avant d'aligner la suivante : une voisine de grille fraîchement placée prime.
        propagateFromNeighbours(placement);
        for (std::size_t component = 1; component < componentCount; ++component) {
            if (placement.isPlaced[component]) continue;
            alignOnShiftedGrid(placement, component);
            propagateFromNeighbours(placement);
        }
    }

}
