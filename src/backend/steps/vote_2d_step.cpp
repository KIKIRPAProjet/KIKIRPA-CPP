// src/backend/steps/vote_2d_step.cpp
#include "steps/vote_2d_step.h"

#include "algorithms/rejection/vote_2d/vote_rejector.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/step/data_store.h"
#include "steps/matching_step_utils.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/types.hpp>

#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace StepsNs {

    using Json = nlohmann::json;

    namespace {

        constexpr int MINIMUM_POINT_COUNT = 2;

        using TileMaxDimMap = std::unordered_map<int, int>;

        struct EffectiveThresholds {
            double seuil;
            double cellSize;
        };

        struct FilterContext {
            const Vote2DInput& input;
            const TileMaxDimMap& tileMaxDims;
            const DataNs::OverlapEstimates* overlapEstimates = nullptr;   // sortie de overlap-estimation, si présente
        };

        TileMaxDimMap buildTileMaxDimMap(const StepNs::DataStoreClass& dataStore) {
            TileMaxDimMap maxDims;
            if (!dataStore.has("tiles")) return maxDims;
            const auto& tiles = dataStore.get<DataNs::TileList>("tiles");
            for (const auto& tile : tiles) {
                if (!tile) continue;
                const DataNs::Level& fullLevel = tile->getLevel(0);
                maxDims[tile->getId()] = std::max(fullLevel.width, fullLevel.height);
            }
            return maxDims;
        }

        int pairMaxTileDimension(const DataNs::PairMatches& pair, const TileMaxDimMap& tileMaxDims) {
            int maxDim = 0;
            if (const auto itA = tileMaxDims.find(pair.tileIdA); itA != tileMaxDims.end()) {
                maxDim = std::max(maxDim, itA->second);
            }
            if (const auto itB = tileMaxDims.find(pair.tileIdB); itB != tileMaxDims.end()) {
                maxDim = std::max(maxDim, itB->second);
            }
            return maxDim;
        }

        EffectiveThresholds resolvePairThresholds(const DataNs::PairMatches& pair,
                                                  const Vote2DInput& input,
                                                  const TileMaxDimMap& tileMaxDims) {
            const double floorSeuil = static_cast<double>(Vote2DInput::AUTO_SEUIL_FLOOR);
            const double floorCase = static_cast<double>(Vote2DInput::AUTO_CASE_FLOOR);
            double effectiveSeuil = static_cast<double>(input.seuil);
            if (input.seuil == 0.f) {
                const int maxDim = pairMaxTileDimension(pair, tileMaxDims);
                effectiveSeuil = maxDim > 0
                    ? std::max(floorSeuil, std::round(Vote2DInput::TILE_SEUIL_RATIO * static_cast<double>(maxDim)))
                    : floorSeuil;
            }
            double effectiveCase = static_cast<double>(input.cellSize);
            if (input.cellSize == 0.f) {
                effectiveCase = effectiveSeuil <= floorSeuil
                    ? floorCase
                    : std::max(floorCase, std::round(effectiveSeuil / Vote2DInput::AUTO_CASE_DIVISOR));
            }
            return {effectiveSeuil, effectiveCase};
        }

        // Vrai si la translation retenue reste à moins de overlapMargin px de celle de overlap-estimation (même convention :
        // position de B dans le repère de A, en pleine résolution), ou s'il n'y a rien à comparer.
        bool agreesWithOverlapEstimate(const DataNs::PairMatches& pair, const FilterContext& context) {
            if (context.input.overlapMargin <= 0.f) return true;
            const std::optional<cv::Point2d> estimated = findEstimatedTranslation(context.overlapEstimates, pair.tileIdA, pair.tileIdB);
            if (!estimated) return true;
            const double deltaX = static_cast<double>(pair.featureMatches.translationX) - estimated->x;
            const double deltaY = static_cast<double>(pair.featureMatches.translationY) - estimated->y;
            return std::hypot(deltaX, deltaY) <= static_cast<double>(context.input.overlapMargin);
        }

        //filtre les paires de correspondances par Vote2D
        void filterPairs(const std::vector<DataNs::PairMatches>& pairs,
                         const FilterContext& context,
                         std::vector<DataNs::PairMatches>& keptPairs,
                         Json& failures) {
            for (const DataNs::PairMatches& pair : pairs) {
                const EffectiveThresholds thresholds = resolvePairThresholds(pair, context.input, context.tileMaxDims);
                RejectionNs::VoteRejectorClass rejector(Json{{"seuil", thresholds.seuil},
                                                             {"case", thresholds.cellSize},
                                                             {"minMatches", context.input.minMatches},
                                                             {"minInliers", context.input.minInliers},
                                                             {"maxSecondPeakRatio", context.input.maxSecondPeakRatio}});
                DataNs::PairMatches filteredPair = pair;
                DataNs::Alignment alignment;
                const auto& scores = filteredPair.featureMatches.confidenceScores;
                const bool hasValidScores = scores.empty() || scores.size() == filteredPair.featureMatches.pointsInA.size();

                //Si les correspondances sont suffisantes et que le filtrage est réussi, on garde la paire, sinon on l'ajoute aux échecs.
                if (!hasValidScores || !rejector.filterPairMatches(filteredPair, alignment)) {
                    const std::string reason = hasValidScores && !rejector.getFailureReason().empty()
                                                   ? rejector.getFailureReason()
                                                   : "insufficient valid correspondences or inliers";
                    failures.push_back({{"idA", pair.tileIdA}, {"idB", pair.tileIdB}, {"reason", reason}});
                    continue;
                }
                if (!agreesWithOverlapEstimate(filteredPair, context)) {
                    failures.push_back({{"idA", pair.tileIdA}, {"idB", pair.tileIdB}, {"reason", "translation diverges from overlap-estimation"}});
                    continue;
                }
                keptPairs.push_back(std::move(filteredPair));
            }
        }

    }

    // Configuration par défaut : nom du step, paramètres avec leurs valeurs par défaut, entrées et sorties.
    Vote2DStepClass::Vote2DStepClass(const Vote2DInput& input) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "vote-2d";
        stepConfig.parameters = {{"float", "seuil", input.seuil},
                                 {"float", "case", input.cellSize},
                                 {"int", "minMatches", input.minMatches},
                                 {"int", "minInliers", input.minInliers},
                                 {"float", "maxSecondPeakRatio", input.maxSecondPeakRatio},
                                 {"float", "overlapMargin", input.overlapMargin}};
        stepConfig.inputs = {{"PairMatches", "matches"}};
        stepConfig.outputs = {{output.type, output.key}};
        configJson = stepConfig;
    }
    //Extraction des paramètres du JSON pour le step avec vérification de leur validité.
    Vote2DInput Vote2DStepClass::readInput() const {
        Vote2DInput input;
        const auto readCount = [this](const char* name) {
            const auto value = getParameter(name);
            if (value < MINIMUM_POINT_COUNT || value > std::numeric_limits<int>::max())
                throw std::invalid_argument(std::string("vote-2d: ") + name + " must be at least 2");
            return value.get<int>();
        };
        input.seuil = getParameter("seuil").get<float>();
        input.cellSize = getParameter("case").get<float>();
        input.minMatches = readCount("minMatches");
        input.minInliers = readCount("minInliers");
        input.maxSecondPeakRatio = getParameter("maxSecondPeakRatio").get<float>();
        input.overlapMargin = getParameter("overlapMargin").get<float>();
        if (!std::isfinite(input.seuil) || input.seuil < 0.f)
            throw std::invalid_argument("vote-2d: seuil must be finite and non-negative");
        if (!std::isfinite(input.cellSize) || input.cellSize < 0.f)
            throw std::invalid_argument("vote-2d: case must be finite and non-negative");
        if (!std::isfinite(input.maxSecondPeakRatio) || input.maxSecondPeakRatio <= 0.f || input.maxSecondPeakRatio > 1.f)
            throw std::invalid_argument("vote-2d: maxSecondPeakRatio must be in ]0, 1]");
        if (!std::isfinite(input.overlapMargin) || input.overlapMargin < 0.f)
            throw std::invalid_argument("vote-2d: overlapMargin must be finite and non-negative");
        return input;
    }

    bool Vote2DStepClass::execute() {
        output.value.clear();
        result = {{"pairs", 0}, {"kept", 0}, {"removed", 0}, {"failures", Json::array()}, {"error", ""}};
        try {
            if (!dataStore) throw std::invalid_argument("vote-2d: DataStore is not attached");
            const Vote2DInput input = readInput();
            const auto& pairs = dataStore->get<std::vector<DataNs::PairMatches>>("matches");
            const TileMaxDimMap tileMaxDims = buildTileMaxDimMap(*dataStore);
            const FilterContext context{input, tileMaxDims, findOverlapEstimates(*dataStore)};
            filterPairs(pairs, context, output.value, result["failures"]);
            result["pairs"] = output.value.size();
            result["kept"] = output.value.size();
            result["removed"] = pairs.size() - output.value.size();

            // En dernier : `pairs` désigne l'ancienne donnée, qui n'existe plus après replace.
            // Même si aucune paire n'est retenue, on publie la liste vide pour que manual-matches puisse prendre le relais.
            dataStore->replace(output.key, output.value);
            return true;
        } catch (const std::exception& exception) {
            output.value.clear();
            result["error"] = exception.what();
            return false;
        }
    }

}
