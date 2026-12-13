// src/backend/steps/absolute_pos_step.cpp
#include "steps/absolute_pos_step.h"

#include "algorithms/stitching/positioning/position_solver.h"
#include "core/checkpoint/checkpoint.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/pair_residual.h"
#include "core/data/tile.h"
#include "core/step/data_store.h"
#include "steps/matching_step_utils.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/types.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace StepsNs {

    using Json = nlohmann::json;

    namespace {

        // Au-delà, une IRLS qui n'a pas convergé ne gagnerait plus rien : la limite protège d'une valeur absurde.
        constexpr int MAXIMUM_HUBER_ITERATIONS = 100;
        // Nombre de points à partir duquel une paire a tout son poids : en dessous, peu de points la rendent moins sûre.
        // Au-delà, les points d'une même paire ne sont pas des mesures indépendantes (un motif répété en donne beaucoup
        // de faux) : le poids ne grandit plus avec leur nombre.
        constexpr double POINT_COUNT_FOR_FULL_WEIGHT = 16.0;
        // Poids plancher : une paire de confiance nulle compte à peine, sans rendre le système singulier.
        constexpr double MINIMUM_PAIR_WEIGHT = 0.01;
        // Une paire saisie à la main pèse ce multiple du plus fort poids automatique (proposé dans #326).
        constexpr double MANUAL_PAIR_WEIGHT_FACTOR = 10.0;

        struct TileIndex {
            std::map<int, std::size_t> indexById;
            std::vector<int> ids;   // ids[indice] = TileClass::getId()
        };

        TileIndex indexTiles(const DataNs::TileList& tiles) {
            if (tiles.empty()) throw std::invalid_argument("absolute-pos: no tiles");
            TileIndex index;
            for (const auto& tile : tiles) {
                if (!tile) throw std::invalid_argument("absolute-pos: null tile");
                if (!index.indexById.emplace(tile->getId(), index.ids.size()).second)
                    throw std::invalid_argument("absolute-pos: duplicate tile id");
                index.ids.push_back(tile->getId());   // pour retrouver l'id d'une tuile à partir de son indice
            }
            return index;
        }

        // Poids d'une paire automatique qui a des points : confiance moyenne de ses points (scores entre 0 et 1 des
        // matchers) × √(min(1, points / POINT_COUNT_FOR_FULL_WEIGHT)) × confiance de la paire (PairMatches::confidence,
        // posée par vote-2d : part d'inliers × (1 − second pic / premier pic), #325 ; 1 si aucun step ne l'a calculée).
        // Une paire sans point est traitée par assignPairWeights.
        double computePointWeight(const DataNs::PairMatches& pair) {
            const DataNs::Matches& matches = pair.featureMatches;
            const std::size_t pointCount = matches.pointsInA.size();
            double meanConfidence = 1.0;   // scores absents ou incohérents : seule la quantité de points compte
            if (matches.confidenceScores.size() == pointCount) {
                double confidenceSum = 0.0;
                for (const float score : matches.confidenceScores)
                    if (std::isfinite(score)) confidenceSum += std::clamp(static_cast<double>(score), 0.0, 1.0);
                meanConfidence = confidenceSum / static_cast<double>(pointCount);
            }
            const double countFactor = std::sqrt(std::min(1.0, static_cast<double>(pointCount) / POINT_COUNT_FOR_FULL_WEIGHT));
            const double pairConfidence = std::isfinite(pair.confidence) ? std::clamp(static_cast<double>(pair.confidence), 0.0, 1.0) : 1.0;
            return std::max(MINIMUM_PAIR_WEIGHT, meanConfidence * countFactor * pairConfidence);
        }

        double computeMedian(std::vector<double> values) {
            const std::size_t middle = values.size() / 2;
            std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(middle), values.end());
            if (values.size() % 2 == 1) return values[middle];
            const double lower = *std::max_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(middle));
            return (lower + values[middle]) / 2;
        }

        // Poids de chaque mesure, en deux temps, car certains dépendent des autres paires :
        // - paire automatique avec points : computePointWeight ;
        // - paire automatique sans point (corrélation de phase dont aucun point de contrôle n'a passé la NCC : la moins
        //   vérifiable) : poids médian des paires automatiques qui ont des points, 1 s'il n'y en a aucune ;
        // - paire manuelle : MANUAL_PAIR_WEIGHT_FACTOR × le plus fort poids automatique, sans facteur de nombre de points
        //   (l'opérateur en saisit souvent un seul), et jamais retirée (isRejectable = false).
        void assignPairWeights(std::vector<PositioningNs::RelativeTilePosition>& offsets,
                               const std::vector<const DataNs::PairMatches*>& sourcePairs) {
            std::vector<double> pointWeights;
            for (std::size_t offsetIndex = 0; offsetIndex < offsets.size(); ++offsetIndex) {
                const DataNs::PairMatches& pair = *sourcePairs[offsetIndex];
                if (pair.source == DataNs::MatchSource::Automatic && !pair.featureMatches.pointsInA.empty()) {
                    offsets[offsetIndex].weight = computePointWeight(pair);
                    pointWeights.push_back(offsets[offsetIndex].weight);
                }
            }
            const double medianWeight = pointWeights.empty() ? 1.0 : computeMedian(pointWeights);
            const double largestWeight = pointWeights.empty() ? 1.0 : *std::max_element(pointWeights.begin(), pointWeights.end());
            for (std::size_t offsetIndex = 0; offsetIndex < offsets.size(); ++offsetIndex) {
                const DataNs::PairMatches& pair = *sourcePairs[offsetIndex];
                if (pair.source == DataNs::MatchSource::Manual) {
                    offsets[offsetIndex].weight = MANUAL_PAIR_WEIGHT_FACTOR * largestWeight;
                    offsets[offsetIndex].isRejectable = false;
                } else if (pair.featureMatches.pointsInA.empty()) {
                    offsets[offsetIndex].weight = medianWeight;
                }
            }
        }

        // Mesures valides, et la paire d'où vient chacune (sourcePairs[i] pour offsets[i]) ; les autres vont dans failures.
        std::vector<PositioningNs::RelativeTilePosition> collectOffsets(const std::vector<DataNs::PairMatches>& pairs,
                                                                       const TileIndex& index, Json& failures,
                                                                       std::vector<const DataNs::PairMatches*>& sourcePairs) {
            std::vector<PositioningNs::RelativeTilePosition> offsets;
            for (const auto& pair : pairs) {
                auto first = index.indexById.find(pair.tileIdA);
                auto second = index.indexById.find(pair.tileIdB);
                std::string reason;
                if (first == index.indexById.end() || second == index.indexById.end()) reason = "unknown tile id";
                else if (first == second) reason = "a pair must reference two different tiles";
                else if (!std::isfinite(pair.featureMatches.translationX) || !std::isfinite(pair.featureMatches.translationY))
                    reason = "non-finite translation";
                if (!reason.empty()) {
                    failures.push_back({{"idA", pair.tileIdA}, {"idB", pair.tileIdB}, {"reason", reason}});
                    continue;
                }
                offsets.push_back({first->second, second->second,
                                   {pair.featureMatches.translationX, pair.featureMatches.translationY}});
                sourcePairs.push_back(&pair);
            }
            assignPairWeights(offsets, sourcePairs);
            return offsets;
        }

        int readReferenceId(const Json& value) {
            if ((value.is_number_unsigned() && value.get<unsigned long long>() > static_cast<unsigned long long>(std::numeric_limits<int>::max())) ||
                (!value.is_number_unsigned() && (value.get<long long>() < std::numeric_limits<int>::min() || value.get<long long>() > std::numeric_limits<int>::max())))
                throw std::invalid_argument("absolute-pos: referenceTileId is outside the supported integer range");
            return value.get<int>();
        }

        double readPositiveThreshold(const Json& value, const char* name) {
            const double threshold = value.get<double>();
            if (!std::isfinite(threshold) || threshold <= 0.0)
                throw std::invalid_argument(std::string("absolute-pos: ") + name + " must be finite and positive");
            return threshold;
        }

        std::size_t selectReference(const TileIndex& index, int tileId) {
            if (tileId == -1) return index.indexById.begin()->second;
            auto entry = index.indexById.find(tileId);
            if (entry == index.indexById.end()) throw std::invalid_argument("absolute-pos: unknown referenceTileId");
            return entry->second;
        }

        // Position nominale de chaque tuile (dans l'ordre de tiles) : colonne × pas horizontal, ligne × pas vertical,
        // le pas étant la taille de la tuile de référence moins le recouvrement nominal.
        std::vector<cv::Point2d> computeNominalPositions(const DataNs::TileList& tiles, std::size_t referenceIndex,
                                                         const AbsolutePosInput& input) {
            const DataNs::Level& referenceSize = tiles[referenceIndex]->getLevel(0);
            const double verticalOverlap = input.verticalOverlap > 0.0 ? input.verticalOverlap : input.overlap;
            const double stepX = referenceSize.width * (1.0 - input.overlap);
            const double stepY = referenceSize.height * (1.0 - verticalOverlap);
            std::vector<cv::Point2d> nominalPositions;
            nominalPositions.reserve(tiles.size());
            for (const auto& tile : tiles) nominalPositions.emplace_back(tile->getGridColumn() * stepX, tile->getGridRow() * stepY);
            return nominalPositions;
        }

        // Voisines de grille (droite et dessous) d'après la case de chaque tuile, en indices de tiles.
        std::vector<std::pair<std::size_t, std::size_t>> collectGridNeighbours(const DataNs::TileList& tiles) {
            std::map<std::pair<int, int>, std::size_t> indexByCell;
            for (std::size_t tileIndex = 0; tileIndex < tiles.size(); ++tileIndex)
                indexByCell.emplace(std::make_pair(tiles[tileIndex]->getGridRow(), tiles[tileIndex]->getGridColumn()), tileIndex);
            std::vector<std::pair<std::size_t, std::size_t>> neighbours;
            for (const auto& [cell, tileIndex] : indexByCell) {
                for (const auto& neighbourCell : {std::make_pair(cell.first, cell.second + 1), std::make_pair(cell.first + 1, cell.second)}) {
                    const auto neighbour = indexByCell.find(neighbourCell);
                    if (neighbour != indexByCell.end()) neighbours.emplace_back(tileIndex, neighbour->second);
                }
            }
            return neighbours;
        }

        std::vector<DataNs::TilePositionData> makePositions(const TileIndex& index, const PositioningNs::PositionSolution& solution) {
            std::vector<DataNs::TilePositionData> positions;
            positions.reserve(index.ids.size());
            // Translations seules : la rotation reste à 0 pour les steps suivants.
            for (std::size_t tileIndex = 0; tileIndex < index.ids.size(); ++tileIndex)
                positions.push_back({index.ids[tileIndex], solution.positions[tileIndex], 0.0});
            return positions;
        }

        Json describeIsolatedTiles(const TileIndex& index, const PositioningNs::PositionSolution& solution) {
            Json isolatedTiles = Json::array();
            for (std::size_t tileIndex = 0; tileIndex < index.ids.size(); ++tileIndex)
                if (!solution.connected[tileIndex]) isolatedTiles.push_back(index.ids[tileIndex]);
            return isolatedTiles;
        }

        // Paires manuelles que les autres mesures contredisent de plus de thresholdPixels : gardées (elles font foi), mais
        // à revoir. residuals est dans l'ordre des mesures, comme offsets.
        Json describeManualPairsInConflict(const std::vector<DataNs::PairResidual>& residuals,
                                           const std::vector<PositioningNs::RelativeTilePosition>& offsets, double thresholdPixels) {
            Json conflicts = Json::array();
            for (std::size_t offsetIndex = 0; offsetIndex < residuals.size(); ++offsetIndex)
                if (!offsets[offsetIndex].isRejectable && residuals[offsetIndex].residualNorm > thresholdPixels)
                    conflicts.push_back({{"idA", residuals[offsetIndex].tileIdA}, {"idB", residuals[offsetIndex].tileIdB},
                                         {"residual", residuals[offsetIndex].residualNorm}});
            return conflicts;
        }

        // residuals est dans l'ordre des mesures, comme solution.rejected.
        Json describeRejectedPairs(const std::vector<DataNs::PairResidual>& residuals, const PositioningNs::PositionSolution& solution) {
            Json rejectedPairs = Json::array();
            for (std::size_t offsetIndex = 0; offsetIndex < residuals.size(); ++offsetIndex)
                if (solution.rejected[offsetIndex])
                    rejectedPairs.push_back({{"idA", residuals[offsetIndex].tileIdA}, {"idB", residuals[offsetIndex].tileIdB},
                                             {"residual", residuals[offsetIndex].residualNorm}});
            return rejectedPairs;
        }

        // Écart de chaque paire après ajustement : translation mesurée − (position B − position A) ajustées, en pixels.
        std::vector<DataNs::PairResidual> computeResiduals(const TileIndex& index,
                                                           const std::vector<PositioningNs::RelativeTilePosition>& offsets,
                                                           const PositioningNs::PositionSolution& solution) {
            std::vector<DataNs::PairResidual> residuals;
            residuals.reserve(offsets.size());
            for (const auto& offset : offsets) {
                const cv::Point2d adjusted = solution.positions[offset.tileIndexB] - solution.positions[offset.tileIndexA];
                const cv::Point2d residual = offset.translation - adjusted;
                residuals.push_back({index.ids[offset.tileIndexA], index.ids[offset.tileIndexB], residual,
                                     std::hypot(residual.x, residual.y)});
            }
            return residuals;
        }

        // Checkpoint du type "PairResiduals" : <clé>.json, une entrée par paire { tileIdA, tileIdB, residual: [rx, ry], residualNorm }.
        void savePairResiduals(const StepNs::DataStoreClass& store, const std::string& key, const std::filesystem::path& directory) {
            Json residualsJson = Json::array();
            for (const DataNs::PairResidual& pairResidual : store.get<std::vector<DataNs::PairResidual>>(key))
                residualsJson.push_back({{"tileIdA", pairResidual.tileIdA}, {"tileIdB", pairResidual.tileIdB},
                                         {"residual", Json::array({pairResidual.residual.x, pairResidual.residual.y})},
                                         {"residualNorm", pairResidual.residualNorm}});
            std::ofstream output(directory / (key + ".json"), std::ios::binary | std::ios::trunc);
            output << residualsJson.dump(2);
            output.close();
            if (!output) throw std::runtime_error("absolute-pos checkpoint: cannot write " + key);
        }

        // Relit le fichier écrit par savePairResiduals.
        void loadPairResiduals(StepNs::DataStoreClass& store, const std::string& key, const std::filesystem::path& directory) {
            std::ifstream input(directory / (key + ".json"), std::ios::binary);
            if (!input) throw std::runtime_error("absolute-pos checkpoint: cannot read " + key);
            std::vector<DataNs::PairResidual> residuals;
            for (const Json& residualJson : Json::parse(input))
                residuals.push_back({residualJson.at("tileIdA").get<int>(), residualJson.at("tileIdB").get<int>(),
                                     cv::Point2d(residualJson.at("residual").at(0).get<double>(),
                                                 residualJson.at("residual").at(1).get<double>()),
                                     residualJson.at("residualNorm").get<double>()});
            store.replace(key, std::move(residuals));
        }

    }

    AbsolutePosStepClass::AbsolutePosStepClass(const AbsolutePosInput& input) {
        // Sérialisation de pairResiduals pour les checkpoints, déclarée une seule fois (comme intensity-correction).
        if (!CheckpointNs::CheckpointClass::hasType("PairResiduals"))
            CheckpointNs::CheckpointClass::registerType("PairResiduals", savePairResiduals, loadPairResiduals);
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "absolute-pos";
        stepConfig.parameters = {{"int", "referenceTileId", input.referenceTileId},
                                 {"float", "overlap", input.overlap},
                                 {"float", "verticalOverlap", input.verticalOverlap},
                                 {"int", "huberIterations", input.huberIterations},
                                 {"float", "huberThreshold", input.huberThreshold},
                                 {"float", "rejectionThreshold", input.rejectionThreshold}};
        stepConfig.inputs = {{"Tiles", "tiles"}, {"PairMatches", "matches"}};
        stepConfig.outputs = {{"Positions", "positions"}, {"PairResiduals", "pairResiduals"}};   // pairResiduals : écart par paire
        configJson = stepConfig;
    }

    AbsolutePosInput AbsolutePosStepClass::readInput() const {
        AbsolutePosInput input;
        input.referenceTileId = readReferenceId(getParameter("referenceTileId"));
        // Lus en double : en float, 0,2 donnerait un pas nominal faux de 1e-7 px par colonne.
        input.overlap = getParameter("overlap").get<double>();
        input.verticalOverlap = getParameter("verticalOverlap").get<double>();
        const std::string overlapError = checkOverlaps(static_cast<float>(input.overlap), static_cast<float>(input.verticalOverlap));
        if (!overlapError.empty()) throw std::invalid_argument("absolute-pos: " + overlapError);
        const Json iterations = getParameter("huberIterations");
        if (iterations < 0 || iterations > MAXIMUM_HUBER_ITERATIONS)
            throw std::invalid_argument("absolute-pos: huberIterations must be between 0 and " + std::to_string(MAXIMUM_HUBER_ITERATIONS));
        input.huberIterations = iterations.get<int>();
        input.huberThreshold = readPositiveThreshold(getParameter("huberThreshold"), "huberThreshold");
        input.rejectionThreshold = readPositiveThreshold(getParameter("rejectionThreshold"), "rejectionThreshold");
        return input;
    }

    void AbsolutePosStepClass::computePositions(const AbsolutePosInput& input) {
        const auto& tiles = dataStore->get<DataNs::TileList>("tiles");
        const TileIndex index = indexTiles(tiles);
        const std::size_t referenceIndex = selectReference(index, input.referenceTileId);
        std::vector<const DataNs::PairMatches*> sourcePairs;
        const auto offsets = collectOffsets(dataStore->get<std::vector<DataNs::PairMatches>>("matches"), index, result["failures"], sourcePairs);
        result["pairs"] = offsets.size();
        const PositioningNs::RobustSolverSettings settings{input.huberIterations, input.huberThreshold, input.rejectionThreshold};
        auto solution = PositioningNs::solveRelativePositions(index.ids.size(), offsets, referenceIndex, settings);
        // Une tuile (ou un groupe de tuiles) sans lien avec la référence est posée sur la grille nominale, recalée sur
        // ses voisines déjà placées : le run continue, et l'interface peut proposer une saisie manuelle.
        PositioningNs::placeComponentsOnGrid(solution, computeNominalPositions(tiles, referenceIndex, input), collectGridNeighbours(tiles));
        output.value = makePositions(index, solution);
        output.residuals = computeResiduals(index, offsets, solution);   // écart de chaque paire après ajustement
        result["rejectedPairs"] = describeRejectedPairs(output.residuals, solution);
        result["isolatedTiles"] = describeIsolatedTiles(index, solution);
        result["manualPairsInConflict"] = describeManualPairsInConflict(output.residuals, offsets, input.rejectionThreshold);
    }

    bool AbsolutePosStepClass::execute() {
        output = {};
        result = {{"pairs", 0}, {"positions", 0}, {"failures", Json::array()}, {"rejectedPairs", Json::array()},
                  {"isolatedTiles", Json::array()}, {"manualPairsInConflict", Json::array()}, {"error", ""}};
        try {
            if (!dataStore) throw std::invalid_argument("absolute-pos: DataStore is not attached");
            dataStore->replace(output.key, std::vector<DataNs::TilePositionData>{});
            dataStore->replace(output.residualsKey, std::vector<DataNs::PairResidual>{});   // aucun ancien résidu publié après un échec
            computePositions(readInput());
            dataStore->replace(output.key, output.value);
            dataStore->replace(output.residualsKey, output.residuals);       // publié seulement en cas de succès
            result["positions"] = output.value.size();
            return true;
        } catch (const std::exception& exception) {
            result["error"] = exception.what();
            return false;
        }
    }

}
