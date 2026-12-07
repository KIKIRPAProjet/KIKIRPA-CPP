// src/backend/algorithms/stitching/phase_correlation/preparation.cpp
#include "algorithms/stitching/phase_correlation/preparation.h"

#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "core/data/algorithm_types.h"

#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

namespace PhaseCorrelationNs {

    using DataNs::Direction;

    namespace {

        // Seuils de findContentRectangle (part de pixels pleins)
        constexpr double MINIMUM_COLUMN_FILL = 0.1;   // en dessous : colonne presque vide, retirée
        constexpr double MINIMUM_LINE_FILL = 0.5;     // en dessous : ligne / colonne à moitié vide, retirée
        constexpr int MINIMUM_CONTENT_SIDE = 32;      // px : zone commune plus petite = mesure peu fiable
        constexpr int MINIMUM_PATCH_SIZE = 8;
        constexpr double MINIMUM_RAIL_MARGIN = 48.0;  // px : marge du rail par défaut minimale
        constexpr double MAXIMUM_AUTOMATIC_MARGIN_FRACTION = 0.5;   // au-delà, la marge dépasse la moitié de la tuile
        constexpr double SATURATION_FRACTION = 0.998; // gris ≥ cette part du maximum du type : pixel saturé (reflet)
        constexpr int EROSION_RADIUS = 4;             // px rognés autour des pixels vides ou saturés
        constexpr double SECOND_PASS_MARGIN = 4.0;    // px : écart maximal permis à la translation de la première passe
        constexpr std::uint8_t MASK_VALUE_MAX = 255;
        constexpr std::uint8_t MASK_VISITED_VALUE = 128;

        // Côté opposé (Top ↔ Bottom, Left ↔ Right).
        Direction oppositeDirection(Direction direction) {
            switch (direction) {
                case Direction::Top:    return Direction::Bottom;
                case Direction::Bottom: return Direction::Top;
                case Direction::Left:   return Direction::Right;
                case Direction::Right:  return Direction::Left;
            }
            return direction;
        }

        // Rectangle de la bande de recouvrement d'une tuile de taille `tileSize` sur le côté `side`.
        cv::Rect stripRectangle(cv::Size tileSize, Direction side, double overlapFraction) {
            const int height = tileSize.height, width = tileSize.width;
            const int stripHeight = static_cast<int>(height * overlapFraction);
            const int stripWidth = static_cast<int>(width * overlapFraction);
            switch (side) {
                case Direction::Top:    return {0, 0, width, stripHeight};
                case Direction::Bottom: return {0, height - stripHeight, width, stripHeight};
                case Direction::Left:   return {0, 0, stripWidth, height};
                case Direction::Right:  return {width - stripWidth, 0, stripWidth, height};
            }
            return {};
        }

        bool regionFitsTile(const cv::Mat& image, cv::Point origin, cv::Size tileSize) {
            return origin.x >= 0 && origin.y >= 0 && origin.x <= tileSize.width && origin.y <= tileSize.height &&
                   image.cols <= tileSize.width - origin.x && image.rows <= tileSize.height - origin.y;
        }

        void expandReadAreas(NominalBandRects& rectangles, Direction direction, cv::Size tileSize, int marginPixels) {
            switch (direction) {
                case Direction::Right:
                    rectangles.readA.x = std::max(0, rectangles.stripA.x - marginPixels);
                    rectangles.readA.width = tileSize.width - rectangles.readA.x;
                    rectangles.readB.width = std::min(tileSize.width, rectangles.stripB.width + marginPixels);
                    break;
                case Direction::Left:
                    rectangles.readA.width = std::min(tileSize.width, rectangles.stripA.width + marginPixels);
                    rectangles.readB.x = std::max(0, rectangles.stripB.x - marginPixels);
                    rectangles.readB.width = tileSize.width - rectangles.readB.x;
                    break;
                case Direction::Bottom:
                    rectangles.readA.y = std::max(0, rectangles.stripA.y - marginPixels);
                    rectangles.readA.height = tileSize.height - rectangles.readA.y;
                    rectangles.readB.height = std::min(tileSize.height, rectangles.stripB.height + marginPixels);
                    break;
                case Direction::Top:
                    rectangles.readA.height = std::min(tileSize.height, rectangles.stripA.height + marginPixels);
                    rectangles.readB.y = std::max(0, rectangles.stripB.y - marginPixels);
                    rectangles.readB.height = tileSize.height - rectangles.readB.y;
                    break;
            }
        }

