// src/frontend/artworkcanvas_draw.cpp

#include "artworkcanvas.h"
#include "frontendutils.h"
#include "algorithms/stitching/match_refinement.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/unicode_path.h"

#include <QFileInfo>
#include <QFont>
#include <QFontMetrics>
#include <QImage>
#include <QImageReader>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QTransform>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <system_error>
#include <utility>

namespace {
constexpr int GRID_TEXT_PADDING = 6;
constexpr int GRID_MIN_LABEL_SCREEN_WIDTH = 140;
constexpr int GRID_MIN_LABEL_SCREEN_HEIGHT = 90;
// Côté des aperçus mis en cache : la taille affichée (zoom compris), arrondie à la puissance de deux supérieure,
// entre ces deux bornes. Une grille de 50 tuiles tient alors en quelques dizaines de Mo, et zoomer de 10 % ne
// relit pas l'image.
constexpr int kPreviewMinDimension = 128;
constexpr int kPreviewMaxDimension = 2048;
constexpr int PREVIEW_MARGIN = 24;
constexpr int MAX_DRAWN_POINTS = 500;   // par paire ; au-delà (SIFT, LightGlue), un point sur N pour rester lisible
constexpr int LABEL_BAND = 20;   // bande au-dessus de chaque tuile pour son nom : le nom ne cache pas l'image
constexpr int LABEL_PADDING = 4;
constexpr double TILE_GAP_FRACTION = 0.04;   // espace entre deux tuiles voisines, en fraction de la plus grande tuile
constexpr double MIN_SCALE = 1e-3;
constexpr qreal OVERLAY_OPACITY = 0.65;
constexpr qreal kMaxViewportPixels = 4'194'304.0;

// Durée pendant laquelle une taille et une date déjà lues servent telles quelles : assez courte pour qu'un
// fichier remplacé pendant que la vue est immobile se voie, assez longue pour qu'un survol ne lise pas le disque.
constexpr qint64 kFileRevisionTtlMs = 250;

// La date native conserve aussi les changements rapprochés ; aucune lecture des pixels pour vérifier le cache.
QString readFileRevision(const QString &path)
{
    const auto filePath = IONs::pathFromUtf8(path.toStdString());
    std::error_code error;
    const auto size = std::filesystem::file_size(filePath, error);
    if (error)
        return QStringLiteral("unreadable");
    const auto modified = std::filesystem::last_write_time(filePath, error);
    if (error)
        return QStringLiteral("unreadable");
    return QStringLiteral("%1:%2").arg(static_cast<qulonglong>(size))
        .arg(static_cast<qlonglong>(modified.time_since_epoch().count()));
}

StitchingNs::ManualTileSource makeManualTileSource(const QString &imagePath)
{
    const QString pyramid = FrontendUtils::findPyramidPathForSource(imagePath);
    return {IONs::pathFromUtf8(imagePath.toStdString()),
            pyramid.isEmpty() ? std::filesystem::path{} : IONs::pathFromUtf8(pyramid.toStdString())};
}

QSize boundedViewportSize(const QSize &requested)
{
    if (requested.width() <= 0 || requested.height() <= 0)
        return QSize(1, 1);
    const qreal pixels = static_cast<qreal>(requested.width()) * requested.height();
    if (pixels <= kMaxViewportPixels)
        return requested;
    const qreal scale = std::sqrt(kMaxViewportPixels / pixels);
    return QSize(qMax(1, qRound(requested.width() * scale)),
                 qMax(1, qRound(requested.height() * scale)));
}

// Langage visuel commun aux vues Alignement et Ligne de couture : des traits fins, une couleur par information, choisie
// pour ressortir sur des images en niveaux de gris sans crier. Les limites (coutures, jonction en échec) sont un peu
// plus épaisses que les liens et les zones. Toutes les paires sont dessinées de la même façon ; la paire sélectionnée
// se reconnaît au nom de ses tuiles.
constexpr qreal LINE_WIDTH = 1.0;       // liens entre points, bord des zones de recouvrement
constexpr qreal BOUNDARY_WIDTH = 1.5;   // coutures, jonction d'une paire en échec
constexpr qreal POINT_RADIUS = 5.5;
constexpr qreal MANUAL_POINT_RADIUS = 4.8;
constexpr qreal MANUAL_LINE_WIDTH = 1.2;
constexpr qreal PAIR_HIT_TOLERANCE_PX = 5.0;   // distance d'écran à laquelle un clic touche un lien ou une jonction
const QColor POINT_COLOR(56, 189, 248);              // bleu ciel : points appariés et leurs liens
const QColor LINK_COLOR(56, 189, 248, 190);
const QColor MANUAL_COLOR(78, 201, 120);             // vert : points placés à la main par l'opérateur
const QColor MANUAL_PENDING_COLOR(251, 191, 36);     // ambre : point en attente de son correspondant dans B
const QColor MANUAL_SELECTED_COLOR(250, 204, 21);    // jaune vif : paire manuelle sélectionnée
constexpr qreal MANUAL_POINT_HIT_RADIUS_PX = 10.0;   // rayon de détection écran pour attraper un point manuel
constexpr qreal MANUAL_LINK_HIT_TOLERANCE_PX = 6.0;  // distance écran maximale pour sélectionner la barre entre A et B
const QColor BOUNDARY_COLOR(251, 113, 133);          // rose corail : couture, point rejeté, jonction en échec
const QColor OVERLAP_COLOR(251, 191, 36, 200);       // ambre : bord de la zone de recouvrement
const QColor OVERLAP_FILL(251, 191, 36, 22);
const QColor POINT_RING(0, 0, 0, 110);               // fin cerne sombre : le point reste visible sur fond clair
const QColor LABEL_COLOR(168, 168, 168);
const QColor SELECTED_LABEL_COLOR(255, 255, 255);
constexpr int PROVENANCE_HUE_START = 25;
constexpr int PROVENANCE_HUE_STEP = 115;
constexpr int PROVENANCE_HUE_RANGE = 295;   // évite le rouge/rose (320°-20°) réservé à la seamline
constexpr int PROVENANCE_SATURATION = 205;
constexpr int PROVENANCE_VALUE = 235;
constexpr int PROVENANCE_ALPHA = 90;

QColor tileProvenanceColor(int index)
{
    const int hue = PROVENANCE_HUE_START + ((index * PROVENANCE_HUE_STEP) % PROVENANCE_HUE_RANGE);
    return QColor::fromHsv(hue, PROVENANCE_SATURATION, PROVENANCE_VALUE, PROVENANCE_ALPHA);
}

void fillTileProvenance(QPainter &p, const QPainterPath &clip, const QRectF &tileRect, int index)
{
    const QColor tint = tileProvenanceColor(index);
    if (!clip.isEmpty()) p.fillPath(clip, tint);
    else p.fillRect(tileRect, tint);
}

void strokePath(QPainter &p, const QPainterPath &path, const QColor &color, qreal width,
                Qt::PenStyle style = Qt::SolidLine)
{
    p.setBrush(Qt::NoBrush);
    QPen pen(color, width, style, Qt::RoundCap, Qt::RoundJoin);
    pen.setCosmetic(true);   // même épaisseur à l'écran quel que soit le zoom
    p.setPen(pen);
    p.drawPath(path);
}

// Côté d'aperçu à lire pour le rectangle r dessiné avec ce facteur d'écran (zoom de la vue × densité de l'écran).
int previewBucket(const QRect &r, qreal screenScale)
{
    const int needed = qCeil(qMax(r.width(), r.height()) * screenScale);
    int bucket = kPreviewMinDimension;
    while (bucket < needed && bucket < kPreviewMaxDimension)
        bucket *= 2;
    return bucket;
}

// Placement d'une tuile dans la vue : rectangle dessiné et facteur pleine résolution -> écran.
struct TilePlacement {
    QRectF rect;
    double scale = 1.0;
    QPointF map(const QPointF &tilePoint) const { return rect.topLeft() + tilePoint * scale; }
    QRectF map(const QRectF &tileRect) const { return {map(tileRect.topLeft()), map(tileRect.bottomRight())}; }
    QPointF unmap(const QPointF &scenePoint) const { return (scenePoint - rect.topLeft()) / qMax(MIN_SCALE, scale); }
};

// Rectangle où drawPhoto dessine une image de taille imageSize dans cell : ratio conservé, centrée.
TilePlacement fitTile(const QRectF &cell, const QSize &imageSize)
{
    const QSizeF size = QSizeF(imageSize).scaled(cell.size(), Qt::KeepAspectRatio);
    const QRectF rect(cell.left() + (cell.width() - size.width()) / 2.0, cell.top() + (cell.height() - size.height()) / 2.0,
                      size.width(), size.height());
    return {rect, size.width() / qMax(1, imageSize.width())};
}

bool hasBackendData(const FrontendUtils::PairAlignmentInfo &pair)
{
    return !pair.imagePathA.isEmpty() && !pair.imagePathB.isEmpty() && !pair.tileSizeA.isEmpty() &&
           !pair.tileSizeB.isEmpty();
}

// Grille des tuiles du calcul à l'échelle 1 : une case de la taille de la plus grande tuile, un espace entre deux cases.
struct TileGrid {
    int rows = 1;
    int columns = 1;
    QSize cell{1, 1};
    double gap = 0.0;
    QSizeF total;   // sans les bandes des noms
};

TileGrid tileGrid(const QVector<ResultTile> &tiles)
{
    TileGrid grid;
    for (const ResultTile &tile : tiles) {
        grid.rows = qMax(grid.rows, tile.row + 1);
        grid.columns = qMax(grid.columns, tile.column + 1);
        grid.cell = grid.cell.expandedTo(tile.size);
    }
    grid.gap = TILE_GAP_FRACTION * qMax(grid.cell.width(), grid.cell.height());
    grid.total = QSizeF(grid.columns * grid.cell.width() + (grid.columns - 1) * grid.gap,
                        grid.rows * grid.cell.height() + (grid.rows - 1) * grid.gap);
    return grid;
}

// Vue d'ensemble : une case par (ligne, colonne), toutes de la taille de la plus grande tuile, avec la bande du nom
// au-dessus de chaque ligne.
std::map<int, TilePlacement> layoutTiles(const QVector<ResultTile> &tiles, const QRectF &area)
{
    const auto [rows, columns, cell, gap, total] = tileGrid(tiles);
    const double scale =
        qMax(MIN_SCALE, qMin(area.width() / total.width(), (area.height() - rows * LABEL_BAND) / total.height()));
    const QSizeF drawn(total.width() * scale, total.height() * scale + rows * LABEL_BAND);
    const QPointF origin(area.center().x() - drawn.width() / 2.0, area.center().y() - drawn.height() / 2.0);
    std::map<int, TilePlacement> placements;
    for (const ResultTile &tile : tiles) {
        const QPointF corner = origin + QPointF(tile.column * (cell.width() + gap) * scale,
                                                tile.row * (cell.height() + gap) * scale + (tile.row + 1) * LABEL_BAND);
        placements[tile.id] = fitTile(QRectF(corner, QSizeF(cell) * scale), tile.size);
    }
    return placements;
}

// Zone commune dans A et dans B (pixels pleine résolution) : celle estimée par overlap-estimation, sinon celle déduite
// de la translation mesurée. Vide si la paire n'a ni l'une ni l'autre.
std::pair<QRectF, QRectF> overlapAreas(const FrontendUtils::PairAlignmentInfo &pair)
{
    if (!pair.overlapInA.isEmpty() && !pair.overlapInB.isEmpty()) return {QRectF(pair.overlapInA), QRectF(pair.overlapInB)};
    if (pair.totalMatches == 0 || pair.tileSizeA.isEmpty() || pair.tileSizeB.isEmpty()) return {};
    const QRectF inA =
        QRectF(QPointF(0, 0), QSizeF(pair.tileSizeA)) & QRectF(QPointF(pair.dx, pair.dy), QSizeF(pair.tileSizeB));
    return {inA, inA.translated(-pair.dx, -pair.dy)};
}

// Zone commune de la paire dans A et dans B (dans A seulement en vue superposée) : remplissage très léger, bord fin.
void drawPairOverlap(QPainter &p, const FrontendUtils::PairAlignmentInfo &pair, const TilePlacement &placementA,
                     const TilePlacement &placementB, bool overlay)
{
    const auto [inA, inB] = overlapAreas(pair);
    if (inA.isEmpty()) return;
    QPainterPath zones;
    zones.addRect(placementA.map(inA));
    if (!overlay) zones.addRect(placementB.map(inB));
    p.fillPath(zones, OVERLAP_FILL);
    strokePath(p, zones, OVERLAP_COLOR, LINE_WIDTH);
}

// Rayon dans le repère scène : diminue doucement à l'écran quand on zoome (plancher 4 px).
qreal scaledPointRadius(qreal baseRadius, qreal zoomPercent)
{
    const qreal zoomScale = qMax(1.0, zoomPercent / 100.0);
    const qreal screenRadius = qMax(4.0, baseRadius / std::pow(zoomScale, 0.25));
    return screenRadius / zoomScale;
}

// Tous les points appariés de la paire (bleu : retenus, rose : rejetés), reliés d'une tuile à l'autre.
void drawPairPoints(QPainter &p, const FrontendUtils::PairAlignmentInfo &pair, const TilePlacement &placementA,
                    const TilePlacement &placementB, bool overlay, bool showControlPoints, bool showErrors,
                    qreal zoomPercent)
{
    const int count = static_cast<int>(qMin(pair.pointsInA.size(), pair.pointsInB.size()));
    const int stride = qMax(1, count / MAX_DRAWN_POINTS);
    const qreal radius = scaledPointRadius(POINT_RADIUS, zoomPercent);
    const QRectF visible = p.worldTransform().inverted().mapRect(QRectF(p.viewport()))
                               .adjusted(-radius * 2.0, -radius * 2.0, radius * 2.0, radius * 2.0);
    QPainterPath retainedLinks;
    QPainterPath rejectedLinks;
    QVector<std::pair<QPointF, bool>> dots;
    for (int index = 0; index < count; index += stride) {
        const bool inlier = index >= pair.isInlier.size() || pair.isInlier.at(index);
        if ((inlier && !showControlPoints) || (!inlier && !showErrors))
            continue;
        const QPointF pointA = placementA.map(pair.pointsInA.at(index));
        const QPointF pointB = placementB.map(pair.pointsInB.at(index));
        const bool inViewA = visible.contains(pointA);
        const bool inViewB = visible.contains(pointB);
        if (!inViewA && !inViewB && !QRectF(pointA, pointB).normalized().intersects(visible))
            continue;
        QPainterPath &links = inlier ? retainedLinks : rejectedLinks;
        links.moveTo(pointA);
        links.lineTo(pointB);
        if (inViewA) dots.append({pointA, inlier});
        if (inViewB) dots.append({pointB, inlier});
    }
    if (!overlay) {
        strokePath(p, retainedLinks, LINK_COLOR, LINE_WIDTH);
        if (showErrors)
            strokePath(p, rejectedLinks, BOUNDARY_COLOR, LINE_WIDTH, Qt::DashLine);
    }
    QPen ring(POINT_RING, LINE_WIDTH);
    ring.setCosmetic(true);
    p.setPen(ring);
    for (const auto &[point, inlier] : dots) {
        p.setBrush(inlier ? POINT_COLOR : BOUNDARY_COLOR);
        p.drawEllipse(point, radius, radius);
    }
    p.setBrush(Qt::NoBrush);
}

// Paire en échec : la jonction entre les deux tuiles est soulignée d'un trait rose, au milieu de l'espace qui
// les sépare (au-dessus de la bande du nom de la tuile du dessous), sur toute la longueur du bord commun.
QLineF failedJunctionLine(const QRectF &rectA, const QRectF &rectB)
{
    if (rectB.left() >= rectA.right()) {   // B à droite de A
        const qreal x = (rectA.right() + rectB.left()) / 2.0;
        return {x, qMax(rectA.top(), rectB.top()), x, qMin(rectA.bottom(), rectB.bottom())};
    }
    const qreal y = (rectA.bottom() + rectB.top() - LABEL_BAND) / 2.0;   // B sous A
    return {qMax(rectA.left(), rectB.left()), y, qMin(rectA.right(), rectB.right()), y};
}

void drawFailedJunction(QPainter &p, const QRectF &rectA, const QRectF &rectB)
{
    QPainterPath junction;
    const QLineF line = failedJunctionLine(rectA, rectB);
    junction.moveTo(line.p1());
    junction.lineTo(line.p2());
    strokePath(p, junction, BOUNDARY_COLOR, BOUNDARY_WIDTH);
}

qreal distanceToSegment(const QPointF &point, const QLineF &segment)
{
    const QPointF along = segment.p2() - segment.p1();
    const qreal lengthSquared = QPointF::dotProduct(along, along);
    const qreal t = lengthSquared > 0.0 ? qBound(0.0, QPointF::dotProduct(point - segment.p1(), along) / lengthSquared, 1.0) : 0.0;
    return QLineF(point, segment.p1() + t * along).length();
}

// Le point est-il sur un lien entre deux points appariés, ou sur la jonction d'une paire en échec ?
bool isOnPairLine(const FrontendUtils::PairAlignmentInfo &pair, const TilePlacement &placementA,
                  const TilePlacement &placementB, const QPointF &point, qreal tolerance)
{
    if (pair.totalMatches == 0)
        return distanceToSegment(point, failedJunctionLine(placementA.rect, placementB.rect)) <= tolerance;
    const int count = static_cast<int>(qMin(pair.pointsInA.size(), pair.pointsInB.size()));
    const int stride = qMax(1, count / MAX_DRAWN_POINTS);
    for (int index = 0; index < count; index += stride) {
        const QLineF link(placementA.map(pair.pointsInA.at(index)), placementB.map(pair.pointsInB.at(index)));
        if (distanceToSegment(point, link) <= tolerance)
            return true;
    }
    return false;
}

// Nom au-dessus de la tuile, dans la bande réservée : rien n'est dessiné sur l'image. En blanc et en gras pour les
// deux tuiles de la paire sélectionnée. Dessiné avant les tracés, sans fond : les liens qui traversent la bande restent
// entiers.
void drawTileLabel(QPainter &p, const QRectF &tileRect, const QString &name, bool highlighted)
{
    const QRect label(qRound(tileRect.left()) + LABEL_PADDING, qRound(tileRect.top()) - LABEL_BAND,
                      qRound(tileRect.width()) - 2 * LABEL_PADDING, LABEL_BAND);
    p.save();
    QFont font = p.font();
    font.setBold(highlighted);
    p.setFont(font);
    p.setPen(highlighted ? SELECTED_LABEL_COLOR : LABEL_COLOR);
    p.drawText(label, Qt::AlignLeft | Qt::AlignVCenter, p.fontMetrics().elidedText(name, Qt::ElideMiddle, label.width()));
    p.restore();
}

std::pair<TilePlacement, TilePlacement> focusedPairPlacements(const FrontendUtils::PairAlignmentInfo &pair,
                                                              const QRectF &area)
{
    const bool vertical = pair.direction == QObject::tr("vertical");
    const QVector<ResultTile> twoTiles{
        {0, pair.tileA, pair.imagePathA, pair.tileSizeA, 0, 0},
        {1, pair.tileB, pair.imagePathB, pair.tileSizeB, vertical ? 1 : 0, vertical ? 0 : 1}
    };
    const std::map<int, TilePlacement> placements = layoutTiles(twoTiles, area);
    return {placements.at(0), placements.at(1)};
}

// Position de B dans le repère de A en vue superposée : la translation mesurée, ou B à côté de A sans mesure.
QPointF superposedOffset(const FrontendUtils::PairAlignmentInfo &pair)
{
    if (pair.totalMatches == 0 && pair.overlapInA.isEmpty() && qFuzzyIsNull(pair.dx) && qFuzzyIsNull(pair.dy)) {
        return (pair.direction == QObject::tr("vertical"))
                   ? QPointF(0.0, pair.tileSizeA.height() * 0.8)
                   : QPointF(pair.tileSizeA.width() * 0.8, 0.0);
    }
    return {pair.dx, pair.dy};
}

QRectF superposedBounds(const FrontendUtils::PairAlignmentInfo &pair)
{
    return QRectF(QPointF(0, 0), QSizeF(pair.tileSizeA)) | QRectF(superposedOffset(pair), QSizeF(pair.tileSizeB));
}

std::pair<TilePlacement, TilePlacement> superposedPairPlacements(const FrontendUtils::PairAlignmentInfo &pair,
                                                                 const QRectF &area)
{
    const QPointF offset = superposedOffset(pair);
    const QRectF bounds = superposedBounds(pair);
    const double scale = qMax(MIN_SCALE, qMin(area.width() / bounds.width(), area.height() / bounds.height()));
    const QPointF topLeftA =
        area.center() - QPointF(bounds.width(), bounds.height()) * scale / 2.0 - bounds.topLeft() * scale;
    const TilePlacement placementA{QRectF(topLeftA, QSizeF(pair.tileSizeA) * scale), scale};
    const TilePlacement placementB{QRectF(placementA.map(offset), QSizeF(pair.tileSizeB) * scale), scale};
    return {placementA, placementB};
}
}

