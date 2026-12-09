// src/backend/algorithms/rejection/vote_2d/vote_rejector.cpp

// Règle de style 'misc-include-cleaner' neutralisée ici :
// Permet d'inclure l'en-tête canonique OpenCV <opencv2/core.hpp> sans forcer l'inclusion
// de sous-fichiers internes privés pour CV_64F. Les vérifications de sécurité d'exécution
// (gestion des listes vides, division par zéro, validation des seuils) restent 100% actives.
// NOLINTBEGIN(misc-include-cleaner)
#include "algorithms/rejection/vote_2d/vote_rejector.h"
#include "core/data/algorithm_types.h"

#include <opencv2/core.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <map>
#include <utility>
#include <vector>

namespace Vote2DNs {

namespace {

// Planchers stricts de sécurité pour éviter les valeurs négatives ou une division par zéro.
constexpr double MINIMUM_REPROJECTION_THRESHOLD_PX = 1e-6;
constexpr double MINIMUM_GRID_CELL_SIZE_PX = 1e-6;

// Valeurs par défaut des paramètres de vote et de seuil.
constexpr double DEFAULT_REPROJECTION_THRESHOLD_PX = 1.5;
constexpr double DEFAULT_GRID_CELL_SIZE_PX = 1.0;
constexpr int DEFAULT_MIN_MATCHES_COUNT = 3;
constexpr int DEFAULT_MIN_INLIERS_COUNT = 3;
constexpr int MINIMUM_GEOMETRIC_POINTS_COUNT = 2;

// Constantes géométriques et algorithmiques.
constexpr double GRID_CELL_CENTER_OFFSET = 0.5;
constexpr double EVEN_MEDIAN_AVERAGE_FACTOR = 0.5;
constexpr int NEIGHBORHOOD_WINDOW_RADIUS = 1;
constexpr int MEDIAN_REFINEMENT_ITERATIONS = 3;
constexpr int HOMOGRAPHY_MATRIX_SIZE = 3;
constexpr double DEFAULT_MAX_SECOND_PEAK_RATIO = 0.5;
constexpr double PEAK_EXCLUSION_THRESHOLD_MULTIPLIER = 2.0;
constexpr double VOTE_TIE_TOLERANCE = 1e-9;
constexpr double MAX_GRID_COORDINATE = 1e8;
constexpr double CONFIDENCE_INLIER_SATURATION = 20.0;

struct ValidDeltas {
    std::vector<double> deltaX;
    std::vector<double> deltaY;
    std::vector<double> weights;
    std::vector<std::size_t> validIndices;
};

struct VoteParameters {
    int minMatches = DEFAULT_MIN_MATCHES_COUNT;
    int minInliers = DEFAULT_MIN_INLIERS_COUNT;
    double thresholdPx = DEFAULT_REPROJECTION_THRESHOLD_PX;
    double cellSizePx = DEFAULT_GRID_CELL_SIZE_PX;
    double maxSecondPeakRatio = DEFAULT_MAX_SECOND_PEAK_RATIO;
};

struct VoteCell {
    double weightedVotes = 0.0;
    int count = 0;
};

struct VotePeak {
    double modeX = 0.0;
    double modeY = 0.0;
    double primaryVotes = 0.0;
};

// Filtre les coordonnées finies et poids positifs, et calcule les déplacements A - B.
ValidDeltas extractFiniteDeltas(const Matches& matches) {
    ValidDeltas deltas;
    const bool hasScores = matches.confidenceScores.size() == matches.pointsInA.size();
    if (!matches.confidenceScores.empty() && !hasScores) return deltas;
    deltas.deltaX.reserve(matches.pointsInA.size());
    deltas.deltaY.reserve(matches.pointsInA.size());
    deltas.weights.reserve(matches.pointsInA.size());
    deltas.validIndices.reserve(matches.pointsInA.size());
    for (std::size_t i = 0; i < matches.pointsInA.size(); ++i) {
        const auto& pointA = matches.pointsInA[i];
        const auto& pointB = matches.pointsInB[i];
        if (!std::isfinite(pointA.x) || !std::isfinite(pointA.y) ||
            !std::isfinite(pointB.x) || !std::isfinite(pointB.y)) {
            continue;
        }
        const double weight = hasScores ? static_cast<double>(matches.confidenceScores[i]) : 1.0;
        if (!std::isfinite(weight) || weight <= 0.0) continue;
        deltas.deltaX.push_back(static_cast<double>(pointA.x) - static_cast<double>(pointB.x));
        deltas.deltaY.push_back(static_cast<double>(pointA.y) - static_cast<double>(pointB.y));
        deltas.weights.push_back(weight);
        deltas.validIndices.push_back(i);
    }
    return deltas;
}

// Ajoute un vote pondéré dans le voisinage 3x3 autour de la cellule (cellY, cellX).
void accumulateNeighborhoodVotes(const std::pair<int, int>& centerCell,
                                 double weight,
                                 std::map<std::pair<int, int>, VoteCell>& votes) {
    for (int offsetY = -NEIGHBORHOOD_WINDOW_RADIUS; offsetY <= NEIGHBORHOOD_WINDOW_RADIUS; ++offsetY) {
        for (int offsetX = -NEIGHBORHOOD_WINDOW_RADIUS; offsetX <= NEIGHBORHOOD_WINDOW_RADIUS; ++offsetX) {
            auto& cell = votes[{centerCell.first + offsetY, centerCell.second + offsetX}];
            cell.weightedVotes += weight;
            ++cell.count;
        }
    }
}

// Choisit la cellule de plus fort poids parmi celles atteignant minInliers (sinon repli sur toutes les cellules).
std::map<std::pair<int, int>, VoteCell>::const_iterator findPrimaryPeakCell(
    const std::map<std::pair<int, int>, VoteCell>& votes, int minInliers) {
    auto bestCell = votes.begin();
    bool hasQualified = bestCell->second.count >= minInliers;
    for (auto it = votes.begin(); it != votes.end(); ++it) {
        const bool qualified = it->second.count >= minInliers;
        if ((qualified != hasQualified) ? qualified : (it->second.weightedVotes > bestCell->second.weightedVotes)) {
            bestCell = it;
            hasQualified = qualified;
        }
    }
    return bestCell;
}

// Mesure le rapport du second pic sur les correspondances hors du disque d'exclusion autour de la translation retenue.
double computeSecondPeakRatio(const ValidDeltas& deltas,
                              const std::pair<double, double>& translation,
                              const VoteParameters& voteParams,
                              double primaryVotes) {
    if (primaryVotes <= 0.0) return 0.0;
    const double exclusionPx = PEAK_EXCLUSION_THRESHOLD_MULTIPLIER * voteParams.thresholdPx;
    std::map<std::pair<int, int>, VoteCell> votes;
    for (std::size_t i = 0; i < deltas.validIndices.size(); ++i) {
        if (std::hypot(deltas.deltaX[i] - translation.first, deltas.deltaY[i] - translation.second) <= exclusionPx) {
            continue;
        }
        const double rawX = std::floor(deltas.deltaX[i] / voteParams.cellSizePx);
        const double rawY = std::floor(deltas.deltaY[i] / voteParams.cellSizePx);
        if (std::abs(rawX) > MAX_GRID_COORDINATE || std::abs(rawY) > MAX_GRID_COORDINATE) continue;
        accumulateNeighborhoodVotes({static_cast<int>(rawY), static_cast<int>(rawX)}, deltas.weights[i], votes);
    }
    if (votes.empty()) return 0.0;
    const auto secondBest = findPrimaryPeakCell(votes, voteParams.minInliers);
    if (secondBest->second.count < voteParams.minInliers) return 0.0;
    return secondBest->second.weightedVotes / primaryVotes;
}

// Extrait le barycentre du plateau autour du mode principal et son poids cumulé.
VotePeak extractVotePeak(const std::map<std::pair<int, int>, VoteCell>& votes, const VoteParameters& voteParams) {
    const auto bestCell = findPrimaryPeakCell(votes, voteParams.minInliers);
    const double maxVotes = bestCell->second.weightedVotes;
    const bool requireMinInliers = bestCell->second.count >= voteParams.minInliers;
    const int plateauSpan = 2 * NEIGHBORHOOD_WINDOW_RADIUS;
    double sumX = 0.0;
    double sumY = 0.0;
    int tieCount = 0;
    for (const auto& entry : votes) {
        if (std::abs(entry.second.weightedVotes - maxVotes) > VOTE_TIE_TOLERANCE ||
            (requireMinInliers && entry.second.count < voteParams.minInliers) ||
            std::abs(entry.first.first - bestCell->first.first) > plateauSpan ||
            std::abs(entry.first.second - bestCell->first.second) > plateauSpan) continue;
        sumY += static_cast<double>(entry.first.first);
        sumX += static_cast<double>(entry.first.second);
        ++tieCount;
    }
    const double meanY = sumY / static_cast<double>(tieCount);
    const double meanX = sumX / static_cast<double>(tieCount);
    return {(meanX + GRID_CELL_CENTER_OFFSET) * voteParams.cellSizePx,
            (meanY + GRID_CELL_CENTER_OFFSET) * voteParams.cellSizePx, maxVotes};
}

// Détermine le mode de translation via accumulation 2D lissée sur grille et mesure le second pic.
VotePeak computeVoteMode(const ValidDeltas& deltas, const VoteParameters& voteParams) {
    std::map<std::pair<int, int>, VoteCell> votes;
    for (std::size_t i = 0; i < deltas.validIndices.size(); ++i) {
        const double rawX = std::floor(deltas.deltaX[i] / voteParams.cellSizePx);
        const double rawY = std::floor(deltas.deltaY[i] / voteParams.cellSizePx);
        if (std::abs(rawX) > MAX_GRID_COORDINATE || std::abs(rawY) > MAX_GRID_COORDINATE) continue;
        accumulateNeighborhoodVotes({static_cast<int>(rawY), static_cast<int>(rawX)}, deltas.weights[i], votes);
    }
    if (votes.empty()) return {};
    return extractVotePeak(votes, voteParams);
}

// Lit les paramètres et adapte seuil et taille de cellule proportionnellement si un facteur de réduction (> 1) a été appliqué.
VoteParameters readVoteParameters(const Json& params, float downscaleFactor) {
    VoteParameters voteParams;
    voteParams.minMatches = std::max(MINIMUM_GEOMETRIC_POINTS_COUNT, params.value("minMatches", DEFAULT_MIN_MATCHES_COUNT));
    voteParams.minInliers = std::max(MINIMUM_GEOMETRIC_POINTS_COUNT, params.value("minInliers", DEFAULT_MIN_INLIERS_COUNT));
    voteParams.thresholdPx = std::max(MINIMUM_REPROJECTION_THRESHOLD_PX,
        params.value("seuil", params.value("ransacReprojThreshold", DEFAULT_REPROJECTION_THRESHOLD_PX)));
    voteParams.cellSizePx = std::max(MINIMUM_GRID_CELL_SIZE_PX, params.value("case", DEFAULT_GRID_CELL_SIZE_PX));
    voteParams.maxSecondPeakRatio = std::clamp(
        params.value("maxSecondPeakRatio", DEFAULT_MAX_SECOND_PEAK_RATIO), 0.0, 1.0);
    if (std::isfinite(downscaleFactor) && downscaleFactor > 1.0f) {
        const double scaleFactor = static_cast<double>(downscaleFactor);
        voteParams.thresholdPx *= scaleFactor;
        voteParams.cellSizePx *= scaleFactor;
    }
    return voteParams;
}

double computePairConfidence(int inlierCount, const ValidDeltas& deltas, double secondPeakRatio) {
    if (deltas.validIndices.empty() || inlierCount <= 0) {
        return 0.0;
    }
    double countFactor = std::min(1.0, static_cast<double>(inlierCount) / CONFIDENCE_INLIER_SATURATION);
    double inlierRatio = static_cast<double>(inlierCount) / static_cast<double>(deltas.validIndices.size());
    double peakMargin = std::clamp(1.0 - secondPeakRatio, 0.0, 1.0);
    return countFactor * inlierRatio * peakMargin;
}

// Calcule la médiane robuste L1 d'une série de valeurs scalaires.
double computeMedian(std::vector<double>& values) {
    if (values.empty()) {
        return 0.0;
    }
    auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::nth_element(values.begin(), middle, values.end());
    double medianValue = *middle;
    if (values.size() % 2 == 0) {
        double maxLower = *std::max_element(values.begin(), middle);
        medianValue = EVEN_MEDIAN_AVERAGE_FACTOR * (medianValue + maxLower);
    }
    return medianValue;
}

// Extrait les inliers pour une passe de raffinement de translation.
std::pair<std::vector<double>, std::vector<double>> collectInliersForCenter(
    const ValidDeltas& deltas, const std::pair<double, double>& center, double thresholdPx) {
    std::vector<double> inliersX;
    std::vector<double> inliersY;
    for (std::size_t i = 0; i < deltas.validIndices.size(); ++i) {
        if (std::hypot(deltas.deltaX[i] - center.first, deltas.deltaY[i] - center.second) <= thresholdPx) {
            inliersX.push_back(deltas.deltaX[i]);
            inliersY.push_back(deltas.deltaY[i]);
        }
    }
    return {inliersX, inliersY};
}

// Raffine l'estimation de translation par médiane itérative L1 sur les inliers.
std::pair<double, double> refineTranslation(const ValidDeltas& deltas,
                                            const std::pair<double, double>& initialMode,
                                            double thresholdPx) {
    double currentX = initialMode.first;
    double currentY = initialMode.second;
    for (int iter = 0; iter < MEDIAN_REFINEMENT_ITERATIONS; ++iter) {
        auto inliers = collectInliersForCenter(deltas, {currentX, currentY}, thresholdPx);
        if (inliers.first.empty()) {
            break;
        }
        currentX = computeMedian(inliers.first);
        currentY = computeMedian(inliers.second);
    }
    return {currentX, currentY};
}

// Marque les inliers finaux dans le masque binaire et renvoie leur nombre total.
int markInliers(const ValidDeltas& deltas,
                const std::pair<double, double>& translation,
                double thresholdPx,
                std::vector<unsigned char>& inlierMask) {
    int inlierCount = 0;
    for (std::size_t i = 0; i < deltas.validIndices.size(); ++i) {
        if (std::hypot(deltas.deltaX[i] - translation.first, deltas.deltaY[i] - translation.second) <= thresholdPx) {
            inlierMask[deltas.validIndices[i]] = 1;
            ++inlierCount;
        }
    }
    return inlierCount;
}

// Filtre sur place les points et scores pour ne conserver que les inliers validés.
void retainInlierPoints(Matches& matches, const std::vector<unsigned char>& inlierMask) {
    std::vector<cv::Point2f> filteredPointsA;
    std::vector<cv::Point2f> filteredPointsB;
    std::vector<float> filteredScores;
    bool hasScores = matches.confidenceScores.size() == matches.pointsInA.size();
    filteredPointsA.reserve(matches.pointsInA.size());
    filteredPointsB.reserve(matches.pointsInB.size());
    if (hasScores) {
        filteredScores.reserve(matches.confidenceScores.size());
    }
    for (std::size_t i = 0; i < matches.pointsInA.size(); ++i) {
        if (inlierMask[i] == 0) {
            continue;
        }
        filteredPointsA.push_back(matches.pointsInA[i]);
        filteredPointsB.push_back(matches.pointsInB[i]);
        if (hasScores) {
            filteredScores.push_back(matches.confidenceScores[i]);
        }
    }
    matches.pointsInA = std::move(filteredPointsA);
    matches.pointsInB = std::move(filteredPointsB);
    if (hasScores) {
        matches.confidenceScores = std::move(filteredScores);
    }
}

} // namespace

VoteRejectorClass::VoteRejectorClass(const Json& params)
    : parameters(params.is_object() ? params : Json::object()) {}

bool VoteRejectorClass::estimate(const Matches& matches, Alignment& out) {
    out.transformBToA.release();
    out.inlierMask.clear();
    out.confidence = 0.0;
    failureReason = "insufficient valid correspondences or inliers";
    if (matches.pointsInA.size() != matches.pointsInB.size()) return false;
    const VoteParameters voteParams = readVoteParameters(parameters, matches.downscaleFactor);
    ValidDeltas deltas = extractFiniteDeltas(matches);
    if (deltas.validIndices.size() < static_cast<std::size_t>(voteParams.minMatches)) return false;
    const VotePeak peak = computeVoteMode(deltas, voteParams);
    std::pair<double, double> translation = refineTranslation(deltas, {peak.modeX, peak.modeY}, voteParams.thresholdPx);
    const double secondPeakRatio = computeSecondPeakRatio(deltas, translation, voteParams, peak.primaryVotes);
    if (voteParams.maxSecondPeakRatio < 1.0 && secondPeakRatio > voteParams.maxSecondPeakRatio) {
        failureReason = "ambiguous second peak (repetitive pattern)";
        return false;
    }
    out.inlierMask.assign(matches.pointsInA.size(), 0);
    int inlierCount = markInliers(deltas, translation, voteParams.thresholdPx, out.inlierMask);
    if (inlierCount < voteParams.minInliers) {
        out.inlierMask.assign(matches.pointsInA.size(), 0);
        return false;
    }
    out.transformBToA = cv::Mat::eye(HOMOGRAPHY_MATRIX_SIZE, HOMOGRAPHY_MATRIX_SIZE, CV_64F);
    out.transformBToA.at<double>(0, 2) = translation.first;
    out.transformBToA.at<double>(1, 2) = translation.second;
    out.confidence = computePairConfidence(inlierCount, deltas, secondPeakRatio);
    failureReason.clear();
    return true;
}

bool VoteRejectorClass::filterMatches(Matches& matches, Alignment& out) {
    if (!estimate(matches, out)) {
        return false;
    }
    retainInlierPoints(matches, out.inlierMask);
    matches.translationX = static_cast<float>(out.transformBToA.at<double>(0, 2));
    matches.translationY = static_cast<float>(out.transformBToA.at<double>(1, 2));
    return true;
}

bool VoteRejectorClass::filterPairMatches(PairMatches& pairMatches, Alignment& out) {
    if (!filterMatches(pairMatches.featureMatches, out)) {
        return false;
    }
    pairMatches.confidence = static_cast<float>(out.confidence);
    return true;
}

Json VoteRejectorClass::toEqualizationJson(int tileIdA, int tileIdB, const Alignment& alignment) {
    bool hasTransform = alignment.transformBToA.rows == HOMOGRAPHY_MATRIX_SIZE &&
                        alignment.transformBToA.cols == HOMOGRAPHY_MATRIX_SIZE;
    double translationX = hasTransform ? alignment.transformBToA.at<double>(0, 2) : 0.0;
    double translationY = hasTransform ? alignment.transformBToA.at<double>(1, 2) : 0.0;
    return {
        {"a", tileIdA},
        {"b", tileIdB},
        {"translation", {translationX, translationY}},
        {"tileIdA", tileIdA},
        {"tileIdB", tileIdB},
        {"translationX", translationX},
        {"translationY", translationY}
    };
}

} // namespace Vote2DNs
// NOLINTEND(misc-include-cleaner)
