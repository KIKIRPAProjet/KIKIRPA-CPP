// src/backend/algorithms/stitching/sift/sift_matcher_algorithm.cpp
#include "algorithms/stitching/sift/sift_matcher_algorithm.h"

#include "algorithms/stitching/robust_normalization.h"
#include "core/data/algorithm_types.h"
#include "core/data/artwork_mask.h"

#include <nlohmann/json.hpp>   // IWYU pragma: keep (méthode .value() sur nlohmann::json)
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/features2d.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numeric>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace SiftNs {

    namespace {

        constexpr int DEFAULT_MAX_FEATURES = 500;
        constexpr float DEFAULT_LOWE_RATIO = 0.75f;
        constexpr double DEFAULT_CONTRAST_THRESHOLD = 0.01;
        constexpr double DEFAULT_CLAHE_CLIP_LIMIT = 2.0;

        constexpr int SIFT_OCTAVE_LAYERS = 3;
        constexpr double SIFT_EDGE_THRESHOLD = 10.0;
        constexpr double SIFT_SIGMA = 1.6;
        constexpr int MINIMUM_MATCH_COUNT = 4;

        constexpr int GRID_ROWS = 4;
        constexpr int GRID_COLS = 4;
        constexpr int GRID_CELL_COUNT = GRID_ROWS * GRID_COLS;
        constexpr double HALF_PIXEL = 0.5;
        constexpr float POSITION_QUANTIZE_SCALE = 100.f;

        struct SiftSettings {
            int maxFeatures = DEFAULT_MAX_FEATURES;
            float loweRatio = DEFAULT_LOWE_RATIO;
            double contrastThreshold = DEFAULT_CONTRAST_THRESHOLD;
            double claheClipLimit = DEFAULT_CLAHE_CLIP_LIMIT;
        };

        struct DetectedFeatures {
            std::vector<cv::KeyPoint> keypoints;
            cv::Mat descriptors;
        };

        struct PreparedStrip {
            cv::Mat enhanced8Bit;
            cv::Mat artworkMask;
        };

        SiftSettings parseSettings(const nlohmann::json& parameters) {
            SiftSettings settings;
            settings.maxFeatures = parameters.value("max_features", DEFAULT_MAX_FEATURES);
            settings.loweRatio = parameters.value("lowe_ratio", DEFAULT_LOWE_RATIO);
            settings.contrastThreshold = parameters.value("contrast_threshold", DEFAULT_CONTRAST_THRESHOLD);
            settings.claheClipLimit = parameters.value("clahe_clip_limit", DEFAULT_CLAHE_CLIP_LIMIT);
            if (settings.maxFeatures <= 0 || !std::isfinite(settings.loweRatio) || settings.loweRatio <= 0.f ||
                settings.loweRatio >= 1.f || !std::isfinite(settings.contrastThreshold) ||
                settings.contrastThreshold <= 0.0 || !std::isfinite(settings.claheClipLimit) ||
                settings.claheClipLimit < 0.0) {
                throw std::invalid_argument(
                    "SIFT parameters must have max_features > 0, lowe_ratio between 0 and 1, "
                    "contrast_threshold > 0, and clahe_clip_limit >= 0");
            }
            return settings;
        }

        // Conversion en niveaux de gris en conservant la profondeur d'origine (8 ou 16 bits, canaux RGB/RGBA).
        cv::Mat convertToGrey(const cv::Mat& image) {
            if (image.depth() != CV_8U && image.depth() != CV_16U) {
                throw std::invalid_argument("SIFT expects 8- or 16-bit integer images");
            }
            cv::Mat grey;
            switch (image.channels()) {
                case 1:
                    return image;
                case 3:
                    cv::cvtColor(image, grey, cv::COLOR_RGB2GRAY);
                    return grey;
                case 4:
                    cv::cvtColor(image, grey, cv::COLOR_RGBA2GRAY);
                    return grey;
                default:
                    throw std::invalid_argument("SIFT expects 1-, 3-, or 4-channel images");
            }
        }

        // Normalisation robuste par percentiles [0,5 % ; 99,5 %] hors fond noir, puis CLAHE sur l'image 8 bits.
        PreparedStrip prepareStrip(const cv::Mat& image, double claheClipLimit) {
            PreparedStrip strip;
            strip.artworkMask = DataNs::computeArtworkMask(image);
            const cv::Mat grey = convertToGrey(image);
            const cv::Mat normalized8Bit = StitchingNs::robustTo8Bit(grey, strip.artworkMask);
            if (claheClipLimit > 0.0) {
                const auto clahe = cv::createCLAHE(claheClipLimit);
                clahe->apply(normalized8Bit, strip.enhanced8Bit);
            } else {
                strip.enhanced8Bit = normalized8Bit;
            }
            return strip;
        }

        bool isStrongerKeypoint(const cv::KeyPoint& left, const cv::KeyPoint& right) {
            if (left.response != right.response) return left.response > right.response;
            if (left.pt.y != right.pt.y) return left.pt.y < right.pt.y;
            return left.pt.x < right.pt.x;
        }

        std::array<std::vector<cv::KeyPoint>, GRID_CELL_COUNT> bucketKeypoints(
            const std::vector<cv::KeyPoint>& allKeypoints, cv::Size imageSize) {
            std::array<std::vector<cv::KeyPoint>, GRID_CELL_COUNT> cells;
            for (const auto& keypoint : allKeypoints) {
                const int column = std::clamp(
                    static_cast<int>(keypoint.pt.x * static_cast<float>(GRID_COLS) / static_cast<float>(imageSize.width)),
                    0, GRID_COLS - 1);
                const int row = std::clamp(
                    static_cast<int>(keypoint.pt.y * static_cast<float>(GRID_ROWS) / static_cast<float>(imageSize.height)),
                    0, GRID_ROWS - 1);
                const std::size_t cellIndex =
                    static_cast<std::size_t>(row) * static_cast<std::size_t>(GRID_COLS) +
                    static_cast<std::size_t>(column);
                cells[cellIndex].push_back(keypoint);
            }
            for (auto& cell : cells) {
                std::sort(cell.begin(), cell.end(), isStrongerKeypoint);
            }
            return cells;
        }

        struct RoundRobinState {
            const std::array<std::vector<cv::KeyPoint>, GRID_CELL_COUNT>& cells;
            std::array<std::size_t, GRID_CELL_COUNT>& consumed;
            std::size_t maxFeatures = 0;
        };

        bool takeOneRoundRobinPass(const std::array<std::size_t, GRID_CELL_COUNT>& order,
                                   RoundRobinState& state, std::vector<cv::KeyPoint>& selected) {
            bool progress = false;
            for (const std::size_t cellIndex : order) {
                if (selected.size() >= state.maxFeatures) break;
                if (state.consumed[cellIndex] >= state.cells[cellIndex].size()) continue;
                selected.push_back(state.cells[cellIndex][state.consumed[cellIndex]++]);
                progress = true;
            }
            return progress;
        }

        void fillRemainderRoundRobin(RoundRobinState& state, std::vector<cv::KeyPoint>& selected) {
            std::array<std::size_t, GRID_CELL_COUNT> order{};
            std::iota(order.begin(), order.end(), 0);
            std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
                const bool hasA = state.consumed[a] < state.cells[a].size();
                const bool hasB = state.consumed[b] < state.cells[b].size();
                if (hasA != hasB) return hasA;
                if (!hasA) return a < b;
                return isStrongerKeypoint(state.cells[a][state.consumed[a]], state.cells[b][state.consumed[b]]);
            });

            while (selected.size() < state.maxFeatures && takeOneRoundRobinPass(order, state, selected)) {}
        }

        // Répartit le budget `maxFeatures` sur une grille 4×4 (quota par cellule + complément équilibré)
        // en gardant les points les plus forts par cellule.
        std::vector<cv::KeyPoint> selectGridKeypoints(const std::vector<cv::KeyPoint>& allKeypoints,
                                                      cv::Size imageSize, int maxFeatures) {
            if (allKeypoints.empty() || imageSize.width <= 0 || imageSize.height <= 0) return {};
            auto cells = bucketKeypoints(allKeypoints, imageSize);
            const auto targetCount = static_cast<std::size_t>(maxFeatures);
            const std::size_t baseQuota = targetCount / GRID_CELL_COUNT;

            std::vector<cv::KeyPoint> selected;
            selected.reserve(std::min(targetCount, allKeypoints.size()));
            std::array<std::size_t, GRID_CELL_COUNT> consumed{};
            for (std::size_t cellIndex = 0; cellIndex < GRID_CELL_COUNT; ++cellIndex) {
                const std::size_t count = std::min(baseQuota, cells[cellIndex].size());
                selected.insert(selected.end(), cells[cellIndex].begin(),
                                cells[cellIndex].begin() + static_cast<std::ptrdiff_t>(count));
                consumed[cellIndex] = count;
            }
            RoundRobinState state{cells, consumed, targetCount};
            fillRemainderRoundRobin(state, selected);
            return selected;
        }

        // Une seule détection globale (pyramide SIFT construite une seule fois), filtrage par grille 4×4,
        // puis calcul des descripteurs uniquement sur les points retenus.
        DetectedFeatures detectAndComputeBalanced(const PreparedStrip& strip, const SiftSettings& settings) {
            const auto detector = cv::SIFT::create(
                0, SIFT_OCTAVE_LAYERS, settings.contrastThreshold, SIFT_EDGE_THRESHOLD, SIFT_SIGMA);
            std::vector<cv::KeyPoint> rawKeypoints;
            detector->detect(strip.enhanced8Bit, rawKeypoints, strip.artworkMask);

            DetectedFeatures features;
            features.keypoints = selectGridKeypoints(rawKeypoints, strip.enhanced8Bit.size(), settings.maxFeatures);
            if (!features.keypoints.empty()) {
                detector->compute(strip.enhanced8Bit, features.keypoints, features.descriptors);
            }
            return features;
        }

        bool passesLoweRatio(const std::vector<cv::DMatch>& candidates, float loweRatio) {
            return candidates.size() >= 2 && candidates[1].distance > 0.f
                && candidates[0].distance < loweRatio * candidates[1].distance;
        }

        struct CandidateMatch {
            cv::Point2f pointA;
            cv::Point2f pointB;
            float confidence = 0.f;
        };

        std::pair<int, int> quantizePosition(cv::Point2f point) {
            return {static_cast<int>(std::lround(point.x * POSITION_QUANTIZE_SCALE)),
                    static_cast<int>(std::lround(point.y * POSITION_QUANTIZE_SCALE))};
        }

        // Élimine les doublons spatiaux (ex. keypoints SIFT multi-orientations au même pixel) en gardant le meilleur score.
        void appendUniqueMatches(std::vector<CandidateMatch>& candidates, DataNs::Matches& matches) {
            std::sort(candidates.begin(), candidates.end(), [](const CandidateMatch& left, const CandidateMatch& right) {
                return left.confidence > right.confidence;
            });
            std::set<std::pair<int, int>> usedInA;
            std::set<std::pair<int, int>> usedInB;
            for (const auto& candidate : candidates) {
                const auto keyA = quantizePosition(candidate.pointA);
                const auto keyB = quantizePosition(candidate.pointB);
                if (usedInA.count(keyA) > 0 || usedInB.count(keyB) > 0) continue;
                usedInA.insert(keyA);
                usedInB.insert(keyB);
                matches.pointsInA.push_back(candidate.pointA);
                matches.pointsInB.push_back(candidate.pointB);
                matches.confidenceScores.push_back(candidate.confidence);
            }
        }

        // Appariement bidirectionnel : une paire (a, b) est gardée seulement si elle passe le test de Lowe dans les
        // deux sens ET si a et b sont mutuellement meilleurs voisins (garantit des correspondances 1-vers-1).
        void matchBidirectional(const DetectedFeatures& featuresA, const DetectedFeatures& featuresB,
                                float loweRatio, DataNs::Matches& matches) {
            const cv::BFMatcher bruteForceMatcher(cv::NORM_L2);
            std::vector<std::vector<cv::DMatch>> matchesBToA;
            std::vector<std::vector<cv::DMatch>> matchesAToB;
            bruteForceMatcher.knnMatch(featuresB.descriptors, featuresA.descriptors, matchesBToA, 2);
            bruteForceMatcher.knnMatch(featuresA.descriptors, featuresB.descriptors, matchesAToB, 2);

            std::vector<CandidateMatch> candidates;
            for (std::size_t indexB = 0; indexB < matchesBToA.size(); ++indexB) {
                const auto& forward = matchesBToA[indexB];
                if (!passesLoweRatio(forward, loweRatio)) continue;
                const int indexA = forward[0].trainIdx;
                if (indexA < 0 || static_cast<std::size_t>(indexA) >= matchesAToB.size()) continue;
                const auto& backward = matchesAToB[static_cast<std::size_t>(indexA)];
                if (!passesLoweRatio(backward, loweRatio) || backward[0].trainIdx != static_cast<int>(indexB)) continue;

                const float ratioForward = forward[0].distance / forward[1].distance;
                const float ratioBackward = backward[0].distance / backward[1].distance;
                candidates.push_back({featuresA.keypoints[static_cast<std::size_t>(indexA)].pt,
                                      featuresB.keypoints[indexB].pt,
                                      std::clamp(1.f - std::max(ratioForward, ratioBackward), 0.f, 1.f)});
            }
            appendUniqueMatches(candidates, matches);
        }

        float computeMedian(std::vector<float>& values) {
            const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
            std::nth_element(values.begin(), middle, values.end());
            if (values.size() % 2 == 0) {
                const float upper = *middle;
                const float lower = *std::max_element(values.begin(), middle);
                return static_cast<float>(HALF_PIXEL) * (lower + upper);
            }
            return *middle;
        }

        void updateMedianTranslation(DataNs::Matches& matches) {
            if (matches.pointsInA.empty()) {
                matches.translationX = 0.f;
                matches.translationY = 0.f;
                return;
            }
            std::vector<float> translationsX;
            std::vector<float> translationsY;
            translationsX.reserve(matches.pointsInA.size());
            translationsY.reserve(matches.pointsInA.size());
            for (std::size_t i = 0; i < matches.pointsInA.size(); ++i) {
                translationsX.push_back(matches.pointsInA[i].x - matches.pointsInB[i].x);
                translationsY.push_back(matches.pointsInA[i].y - matches.pointsInB[i].y);
            }
            matches.translationX = computeMedian(translationsX);
            matches.translationY = computeMedian(translationsY);
        }

    }

    bool runSiftMatching(const cv::Mat& imageA, const cv::Mat& imageB,
                         const nlohmann::json& parameters, DataNs::Matches& matches) {
        matches.pointsInA.clear();
        matches.pointsInB.clear();
        matches.confidenceScores.clear();
        matches.translationX = 0.f;
        matches.translationY = 0.f;

        if (imageA.empty() || imageB.empty()) return false;
        const SiftSettings settings = parseSettings(parameters);

        const PreparedStrip stripA = prepareStrip(imageA, settings.claheClipLimit);
        const PreparedStrip stripB = prepareStrip(imageB, settings.claheClipLimit);
        const DetectedFeatures featuresA = detectAndComputeBalanced(stripA, settings);
        const DetectedFeatures featuresB = detectAndComputeBalanced(stripB, settings);
        if (featuresA.descriptors.empty() || featuresB.descriptors.empty()
            || featuresA.descriptors.rows < 2 || featuresB.descriptors.rows < 2) {
            return false;
        }

        matchBidirectional(featuresA, featuresB, settings.loweRatio, matches);
        if (matches.pointsInA.size() < static_cast<std::size_t>(MINIMUM_MATCH_COUNT)) {
            matches.pointsInA.clear();
            matches.pointsInB.clear();
            matches.confidenceScores.clear();
            return false;
        }

        updateMedianTranslation(matches);
        return true;
    }

}