// Une seule interrogation du disque par fichier et par tranche de kFileRevisionTtlMs, partagée par les clés
// d'aperçu, de viewport et par la résolution des niveaux de pyramide.
QString ArtworkCanvas::fileRevision(const QString &path) const
{
    if (!m_fileRevisionClock.isValid())
        m_fileRevisionClock.start();
    const qint64 now = m_fileRevisionClock.elapsed();
    const auto known = m_fileRevisions.constFind(path);
    if (known != m_fileRevisions.constEnd() && (m_panning || now - known->readAtMs < kFileRevisionTtlMs))
        return known->value;
    const QString revision = readFileRevision(path);
    m_fileRevisions.insert(path, FileRevision{revision, now});
    return revision;
}

// Teinte par tuile d'origine, seulement en Ligne de couture : le bouton n'existe pas dans les autres modes.
void ArtworkCanvas::drawMosaicTiles(QPainter &p, const QRectF &imageRect, const QTransform &toScreen)
{
    const bool showProvenance =
    modeValue == FrontendUtils::kModeSeam
        ? seamModeProvenanceVisible
        : tileProvenanceVisible;

    if (!showProvenance|| m_resultTiles.isEmpty() ||
        imageRect.isEmpty()) return;
    const QTransform world = p.worldTransform();
    const QRectF viewport(rect());
    for (int index = 0; index < m_resultTiles.size(); ++index) {
        const ResultTile &tile = m_resultTiles.at(index);
        if (tile.mosaicRect.isEmpty()) continue;
        if (tile.hasTerritory && tile.territoryClip.isEmpty()) continue;
        const QRectF tileRect = toScreen.mapRect(tile.mosaicRect);
        if (!world.mapRect(tileRect).intersects(viewport)) continue;
        const QPainterPath clip = tile.territoryClip.isEmpty() ? QPainterPath() : toScreen.map(tile.territoryClip);
        fillTileProvenance(p, clip, tileRect, index);
    }
}