        // Un bord (ligne ou colonne d'un pixel) d'une région, et s'il est aussi un bord réel de sa tuile.
        struct RegionEdge {
            cv::Rect line;
            bool isTileEdge;
        };

        // Les quatre bords de `regionInTile`, en coordonnées de la région.
        std::array<RegionEdge, 4> regionEdges(const cv::Rect& regionInTile, cv::Size tileSize) {
            const int height = regionInTile.height, width = regionInTile.width;
            return {{{cv::Rect(0, 0, width, 1), regionInTile.y == 0},
                     {cv::Rect(0, height - 1, width, 1), regionInTile.br().y == tileSize.height},
                     {cv::Rect(0, 0, 1, height), regionInTile.x == 0},
                     {cv::Rect(width - 1, 0, 1, height), regionInTile.br().x == tileSize.width}}};
        }

        // Marque MASK_VISITED_VALUE les pixels vides reliés (4-connexité) à un pixel vide de `line`.
        void floodFromLine(cv::Mat& emptyMask, cv::Rect line) {
            for (int row = line.y; row < line.y + line.height; ++row)
                for (int column = line.x; column < line.x + line.width; ++column)
                    if (emptyMask.at<std::uint8_t>(row, column) == MASK_VALUE_MAX)
                        cv::floodFill(emptyMask, cv::Point(column, row), cv::Scalar(MASK_VISITED_VALUE), nullptr,
                                      cv::Scalar(), cv::Scalar(), 4);
        }

        struct OutsideMask {
            cv::Mat mask;      // 255 = hors de l'œuvre
            bool isComplete;   // false : des pixels vides touchent un bord de découpe sans être reliés à un bord réel
        };

        // Masque des pixels à 0 (tous les canaux) reliés à un bord réel de la tuile : la zone hors de l'œuvre.
        OutsideMask computeOutsideMask(const cv::Mat& region, cv::Point origin, cv::Size tileSize) {
            // Un pixel noir à l'intérieur de la peinture (ombre bouchée à 0) qui ne touche pas le bord reste une donnée.
            cv::Mat emptyMask;
            cv::inRange(region, cv::Scalar::all(0), cv::Scalar::all(0), emptyMask);   // 255 si tous les canaux valent 0

            // Une lecture partielle peut commencer ou finir à l'intérieur de la tuile : ces bords de découpe ne
            // doivent pas transformer en extérieur les pixels noirs de la peinture.
            const auto edges = regionEdges(cv::Rect(origin, emptyMask.size()), tileSize);
            for (const RegionEdge& edge : edges)
                if (edge.isTileEdge) floodFromLine(emptyMask, edge.line);

            // Une zone vide reliée à un bord réel seulement hors de la région en sort forcément par un bord de découpe :
            // s'il n'y reste aucun pixel vide non marqué, le masque est celui de la tuile entière.
            bool isComplete = true;
            for (const RegionEdge& edge : edges)
                if (!edge.isTileEdge && cv::countNonZero(emptyMask(edge.line) == MASK_VALUE_MAX) > 0) isComplete = false;
            return {emptyMask == MASK_VISITED_VALUE, isComplete};
        }

        // Plus grande valeur d'un pixel pour la profondeur OpenCV `depth` (255, 65535… ; 1 pour un flottant).
        double maximumValueOfDepth(int depth) {
            // Les tuiles flottantes sont supposées normalisées entre 0 et 1
            switch (depth) {
                case CV_8U:  return std::numeric_limits<uint8_t>::max();
                case CV_8S:  return std::numeric_limits<int8_t>::max();
                case CV_16U: return std::numeric_limits<uint16_t>::max();
                case CV_16S: return std::numeric_limits<int16_t>::max();
                case CV_32S: return std::numeric_limits<int32_t>::max();
                default:     return 1.0;
            }
        }

        struct MaskedImage {
            const cv::Mat& pixels;
            const cv::Mat& outsideMask;
        };

