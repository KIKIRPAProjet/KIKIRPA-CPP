// src/backend/steps/sift_step.cpp
#include "steps/sift_step.h"

#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "algorithms/stitching/sift/sift_matcher.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "steps/matching_step_utils.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <cmath>
#include <exception>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace StepsNs {

    namespace {

        constexpr int MINIMUM_SIFT_MATCH_COUNT = 4;
        constexpr const char* SIFT_MATCH_FAILURE_MESSAGE = "SIFT found fewer than four correspondences";

    }

    void to_json(nlohmann::json& json, const SiftOutput& output) {
        json = serializeOutput(output.key, output.value, output.type);
    }

    SiftStepClass::SiftStepClass(const SiftInput& input) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "sift";
        stepConfig.parameters = {{"float", "overlap", input.overlap}, {"int", "maxFeatures", input.maxFeatures},
                                 {"float", "loweRatio", input.loweRatio}, {"float", "contrastThreshold", input.contrastThreshold},
                                 {"float", "claheClipLimit", input.claheClipLimit}, {"int", "minMatches", input.minMatches},
                                 {"float", "verticalOverlap", input.verticalOverlap}, {"float", "railMargin", input.railMargin}};
        stepConfig.inputs = {{"Tiles", "tiles"}};
        stepConfig.outputs = {{output.type, output.key}};
        configJson = stepConfig;
    }

    SiftInput SiftStepClass::readInput() const {
        SiftInput input;
        // La structure, les noms et les types sont contrôlés par StepClass::importConfig().
        const auto readCount = [this](const char* name) {
            const auto value = getParameter(name);
            if (value < MINIMUM_SIFT_MATCH_COUNT || value > std::numeric_limits<int>::max())
                throw std::invalid_argument(std::string(name) + " must be in [4, INT_MAX]");
            return value.get<int>();
        };
        input.maxFeatures = readCount("maxFeatures");
        input.minMatches = readCount("minMatches");
        input.overlap = getParameter("overlap").get<float>();
        input.verticalOverlap = getParameter("verticalOverlap").get<float>();
        input.railMargin = getParameter("railMargin").get<double>();
        input.loweRatio = getParameter("loweRatio").get<float>();
        input.contrastThreshold = getParameter("contrastThreshold").get<double>();
        input.claheClipLimit = getParameter("claheClipLimit").get<double>();
        const std::string overlapError = checkOverlaps(input.overlap, input.verticalOverlap);
        if (!overlapError.empty()) throw std::invalid_argument(overlapError);
        if (!std::isfinite(input.railMargin) || input.railMargin < 0.0)
            throw std::invalid_argument("railMargin must be finite and nonnegative");
        if (!std::isfinite(input.loweRatio) || !(input.loweRatio > 0.f && input.loweRatio < 1.f))
            throw std::invalid_argument("loweRatio must be in (0, 1)");
        if (!std::isfinite(input.contrastThreshold) || input.contrastThreshold <= 0.0)
            throw std::invalid_argument("contrastThreshold must be finite and positive");
        if (!std::isfinite(input.claheClipLimit) || input.claheClipLimit < 0.0)
            throw std::invalid_argument("claheClipLimit must be finite and nonnegative");
        if (input.minMatches > input.maxFeatures)
            throw std::invalid_argument("minMatches cannot exceed maxFeatures");
        return input;
    }

    bool SiftStepClass::execute() {
        output = {};
        result = {{"pairs", 0}, {"removedMatches", 0}, {"failures", nlohmann::json::array()}};
        try {
            if (!dataStore) throw std::runtime_error("DataStore is not attached");
            dataStore->replace(output.key, std::vector<DataNs::PairMatches>{});
            const auto input = readInput();
            const auto pairs = collectPairs(dataStore->get<DataNs::TileList>("tiles"));
            // L'API de l'algorithme conserve ses paramètres internes en snake_case.
            SiftNs::SiftMatcherClass matcher(nlohmann::json{{"max_features", input.maxFeatures}, {"lowe_ratio", input.loweRatio},
                                                         {"contrast_threshold", input.contrastThreshold},
                                                         {"clahe_clip_limit", input.claheClipLimit}});
            PhaseCorrelationNs::Parameters firstPassParameters;
            firstPassParameters.railMargin = input.railMargin;
            OverlapEstimationNs::OverlapEstimatorClass estimator(firstPassParameters);
            const PairMatchingConfig config{input.overlap, input.verticalOverlap, input.minMatches, SIFT_MATCH_FAILURE_MESSAGE};
            const PairMatchingContext context{config, matcher, estimator, findOverlapEstimates(*dataStore)};
            measurePairs(pairs, context, output.value, result);
            result["pairs"] = output.value.size();
            if (output.value.empty()) {
                result["error"] = "no pair could be measured";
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