void ArtworkCanvas::drawTileOutlines(QPainter &p, const QRectF &imageRect, const QTransform &toScreen)
{
    if (!tileOutlinesVisible || m_resultTiles.isEmpty() || imageRect.isEmpty())
        return;
    const QTransform world = p.worldTransform();
    const QRectF viewport(rect());
    QPen outline(QColor(80, 220, 245, 220), 1.5);
    outline.setCosmetic(true);
    for (const ResultTile &tile : m_resultTiles) {
        if (tile.mosaicRect.isEmpty())
            continue;
        const QRectF tileRect = toScreen.mapRect(tile.mosaicRect);
        if (!world.mapRect(tileRect).intersects(viewport))
            continue;
        p.save();
        p.setPen(outline);
        p.setBrush(Qt::NoBrush);
        p.drawRect(tileRect);
        const QRectF label(tileRect.left() + 4, tileRect.top() + 4, 36, 20);
        p.fillRect(label, QColor(0, 0, 0, 170));
        p.setPen(Qt::white);
        p.drawText(label, Qt::AlignCenter, QString::number(tile.id));
        p.restore();
    }
}

QRect ArtworkCanvas::contentRect() const
{
    QSize size;
    if (modeValue == FrontendUtils::kModeExport || modeValue == FrontendUtils::kModeSeam)
        return mosaicDisplayedRect();
    if (modeValue == FrontendUtils::kModePair) {
        // Mêmes cas que drawPairView ; la paire isolée est déjà ajustée au widget.
        if (pairOverlayMode && hasBackendData(currentPair)) {
            size = superposedBounds(currentPair).size().toSize();
        } else if (!(m_pairIsolated && hasBackendData(currentPair)) && !m_resultTiles.isEmpty()) {
            const TileGrid grid = tileGrid(m_resultTiles);
            size = (grid.total + QSizeF(0.0, grid.rows * LABEL_BAND)).toSize();
        }
    } else if (!imagePaths.isEmpty()) {
        if (m_cachedFirstImagePath != imagePaths.first()) {
            m_cachedFirstImagePath = imagePaths.first();
            m_cachedFirstImageSize = QImageReader(m_cachedFirstImagePath).size();
        }
        size = m_cachedFirstImageSize;
    }
    if (size.isEmpty())
        return {};
    return {(width() - size.width()) / 2, (height() - size.height()) / 2, size.width(), size.height()};
}
// Position de la mosaïque complète dans le repère du recadrage.
// Le même repère sert à l'aperçu, aux régions haute résolution
// et aux superpositions.
QRectF ArtworkCanvas::mosaicSourceDisplayRect(
    const QRectF& displayedRect) const
{
    if (modeValue != FrontendUtils::kModeExport || !m_isCropped)
        return displayedRect;

    if (m_cropNormalizedRect.isEmpty())
        return displayedRect;

    const qreal sourceWidth =
        displayedRect.width() / m_cropNormalizedRect.width();

    const qreal sourceHeight =
        displayedRect.height() / m_cropNormalizedRect.height();

    return QRectF(
        displayedRect.left() - m_cropNormalizedRect.x() * sourceWidth,
        displayedRect.top() - m_cropNormalizedRect.y() * sourceHeight,
        sourceWidth,
        sourceHeight);
}