        cv::Mat toLuminance(const cv::Mat& pixels) {
            // Pas de normalisation par percentiles comme dans le Python : la corrélation de phase (phase seule)
            // et la NCC sont insensibles à une transformation affine de l'intensité.
            cv::Mat luminance;
            pixels.convertTo(luminance, CV_64F);   // pas de mise à l'échelle : la dynamique 16 bits est conservée
            if (luminance.channels() > 1) {      // tuile couleur : moyenne des canaux
                cv::Mat grey;
                cv::transform(luminance, grey, cv::Mat(1, luminance.channels(), CV_64F, cv::Scalar(1.0 / luminance.channels())));
                luminance = grey;
            }
            return luminance;
        }

        void maskOutsideAndSaturated(cv::Mat& luminance, const cv::Mat& outsideMask, int depth) {
            luminance.setTo(std::numeric_limits<double>::quiet_NaN(), outsideMask);
            // Pixels saturés (reflets) : l'écrêtage efface la texture, et la tache claire n'est pas au même endroit
            // dans les deux tuiles ; elle attirerait le pic vers un faux décalage.
            luminance.setTo(std::numeric_limits<double>::quiet_NaN(),
                            luminance >= SATURATION_FRACTION * maximumValueOfDepth(depth));
        }

        void erodeInvalidBorders(cv::Mat& luminance) {
            // La transition entre une zone retirée et la peinture (quelques px sombres ou très clairs, non retirés)
            // est au même endroit dans les deux tuiles : elle formerait un faux détail commun, de décalage nul.
            // On la rogne. Le bord de l'image n'est pas érodé (valeur de bord par défaut de cv::erode).
            cv::Mat validMask = PreparationClass::computeValidMask(luminance);
            if (cv::countNonZero(validMask) < static_cast<int>(validMask.total())) {
                cv::Mat erodedMask;
                cv::erode(validMask, erodedMask,
                          cv::getStructuringElement(cv::MORPH_RECT,
                                                    cv::Size(2 * EROSION_RADIUS + 1, 2 * EROSION_RADIUS + 1)));
                luminance.setTo(std::numeric_limits<double>::quiet_NaN(), ~erodedMask);
            }
        }

        void maskUniformImage(cv::Mat& luminance) {
            const cv::Mat validMask = PreparationClass::computeValidMask(luminance);
            double lowestValue = 0, highestValue = 0;
            if (cv::countNonZero(validMask) > 0)
                cv::minMaxLoc(luminance, &lowestValue, &highestValue, nullptr, nullptr, validMask);
            if (highestValue == lowestValue) luminance.setTo(std::numeric_limits<double>::quiet_NaN());
        }

        // Gris float64 ; zones extérieures, pixels saturés et pixels érodés → NaN ; zone uniforme → tout NaN.
        cv::Mat convertToGrey(const MaskedImage& tile) {
            cv::Mat luminance = toLuminance(tile.pixels);
            maskOutsideAndSaturated(luminance, tile.outsideMask, tile.pixels.depth());
            erodeInvalidBorders(luminance);
            maskUniformImage(luminance);
            return luminance;
        }

        std::vector<int> columnsAboveThreshold(const cv::Mat& filledFraction, double threshold) {
            std::vector<int> columns;
            cv::Mat columnMeans;
            cv::reduce(filledFraction, columnMeans, 0, cv::REDUCE_AVG);
            for (int column = 0; column < filledFraction.cols; ++column)
                if (columnMeans.at<double>(0, column) > threshold) columns.push_back(column);
            return columns;
        }

        std::vector<int> rowsAboveThreshold(const cv::Mat& filledFraction, const std::vector<int>& columns,
                                            double threshold) {
            std::vector<int> rows;
            for (int row = 0; row < filledFraction.rows; ++row) {
                const double* rowValues = filledFraction.ptr<double>(row);
                double rowSum = 0;
                for (int column : columns) rowSum += rowValues[column];
                if (rowSum / static_cast<double>(columns.size()) > threshold) rows.push_back(row);
            }
            return rows;
        }

        std::vector<int> columnsAboveRowThreshold(const cv::Mat& filledFraction, const std::vector<int>& rows,
                                                  double threshold) {
            std::vector<double> columnSums(static_cast<std::size_t>(filledFraction.cols), 0.0);
            for (int row : rows) {
                const double* rowValues = filledFraction.ptr<double>(row);
                for (int column = 0; column < filledFraction.cols; ++column) columnSums[column] += rowValues[column];
            }
            std::vector<int> columns;
            for (int column = 0; column < filledFraction.cols; ++column)
                if (columnSums[column] / static_cast<double>(rows.size()) > threshold) columns.push_back(column);
            return columns;
        }

