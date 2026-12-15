// src/backend/steps/lightglue_step.cpp
#include "steps/lightglue_step.h"

#include "algorithms/stitching/feature_matcher.h"
#include "algorithms/stitching/lightglue/lightglue_matcher.h"
#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "steps/matching_step_utils.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace StepsNs {

    namespace {

        constexpr const char* LIGHTGLUE_MATCH_FAILURE_MESSAGE = "matcher could not find correspondences";

        std::unique_ptr<StitchingNs::FeatureMatcherClass> createMatcher(const nlohmann::json& parameters) {
            return std::make_unique<LightGlueNs::LightGlueMatcherClass>(parameters);
        }

    }

    void to_json(nlohmann::json& json, const LightGlueOutput& output) {
        json = serializeOutput(output.key, output.value, output.type);
    }

    LightGlueStepClass::LightGlueStepClass(const LightGlueInput& input, MatcherFactory matcherFactory)
        : factory(matcherFactory ? std::move(matcherFactory) : MatcherFactory(createMatcher)) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "lightglue";
        stepConfig.parameters = {{"string", "modelPath", input.modelPath}, {"int", "minMatches", input.minMatches},
                                 {"float", "overlap", input.overlap}, {"float", "verticalOverlap", input.verticalOverlap},
                                 {"float", "railMargin", input.railMargin}, {"float", "minConfidence", input.minConfidence}};
        stepConfig.inputs = {{"Tiles", "tiles"}};
        stepConfig.outputs = {{output.type, output.key}};
        configJson = stepConfig;
    }

    LightGlueInput LightGlueStepClass::readInput() const {
        LightGlueInput input;
        input.modelPath = getParameter("modelPath").get<std::string>();
        const auto minimumMatchCount = getParameter("minMatches");
        if (input.modelPath.empty()) throw std::invalid_argument("modelPath must be non-empty");
        if (minimumMatchCount < 1 || minimumMatchCount > std::numeric_limits<int>::max())
            throw std::invalid_argument("minMatches must be a positive integer within int range");
        input.minMatches = minimumMatchCount.get<int>();
        input.overlap = getParameter("overlap").get<float>();
        input.verticalOverlap = getParameter("verticalOverlap").get<float>();
        input.railMargin = getParameter("railMargin").get<double>();
        input.minConfidence = getParameter("minConfidence").get<float>();
        const std::string overlapError = checkOverlaps(input.overlap, input.verticalOverlap);
        if (!overlapError.empty()) throw std::invalid_argument(overlapError);
        if (!std::isfinite(input.railMargin) || input.railMargin < 0.0)
            throw std::invalid_argument("railMargin must be finite and nonnegative");
        if (!std::isfinite(input.minConfidence) || input.minConfidence < 0.f || input.minConfidence > 1.f)
            throw std::invalid_argument("minConfidence must be finite and in [0, 1]");
        return input;
    }

    void LightGlueStepClass::loadMatcher(const std::string& modelPath, float minConfidence, std::size_t maxMatches) {
        if (matcher && loadedModel == modelPath && loadedMinConfidence == minConfidence &&
            loadedMaxMatches == maxMatches) {
            return;
        }
        auto nextMatcher = factory(nlohmann::json{{"model_path", modelPath},
                                                  {"min_confidence", minConfidence},
                                                  {"max_matches", maxMatches}});
        if (!nextMatcher) throw std::runtime_error("matcher factory returned null");
        matcher = std::move(nextMatcher);
        loadedModel = modelPath;
        loadedMinConfidence = minConfidence;
        loadedMaxMatches = maxMatches;
    }

    bool LightGlueStepClass::execute() {
        output = {};
        result = {{"pairs", 0}, {"removedMatches", 0}, {"failures", nlohmann::json::array()}};
        try {
            if (!dataStore) throw std::runtime_error("DataStore is not attached");
            dataStore->replace(output.key, std::vector<DataNs::PairMatches>{});
            const auto input = readInput();
            const auto pairs = collectPairs(dataStore->get<DataNs::TileList>("tiles"));
            const std::size_t maxMatches =
                std::max(LightGlueNs::DEFAULT_MAXIMUM_MATCHES, static_cast<std::size_t>(input.minMatches));
            loadMatcher(input.modelPath, input.minConfidence, maxMatches);
            PhaseCorrelationNs::Parameters firstPassParameters;
            firstPassParameters.railMargin = input.railMargin;
            OverlapEstimationNs::OverlapEstimatorClass estimator(firstPassParameters);
            const PairMatchingConfig config{input.overlap, input.verticalOverlap, input.minMatches,
                                            LIGHTGLUE_MATCH_FAILURE_MESSAGE};
            const PairMatchingContext context{config, *matcher, estimator, findOverlapEstimates(*dataStore)};
            measurePairs(pairs, context, output.value, result);
            result["pairs"] = output.value.size();
            // Aucune paire mesurée : on continue (liste vide) seulement si manual-matches fournit des paires.
            if (output.value.empty() && !allowsEmptyMatches()) {
                result["error"] = NO_PAIR_MEASURED;
                return false;
            }
            dataStore->replace(output.key, output.value);
            return true;
        } catch (const std::exception& exception) {
            output = {};
            result["error"] = exception.what();
            return false;
        }
    }

}