bool ArtworkCanvas::drawMosaicPreview(QPainter& p, bool withSeams)
{
    // En mode Ligne de couture, toujours la mosaïque entière (les coutures sont dans son repère).
    // En mode Image finale, si l'opérateur a validé un recadrage, on affiche la région recadrée.
    const bool showCropped = (modeValue == FrontendUtils::kModeExport && m_isCropped);
    const QRectF imageRect(mosaicDisplayedRect());
    if (imageRect.isEmpty())
        return false;

    QImage preview = showCropped ? m_mosaicPreview : m_originalMosaicPreview;
    bool previewNeedsCrop = false;
    if (preview.isNull() && !m_mosaicFilePath.isEmpty()) {
        const QString revision = fileRevision(m_mosaicFilePath);
        const QString previewKey = QStringLiteral("mosaic_base|%1|%2").arg(m_mosaicFilePath, revision);
        if (const QImage *cached = m_imageCache.object(previewKey)) {
            preview = *cached;
            previewNeedsCrop = showCropped;
        } else if (!m_panning) {
            requestPreview(m_mosaicFilePath, QSize(1200, 1200), previewKey, revision);
        }
    }
    int effectivePreviewWidth = preview.width();
    if (!preview.isNull()) {
        if (previewNeedsCrop) {
            const QRectF srcRect(
                m_cropNormalizedRect.x() * preview.width(),
                m_cropNormalizedRect.y() * preview.height(),
                qMax(1.0, m_cropNormalizedRect.width() * preview.width()),
                qMax(1.0, m_cropNormalizedRect.height() * preview.height()));
            p.drawImage(imageRect, preview, srcRect);
            effectivePreviewWidth = qMax(1, qRound(srcRect.width()));
        } else {
            p.drawImage(imageRect, preview);
        }
    }
    if (!m_mosaicFilePath.isEmpty()) {
        drawVisibleRegion(p, m_mosaicFilePath, imageRect, effectivePreviewWidth,
                          showCropped ? m_cropNormalizedRect : QRectF(0.0, 0.0, 1.0, 1.0));
    }

    if (showCropped) {
        const QRectF fullMosaicRect = mosaicSourceDisplayRect(imageRect);
        const QSize baseSize = !m_originalMosaicPreview.isNull() ? m_originalMosaicPreview.size() : preview.size();
        p.save();
        p.setClipRect(imageRect, Qt::IntersectClip);
        drawMosaicOverlays(p, fullMosaicRect, baseSize);
        if (withSeams) drawSeamLines(p, fullMosaicRect);
        p.restore();
    } else {
        drawMosaicOverlays(p, imageRect, preview.size());
        if (withSeams) drawSeamLines(p, imageRect);
    }
    return true;
}

void ArtworkCanvas::drawMosaicOverlays(QPainter &p, const QRectF &imageRect, const QSize &previewSize)
{
    if (referenceVisible && !m_referenceImage.isNull()) {
        // Le calage (échelle et déplacement) est propre au mode Image finale. L'échelle garde le centre de la
        // référence en place : elle se règle sans défaire le déplacement.
        const bool usesCalibration = modeValue == FrontendUtils::kModeExport;
        const QSizeF referenceSize = QSizeF(m_referenceImage.size()).scaled(imageRect.size(), Qt::KeepAspectRatio)
                                     * (usesCalibration ? m_referenceScale : 1.0);
        const QRectF referenceRect(imageRect.center() - QPointF(referenceSize.width(), referenceSize.height()) / 2.0,
                                   referenceSize);
        p.save();
        p.setOpacity(0.45);
        if (usesCalibration)
            p.translate(m_referenceOffset + m_referenceDragDelta);
        p.drawImage(referenceRect, m_referenceImage);
        p.restore();
    }
    if (excludedMaskVisible && !m_excludedMaskOverlay.isNull())
        p.drawImage(imageRect, m_excludedMaskOverlay);

    // Les territoires sont dans le repère de l'aperçu ; les worldRect des calques ont une autre origine et échelle.
    const QSizeF frame = !m_seamLines.frame.isEmpty() ? QSizeF(m_seamLines.frame) : QSizeF(previewSize);
    QTransform toScreen = QTransform::fromTranslate(imageRect.left(), imageRect.top());
    toScreen.scale(imageRect.width() / qMax(1.0, frame.width()), imageRect.height() / qMax(1.0, frame.height()));
    drawMosaicTiles(p, imageRect, toScreen);
    drawTileOutlines(p, imageRect, toScreen);
}

void ArtworkCanvas::drawVisibleRegion(QPainter &p, const QString &path, const QRectF &target, int previewWidth,
                                      const QRectF &normalizedSourceRegion)
{
    const QTransform &world = p.worldTransform();
    const qreal screenScale = qMax(qAbs(world.m11()), qAbs(world.m12())) * devicePixelRatioF();
    const QRectF visible = world.inverted().mapRect(QRectF(rect())).intersected(target);
    if (visible.isEmpty() || target.width() * screenScale <= previewWidth)
        return;   // l'aperçu suffit

    auto pyramid = m_pyramidLevels.constFind(path);
    const QString sourceRevision = fileRevision(path);
    if (pyramid == m_pyramidLevels.constEnd()
        || pyramid->revision != sourceRevision + QLatin1Char('|') + fileRevision(pyramid->path)) {
        const QString pyramidPath = FrontendUtils::findPyramidPathForSource(path);
        const QString resolvedPath = pyramidPath.isEmpty() ? path : pyramidPath;
        const QString resolvedSource = (resolvedPath != path) ? path : QString();
        PyramidLevels entry{resolvedPath, resolvedSource, {}, {}};
        entry.revision = sourceRevision + QLatin1Char('|') + fileRevision(entry.path);
        std::string error;
        if (!entry.sourcePath.isEmpty()) {
            const IONs::TilePixelReaderClass reader(IONs::pathFromUtf8(entry.sourcePath.toStdString()),
                                                    IONs::pathFromUtf8(entry.path.toStdString()));
            const int levelCount = reader.getLevelCount();
            for (int level = 0; level < levelCount; ++level) {
                int w = 0;
                int h = 0;
                if (!reader.getLevelDimensions(level, w, h, error) || w <= 0 || h <= 0) {
                    entry.sizes.clear();
                    break;
                }
                entry.sizes.append(QSize(w, h));
            }
        } else {
            std::vector<cv::Size> sizes;
            if (IONs::PyramidalTiffReaderClass(IONs::pathFromUtf8(entry.path.toStdString()))
                    .readPyramidDimensions(sizes, error)) {
                for (const cv::Size &size : sizes)
                    entry.sizes.append(QSize(size.width, size.height));
            }
        }
        pyramid = m_pyramidLevels.insert(path, entry);
    }
    const QString &pathToRead = pyramid->path;
    const QString &sourcePath = pyramid->sourcePath;
    const QVector<QSize> &levels = pyramid->sizes;
    if (levels.isEmpty() || levels.front().isEmpty())
        return;

    const QRectF clampedNorm = normalizedSourceRegion.intersected(QRectF(0.0, 0.0, 1.0, 1.0));
    if (clampedNorm.width() <= 0.0 || clampedNorm.height() <= 0.0)
        return;
    const bool isSubRegion = clampedNorm != QRectF(0.0, 0.0, 1.0, 1.0);
    const QRectF fullSourceRect(
        clampedNorm.x() * levels.front().width(),
        clampedNorm.y() * levels.front().height(),
        clampedNorm.width() * levels.front().width(),
        clampedNorm.height() * levels.front().height());
    if (fullSourceRect.width() <= 0.0 || fullSourceRect.height() <= 0.0)
        return;

    const double toLevel0X = fullSourceRect.width() / target.width();   // pixels du niveau 0 par pixel de `target`
    const double toLevel0Y = fullSourceRect.height() / target.height();
    // Moins d'un demi-pixel écran par pixel du niveau le plus réduit : la zone lue dépasserait de loin l'écran.
    const double coarsestScale = static_cast<double>(levels.back().width()) / levels.front().width();
    if (screenScale / toLevel0X < coarsestScale / 2.0)
        return;

    // Zone visible dans le niveau 0, alignée sur des blocs de 256 px : un petit déplacement retrouve le bloc en cache.
    constexpr double kBlock = 256.0;
    const QRectF visibleInLevel0(
        fullSourceRect.left() + (visible.left() - target.left()) * toLevel0X,
        fullSourceRect.top() + (visible.top() - target.top()) * toLevel0Y,
        visible.width() * toLevel0X,
        visible.height() * toLevel0Y);
    const double left = std::max<double>(0.0, std::floor(visibleInLevel0.left() / kBlock) * kBlock);
    const double top = std::max<double>(0.0, std::floor(visibleInLevel0.top() / kBlock) * kBlock);
    const double right = std::min<double>(levels.front().width(), std::ceil(visibleInLevel0.right() / kBlock) * kBlock);
    const double bottom =
        std::min<double>(levels.front().height(), std::ceil(visibleInLevel0.bottom() / kBlock) * kBlock);
    if (right <= left || bottom <= top)
        return;
    const QRectF block(left, top, right - left, bottom - top);
    const QSize screenSize = boundedViewportSize(
        QSize(qRound(block.width() / toLevel0X * screenScale), qRound(block.height() / toLevel0Y * screenScale)));
    // Zoom déduit de la taille demandée, plafond et densité de l'écran compris : la lecture couvre tout le bloc.
    const qreal readZoom = 100.0 * screenSize.width() / block.width();

    // Détermine le niveau pyramidal discret choisi par readViewport : la clé de cache suit le niveau au lieu de la
    // largeur écran exacte, ce qui évite de relire le disque à chaque cran de molette dans un même niveau.
    const double readScale = readZoom / 100.0;
    int selectedLevel = 0;
    double bestDistance = std::numeric_limits<double>::infinity();
    for (int level = 0; level < levels.size(); ++level) {
        const QSize &levelSize = levels.at(level);
        if (levelSize.isEmpty()) continue;
        const double distX = std::abs(std::log(readScale * levels.front().width() / levelSize.width()));
        const double distY = std::abs(std::log(readScale * levels.front().height() / levelSize.height()));
        const double distance = std::max(distX, distY);
        if (distance < bestDistance) {
            selectedLevel = level;
            bestDistance = distance;
        }
    }

    const auto mapFullResToTarget = [&](const QRectF &fullRegion) {
        return QRectF(
            target.left() + (fullRegion.left() - fullSourceRect.left()) / toLevel0X,
            target.top() + (fullRegion.top() - fullSourceRect.top()) / toLevel0Y,
            fullRegion.width() / toLevel0X,
            fullRegion.height() / toLevel0Y);
    };

    const QString key = QStringLiteral("vp|%1|%2|%3|%4|%5|L%6|%7|%8")
                            .arg(pathToRead).arg(left).arg(top).arg(right).arg(bottom).arg(selectedLevel)
                            .arg(pyramid->revision, m_projectCacheDirectory);
    if (const QImage *cached = m_imageCache.object(key)) {
        const QRectF fullRegion = m_viewportRegions.value(key, block);
        if (isSubRegion) {
            p.save();
            p.setClipRect(target);
            p.drawImage(mapFullResToTarget(fullRegion), *cached);
            p.restore();
        } else {
            p.drawImage(mapFullResToTarget(fullRegion), *cached);
        }
    } else {
        // Repli immédiat sur le dernier viewport valide de même révision pendant le chargement du nouveau bloc/niveau.
        const auto lastIt = m_lastViewports.constFind(pathToRead);
        if (lastIt != m_lastViewports.constEnd() && lastIt->revision == pyramid->revision
            && !lastIt->image.isNull() && !lastIt->fullResRegion.isEmpty()) {
            const QRectF lastTarget = mapFullResToTarget(lastIt->fullResRegion);
            if (isSubRegion) {
                p.save();
                p.setClipRect(target);
                p.drawImage(lastTarget, lastIt->image);
                p.restore();
            } else {
                p.drawImage(lastTarget, lastIt->image);
            }
        }
        if (!m_panning)
            requestViewport(pathToRead, sourcePath, block.topLeft(), screenSize, readZoom, key, pyramid->revision);
    }
}