        // Rectangle où les deux images ont du contenu ; vide si moins de MINIMUM_CONTENT_SIDE px de côté.
        std::optional<cv::Rect> findContentRectangle(const cv::Mat& imageA, const cv::Mat& imageB) {
            // Le bord d'une zone vide est au même endroit dans les deux bandes : on le coupe,
            // sinon il crée un faux pic à décalage nul.
            cv::Mat filledFraction;
            cv::Mat(PreparationClass::computeValidMask(imageA) & PreparationClass::computeValidMask(imageB))
                .convertTo(filledFraction, CV_64F, 1.0 / MASK_VALUE_MAX);
            std::vector<int> keptColumns = columnsAboveThreshold(filledFraction, MINIMUM_COLUMN_FILL);
            if (keptColumns.empty()) return std::nullopt;
            std::vector<int> keptRows = rowsAboveThreshold(filledFraction, keptColumns, MINIMUM_LINE_FILL);
            if (!keptRows.empty())
                keptColumns = columnsAboveRowThreshold(filledFraction, keptRows, MINIMUM_LINE_FILL);

            if (keptRows.empty() || keptColumns.empty()) return std::nullopt;
            if (keptRows.back() - keptRows.front() < MINIMUM_CONTENT_SIDE ||
                keptColumns.back() - keptColumns.front() < MINIMUM_CONTENT_SIDE)
                return std::nullopt;
            return cv::Rect(keptColumns.front(), keptRows.front(),
                            keptColumns.back() - keptColumns.front() + 1, keptRows.back() - keptRows.front() + 1);
        }

        bool hasEnoughCommonPixels(const cv::Mat& stripA, const cv::Mat& stripB, double minimumValidFraction) {
            const cv::Mat commonValidMask = PreparationClass::computeValidMask(stripA) &
                                           PreparationClass::computeValidMask(stripB);
            const double validFraction = cv::countNonZero(commonValidMask) / static_cast<double>(stripA.total());
            return validFraction >= minimumValidFraction;
        }

        // Zones à corréler et repère de la mesure (voir Strips).
        struct StripRequest {
            cv::Rect rectangleA, rectangleB;   // même taille, dans les images de la paire orientée
            cv::Point2d origin;
            double searchMargin;
        };

        // Zones `rectangleA` de A et `rectangleB` de B en gris ; vide si le contenu est insuffisant.
        std::optional<Strips> prepareStrips(const OrientedPair& pair, const StripRequest& request,
                                            const Parameters& parameters) {
            const cv::Rect& rectangleA = request.rectangleA;
            const cv::Rect& rectangleB = request.rectangleB;
            if (rectangleA.width < 2 || rectangleA.height < 2) return std::nullopt;
            const cv::Mat stripA = convertToGrey({pair.imageA(rectangleA), pair.outsideMaskA(rectangleA)});
            const cv::Mat stripB = convertToGrey({pair.imageB(rectangleB), pair.outsideMaskB(rectangleB)});

            // Bandes surtout faites de fond ou de reflets : le peu qui reste ne suffit pas à une mesure fiable
            if (!hasEnoughCommonPixels(stripA, stripB, parameters.minimumValidFraction)) return std::nullopt;

            // Même découpe dans les deux bandes : le décalage résiduel mesuré n'en est pas modifié
            const auto contentRectangle = findContentRectangle(stripA, stripB);
            if (!contentRectangle) return std::nullopt;

            Strips strips;
            strips.stripA = stripA(*contentRectangle);
            strips.stripB = stripB(*contentRectangle);
            strips.origin = request.origin;
            strips.searchMargin = request.searchMargin;
            return strips;
        }

    }

