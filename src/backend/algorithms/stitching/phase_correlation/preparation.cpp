// src/backend/algorithms/stitching/phase_correlation/preparation.cpp
#include "algorithms/stitching/phase_correlation/preparation.h"

#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "core/data/algorithm_types.h"
#include "core/data/artwork_mask.h"

#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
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
        constexpr double SATURATION_FRACTION = 0.998; // gris ≥ cette part du plafond du capteur : pixel saturé (reflet)
        // Valeur maximale d'un capteur 8, 10, 12, 14 ou 16 bits
        constexpr std::array<double, 5> SENSOR_MAXIMA = {255, 1023, 4095, 16383, 65535};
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

        // Rectangle de taille `stripSize`, collé au côté `side` d'une tuile de taille `tileSize` (en haut à gauche de
        // ce côté).
        cv::Rect stripRectangle(cv::Size tileSize, cv::Size stripSize, Direction side) {
            switch (side) {
                case Direction::Top:
                case Direction::Left:   return {cv::Point(0, 0), stripSize};
                case Direction::Bottom: return {cv::Point(0, tileSize.height - stripSize.height), stripSize};
                case Direction::Right:  return {cv::Point(tileSize.width - stripSize.width, 0), stripSize};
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
            if (region.size() == tileSize) return {DataNs::computeArtworkMask(region) == 0, true};
            cv::Mat emptyMask = DataNs::computeBlackMask(region);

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

        // Plafond d'écrêtage de la tuile : la plus petite valeur maximale d'un capteur (SENSOR_MAXIMA, ou 1 pour une
        // tuile flottante) au moins égale à sa valeur la plus claire, tous canaux ; 0 si aucune (rien n'est retiré).
        double computeClippingCeiling(const cv::Mat& tile) {
            // La profondeur réelle du capteur n'est connue nulle part (un TIFF ne dit que 8 ou 16 bits) : elle est
            // déduite de la tuile. Un capteur 12 bits rangé en 16 bits écrête à 4095, pas à 65 535. Prise sur la tuile
            // entière, pas sur la bande : une bande sombre d'une tuile 16 bits, avec une plage plate à 4095, n'est pas
            // prise pour du 12 bits. Limite : une tuile 16 bits dont aucun pixel ne dépasse 4095 l'est encore.
            double brightestValue = 0;
            if (tile.channels() == 4) {
                // Ignore le canal alpha (souvent opaque à 65535 même sur un capteur 12 bits).
                cv::Mat rgb;
                cv::cvtColor(tile, rgb, cv::COLOR_RGBA2RGB);
                cv::minMaxLoc(rgb.reshape(1), nullptr, &brightestValue);
            } else {
                cv::minMaxLoc(tile.reshape(1), nullptr, &brightestValue);
            }
            if (tile.depth() == CV_32F || tile.depth() == CV_64F) return brightestValue <= 1.0 ? 1.0 : 0.0;
            for (const double sensorMaximum : SENSOR_MAXIMA)
                if (brightestValue <= sensorMaximum) return sensorMaximum;
            return 0.0;
        }

        cv::Mat saturationMask(const cv::Mat& luminance, double clippingCeiling) {
            cv::Mat mask = luminance >= SATURATION_FRACTION * clippingCeiling;
            cv::morphologyEx(mask, mask, cv::MORPH_OPEN, cv::Mat());
            return mask;
        }

        // Pixels saturés (reflets) de `luminance` (gris d'une zone de la tuile) → NaN : gris ≥ SATURATION_FRACTION ×
        // `clippingCeiling` (plafond de la tuile, voir computeClippingCeiling), en plaques d'au moins 3 × 3 px.
        void removeSaturatedPixels(cv::Mat& luminance, double clippingCeiling) {
            // Pixels saturés (reflets) : l'écrêtage efface la texture, et la tache claire n'est pas au même endroit
            // dans les deux tuiles ; elle attirerait le pic vers un faux décalage. Une zone claire qui n'atteint pas le
            // plafond (papier blanc, ciel) n'est pas retirée.
            // Un reflet forme une plaque ; des pixels isolés au plafond (bruit d'une zone presque écrêtée) sont écartés
            // par l'ouverture 3 × 3 : leurs trous, différents dans A et B, biaiseraient le sous-pixel.
            if (clippingCeiling <= 0) return;
            luminance.setTo(std::numeric_limits<float>::quiet_NaN(), saturationMask(luminance, clippingCeiling));
        }

        // NaN de `luminance` étendu de EROSION_RADIUS px ; renvoie le masque des pixels restés valides.
        cv::Mat erodeAroundEmptyPixels(cv::Mat& luminance) {
            // La transition entre une zone retirée et la peinture (quelques px sombres ou très clairs, non retirés)
            // est au même endroit dans les deux tuiles : elle formerait un faux détail commun, de décalage nul.
            // On la rogne. Le bord de l'image n'est pas érodé (valeur de bord par défaut de cv::erode).
            cv::Mat validMask = PreparationClass::computeValidMask(luminance);
            if (cv::countNonZero(validMask) < static_cast<int>(validMask.total())) {
                cv::Mat erodedMask;
                cv::erode(validMask, erodedMask,
                          cv::getStructuringElement(cv::MORPH_RECT, cv::Size(2 * EROSION_RADIUS + 1, 2 * EROSION_RADIUS + 1)));
                luminance.setTo(std::numeric_limits<float>::quiet_NaN(), ~erodedMask);
                validMask = std::move(erodedMask);
            }
            return validMask;
        }

        cv::Mat toLuminance(const cv::Mat& tile) {
            // Pas de normalisation par percentiles comme dans le Python : la corrélation de phase (phase seule)
            // et la NCC sont insensibles à une transformation affine de l'intensité.
            cv::Mat luminance;
            tile.convertTo(luminance, CV_32F);   // pas de mise à l'échelle : la dynamique 16 bits est conservée (24 bits de
                                                 // mantisse)
            if (luminance.channels() == 4) {      // tuile RGBA : moyenne des 3 canaux RGB sans diluer avec l'alpha
                cv::Mat grey;
                const cv::Mat weights = (cv::Mat_<float>(1, 4) << 1.0F / 3.0F, 1.0F / 3.0F, 1.0F / 3.0F, 0.0F);
                cv::transform(luminance, grey, weights);
                luminance = std::move(grey);
            } else if (luminance.channels() > 1) {      // tuile couleur : moyenne des canaux
                cv::Mat grey;
                cv::transform(luminance, grey, cv::Mat(1, luminance.channels(), CV_32F, cv::Scalar(1.0 / luminance.channels())));
                luminance = std::move(grey);
            }
            return luminance;
        }

        // Un plafond régional ne peut changer le masque que si des pixels atteignent le seuil.
        // On vérifie avant l'ouverture : une plaque peut toucher le bord de la bande nominale.
        bool hasAmbiguousClipping(const cv::Mat& region, double ceiling) {
            if (region.depth() == CV_8U || ceiling <= 0 ||
                (region.depth() == CV_16U && ceiling >= SENSOR_MAXIMA.back()))
                return false;
            return cv::countNonZero(toLuminance(region) >= SATURATION_FRACTION * ceiling) > 0;
        }

        // Gris float32 ; extérieur et saturation deviennent des NaN, étendus autour des pixels invalides.
        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) : la zone, puis son masque extérieur
        cv::Mat convertToGrey(const cv::Mat& tile, const cv::Mat& outsideMask, double clippingCeiling) {
            cv::Mat luminance = toLuminance(tile);
            luminance.setTo(std::numeric_limits<float>::quiet_NaN(), outsideMask);
            removeSaturatedPixels(luminance, clippingCeiling);
            const cv::Mat validMask = erodeAroundEmptyPixels(luminance);
            double lowestValue = 0, highestValue = 0;
            if (cv::countNonZero(validMask) > 0) cv::minMaxLoc(luminance, &lowestValue, &highestValue, nullptr, nullptr, validMask);
            if (highestValue == lowestValue) luminance.setTo(std::numeric_limits<float>::quiet_NaN());
            return luminance;
        }

        // Lignes de `filledFraction` remplies à plus de MINIMUM_LINE_FILL sur les colonnes `columns` (non vides).
        std::vector<int> findFilledRows(const cv::Mat& filledFraction, const std::vector<int>& columns) {
            std::vector<int> keptRows;
            for (int row = 0; row < filledFraction.rows; ++row) {
                const double* rowValues = filledFraction.ptr<double>(row);
                double rowSum = 0;
                for (int column : columns) rowSum += rowValues[column];
                if (rowSum / static_cast<double>(columns.size()) > MINIMUM_LINE_FILL) keptRows.push_back(row);
            }
            return keptRows;
        }

        // Colonnes de `filledFraction` remplies à plus de MINIMUM_LINE_FILL sur les lignes `rows` (non vides).
        std::vector<int> findFilledColumns(const cv::Mat& filledFraction, const std::vector<int>& rows) {
            const int width = filledFraction.cols;
            std::vector<double> columnSums(width, 0.0);
            for (int row : rows) {
                const double* rowValues = filledFraction.ptr<double>(row);
                for (int column = 0; column < width; ++column) columnSums[column] += rowValues[column];
            }
            std::vector<int> keptColumns;
            for (int column = 0; column < width; ++column)
                if (columnSums[column] / static_cast<double>(rows.size()) > MINIMUM_LINE_FILL) keptColumns.push_back(column);
            return keptColumns;
        }

        // Rectangle où les deux images ont du contenu ; vide si moins de MINIMUM_CONTENT_SIDE px de côté.
        std::optional<cv::Rect> findContentRectangle(const cv::Mat& imageA, const cv::Mat& imageB) {
            // Le bord d'une zone vide est au même endroit dans les deux bandes : on le coupe,
            // sinon il crée un faux pic à décalage nul.
            cv::Mat filledFraction;
            cv::Mat(PreparationClass::computeValidMask(imageA) & PreparationClass::computeValidMask(imageB))
                .convertTo(filledFraction, CV_64F, 1.0 / MASK_VALUE_MAX);
            const int width = filledFraction.cols;
            std::vector<int> keptColumns, keptRows;

            // 1. Colonnes presque vides
            cv::Mat columnMeans;
            cv::reduce(filledFraction, columnMeans, 0, cv::REDUCE_AVG);
            for (int column = 0; column < width; ++column)
                if (columnMeans.at<double>(0, column) > MINIMUM_COLUMN_FILL) keptColumns.push_back(column);

            // 2. Lignes à moitié vides (sur les colonnes gardées)
            if (!keptColumns.empty()) keptRows = findFilledRows(filledFraction, keptColumns);

            // 3. Colonnes à moitié vides (sur les lignes gardées)
            if (!keptRows.empty()) keptColumns = findFilledColumns(filledFraction, keptRows);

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
            const cv::Mat stripA = convertToGrey(pair.imageA(rectangleA), pair.outsideMaskA(rectangleA), pair.clippingCeilingA);
            const cv::Mat stripB = convertToGrey(pair.imageB(rectangleB), pair.outsideMaskB(rectangleB), pair.clippingCeilingB);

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
            strips.ambiguityMargin = PreparationClass::computeRailMargin(pair.tileSize, pair.direction, parameters);
            return strips;
        }

    }

    void PreparationClass::validateParameters(const Parameters& parameters) {
        // Vérifié une fois à la construction : une valeur hors domaine est une erreur de configuration,
        // pas un échec de mesure, d'où l'exception plutôt qu'un false dans match()
        if (parameters.maximumPointCount < 0 || parameters.patchSize < MINIMUM_PATCH_SIZE ||
            !std::isfinite(parameters.smoothingSigma) || parameters.smoothingSigma < 0 ||
            !std::isfinite(parameters.localSmoothingSigma) || parameters.localSmoothingSigma < 0 ||
            !std::isfinite(parameters.maximumLocalDeviation) || parameters.maximumLocalDeviation < 0 ||
            !std::isfinite(parameters.minimumPointSpacing) || parameters.minimumPointSpacing < 0 ||
            !std::isfinite(parameters.railMargin) || parameters.railMargin < 0 ||
            !std::isfinite(parameters.minimumValidFraction) || parameters.minimumValidFraction < 0 ||
            parameters.minimumValidFraction > 1 || parameters.upsamplingFactor < 1 ||
            !std::isfinite(parameters.automaticRailMarginFraction) || !(parameters.automaticRailMarginFraction > 0) ||
            parameters.automaticRailMarginFraction > MAXIMUM_AUTOMATIC_MARGIN_FRACTION)
            throw std::invalid_argument("phase-correlation: invalid parameter (nbPoints >= 0, fenetre >= 8, "
                                        "facteurDft >= 1, fractionValideMin in [0, 1], "
                                        "lissage, lissageLocal, ecartMax, espacementMin, marge >= 0, "
                                        "automaticRailMarginFraction in ]0, 0.5])");
    }

    std::optional<OrientedPair> PreparationClass::orientPair(const cv::Mat& imageA, const cv::Mat& imageB,
                                                             const DataNs::PairContext& context) {
        return orientPair(imageA, imageB, context, {cv::Size(), cv::Point(), cv::Point()});
    }

    std::optional<OrientedPair> PreparationClass::orientPair(const cv::Mat& imageA, const cv::Mat& imageB,
                                                             const DataNs::PairContext& context,
                                                             const RegionGeometry& geometry) {
        if (imageA.empty() || imageB.empty() || context.overlapFraction <= 0.f || context.overlapFraction > 1.f)
            return std::nullopt;
        const cv::Size sizeA = geometry.tileSize == cv::Size() ? imageA.size() : geometry.tileSize;
        const cv::Size sizeB = geometry.tileSize == cv::Size() ? imageB.size() : geometry.tileSize;
        if (!regionFitsTile(imageA, geometry.originA, sizeA) || !regionFitsTile(imageB, geometry.originB, sizeB))
            return std::nullopt;

        // B en haut ou à gauche : on se ramène au cas bas / droite en échangeant A et B
        const bool isSwapped = context.direction == Direction::Top || context.direction == Direction::Left;
        OrientedPair pair;
        pair.imageA = isSwapped ? imageB : imageA;
        pair.imageB = isSwapped ? imageA : imageB;
        pair.tileSize = isSwapped ? sizeB : sizeA;
        pair.originA = isSwapped ? geometry.originB : geometry.originA;
        pair.originB = isSwapped ? geometry.originA : geometry.originB;
        const OutsideMask outsideA = computeOutsideMask(pair.imageA, pair.originA, pair.tileSize);
        const OutsideMask outsideB = computeOutsideMask(pair.imageB, pair.originB, isSwapped ? sizeA : sizeB);
        pair.outsideMaskA = outsideA.mask;
        pair.outsideMaskB = outsideB.mask;
        pair.isOutsideMaskComplete = outsideA.isComplete && outsideB.isComplete;
        pair.clippingCeilingA = computeClippingCeiling(pair.imageA);
        pair.clippingCeilingB = computeClippingCeiling(pair.imageB);
        pair.isClippingCeilingComplete =
            (pair.imageA.size() == pair.tileSize || !hasAmbiguousClipping(pair.imageA, pair.clippingCeilingA)) &&
            (pair.imageB.size() == (isSwapped ? sizeA : sizeB) || !hasAmbiguousClipping(pair.imageB, pair.clippingCeilingB));
        pair.direction = isSwapped ? oppositeDirection(context.direction) : context.direction;
        pair.isSwapped = isSwapped;
        return pair;
    }

    NominalBandRects PreparationClass::nominalBandRects(Direction direction, cv::Size tileSize,
                                                         double overlapFraction, double margin) {
        if (tileSize.width <= 0 || tileSize.height <= 0 || !std::isfinite(overlapFraction) ||
            overlapFraction <= 0 || overlapFraction > 1 || !std::isfinite(margin) || margin < 0)
            return {};

        const bool isVertical = direction == Direction::Top || direction == Direction::Bottom;
        const int length = isVertical ? tileSize.height : tileSize.width;
        const int thickness = static_cast<int>(std::lround(length * overlapFraction));
        const cv::Size stripSize = isVertical ? cv::Size(tileSize.width, thickness) : cv::Size(thickness, tileSize.height);
        const cv::Rect stripA = stripRectangle(tileSize, stripSize, direction);
        const cv::Rect stripB = stripRectangle(tileSize, stripSize, oppositeDirection(direction));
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
        // Même taille dans les deux tuiles, prise sur la plus petite : B est posée contre le bord gauche (Bottom) ou
        // haut (Right) de A. L'épaisseur est une part de A, comme le recouvrement que mesurent overlap-estimation et
        // le recalage (tuiles de tailles différentes), bornée à la plus petite tuile.
        const cv::Size commonSize(std::min(pair.imageA.cols, pair.imageB.cols), std::min(pair.imageA.rows, pair.imageB.rows));
        const bool isBottom = pair.direction == Direction::Bottom;
        const int lengthA = isBottom ? pair.imageA.rows : pair.imageA.cols;
        const int thickness = std::min(static_cast<int>(std::lround(lengthA * overlapFraction)),
                                       isBottom ? commonSize.height : commonSize.width);
        const cv::Size stripSize = isBottom ? cv::Size(commonSize.width, thickness) : cv::Size(thickness, commonSize.height);
        const cv::Rect rectangleA = stripRectangle(pair.imageA.size(), stripSize, pair.direction);
        const cv::Rect rectangleB = stripRectangle(pair.imageB.size(), stripSize, oppositeDirection(pair.direction));
        // Les bandes sont prises au recouvrement nominal : le décalage résiduel attendu est nul (B en
        // rectangleA.tl() - rectangleB.tl()), et la marge du rail le borne directement
        return prepareStrips(pair,
                             {rectangleA, rectangleB, cv::Point2d(rectangleA.tl() - rectangleB.tl()),
                              computeRailMargin(pair.tileSize, pair.direction, parameters)},
                             parameters);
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
        overlap.regionA = convertToGrey(pair.imageA(areaA), pair.outsideMaskA(areaA), pair.clippingCeilingA);
        overlap.regionB = convertToGrey(pair.imageB(areaB), pair.outsideMaskB(areaB), pair.clippingCeilingB);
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