void ArtworkCanvas::drawSeamOverlay(QPainter &p, const QRectF &imageRect)
{
    drawSeamLines(p, imageRect);
}

// Coutures en vecteur, mises à l'échelle de l'image affichée (chemins et bornes précalculés dans setSeamLines).
void ArtworkCanvas::drawSeamLines(QPainter &p, const QRectF &imageRect) const
{
    if (m_seamCache.isEmpty() || m_seamLines.frame.isEmpty()) return;
    QTransform toScreen = QTransform::fromTranslate(imageRect.left(), imageRect.top());
    toScreen.scale(imageRect.width() / m_seamLines.frame.width(), imageRect.height() / m_seamLines.frame.height());
    p.save();
    p.setTransform(toScreen, true);
    const QRectF visible = p.worldTransform().inverted().mapRect(QRectF(p.viewport()));
    for (const CachedSeamPath &entry : m_seamCache) {
        // Test direct sur les bornes : QRectF::intersects() renvoie false si largeur ou hauteur vaut 0 (lignes droites).
        if (entry.bounds.right() >= visible.left() && entry.bounds.left() <= visible.right() &&
            entry.bounds.bottom() >= visible.top() && entry.bounds.top() <= visible.bottom()) {
            strokePath(p, entry.path, BOUNDARY_COLOR, BOUNDARY_WIDTH);
        }
    }
    p.restore();
}

bool ArtworkCanvas::drawAssemblyLayers(QPainter &p)
{
    if (imageLayers.isEmpty()) return false;
    QRectF bounds = imageLayerBounds;
    if (bounds.isEmpty()) {
        for (const ImageLayer &layer : imageLayers)
            bounds = bounds.united(layer.worldRect);
    }
    if (bounds.isEmpty()) return false;

    // Dans le cadre de la mosaïque, à sa taille réelle : le zoom et « Ajuster » valent pour les deux vues.
    // Après un recadrage, ce cadre est celui de la mosaïque entière, dont seule la zone gardée est dessinée.
    const QRectF displayedRect(mosaicDisplayedRect());
    QRectF area = mosaicSourceDisplayRect(displayedRect);
    if (area.isEmpty())
        area = rect().adjusted(PREVIEW_MARGIN, PREVIEW_MARGIN, -PREVIEW_MARGIN, -PREVIEW_MARGIN);
    const qreal scale = qMin(area.width() / bounds.width(), area.height() / bounds.height());
    const QSizeF size = bounds.size() * scale;
    const QRectF frame(area.center() - QPointF(size.width(), size.height()) / 2, size);
    p.save();
    if (m_isCropped && !displayedRect.isEmpty())
        p.setClipRect(displayedRect, Qt::IntersectClip);
    p.save();
    p.setClipRect(frame, Qt::IntersectClip);
    for (const ImageLayer &layer : imageLayers) {
        if (!layer.visible || layer.image.isNull()) continue;
        const QRectF target(frame.topLeft() + (layer.worldRect.topLeft() - bounds.topLeft()) * scale,
                            layer.worldRect.size() * scale);
        p.setOpacity(globalImageLayerOpacity * layer.opacity);
        const QImage &image = brightnessCorrectionVisible && !layer.correctedImage.isNull()
                                  ? layer.correctedImage
                                  : layer.image;
        p.drawImage(target, image);
    }
    p.restore();
    drawMosaicOverlays(p, frame, m_originalMosaicPreview.size());
    if (seamVisible) drawSeamLines(p, frame);
    p.restore();
    return true;
}

void ArtworkCanvas::drawCenteredMessage(QPainter &p, const QString &message)
{
    p.setPen(QColor("#dddddd"));
    p.drawText(rect().adjusted(PREVIEW_MARGIN, PREVIEW_MARGIN, -PREVIEW_MARGIN, -PREVIEW_MARGIN),
               Qt::AlignCenter | Qt::TextWordWrap, message);
}

void ArtworkCanvas::drawPairView(QPainter &p)
{
    if (pairOverlayMode && hasBackendData(currentPair)) {
        drawSuperposedPair(p);
        return;
    }
    if (m_pairIsolated && hasBackendData(currentPair)) {
        drawFocusedPair(p);
        return;
    }
    if (m_resultTiles.isEmpty()) {
        drawCenteredMessage(p, tr("Lancez l'assemblage pour voir les tuiles et les points trouvés entre elles."));
        return;
    }
    drawTilesOverview(p);
}

void ArtworkCanvas::drawTilesOverview(QPainter &p)
{
    const std::map<int, TilePlacement> placements = layoutTiles(m_resultTiles, contentRect());
    for (const ResultTile &tile : m_resultTiles) {
        drawPhoto(p, placements.at(tile.id).rect.toRect(), tile.imagePath);
        // En vue d'ensemble, aucune paire n'est sélectionnée : tous les noms gardent le style normal.
        drawTileLabel(p, placements.at(tile.id).rect, tile.name, false);
    }
    // Recouvrements d'abord, puis points et liens par-dessus, puis les jonctions des paires en échec.
    for (const int pass : {0, 1, 2}) {
        for (const FrontendUtils::PairAlignmentInfo &pair : m_allPairs) {
            const auto placementA = placements.find(pair.tileIndexA);
            const auto placementB = placements.find(pair.tileIndexB);
            if (placementA == placements.end() || placementB == placements.end()) continue;
            if (pass == 0) drawPairOverlap(p, pair, placementA->second, placementB->second, false);
            else if (pass == 1)
                drawPairPoints(p, pair, placementA->second, placementB->second, false, controlPointsVisible,
                               alignmentErrorVisible, zoomPercent);
            else if (pair.totalMatches == 0 && alignmentErrorVisible)
                drawFailedJunction(p, placementA->second.rect, placementB->second.rect);
        }
    }
}

// Paire sous le point (repère de la vue non zoomée) : un lien ou une jonction d'abord, sinon la plus petite zone de
// recouvrement qui le contient (deux zones se chevauchent dans les coins). -1 si aucune.
int ArtworkCanvas::pairAt(const QPointF &scenePos) const
{
    const std::map<int, TilePlacement> placements = layoutTiles(m_resultTiles, contentRect());   // comme le dessin
    const qreal tolerance = PAIR_HIT_TOLERANCE_PX * 100.0
        / qMax(qreal(1), zoomPercent);   // px d'écran, quel que soit le zoom
    int smallestZonePair = -1;
    qreal smallestZoneArea = std::numeric_limits<qreal>::max();
    for (const FrontendUtils::PairAlignmentInfo &pair : m_allPairs) {
        const auto placementA = placements.find(pair.tileIndexA);
        const auto placementB = placements.find(pair.tileIndexB);
        if (placementA == placements.end() || placementB == placements.end()) continue;
        if (isOnPairLine(pair, placementA->second, placementB->second, scenePos, tolerance)) return pair.pairIndex;
        const auto [inA, inB] = overlapAreas(pair);
        if (inA.isEmpty()) continue;
        for (const QRectF &zone : {placementA->second.map(inA), placementB->second.map(inB)}) {
            const qreal zoneArea = zone.width() * zone.height();
            if (zone.contains(scenePos) && zoneArea < smallestZoneArea) {
                smallestZonePair = pair.pairIndex;
                smallestZoneArea = zoneArea;
            }
        }
    }
    return smallestZonePair;
}