    void PreparationClass::validateParameters(const Parameters& parameters) {
        // Vérifié une fois à la construction : une valeur hors domaine est une erreur de configuration,
        // pas un échec de mesure, d'où l'exception plutôt qu'un false dans match()
        if (parameters.maximumPointCount < 0 || parameters.patchSize < MINIMUM_PATCH_SIZE || parameters.smoothingSigma < 0 ||
            parameters.localSmoothingSigma < 0 || parameters.maximumLocalDeviation < 0 || parameters.minimumPointSpacing < 0 ||
            parameters.railMargin < 0 || parameters.minimumValidFraction < 0 || parameters.minimumValidFraction > 1 ||
            parameters.upsamplingFactor < 1 || !(parameters.automaticRailMarginFraction > 0) ||
            parameters.automaticRailMarginFraction > MAXIMUM_AUTOMATIC_MARGIN_FRACTION)
            throw std::invalid_argument("phase-correlation: invalid parameter (nbPoints >= 0, fenetre >= 8, "
                                        "facteurDft >= 1, fractionValideMin in [0, 1], "
                                        "lissage, lissageLocal, ecartMax, espacementMin, marge >= 0, "
                                        "automaticRailMarginFraction in ]0, 0.5])");
    }

    std::optional<OrientedPair> PreparationClass::orientPair(const cv::Mat& imageA, const cv::Mat& imageB,
                                                             const DataNs::PairContext& context) {
        return orientPair(imageA, imageB, context, {imageA.size(), cv::Point(), cv::Point()});
    }

    std::optional<OrientedPair> PreparationClass::orientPair(const cv::Mat& imageA, const cv::Mat& imageB,
                                                             const DataNs::PairContext& context,
                                                             const RegionGeometry& geometry) {
        const cv::Size tileSize = geometry.tileSize;
        if (imageA.empty() || imageB.empty() || imageA.size() != imageB.size() || tileSize.width <= 0 ||
            tileSize.height <= 0 || context.overlapFraction <= 0.f || context.overlapFraction > 1.f)
            return std::nullopt;
        if (!regionFitsTile(imageA, geometry.originA, tileSize) || !regionFitsTile(imageB, geometry.originB, tileSize))
            return std::nullopt;

        // B en haut ou à gauche : on se ramène au cas bas / droite en échangeant A et B
        const bool isSwapped = context.direction == Direction::Top || context.direction == Direction::Left;
        OrientedPair pair;
        pair.imageA = isSwapped ? imageB : imageA;
        pair.imageB = isSwapped ? imageA : imageB;
        pair.tileSize = tileSize;
        pair.originA = isSwapped ? geometry.originB : geometry.originA;
        pair.originB = isSwapped ? geometry.originA : geometry.originB;
        const OutsideMask outsideA = computeOutsideMask(pair.imageA, pair.originA, tileSize);
        const OutsideMask outsideB = computeOutsideMask(pair.imageB, pair.originB, tileSize);
        pair.outsideMaskA = outsideA.mask;
        pair.outsideMaskB = outsideB.mask;
        pair.isOutsideMaskComplete = outsideA.isComplete && outsideB.isComplete;
        pair.direction = isSwapped ? oppositeDirection(context.direction) : context.direction;
        pair.isSwapped = isSwapped;
        return pair;
    }

    NominalBandRects PreparationClass::nominalBandRects(Direction direction, cv::Size tileSize,
                                                         double overlapFraction, double margin) {
        if (tileSize.width <= 0 || tileSize.height <= 0 || !std::isfinite(overlapFraction) ||
            overlapFraction <= 0 || overlapFraction > 1 || !std::isfinite(margin) || margin < 0)
            return {};

        const cv::Rect stripA = stripRectangle(tileSize, direction, overlapFraction);
        const cv::Rect stripB = stripRectangle(tileSize, oppositeDirection(direction), overlapFraction);
        if (stripA.empty() || stripB.empty()) return {};

        const int maximumMargin = std::max(tileSize.width, tileSize.height);
        const int marginPixels = static_cast<int>(std::ceil(std::min(margin, static_cast<double>(maximumMargin))));
        NominalBandRects rectangles{stripA, stripB, stripA, stripB, stripA.tl() - stripB.tl()};
        expandReadAreas(rectangles, direction, tileSize, marginPixels);
        return rectangles;
    }

    double PreparationClass::computeRailMargin(cv::Size tileSize, Direction direction, const Parameters& parameters) {
        if (parameters.railMargin > 0) return parameters.railMargin;
        const int tileLength = direction == Direction::Bottom || direction == Direction::Top ? tileSize.height
                                                                                              : tileSize.width;
        return std::max(parameters.automaticRailMarginFraction * tileLength, MINIMUM_RAIL_MARGIN);
    }

