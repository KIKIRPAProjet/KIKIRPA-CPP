// src/backend/steps/phase_correlation_step.cpp
#include "steps/phase_correlation_step.h"

#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_matcher.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/unicode_path.h"
#include "core/step/step.h"
#include "steps/matching_step_utils.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace StepsNs {

    using Json = nlohmann::json;

    namespace {

        constexpr float PIXEL_CENTER = 0.5f;

        // Auto-similarité : calculée sur la zone commune réduite de moitié (comme le niveau suivant de la pyramide) :
        // 4 fois moins de pixels. Les longueurs ci-dessous sont en px du niveau analysé, et réduites avec elle.
        constexpr double SELF_SIMILARITY_SCALE = 0.5;
        // Passe-haut (les grandes taches d'une texture normale se ressemblent à quelques px près, pas le grain fin),
        // puis écrêtage à ±3 écarts robustes (1,4826 × médiane des |valeurs| non vides).
        constexpr double HIGH_PASS_SIGMA = 4.0;
        constexpr float CLIP_DEVIATIONS = 3.0f;
        constexpr float ROBUST_DEVIATION_FACTOR = 1.4826f;
        constexpr int NEIGHBOURHOOD = 10;              // px : comme le voisinage exclu autour du pic de l'algorithme
        constexpr int MINIMUM_CENTER_SIZE = 16;        // px de la zone réduite : côté minimal de sa partie centrale
        constexpr double DEFAULT_MARGIN_FRACTION = 0.05;   // marge du rail par défaut, comme l'algorithme
        constexpr double MINIMUM_DEFAULT_MARGIN = 48.0;

        constexpr double JSON_ROUNDING = 1000.0;       // valeurs du JSON arrondies au millième
        constexpr std::size_t NUMBER_TEXT_SIZE = 32;

        // Ce qu'il faut pour mesurer les paires.
        struct MeasureContext {
            const PhaseCorrelationInput& input;
            PhaseCorrelationNs::PhaseCorrelationMatcherClass& matcher;
            const DataNs::OverlapEstimates* overlapEstimates = nullptr;   // sortie de overlap-estimation, si présente
        };

        // Une paire voisine et son résultat. Les paires sont gardées dans l'ordre de parcours (tuile par tuile, voisine
        // de droite puis du dessous) : un recalage remplace le résultat d'une paire sans changer cet ordre.
        struct PairRecord {
            const DataNs::TileClass* tileA = nullptr;
            const DataNs::TileClass* tileB = nullptr;
            DataNs::PairMatches pair;
            PairConfidence confidence;                          // reason vide : paire gardée
            std::optional<OverlapObservation> observation;      // recouvrement vu par la première passe, s'il est connu
        };

        const char* directionName(DataNs::Direction direction) {
            return direction == DataNs::Direction::Bottom ? "Bottom" : "Right";
        }

        std::string formatNumber(double number) {
            std::array<char, NUMBER_TEXT_SIZE> text{};
            std::snprintf(text.data(), text.size(), "%.2f", number);
            return text.data();
        }

        double computeMedian(std::vector<double> values) {
            const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
            std::nth_element(values.begin(), middle, values.end());
            return *middle;
        }

        // Zone commune de A quand B (de taille `sizeB`) est placée à `translation`, en gris float, réduite de
        // SELF_SIMILARITY_SCALE. Vide si les tuiles ne se superposent pas.
        cv::Mat extractReducedGreyArea(const cv::Mat& imageA, cv::Size sizeB, cv::Point2d translation) {
            // Même découpe (et même arrondi) que la zone commune de l'algorithme
            const cv::Rect area =
                OverlapEstimationNs::OverlapEstimatorClass::computeCommonAreas(imageA.size(), sizeB, translation).first;
            if (area.width < 2 || area.height < 2) return {};
            cv::Mat grey = imageA(area);
            // Les pixels arrivent en RGB (core/io/tile_pixel_reader.h) ; la luminance est la même qu'avec du BGR
            // converti par COLOR_BGR2GRAY, seuls les noms changent.
            if (grey.channels() > 1) cv::cvtColor(grey, grey, grey.channels() == 4 ? cv::COLOR_RGBA2GRAY : cv::COLOR_RGB2GRAY);
            cv::Mat band;
            grey.convertTo(band, CV_32F);
            cv::resize(band, band, cv::Size(), SELF_SIMILARITY_SCALE, SELF_SIMILARITY_SCALE, cv::INTER_AREA);
            return band;
        }

        // Un bord net (fond / peinture) aurait sinon un poids énorme, et un bord droit se superpose à lui-même quand on le
        // décale le long du bord.
        void highPassAndClip(cv::Mat& band, const cv::Mat& notEmpty) {
            cv::Mat blurred;
            cv::GaussianBlur(band, blurred, {0, 0}, HIGH_PASS_SIGMA * SELF_SIMILARITY_SCALE);
            band -= blurred;

            std::vector<float> values;
            cv::Mat absoluteBand = cv::abs(band);
            for (int y = 0; y < band.rows; ++y) {
                const auto* isKept = notEmpty.ptr<uchar>(y);
                const auto* absolute = absoluteBand.ptr<float>(y);
                for (int x = 0; x < band.cols; ++x) {
                    if (isKept[x] != 0) values.push_back(absolute[x]);
                }
            }
            const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
            std::nth_element(values.begin(), middle, values.end());
            const float ceiling = CLIP_DEVIATIONS * ROBUST_DEVIATION_FACTOR * *middle;
            if (ceiling > 0) cv::min(cv::max(band, -ceiling), ceiling, band);
        }

        // Meilleure ressemblance de la bande (réduite) avec elle-même, à un décalage non nul dans la marge (px du niveau
        // analysé). NaN si la bande est trop étroite pour chercher une répétition.
        double computeBestShiftedCorrelation(const cv::Mat& band, double margin, int side) {
            const double railMargin = margin > 0 ? margin : std::max(DEFAULT_MARGIN_FRACTION * side, MINIMUM_DEFAULT_MARGIN);
            const auto reducedMargin = static_cast<int>(railMargin * SELF_SIMILARITY_SCALE);
            const auto neighbourhood = static_cast<int>(std::lround(NEIGHBOURHOOD * SELF_SIMILARITY_SCALE));
            const int marginY = std::min(reducedMargin, (band.rows - MINIMUM_CENTER_SIZE) / 2);
            const int marginX = std::min(reducedMargin, (band.cols - MINIMUM_CENTER_SIZE) / 2);
            if (marginY <= neighbourhood || marginX <= neighbourhood) return NAN;

            const cv::Mat center = band(cv::Rect(marginX, marginY, band.cols - 2 * marginX, band.rows - 2 * marginY));
            cv::Mat map;   // (2·marginY + 1) × (2·marginX + 1), décalage nul au centre
            cv::matchTemplate(band, center, map, cv::TM_CCOEFF_NORMED);
            const int excludedSize = 2 * neighbourhood + 1;
            map(cv::Rect(marginX - neighbourhood, marginY - neighbourhood, excludedSize, excludedSize)).setTo(-1);
            double maximum = 0.0;
            cv::minMaxLoc(map, nullptr, &maximum);
            return maximum;
        }

        // Tous les indicateurs mesurables d'une paire, sans décision.
        PairConfidence measureIndicators(const DataNs::Matches& matches, const cv::Mat& imageA, cv::Size sizeB,
                                         const ConfidenceContext& context) {
            PairConfidence confidence;
            confidence.direction = context.direction;
            if (!matches.pointsInA.empty()) {
                std::vector<double> gaps;
                const cv::Point2f translation(matches.translationX, matches.translationY);
                for (std::size_t index = 0; index < matches.pointsInA.size(); ++index) {
                    const cv::Point2f gap = matches.pointsInA[index] - matches.pointsInB[index] - translation;
                    gaps.push_back(std::hypot(gap.x, gap.y));
                }
                confidence.ncc = computeMedian(std::vector<double>(matches.confidenceScores.begin(), matches.confidenceScores.end()));
                confidence.dispersion = computeMedian(gaps);
            }
            const double autosim = PhaseCorrelationStepClass::selfSimilarity(
                imageA, sizeB, context.direction, {matches.translationX, matches.translationY}, context.parameters.railMargin);
            if (!std::isnan(autosim)) confidence.autosim = autosim;
            return confidence;
        }

        // Pas de point : soit la zone commune est trop petite pour un patch (rien à vérifier, la paire est gardée), soit
        // elle est assez grande mais aucun point n'a été jugé fiable (bruit, zone sans texture) : rejet. Taille minimale :
        // celle qu'exige PreparationClass::extractOverlap pour chercher des points, sur la même zone commune.
        std::string findMissingPointsReason(const DataNs::Matches& matches, const cv::Mat& imageA, cv::Size sizeB,
                                            const ConfidenceContext& context) {
            const auto& parameters = context.parameters;
            const bool checksPoints = context.control.nccMin > 0 || context.control.dispersionMax > 0;
            if (!checksPoints || parameters.maximumPointCount <= 0) return {};
            const int patchMargin = parameters.patchSize / 2 + static_cast<int>(std::ceil(parameters.maximumLocalDeviation)) + 1;
            const int minimum = parameters.patchSize + 2 * patchMargin;
            const cv::Rect area = OverlapEstimationNs::OverlapEstimatorClass::computeCommonAreas(
                imageA.size(), sizeB, {matches.translationX, matches.translationY}).first;
            const int width = area.width, height = area.height;
            if (width < minimum || height < minimum) return {};
            return "confiance : aucun point local fiable alors que la zone commune (" + std::to_string(width) + " x " +
                   std::to_string(height) + " px) permet d'en placer : bruit ou zone sans texture, translation non vérifiable";
        }

        // Points locaux (fond sombre, bruit) : le pic peut être franc mais décalé, les patchs le révèlent.
        std::string findPointsReason(const PairConfidence& confidence, const ConfidenceControl& control) {
            if (control.nccMin > 0 && confidence.ncc && *confidence.ncc < control.nccMin) {
                return "confiance : patchs locaux peu ressemblants (NCC médiane " + formatNumber(*confidence.ncc) + " < nccMin " +
                       formatNumber(control.nccMin) + ") : fond sombre ou bruit, la translation peut être décalée de plusieurs px";
            }
            if (control.dispersionMax > 0 && confidence.dispersion && *confidence.dispersion > control.dispersionMax) {
                return "confiance : points locaux en désaccord avec la translation (écart médian " +
                       formatNumber(*confidence.dispersion) + " px > dispersionMax " + formatNumber(control.dispersionMax) +
                       " px) : fond sombre ou bruit dans une partie de la bande";
            }
            return {};
        }

        std::string checkInput(const PhaseCorrelationInput& input) {
            std::string overlapError = checkOverlaps(input.overlap, input.verticalOverlap);
            if (!overlapError.empty()) return overlapError;
            if (input.level < 0 || input.level >= DataNs::LEVEL_COUNT) {
                return "level must be in [0, " + std::to_string(DataNs::LEVEL_COUNT - 1) + "], got " + std::to_string(input.level);
            }
            return {};
        }

        // Après une mesure réussie (record.pair.featureMatches, au niveau analysé) : contrôles de confiance, recouvrement
        // observé (record.observation) et conversion en pleine résolution. Renvoie la confiance de la paire.
        // NOLINTNEXTLINE(readability-function-size) : 5 paramètres, le contexte, la paire d'images et son résultat
        PairConfidence checkMeasuredPair(const MeasureContext& context, const cv::Mat& imageA, cv::Size sizeB, float overlap,
                                         PairRecord& record) {
            const PhaseCorrelationInput& input = context.input;
            DataNs::PairMatches& pair = record.pair;
            const ConfidenceContext confidenceContext{pair.direction, overlap, input.parameters, input.confiance};
            PairConfidence confidence =
                PhaseCorrelationStepClass::checkConfidence(pair.featureMatches, imageA, sizeB, confidenceContext);
            confidence.ambiguityTestSkipped = context.matcher.isAmbiguityTestSkipped();
            // Seule une paire gardée témoigne du recouvrement réel (une paire ambiguë peut être fausse d'une période)
            if (confidence.reason.empty()) {
                const cv::Point2d translation(pair.featureMatches.translationX, pair.featureMatches.translationY);
                record.observation = OverlapObservation{
                    pair.direction, measuredOverlapFraction(pair.direction, imageA.size(), translation), false};
            }
            PhaseCorrelationStepClass::scaleToFullResolution(pair.featureMatches, input.level);
            if (confidence.dispersion) *confidence.dispersion *= static_cast<double>(1 << input.level);
            const DataNs::Matches& matches = pair.featureMatches;
            for (std::size_t index = 0; index < matches.pointsInA.size(); ++index) {
                confidence.points.push_back({matches.pointsInA[index], matches.pointsInB[index], matches.confidenceScores[index]});
            }
            return confidence;
        }

        // Mesure sur les images du niveau analysé, au recouvrement nominal `overlap`, contrôles de confiance, puis
        // conversion en pleine résolution. Remplit record.pair.featureMatches, record.confidence et record.observation.
        // NOLINTNEXTLINE(readability-function-size) : 5 paramètres, le contexte, la paire d'images et son résultat
        void measurePair(const MeasureContext& context, const cv::Mat& imageA, const cv::Mat& imageB, float overlap,
                         PairRecord& record) {
            const PhaseCorrelationInput& input = context.input;
            DataNs::PairMatches& pair = record.pair;
            pair.featureMatches = {};
            record.observation.reset();
            PairConfidence confidence;
            // Première passe : la translation mesurée par overlap-estimation (pleine résolution), ramenée au niveau analysé.
            // Absente, l'algorithme part du recouvrement nominal, comme avant.
            std::optional<cv::Point2d> estimatedTranslation =
                findEstimatedTranslation(context.overlapEstimates, pair.tileIdA, pair.tileIdB);
            if (estimatedTranslation) *estimatedTranslation /= static_cast<double>(1 << input.level);
            if (context.matcher.match(imageA, imageB, DataNs::PairContext{pair.direction, overlap, estimatedTranslation},
                                      pair.featureMatches)) {
                confidence = checkMeasuredPair(context, imageA, imageB.size(), overlap, record);
            } else {
                confidence.state = ConfidenceState::Rejected;
                confidence.reason = context.matcher.getFailureReason();
                if (const auto& peak = context.matcher.getOutOfMarginPeak())
                    record.observation = OverlapObservation{pair.direction, peak->overlapFraction, true};
            }
            confidence.tileIdA = pair.tileIdA;
            confidence.tileIdB = pair.tileIdB;
            confidence.direction = pair.direction;
            record.confidence = std::move(confidence);
        }

        constexpr std::size_t MAX_PAIR_WORKERS = 4;

        struct PairJob {
            const DataNs::TileClass* tileA = nullptr;
            const DataNs::TileClass* tileB = nullptr;
            DataNs::Direction direction = DataNs::Direction::Right;
        };

        // Cache borné des images d'un niveau pour les paires d'un même run : chaque tuile n'est lue du disque qu'une
        // seule fois puis libérée dès que sa dernière paire est terminée.
        class TileLevelCacheClass {
            public:
                TileLevelCacheClass(const std::vector<PairJob>& jobs, int level) : levelIndex(level) {
                    for (const PairJob& job : jobs) {
                        ++entries[job.tileA->getId()].remainingUses;
                        ++entries[job.tileB->getId()].remainingUses;
                    }
                }

                // Renvoie l'image de `tile` (lue une seule fois même si plusieurs threads la demandent simultanément).
                // NOLINTNEXTLINE(readability-function-size) -- Synchronisation de chargement concurrent et propagation d'exception.
                cv::Mat acquire(const DataNs::TileClass& tile, std::string& errorMessage) {
                    const int tileId = tile.getId();
                    std::unique_lock<std::mutex> lock(cacheMutex);
                    Entry& entry = entries[tileId];
                    while (entry.loading) loadCondition.wait(lock);
                    if (entry.loaded) {
                        if (entry.image.empty()) errorMessage = entry.error;
                        return entry.image;
                    }
                    entry.loading = true;
                    lock.unlock();

                    cv::Mat loaded;
                    std::string readError;
                    std::exception_ptr loadException;
                    try {
                        loaded = PhaseCorrelationStepClass::readPixels(tile, levelIndex);
                        if (loaded.empty()) readError = "cannot read " + IONs::pathToUtf8(tile.getSource());
                    } catch (const std::exception& exception) {
                        readError = exception.what();
                        loadException = std::current_exception();
                    } catch (...) {
                        readError = "cannot read " + IONs::pathToUtf8(tile.getSource());
                        loadException = std::current_exception();
                    }

                    lock.lock();
                    entry.image = loaded;
                    entry.error = readError;
                    entry.loaded = true;
                    entry.loading = false;
                    loadCondition.notify_all();
                    errorMessage = readError;
                    if (loadException) {
                        lock.unlock();
                        std::rethrow_exception(loadException);
                    }
                    return loaded;
                }

                void release(int tileId) {
                    const std::lock_guard<std::mutex> lock(cacheMutex);
                    auto it = entries.find(tileId);
                    if (it == entries.end() || it->second.remainingUses == 0) return;
                    if (--it->second.remainingUses == 0) it->second.image.release();
                }

            private:
                struct Entry {
                    cv::Mat image;
                    std::string error;
                    std::size_t remainingUses = 0;
                    bool loaded = false;
                    bool loading = false;
                };

                int levelIndex = 0;
                std::mutex cacheMutex;
                std::condition_variable loadCondition;
                std::map<int, Entry> entries;
        };

        // Mesure une seconde fois la paire `record` (refusée) au recouvrement recalé `overlap`, et garde ce résultat s'il
        // passe (++recoveredCount). Renvoie l'erreur qui arrête le step, vide sinon.
        std::string retryPair(const MeasureContext& context, float overlap, PairRecord& record, int& recoveredCount) {
            const cv::Mat imageA = PhaseCorrelationStepClass::readPixels(*record.tileA, context.input.level);
            if (imageA.empty()) return "cannot read " + IONs::pathToUtf8(record.tileA->getSource());
            const cv::Mat imageB = PhaseCorrelationStepClass::readPixels(*record.tileB, context.input.level);
            if (imageB.empty()) return "cannot read " + IONs::pathToUtf8(record.tileB->getSource());
            PairRecord retry = record;
            // Lors du recalage du recouvrement, on repart du recouvrement calibré sans réutiliser une estimation préalable ayant échoué.
            const MeasureContext retryContext{context.input, context.matcher, nullptr};
            measurePair(retryContext, imageA, imageB, overlap, retry);
            if (retry.confidence.reason.empty()) {
                record = std::move(retry);
                ++recoveredCount;
            }
            return {};
        }

        // Recalage du recouvrement nominal (voir calibrateOverlap) : pour chaque direction recalée, les paires refusées
        // sont mesurées une seconde fois au recouvrement recalé. Une paire qui échoue encore garde sa première raison.
        // Le détail va dans result["overlapCalibration"]. Renvoie l'erreur qui arrête le step, vide sinon.
        std::string retryWithCalibratedOverlaps(const MeasureContext& context, std::vector<PairRecord>& records, Json& result) {
            std::vector<OverlapObservation> observations;
            for (const PairRecord& record : records)
                if (record.observation) observations.push_back(*record.observation);

            const PhaseCorrelationInput& input = context.input;
            for (const DataNs::Direction direction : {DataNs::Direction::Right, DataNs::Direction::Bottom}) {
                const std::optional<double> calibrated = calibrateOverlap(observations, direction);
                if (!calibrated) continue;
                int recoveredCount = 0;
                for (PairRecord& record : records) {
                    if (record.pair.direction != direction || record.confidence.reason.empty()) continue;
                    std::string error = retryPair(context, static_cast<float>(*calibrated), record, recoveredCount);
                    if (!error.empty()) return error;
                }
                result["overlapCalibration"].push_back(
                    {{"dir", directionName(direction)},
                     {"nominal", std::round(overlapForDirection(direction, input.overlap, input.verticalOverlap) * JSON_ROUNDING) / JSON_ROUNDING},
                     {"calibrated", std::round(*calibrated * JSON_ROUNDING) / JSON_ROUNDING},
                     {"recoveredPairs", recoveredCount}});
            }
            return {};
        }

        // Mesure toutes les paires voisines de `tiles`, puis reprend les paires refusées si le recalage du recouvrement
        // est demandé (détail dans result["overlapCalibration"]). Renvoie l'erreur qui arrête le step, vide sinon.
        // NOLINTNEXTLINE(readability-function-size) -- Planification parallèle par paire puis reprise des paires rejetées.
        std::string measureAllPairs(const MeasureContext& context, const DataNs::TileList& tiles,
                                    std::vector<PairRecord>& records, Json& result) {
            std::vector<PairJob> jobs;
            for (const auto& tile : tiles) {
                if (tile->getRight() != nullptr) jobs.push_back({tile.get(), tile->getRight(), DataNs::Direction::Right});
                if (tile->getBottom() != nullptr) jobs.push_back({tile.get(), tile->getBottom(), DataNs::Direction::Bottom});
            }
            records.resize(jobs.size());

            TileLevelCacheClass cache(jobs, context.input.level);
            const unsigned int hw = std::thread::hardware_concurrency();
            const std::size_t maxWorkers = hw > 1 ? std::min<std::size_t>(hw, MAX_PAIR_WORKERS) : 1;
            const std::size_t workerCount = std::min(jobs.size(), maxWorkers);

            const auto runJob = [&](std::size_t jobIndex, PhaseCorrelationNs::PhaseCorrelationMatcherClass& matcher,
                                    std::string& errorMessage) -> bool {
                const PairJob& job = jobs[jobIndex];
                const cv::Mat imageA = cache.acquire(*job.tileA, errorMessage);
                if (imageA.empty()) {
                    cache.release(job.tileA->getId());
                    cache.release(job.tileB->getId());
                    return false;
                }
                const cv::Mat imageB = cache.acquire(*job.tileB, errorMessage);
                if (imageB.empty()) {
                    cache.release(job.tileA->getId());
                    cache.release(job.tileB->getId());
                    return false;
                }
                PairRecord record;
                record.tileA = job.tileA;
                record.tileB = job.tileB;
                record.pair = DataNs::PairMatches{job.tileA->getId(), job.tileB->getId(), job.direction, {}};
                const float overlap =
                    overlapForDirection(job.direction, context.input.overlap, context.input.verticalOverlap);
                const MeasureContext localContext{context.input, matcher, context.overlapEstimates};
                measurePair(localContext, imageA, imageB, overlap, record);
                records[jobIndex] = std::move(record);
                cache.release(job.tileA->getId());
                cache.release(job.tileB->getId());
                return true;
            };

            if (workerCount <= 1) {
                for (std::size_t i = 0; i < jobs.size(); ++i) {
                    std::string errorMessage;
                    if (!runJob(i, context.matcher, errorMessage)) return errorMessage;
                }
            } else {
                std::atomic<std::size_t> nextIndex{0};
                std::mutex errorMutex;
                std::string firstError;
                std::exception_ptr firstException;
                std::size_t firstErrorIndex = jobs.size();
                std::vector<std::thread> workers;
                workers.reserve(workerCount);
                struct WorkerJoinGuard {
                    std::atomic<std::size_t>& next;
                    std::size_t stopValue;
                    std::vector<std::thread>& threads;
                    ~WorkerJoinGuard() {
                        next.store(stopValue);
                        for (std::thread& thread : threads) {
                            if (thread.joinable()) thread.join();
                        }
                    }
                } joinGuard{nextIndex, jobs.size(), workers};
                for (std::size_t w = 0; w < workerCount; ++w) {
                    workers.emplace_back([&]() {
                        try {
                            PhaseCorrelationNs::PhaseCorrelationMatcherClass localMatcher(context.input.parameters);
                            while (true) {
                                const std::size_t i = nextIndex.fetch_add(1);
                                if (i >= jobs.size()) break;
                                std::string localError;
                                if (!runJob(i, localMatcher, localError)) {
                                    const std::lock_guard<std::mutex> lock(errorMutex);
                                    if (i < firstErrorIndex) {
                                        firstErrorIndex = i;
                                        firstError = std::move(localError);
                                    }
                                    nextIndex.store(jobs.size());
                                    break;
                                }
                            }
                        } catch (...) {
                            const std::lock_guard<std::mutex> lock(errorMutex);
                            if (!firstException) firstException = std::current_exception();
                            nextIndex.store(jobs.size());
                        }
                    });
                }
                for (std::thread& worker : workers) {
                    if (worker.joinable()) worker.join();
                }
                if (firstException) std::rethrow_exception(firstException);
                if (!firstError.empty()) return firstError;
            }

            if (context.input.overlapCalibration) return retryWithCalibratedOverlaps(context, records, result);
            return {};
        }

        // Range chaque paire dans output (paires gardées, confiance de toutes) et dans result : "failures" (paires
        // refusées, avec leur raison ; absent s'il n'y en a pas) et "confidence" (confiance de toutes).
        void publishRecords(std::vector<PairRecord>& records, PhaseCorrelationOutput& output, Json& result) {
            Json failures = Json::array();
            Json confidences = Json::array();
            for (PairRecord& record : records) {
                confidences.push_back(PhaseCorrelationStepClass::toJson(record.confidence));
                if (record.confidence.reason.empty()) {
                    output.pairs.push_back(std::move(record.pair));
                } else {
                    failures.push_back({{"idA", record.pair.tileIdA}, {"idB", record.pair.tileIdB}, {"reason", record.confidence.reason}});
                }
                output.confidence.push_back(std::move(record.confidence));
            }
            if (!failures.empty()) result["failures"] = failures;
            result["confidence"] = confidences;
        }

        // Anciens noms des paramètres (français, avant l'issue #321) et leur nom actuel
        constexpr std::array<std::pair<const char*, const char*>, 11> OLD_PARAMETER_NAMES = {{
            {"niveau", "level"}, {"lissage", "smoothingSigma"}, {"seuilRapport", "minimumPeakRatio"},
            {"lissageLocal", "localSmoothingSigma"}, {"ecartMax", "maximumLocalDeviation"},
            {"espacementMin", "minimumPointSpacing"}, {"marge", "railMargin"}, {"fractionValideMin", "minimumValidFraction"},
            {"nbPoints", "maximumPointCount"}, {"fenetre", "patchSize"}, {"facteurDft", "upsamplingFactor"}}};

        // Ancien défaut de facteurDft, écrit dans le script de chaque projet enregistré avant l'issue #321
        constexpr int OLD_DEFAULT_UPSAMPLING_FACTOR = 100;

        // Donne son nom actuel à un paramètre du script JSON qui porte un ancien nom. Un facteurDft resté à l'ancien
        // défaut (×100) prend le nouveau (×10) : sinon, aucun projet existant ne profiterait du changement.
        void renameOldParameter(Json& parameter) {
            if (!parameter.is_object() || !parameter.contains("name") || !parameter.at("name").is_string()) return;
            const std::string name = parameter.at("name").get<std::string>();
            if (name == "facteurDft" && parameter.contains("value") && parameter.at("value") == OLD_DEFAULT_UPSAMPLING_FACTOR)
                parameter["value"] = PhaseCorrelationNs::DEFAULT_UPSAMPLING_FACTOR;
            for (const auto& [oldName, newName] : OLD_PARAMETER_NAMES)
                if (name == oldName) parameter["name"] = newName;
        }

    }

    // Déclare l'identité du step : son nom, ses 17 paramètres (valeurs par défaut = celles de l'entrée), la donnée
    // qu'il lit (tuiles) et celle qu'il produit (appariements). Le pipeline s'en sert pour vérifier l'enchaînement.
    PhaseCorrelationStepClass::PhaseCorrelationStepClass(const PhaseCorrelationInput& initialInput) {
        const auto& correlationParameters = initialInput.parameters;
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "phase-correlation";
        stepConfig.parameters = {{"float", "overlap", initialInput.overlap},
                                 {"float", "verticalOverlap", initialInput.verticalOverlap},
                                 {"bool", "overlapCalibration", initialInput.overlapCalibration},
                                 {"int", "level", initialInput.level},
                                 {"float", "smoothingSigma", correlationParameters.smoothingSigma},
                                 {"float", "minimumPeakRatio", correlationParameters.minimumPeakRatio},
                                 {"float", "localSmoothingSigma", correlationParameters.localSmoothingSigma},
                                 {"float", "maximumLocalDeviation", correlationParameters.maximumLocalDeviation},
                                 {"float", "minimumPointSpacing", correlationParameters.minimumPointSpacing},
                                 {"float", "railMargin", correlationParameters.railMargin},
                                 {"float", "minimumValidFraction", correlationParameters.minimumValidFraction},
                                 {"int", "maximumPointCount", correlationParameters.maximumPointCount},
                                 {"int", "patchSize", correlationParameters.patchSize},
                                 {"int", "upsamplingFactor", correlationParameters.upsamplingFactor},
                                 {"float", "nccMin", initialInput.confiance.nccMin},
                                 {"float", "dispersionMax", initialInput.confiance.dispersionMax},
                                 {"float", "autosimMax", initialInput.confiance.autosimMax}};
        stepConfig.inputs = {{"Tiles", "tiles"}};
        stepConfig.outputs = {{"PairMatches", "matches"}};
        configJson = stepConfig;
    }

    cv::Mat PhaseCorrelationStepClass::readPixels(const DataNs::TileClass& tile, int level) {
        // Le niveau demandé est lu dans le cache quand celui-ci le contient (le niveau 0 vient de l'image de
        // l'œuvre dès que le cache est réduit), au lieu de lire la pleine résolution et
        // de la réduire : au niveau 1, 145 Mio au lieu de 578, sans la seconde image que la réduction alloue.
        return IONs::readTileLevel(tile.getSource(), tile.getTiff(), level);
    }

    void PhaseCorrelationStepClass::scaleToFullResolution(DataNs::Matches& matches, int level) {
        if (level == 0) return;
        const auto scale = static_cast<float>(1 << level);   // 2^level
        // Le pixel p du niveau réduit moyenne les pixels [p·scale, (p + 1)·scale[ : son centre est en (p + 0,5)·scale − 0,5.
        const cv::Point2f center(PIXEL_CENTER, PIXEL_CENTER);
        auto convertPoint = [scale, center](cv::Point2f& point) { point = (point + center) * scale - center; };
        for (auto& point : matches.pointsInA) convertPoint(point);
        for (auto& point : matches.pointsInB) convertPoint(point);
        matches.translationX *= scale;
        matches.translationY *= scale;
    }

    // Anciens noms (français, avant l'issue #321) relus comme les nouveaux : un projet enregistré avant s'ouvre encore.
    // Le script réécrit ensuite (getConfigJson) porte les nouveaux noms.
    void PhaseCorrelationStepClass::importConfig(const Json& newConfig) {
        Json renamedConfig = newConfig;
        if (renamedConfig.is_object() && renamedConfig.contains("parameters") && renamedConfig.at("parameters").is_array())
            for (Json& parameter : renamedConfig.at("parameters")) renameOldParameter(parameter);
        StepClass::importConfig(renamedConfig);   // contrôles habituels (structure, nom, types)
    }

    // NOLINTNEXTLINE(readability-function-size) : 5 paramètres, la tuile A, la taille de B, leur position et la marge
    double PhaseCorrelationStepClass::selfSimilarity(const cv::Mat& imageA, cv::Size sizeB, DataNs::Direction direction,
                                                     cv::Point2d translation, double margin) {
        cv::Mat band = extractReducedGreyArea(imageA, sizeB, translation);
        if (band.empty()) return NAN;
        const cv::Mat notEmpty = (band != 0);   // noir exact = hors de l'œuvre
        // Aucun pixel gardé : rien à mesurer (le quart de la bande vaut 0 quand elle a moins de 4 px)
        const int keptCount = cv::countNonZero(notEmpty);
        if (keptCount == 0 || keptCount < static_cast<int>(band.total() / 4)) return NAN;
        highPassAndClip(band, notEmpty);
        const int side = direction == DataNs::Direction::Bottom ? imageA.rows : imageA.cols;
        return computeBestShiftedCorrelation(band, margin, side);
    }

    const char* PhaseCorrelationStepClass::stateName(ConfidenceState state) {
        switch (state) {
            case ConfidenceState::Reliable:   return "fiable";
            case ConfidenceState::Unverified: return "non_verifie";
            case ConfidenceState::Ambiguous:  return "ambigu";
            case ConfidenceState::Rejected:   return "rejete";
        }
        return "";
    }

    Json PhaseCorrelationStepClass::toJson(const PairConfidence& confidence) {
        auto rounded = [](double number) { return std::round(number * JSON_ROUNDING) / JSON_ROUNDING; };
        auto value = [&rounded](const std::optional<double>& number) {
            return number && std::isfinite(*number) ? Json(rounded(*number)) : Json();
        };
        Json points = Json::array();
        for (const PointConfidence& point : confidence.points) {
            points.push_back({{"a", {rounded(point.pointInA.x), rounded(point.pointInA.y)}},
                              {"b", {rounded(point.pointInB.x), rounded(point.pointInB.y)}},
                              {"ncc", rounded(point.ncc)}});
        }
        Json json = {{"idA", confidence.tileIdA}, {"idB", confidence.tileIdB},
                     {"dir", confidence.direction == DataNs::Direction::Bottom ? "Bottom" : "Right"},
                     {"etat", stateName(confidence.state)}, {"ncc", value(confidence.ncc)},
                     {"dispersion", value(confidence.dispersion)}, {"autosim", value(confidence.autosim)}, {"points", points}};
        if (confidence.ambiguityTestSkipped) json["ambiguityTestSkipped"] = true;
        return json;
    }

    PairConfidence PhaseCorrelationStepClass::checkConfidence(const DataNs::Matches& matches, const cv::Mat& imageA,
                                                              cv::Size sizeB, const ConfidenceContext& context) {
        PairConfidence confidence = measureIndicators(matches, imageA, sizeB, context);
        const bool hasPoints = !matches.pointsInA.empty();
        const ConfidenceControl& control = context.control;

        std::string reason =
            hasPoints ? findPointsReason(confidence, control) : findMissingPointsReason(matches, imageA, sizeB, context);
        if (!reason.empty()) {
            confidence.state = ConfidenceState::Rejected;
            confidence.reason = std::move(reason);
            return confidence;
        }
        // Motif répété de période inférieure à la marge : plusieurs positions de B sont possibles
        if (control.autosimMax < 1 && confidence.autosim && *confidence.autosim >= control.autosimMax) {
            confidence.state = ConfidenceState::Ambiguous;
            confidence.reason = "confiance : motif répété dans la bande de recouvrement (auto-similarité " +
                                formatNumber(*confidence.autosim) + " >= autosimMax " + formatNumber(control.autosimMax) +
                                ") : mesure ambiguë, elle peut être fausse d'une période";
            return confidence;
        }
        confidence.state = hasPoints ? ConfidenceState::Reliable : ConfidenceState::Unverified;
        return confidence;
    }

    // Paramètres relus dans la configuration : un JSON chargé après la construction remplace les valeurs par défaut. Un
    // paramètre absent (JSON écrit avant son ajout) garde la valeur par défaut de PhaseCorrelationInput.
    void PhaseCorrelationStepClass::readInput(PhaseCorrelationInput& input) const {
        auto readParameter = [this](const char* parameterName, auto& value) {
            try {
                value = getParameter(parameterName).get<std::decay_t<decltype(value)>>();
            } catch (const std::out_of_range&) {   // NOLINT(bugprone-empty-catch) : paramètre absent, valeur par défaut gardée
            }
        };
        auto& correlationParameters = input.parameters;
        readParameter("overlap", input.overlap);
        readParameter("verticalOverlap", input.verticalOverlap);
        readParameter("overlapCalibration", input.overlapCalibration);
        readParameter("level", input.level);
        readParameter("smoothingSigma", correlationParameters.smoothingSigma);
        readParameter("minimumPeakRatio", correlationParameters.minimumPeakRatio);
        readParameter("localSmoothingSigma", correlationParameters.localSmoothingSigma);
        readParameter("maximumLocalDeviation", correlationParameters.maximumLocalDeviation);
        readParameter("minimumPointSpacing", correlationParameters.minimumPointSpacing);
        readParameter("railMargin", correlationParameters.railMargin);
        readParameter("minimumValidFraction", correlationParameters.minimumValidFraction);
        readParameter("maximumPointCount", correlationParameters.maximumPointCount);
        readParameter("patchSize", correlationParameters.patchSize);
        readParameter("upsamplingFactor", correlationParameters.upsamplingFactor);
        readParameter("nccMin", input.confiance.nccMin);
        readParameter("dispersionMax", input.confiance.dispersionMax);
        readParameter("autosimMax", input.confiance.autosimMax);
    }

    // Lit et contrôle les paramètres. false : cause dans result["error"].
    bool PhaseCorrelationStepClass::loadInput(PhaseCorrelationInput& input) {
        try {
            readInput(input);
        } catch (const Json::exception& exception) {
            result["error"] = std::string("invalid option type: ") + exception.what();
            return false;
        }
        const std::string inputError = checkInput(input);
        if (!inputError.empty()) {
            result["error"] = inputError;
            return false;
        }
        if (!dataStore || !dataStore->has("tiles")) {
            result["error"] = "no tiles: run the import step first";
            return false;
        }
        return true;
    }

    // Étapes : 1. lire et contrôler les paramètres ; 2. créer l'algorithme ; 3. pour chaque tuile et chacune de ses
    // voisines (droite, dessous), lire les deux images, mesurer, ramener en pleine résolution ; 4. publier les résultats.
    bool PhaseCorrelationStepClass::execute() {
        output = {};
        result = Json::object();

        PhaseCorrelationInput input;
        if (!loadInput(input)) return false;

        // L'algorithme valide ses réglages à la construction (std::invalid_argument si l'un est incohérent).
        std::optional<PhaseCorrelationNs::PhaseCorrelationMatcherClass> matcher;
        try {
            matcher.emplace(input.parameters);
        } catch (const std::invalid_argument& exception) {
            result["error"] = std::string("invalid parameters: ") + exception.what();
            return false;
        }

        return measureAllTiles(input, *matcher);
    }

    bool PhaseCorrelationStepClass::measureAllTiles(const PhaseCorrelationInput& input,
                                                    PhaseCorrelationNs::PhaseCorrelationMatcherClass& matcher) {
        const MeasureContext context{input, matcher, findOverlapEstimates(*dataStore)};
        std::vector<PairRecord> records;
        const std::string error = measureAllPairs(context, dataStore->get<DataNs::TileList>("tiles"), records, result);
        if (!error.empty()) {
            result["error"] = error;
            return false;
        }

        publishRecords(records, output, result);
        result["level"] = input.level;
        result["pairs"] = output.pairs.size();
        // Aucune paire mesurée : on continue (liste vide) seulement si manual-matches fournit des paires.
        if (output.pairs.empty() && !allowsEmptyMatches()) {
            result["error"] = NO_PAIR_MEASURED;
            return false;
        }
        dataStore->replace("matches", output.pairs);   // pour les steps suivants (rejet des aberrants, placement global)
        return true;
    }

}