// Uniquement les 2 tuiles de la paire courante, côte à côte ou l'une sous l'autre, avec leurs points.
void ArtworkCanvas::drawFocusedPair(QPainter &p)
{
    const QRectF area = QRectF(rect()).adjusted(PREVIEW_MARGIN, PREVIEW_MARGIN, -PREVIEW_MARGIN, -PREVIEW_MARGIN);
    const auto [placementA, placementB] = focusedPairPlacements(currentPair, area);
    drawPhoto(p, placementA.rect.toRect(), currentPair.imagePathA);
    drawPhoto(p, placementB.rect.toRect(), currentPair.imagePathB);
    drawTileLabel(p, placementA.rect, currentPair.tileA, true);
    drawTileLabel(p, placementB.rect, currentPair.tileB, true);
    drawPairOverlap(p, currentPair, placementA, placementB, false);
    if (!m_pickingPoints) {
        drawPairPoints(p, currentPair, placementA, placementB, false, controlPointsVisible, alignmentErrorVisible,
                       zoomPercent);
    }
    if (currentPair.totalMatches == 0 && alignmentErrorVisible)
        drawFailedJunction(p, placementA.rect, placementB.rect);
    if (m_pickingPoints)
        drawManualPickingOverlay(p, placementA.rect, placementA.scale, placementB.rect, placementB.scale);
}

// B posée sur A à sa translation mesurée, à l'échelle native, le nom de la paire au-dessus.
void ArtworkCanvas::drawSuperposedPair(QPainter &p)
{
    const auto [placementA, placementB] = superposedPairPlacements(currentPair, contentRect());
    drawPhoto(p, placementA.rect.toRect(), currentPair.imagePathA);
    p.setOpacity(OVERLAY_OPACITY);
    drawPhoto(p, placementB.rect.toRect(), currentPair.imagePathB);
    p.setOpacity(1.0);
    drawPairOverlap(p, currentPair, placementA, placementB, true);
    if (!m_pickingPoints) {
        drawPairPoints(p, currentPair, placementA, placementB, true, controlPointsVisible, alignmentErrorVisible,
                       zoomPercent);
    }
    drawTileLabel(p, placementA.rect | placementB.rect, currentPair.pairLabel(), true);
    if (m_pickingPoints)
        drawManualPickingOverlay(p, placementA.rect, placementA.scale, placementB.rect, placementB.scale);
}

void ArtworkCanvas::drawManualPickingOverlay(QPainter &p, const QRectF &rectA, double scaleA,
                                             const QRectF &rectB, double scaleB)
{
    p.save();
    QPainterPath links;
    QPainterPath hoveredLink;
    QPainterPath selectedLink;
    const int count = static_cast<int>(qMin(m_manualPointsA.size(), m_manualPointsB.size()));
    for (int i = 0; i < count; ++i) {
        const QPointF pA = rectA.topLeft() + m_manualPointsA.at(i) * scaleA;
        const QPointF pB = rectB.topLeft() + m_manualPointsB.at(i) * scaleB;
        QPainterPath &target = (i == m_selectedManualPairIndex)
            ? selectedLink
            : ((i == m_hoveredManualPairIndex) ? hoveredLink : links);
        target.moveTo(pA);
        target.lineTo(pB);
    }
    strokePath(p, links, MANUAL_COLOR, MANUAL_LINE_WIDTH);
    if (!hoveredLink.isEmpty())
        strokePath(p, hoveredLink, MANUAL_COLOR.lighter(120), MANUAL_LINE_WIDTH * 1.6);
    if (!selectedLink.isEmpty())
        strokePath(p, selectedLink, MANUAL_SELECTED_COLOR, MANUAL_LINE_WIDTH * 1.8);

    const qreal radius = scaledPointRadius(MANUAL_POINT_RADIUS, zoomPercent);

    QPen ring(POINT_RING, LINE_WIDTH);
    ring.setCosmetic(true);
    // Numéros dessinés à l'écran, et non dans le repère zoomé : une police réduite à 9 / zoom points sous une
    // transformation ×16 (et plus avec la densité de l'écran) faisait passer le texte par le moteur de polices
    // avec une taille minuscule et une échelle énorme, ce qui pouvait faire planter le rendu quand on zoomait fort.
    const QTransform toScreen = p.worldTransform();
    QVector<std::pair<QPointF, QString>> labels;
    for (int i = 0; i < count; ++i) {
        const bool isSelected = (i == m_selectedManualPairIndex);
        const bool isHovered = (i == m_hoveredManualPairIndex);
        const QPointF pA = rectA.topLeft() + m_manualPointsA.at(i) * scaleA;
        const QPointF pB = rectB.topLeft() + m_manualPointsB.at(i) * scaleB;
        const QString indexText = QString::number(i + 1);
        const QColor fillColor = isSelected ? MANUAL_SELECTED_COLOR : MANUAL_COLOR;
        const qreal pointRadius = (isSelected || isHovered) ? radius * 1.35 : radius;
        for (const QPointF &pt : {pA, pB}) {
            p.setPen(ring);
            p.setBrush(fillColor);
            p.drawEllipse(pt, pointRadius, pointRadius);
            labels.append({toScreen.map(pt), indexText});
        }
    }
    if (!labels.isEmpty()) {
        p.save();
        p.resetTransform();
        QFont indexFont = p.font();
        indexFont.setPointSizeF(9.0);
        p.setFont(indexFont);
        p.setPen(MANUAL_COLOR);
        const QRectF screen(rect());
        for (const auto &[screenPos, text] : labels) {
            if (screen.adjusted(-20, -20, 20, 20).contains(screenPos))   // inutile de dessiner hors de la vue
                p.drawText(screenPos + QPointF(6.0, -4.0), text);
        }
        p.restore();
    }

    if (m_pendingPointInA.has_value()) {
        const QPointF pPending = rectA.topLeft() + (*m_pendingPointInA) * scaleA;
        QPainterPath guide;
        guide.moveTo(pPending);
        guide.lineTo(m_hoverScenePos);
        strokePath(p, guide, MANUAL_PENDING_COLOR, MANUAL_LINE_WIDTH, Qt::DashLine);
        p.setPen(ring);
        p.setBrush(MANUAL_PENDING_COLOR);
        p.drawEllipse(pPending, radius, radius);
    }
    p.restore();
}

bool ArtworkCanvas::handlePointPickingClick(const QPointF &scenePos)
{
    if (!hasBackendData(currentPair))
        return false;
    // Mêmes placements que drawSuperposedPair et drawFocusedPair.
    const QRectF fitted = QRectF(rect()).adjusted(PREVIEW_MARGIN, PREVIEW_MARGIN, -PREVIEW_MARGIN, -PREVIEW_MARGIN);
    const auto [placementA, placementB] = pairOverlayMode
        ? superposedPairPlacements(currentPair, contentRect())
        : focusedPairPlacements(currentPair, fitted);
    const auto clampToTile = [](const QPointF &point, const QSize &size) {
        return QPointF(qBound(0.0, point.x(), static_cast<double>(size.width())),
                       qBound(0.0, point.y(), static_cast<double>(size.height())));
    };

    const PointPickingState before = pointPickingState();
    if ((!pairOverlayMode || !m_pendingPointInA.has_value()) && placementA.rect.contains(scenePos)) {
        m_pendingPointInA = clampToTile(placementA.unmap(scenePos), currentPair.tileSizeA);
        const PointPickingState after = pointPickingState();
        emit manualPointsChanged();
        update();
        if (after != before) {
            emit pointPickingEdited(tr("Placer un point dans A"), before, after);
        }
        return true;
    }
    if (m_pendingPointInA.has_value() && placementB.rect.contains(scenePos)) {
        const QPointF pointA = *m_pendingPointInA;
        QPointF pointB = clampToTile(placementB.unmap(scenePos), currentPair.tileSizeB);
        bool hasRefinement = false;
        StitchingNs::ManualPointRefinementResult refinement;
        if (m_autoRefineManualPoints && !currentPair.imagePathA.isEmpty() && !currentPair.imagePathB.isEmpty()) {
            const StitchingNs::ManualTileSource sourceA = makeManualTileSource(currentPair.imagePathA);
            const StitchingNs::ManualTileSource sourceB = makeManualTileSource(currentPair.imagePathB);
            refinement = StitchingNs::refineInteractivePoint(
                sourceA, sourceB,
                {cv::Point2f(static_cast<float>(pointA.x()), static_cast<float>(pointA.y())),
                 cv::Point2f(static_cast<float>(pointB.x()), static_cast<float>(pointB.y()))});
            if (refinement.refined)
                pointB = clampToTile(QPointF(refinement.pointB.x, refinement.pointB.y), currentPair.tileSizeB);
            hasRefinement = true;
        }
        m_manualPointsA.append(pointA);
        m_manualPointsB.append(pointB);
        m_pendingPointInA.reset();
        const PointPickingState after = pointPickingState();
        emit manualPointsChanged();
        update();
        if (after != before) {
            emit pointPickingEdited(tr("Placer un point dans B"), before, after);
        }
        if (hasRefinement) {
            emit manualPointRefined(refinement.refined, refinement.shiftX, refinement.shiftY, refinement.nccScore);
        }
        return true;
    }
    return false;
}