    cv::Point2d PreparationClass::orientTranslation(const OrientedPair& pair, cv::Point2d translation) {
        // Échanger A et B revient à placer A dans le repère de B : la translation change de signe
        return pair.isSwapped ? -translation : translation;
    }

    std::optional<Strips> PreparationClass::extractNominalStrips(const OrientedPair& pair, double overlapFraction,
                                                                 const Parameters& parameters) {
        // On corrèle seulement les deux bandes censées se recouvrir (recouvrement nominal du rail),
        // pas les tuiles entières : ailleurs, le contenu est différent et brouillerait le pic.
        const double searchMargin = computeRailMargin(pair.tileSize, pair.direction, parameters);
        const NominalBandRects rectangles = nominalBandRects(pair.direction, pair.tileSize, overlapFraction, searchMargin);
        if (rectangles.stripA.empty() || rectangles.stripB.empty()) return std::nullopt;
        // Les bandes sont prises au recouvrement nominal : le décalage résiduel attendu est nul,
        // et la marge du rail le borne directement
        return extractNominalStrips(pair, rectangles, parameters);
    }

    std::optional<Strips> PreparationClass::extractNominalStrips(const OrientedPair& pair,
                                                                 const NominalBandRects& rectangles,
                                                                 const Parameters& parameters) {
        return prepareStrips(pair,
                             {rectangles.stripA, rectangles.stripB, rectangles.origin,
                              computeRailMargin(pair.tileSize, pair.direction, parameters)},
                             parameters);
    }

    std::optional<Strips> PreparationClass::extractCommonArea(const OrientedPair& pair, cv::Point2d translation,
                                                              const Parameters& parameters) {
        // Les deux images montrent la même partie de la peinture, à l'erreur de la première passe près : tout leur
        // contenu se correspond. Rien n'est perdu quand le recouvrement réel dépasse le nominal, et aucun contenu
        // sans correspondance n'affaiblit le pic quand il est plus petit.
        const auto [rectangleA, rectangleB] = OverlapEstimationNs::OverlapEstimatorClass::computeCommonAreas(
            pair.imageA.size(), pair.imageB.size(), translation);
        // Le décalage résiduel est mesuré autour de la translation arrondie : il est de l'ordre du pixel
        return prepareStrips(pair,
                             {rectangleA, rectangleB, cv::Point2d(rectangleA.tl() - rectangleB.tl()), SECOND_PASS_MARGIN},
                             parameters);
    }

    std::optional<Overlap> PreparationClass::extractOverlap(const OrientedPair& pair, const Measurement& measurement,
                                                            const Parameters& parameters) {
        // Parties de A et de B qui se superposent quand B est placée à la translation globale arrondie
        const auto [areaA, areaB] = OverlapEstimationNs::OverlapEstimatorClass::computeCommonAreas(
            pair.imageA.size(), pair.imageB.size(), {measurement.translationX, measurement.translationY});

        // Un patch centré sur un candidat, puis décalé de la correction locale, doit rester dans la zone
        const int borderMargin = parameters.patchSize / 2 + static_cast<int>(std::ceil(parameters.maximumLocalDeviation)) + 1;
        if (areaA.height < parameters.patchSize + 2 * borderMargin || areaA.width < parameters.patchSize + 2 * borderMargin)
            return std::nullopt;

        Overlap overlap;
        overlap.regionA = convertToGrey({pair.imageA(areaA), pair.outsideMaskA(areaA)});
        overlap.regionB = convertToGrey({pair.imageB(areaB), pair.outsideMaskB(areaB)});
        overlap.originInA = areaA.tl();
        overlap.roundedTranslation = areaA.tl() - areaB.tl();
        overlap.borderMargin = borderMargin;
        return overlap;
    }

    cv::Mat PreparationClass::computeValidMask(const cv::Mat& image) {
        return image == image;   // NaN != NaN
    }

    cv::Mat PreparationClass::fillEmptyPixels(const cv::Mat& image) {
        const cv::Mat validMask = computeValidMask(image);
        cv::Mat filledImage = image.clone();
        filledImage.setTo(cv::mean(image, validMask)[0], ~validMask);
        return filledImage;
    }

}