bool ArtworkCanvas::hitTestManualPoint(const QPointF &scenePos, int &pairIndex, bool &isTileB) const
{
    if (!m_pickingPoints || !hasBackendData(currentPair))
        return false;
    const QRectF fitted = QRectF(rect()).adjusted(PREVIEW_MARGIN, PREVIEW_MARGIN, -PREVIEW_MARGIN, -PREVIEW_MARGIN);
    const auto [placementA, placementB] = pairOverlayMode
        ? superposedPairPlacements(currentPair, contentRect())
        : focusedPairPlacements(currentPair, fitted);

    // Tolérance convertie en repère scène pour rester constante en pixels écran quel que soit le zoom.
    const qreal sceneTolerance = MANUAL_POINT_HIT_RADIUS_PX / qMax(qreal(0.01), zoomPercent / 100.0);
    const qreal maxDistSq = sceneTolerance * sceneTolerance;
    qreal bestDistSq = maxDistSq;
    int bestIndex = -1;
    bool bestIsB = false;

    const int count = static_cast<int>(qMin(m_manualPointsA.size(), m_manualPointsB.size()));
    for (int i = 0; i < count; ++i) {
        const QPointF pA = placementA.rect.topLeft() + m_manualPointsA.at(i) * placementA.scale;
        const QPointF dA = scenePos - pA;
        const qreal distASq = dA.x() * dA.x() + dA.y() * dA.y();
        if (distASq <= bestDistSq) {
            bestDistSq = distASq;
            bestIndex = i;
            bestIsB = false;
        }
        const QPointF pB = placementB.rect.topLeft() + m_manualPointsB.at(i) * placementB.scale;
        const QPointF dB = scenePos - pB;
        const qreal distBSq = dB.x() * dB.x() + dB.y() * dB.y();
        if (distBSq <= bestDistSq) {
            bestDistSq = distBSq;
            bestIndex = i;
            bestIsB = true;
        }
    }
    if (bestIndex < 0)
        return false;
    pairIndex = bestIndex;
    isTileB = bestIsB;
    return true;
}

int ArtworkCanvas::hitTestManualLink(const QPointF &scenePos) const
{
    if (!m_pickingPoints || !hasBackendData(currentPair))
        return -1;
    const QRectF fitted = QRectF(rect()).adjusted(PREVIEW_MARGIN, PREVIEW_MARGIN, -PREVIEW_MARGIN, -PREVIEW_MARGIN);
    const auto [placementA, placementB] = pairOverlayMode
        ? superposedPairPlacements(currentPair, contentRect())
        : focusedPairPlacements(currentPair, fitted);

    // Tolérance convertie en repère scène pour rester constante en pixels écran quel que soit le zoom.
    const qreal sceneTolerance = MANUAL_LINK_HIT_TOLERANCE_PX / qMax(qreal(0.01), zoomPercent / 100.0);
    qreal bestDist = sceneTolerance;
    int bestIndex = -1;

    const int count = static_cast<int>(qMin(m_manualPointsA.size(), m_manualPointsB.size()));
    for (int i = 0; i < count; ++i) {
        const QPointF pA = placementA.rect.topLeft() + m_manualPointsA.at(i) * placementA.scale;
        const QPointF pB = placementB.rect.topLeft() + m_manualPointsB.at(i) * placementB.scale;
        const qreal dist = distanceToSegment(scenePos, QLineF(pA, pB));
        if (dist <= bestDist) {
            bestDist = dist;
            bestIndex = i;
        }
    }
    return bestIndex;
}

bool ArtworkCanvas::isOverPairTile(const QPointF &scenePos) const
{
    if (!hasBackendData(currentPair))
        return false;
    const QRectF fitted = QRectF(rect()).adjusted(PREVIEW_MARGIN, PREVIEW_MARGIN, -PREVIEW_MARGIN, -PREVIEW_MARGIN);
    const auto [placementA, placementB] = pairOverlayMode
        ? superposedPairPlacements(currentPair, contentRect())
        : focusedPairPlacements(currentPair, fitted);
    return placementA.rect.contains(scenePos) || placementB.rect.contains(scenePos);
}

void ArtworkCanvas::updateDraggedManualPoint(const QPointF &scenePos)
{
    if (!m_draggingManualPoint || !hasBackendData(currentPair))
        return;
    const int count = static_cast<int>(qMin(m_manualPointsA.size(), m_manualPointsB.size()));
    if (m_draggedPairIndex < 0 || m_draggedPairIndex >= count)
        return;

    const QRectF fitted = QRectF(rect()).adjusted(PREVIEW_MARGIN, PREVIEW_MARGIN, -PREVIEW_MARGIN, -PREVIEW_MARGIN);
    const auto [placementA, placementB] = pairOverlayMode
        ? superposedPairPlacements(currentPair, contentRect())
        : focusedPairPlacements(currentPair, fitted);

    const auto clampToTile = [](const QPointF &point, const QSize &size) {
        return QPointF(qBound(0.0, point.x(), static_cast<double>(size.width())),
                       qBound(0.0, point.y(), static_cast<double>(size.height())));
    };

    if (m_draggedInTileB)
        m_manualPointsB[m_draggedPairIndex] = clampToTile(placementB.unmap(scenePos), currentPair.tileSizeB);
    else
        m_manualPointsA[m_draggedPairIndex] = clampToTile(placementA.unmap(scenePos), currentPair.tileSizeA);
    update();
}

void ArtworkCanvas::drawEmptyState(QPainter &p)
{
    const QRect card = emptyImportCardRect();

    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);

    const QColor bgColor = m_emptyCardHovered ? QColor("#3e4852") : QColor("#3a3a3a");
    const QColor borderColor = m_emptyCardHovered ? QColor("#4b9bea") : QColor("#6d6d6d");
    p.setBrush(bgColor);
    p.setPen(QPen(borderColor, 1.5, Qt::DashLine));
    p.drawRoundedRect(card, 10, 10);

    const int circleSize = 48;
    const QRect circleRect(card.center().x() - circleSize / 2,
                           card.top() + 34, circleSize, circleSize);
    p.setPen(Qt::NoPen);
    p.setBrush(m_emptyCardHovered ? QColor("#4b91cd") : QColor("#397fb8"));
    p.drawEllipse(circleRect);

    p.setPen(QPen(Qt::white, 2.6, Qt::SolidLine, Qt::RoundCap));
    const QPoint c = circleRect.center();
    p.drawLine(QPoint(c.x() - 10, c.y()), QPoint(c.x() + 10, c.y()));
    p.drawLine(QPoint(c.x(), c.y() - 10), QPoint(c.x(), c.y() + 10));

    QFont titleFont = p.font();
    if (titleFont.pointSize() > 0)
        titleFont.setPointSize(titleFont.pointSize() + 1);
    else if (titleFont.pixelSize() > 0)
        titleFont.setPixelSize(titleFont.pixelSize() + 2);
    titleFont.setBold(true);
    p.setFont(titleFont);
    p.setPen(QColor("#ececec"));
    p.drawText(QRect(card.left() + 16, circleRect.bottom() + 16, card.width() - 32, 24),
               Qt::AlignCenter, tr("Ajouter des images"));

    QFont subFont = p.font();
    subFont.setBold(false);
    if (subFont.pointSize() > 0)
        subFont.setPointSize(qMax(8, subFont.pointSize() - 2));
    else if (subFont.pixelSize() > 0)
        subFont.setPixelSize(qMax(10, subFont.pixelSize() - 2));
    p.setFont(subFont);
    p.setPen(QColor("#aaaaaa"));
    p.drawText(QRect(card.left() + 18, circleRect.bottom() + 42, card.width() - 36, 36),
               Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap,
               tr("Cliquez ici pour importer un dossier de tuiles"));

    p.restore();
}

void ArtworkCanvas::drawGrid(QPainter& painter)
{
    const int cellCount = qMax(1, gridRows) * qMax(1, gridColumns);
    const QTransform transform = getGridTransform();
    int activeTileCount = 0;

    painter.save();
    painter.setClipRect(gridViewportRect, Qt::IntersectClip);
    painter.setWorldTransform(transform, true);

    for (int cellIndex = 0; cellIndex < cellCount; ++cellIndex) {
        if (cellIndex < gridTiles.size() &&
            !gridTiles.at(cellIndex).path.isEmpty() &&
            !gridTiles.at(cellIndex).empty)
            ++activeTileCount;

        // Les images hors écran ne sont ni lues ni redessinées.
        const QRectF screenRect =
            transform.mapRect(QRectF(getGridCellRect(cellIndex)));
        if (screenRect.intersects(QRectF(gridViewportRect)))
            drawGridCell(painter, cellIndex);
    }

    painter.restore();
    painter.setPen(QColor("#eeeeee"));
    const QRect summaryRect(
        GRID_TEXT_PADDING, gridViewportRect.top() - GRID_SUMMARY_HEIGHT,
        width() - 2 * GRID_TEXT_PADDING, GRID_SUMMARY_HEIGHT);
    painter.drawText(summaryRect, Qt::AlignLeft | Qt::AlignVCenter,
        tr("Grille %1 × %2 : %3 tuile(s)")
        .arg(gridRows).arg(gridColumns).arg(activeTileCount));
}

void ArtworkCanvas::drawGridCell(QPainter& painter, int cellIndex)
{
    const QRect cellRect = getGridCellRect(cellIndex);
    const GridTile fallbackTile;
    const GridTile& tile = cellIndex < gridTiles.size()
        ? gridTiles.at(cellIndex) : fallbackTile;
    painter.fillRect(cellRect, QColor("#282828"));

    if (!tile.path.isEmpty()) {
        const QRect imageRect =
            cellRect.adjusted(0, 0, 0, -GRID_LABEL_HEIGHT);
        drawPhoto(painter, imageRect, tile.path);
    }
    if (tile.empty)
        painter.fillRect(cellRect, QColor(20, 20, 20, 170));

    drawGridCellLabel(painter, cellRect, cellIndex);

    const bool isDragTarget =
        gridDragActive && cellIndex == dragTargetCell &&
        cellIndex != dragStartCell;
    if (isDragTarget)
        painter.fillRect(cellRect, QColor(75, 155, 234, 55));

    const bool selected = cellIndex == selectedGridCell;
    const bool highlighted = selected || isDragTarget;
    const bool unassigned = tile.path.isEmpty() && !tile.empty;
    const QColor normalBorder(unassigned ? "#555555" : "#e8c638");

    if (selected && unassigned &&
        cellRect.width() * gridDisplayScale >= GRID_MIN_LABEL_SCREEN_WIDTH &&
        cellRect.height() * gridDisplayScale >= GRID_MIN_LABEL_SCREEN_HEIGHT) {
        painter.setPen(QColor("#4b9bea"));
        painter.drawText(cellRect.adjusted(0, 0, 0, -GRID_LABEL_HEIGHT),
                         Qt::AlignCenter, tr("+ Ajouter une tuile"));
    }

    QPen border(highlighted ? QColor("#4b9bea") : normalBorder,
        highlighted ? 3 : 1, Qt::DashLine);
    border.setCosmetic(true);
    painter.setPen(border);
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(cellRect.adjusted(1, 1, -2, -2));
}

void ArtworkCanvas::drawGridCellLabel(QPainter& painter,
    const QRect& cellRect,
    int cellIndex)
{
    // En vue d'ensemble, masquer le texte devenu illisible.
    if (cellRect.width() * gridDisplayScale < GRID_MIN_LABEL_SCREEN_WIDTH ||
        cellRect.height() * gridDisplayScale < GRID_MIN_LABEL_SCREEN_HEIGHT)
        return;

    const GridTile fallbackTile;
    const GridTile& tile = cellIndex < gridTiles.size()
        ? gridTiles.at(cellIndex) : fallbackTile;
    const int columnCount = qMax(1, gridColumns);
    QString label = QStringLiteral("r%1_c%2")
        .arg(cellIndex / columnCount, 2, 10, QLatin1Char('0'))
        .arg(cellIndex % columnCount, 2, 10, QLatin1Char('0'));

    if (tile.empty)
        label += tr(" : CASE VIDE");
    else if (tile.path.isEmpty())
        label += tr(" : Déposer une tuile ici");
    else
        label += QStringLiteral(" : ") + QFileInfo(tile.path).fileName();

    const QRect labelRect(
        cellRect.left(), cellRect.bottom() - GRID_LABEL_HEIGHT + 1,
        cellRect.width(), GRID_LABEL_HEIGHT);
    painter.fillRect(labelRect, QColor(0, 0, 0, 170));
    painter.setPen(Qt::white);
    painter.drawText(
        labelRect.adjusted(GRID_TEXT_PADDING, 0, -GRID_TEXT_PADDING, 0),
        Qt::AlignLeft | Qt::AlignVCenter,
        QFontMetrics(painter.font()).elidedText(
            label, Qt::ElideRight, labelRect.width() - 2 * GRID_TEXT_PADDING));
}

void ArtworkCanvas::drawPainting(QPainter &p, const QRect &r)
{
    p.save();
    p.setClipRect(r);
    QLinearGradient bg(r.topLeft(), r.bottomRight());
    bg.setColorAt(0, QColor("#b6b5af"));
    bg.setColorAt(.55, QColor("#777872"));
    bg.setColorAt(1, QColor("#343532"));
    p.fillRect(r, bg);
    p.fillRect(r.adjusted(0, 0, 0, -int(r.height() * .80)), QColor("#171817"));

    const double sx = r.width() / 240.0;
    const double sy = r.height() / 360.0;
    p.translate(r.topLeft());
    p.scale(sx, sy);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor("#393a37"));
    QPainterPath body;
    body.moveTo(34, 360);
    body.cubicTo(38, 260, 64, 214, 101, 208);
    body.cubicTo(158, 198, 205, 276, 218, 360);
    body.closeSubpath();
    p.drawPath(body);
    p.setBrush(QColor("#b8b7b0"));
    p.drawEllipse(QRectF(88, 92, 68, 96));
    p.setBrush(QColor("#222321"));
    QPainterPath hair;
    hair.moveTo(84, 142);
    hair.cubicTo(69, 76, 82, 28, 132, 32);
    hair.cubicTo(184, 36, 193, 94, 168, 147);
    hair.cubicTo(166, 99, 140, 69, 104, 91);
    hair.closeSubpath();
    p.drawPath(hair);
    p.setBrush(QColor("#d4d1c7"));
    QPainterPath hat;
    hat.moveTo(68, 88);
    hat.cubicTo(75, 38, 158, 31, 181, 75);
    hat.lineTo(201, 102);
    hat.cubicTo(151, 85, 105, 83, 68, 101);
    hat.closeSubpath();
    p.drawPath(hat);
    p.setPen(QPen(QColor("#484945"), 2));
    p.drawLine(103, 137, 119, 135);
    p.drawLine(136, 135, 151, 137);
    p.drawLine(120, 140, 116, 159);
    p.drawLine(115, 169, 132, 170);
    p.setPen(QPen(QColor("#aaa9a2"), 1));
    for (int y = 210; y < 350; y += 14) {
        p.drawLine(48, y, 198, y - 8);
    }
    p.restore();

    p.setPen(QPen(QColor("#101010"), 5));
    p.setBrush(Qt::NoBrush);
    p.drawRect(r);
}

void ArtworkCanvas::drawPhoto(QPainter &p, const QRect &r, const QString &path)
{
        // Taille à lire : celle qui sera vraiment affichée, zoom de la vue et densité de l'écran compris.
    const QTransform &world = p.worldTransform();
    const qreal screenScale = qMax(qAbs(world.m11()), qAbs(world.m12())) * devicePixelRatioF();
    const int bucket = previewBucket(r, screenScale);
    const QString revision = fileRevision(path);
    const QString key = QStringLiteral("%1|%2|%3|%4").arg(path).arg(bucket).arg(revision, m_projectCacheDirectory);

    QImage image;
    if (const QImage *cached = m_imageCache.object(key)) {
        image = *cached;
    } else {
        // Repli sans flash « Chargement… » sur le dernier aperçu valide de même révision pendant la lecture du nouveau palier.
        const auto lastIt = m_lastPreviews.constFind(path);
        if (lastIt != m_lastPreviews.constEnd() && lastIt->revision == revision && !lastIt->image.isNull())
            image = lastIt->image;
        if (!m_panning)
            requestPreview(path, QSize(bucket, bucket), key, revision);
    }
    if (image.isNull()) {
        p.fillRect(r, QColor("#262626"));
        const bool unreadable = m_failedPreviewKeys.contains(key) && !m_pyramidLoading;
        p.setPen(unreadable ? QColor("#d35b55") : QColor("#b0b0b0"));
        p.drawText(r, Qt::AlignCenter, unreadable ? tr("Image illisible") : tr("Chargement…"));
        return;
    }

    const QSize targetSize = image.size().scaled(r.size(), Qt::KeepAspectRatio);
    const QRect targetRect(r.left() + (r.width() - targetSize.width()) / 2,
                           r.top() + (r.height() - targetSize.height()) / 2,
                           targetSize.width(), targetSize.height());

    p.save();
    p.setClipRect(r, Qt::IntersectClip);
    p.drawImage(targetRect, image);

    // Hors grille, la zone visible est relue plus finement dans la pyramide quand on zoome.
    if (modeValue != FrontendUtils::kModeGrid)
        drawVisibleRegion(p, path, QRectF(targetRect), image.width());
    p.restore();
}
