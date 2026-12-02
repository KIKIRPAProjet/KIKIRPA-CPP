// src/frontend/artworkcanvas.cpp
#include "artworkcanvas.h"
#include "core/io/pyramid_cache.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"
#include "frontendutils.h"
#include "left_toolbar.h"

#include <QApplication>
#include <QFileInfo>
#include <QImageReader>
#include <QtConcurrent>
#include <QEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QWheelEvent>

#include <algorithm>
#include <utility>

namespace {
constexpr int kMinimumWidth = 360;
constexpr int kMinimumHeight = 120;   // assez bas pour laisser grandir le panneau du bas ; le dessin est recadré
constexpr int kPairGutter = 22;
constexpr int kMinImageWidth = 130;
constexpr int kMinImageHeight = 180;
constexpr double kPairAspect = 0.78;
constexpr double kSingleAspect = 0.70;
constexpr int kMinZoomPercent = 1;
constexpr int kMaxZoomPercent = 1600;
constexpr double kZoomWheelFactor = 1.15;
constexpr qsizetype kImageCacheMaxBytes = 64 * 1024 * 1024; // 64 Mio max pour le cache d'aperçus

// Modes de l'espace de travail (voir FrontendUtils::MODE_NAMES).
constexpr int kModeGrid = 1;
constexpr int kModePair = 2;
constexpr int MODE_SEAM = 3;
constexpr int kModeExport = 4;   // Image finale

// Index de l'outil de recadrage dans la barre latérale gauche.
constexpr int kCropTool = LeftToolbar::kCropToolIndex;
}

ArtworkCanvas::ArtworkCanvas(QWidget *parent) : QWidget(parent)
{
    setMinimumSize(kMinimumWidth, kMinimumHeight);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    m_imageCache.setMaxCost(kImageCacheMaxBytes);
    m_previewWatcher = new QFutureWatcher<QImage>(this);
    connect(m_previewWatcher, &QFutureWatcher<QImage>::finished, this, [this]() {
        const QImage image = m_previewWatcher->result();
        const QString key = m_pendingPreviewKey;
        m_pendingPreviewKey.clear();
        if (!image.isNull() && !key.isEmpty()) {
            const qsizetype cost = std::max<qsizetype>(1, image.sizeInBytes());
            m_imageCache.insert(key, new QImage(image), cost);
            m_failedPreviewKey.clear();
        } else {
            m_failedPreviewKey = key;
        }
        update();
    });
    m_viewportWatcher = new QFutureWatcher<FrontendUtils::PyramidalViewport>(this);
    connect(m_viewportWatcher, &QFutureWatcher<FrontendUtils::PyramidalViewport>::finished,
            this, [this]() {
        const FrontendUtils::PyramidalViewport viewport = m_viewportWatcher->result();
        const QString key = m_pendingViewportKey;
        m_pendingViewportKey.clear();
        if (viewport.isValid && !viewport.image.isNull() && !key.isEmpty()) {
            const qsizetype cost = std::max<qsizetype>(1, viewport.image.sizeInBytes());
            m_imageCache.insert(key, new QImage(viewport.image), cost);
            m_failedViewportKey.clear();
        } else {
            m_failedViewportKey = key;
        }
        update();
    });
}

void ArtworkCanvas::requestPreview(const QString &path, const QSize &size, const QString &cacheKey)
{
    if (path.isEmpty() || cacheKey.isEmpty() || cacheKey == m_failedPreviewKey
        || m_imageCache.contains(cacheKey) || m_previewWatcher->isRunning()
        || m_viewportWatcher->isRunning()) {
        return;
    }

    m_pendingPreviewKey = cacheKey;
    m_previewWatcher->setFuture(QtConcurrent::run([path, size]() {
        return readPreviewImage(path, size);
    }));
}

void ArtworkCanvas::requestViewport(const QString &path, const QPointF &origin, const QSize &size,
                                   qreal zoom, const QString &cacheKey)
{
    if (path.isEmpty() || cacheKey.isEmpty() || cacheKey == m_failedViewportKey
        || m_imageCache.contains(cacheKey) || m_viewportWatcher->isRunning()
        || m_previewWatcher->isRunning()) {
        return;
    }

    m_pendingViewportKey = cacheKey;
    m_viewportWatcher->setFuture(QtConcurrent::run([path, origin, size, zoom]() {
        return FrontendUtils::readPyramidalViewport(path, origin, size, zoom);
    }));
}

//enregistrement de la nouvelle paire choisie + envoie l'update pour afficher les bonnes paires à l'écran
void ArtworkCanvas::setCurrentPair(const FrontendUtils::PairAlignmentInfo &pair)
{
    currentPair = pair;
    if (pair.pairIndex >= 0 && pair.pairIndex < m_allPairs.size()
        && m_allPairs.at(pair.pairIndex).pairIndex == pair.pairIndex) {
        m_allPairs[pair.pairIndex] = pair;
    }
    if (modeValue == kModePair && pairOverlayMode)
        fitToWindow();
    else
        update();
}

void ArtworkCanvas::setMode(int mode)
{
    if (modeValue != mode) {
        modeValue = mode;
        fitToWindow();
        update();
    }
}

void ArtworkCanvas::setZoom(qreal zoom)
{
    const qreal newZoom = qBound(qreal(kMinZoomPercent), zoom, qreal(kMaxZoomPercent));
    if (newZoom != zoomPercent) {
        if (zoomPercent > 0) {
            const qreal oldScale = zoomPercent / 100.0;
            const qreal newScale = newZoom / 100.0;
            // Préserver le centre de la vue (centre de la fenêtre) lors du zoom
            m_panOffset = m_panOffset * (newScale / oldScale);
        }
        zoomPercent = newZoom;
        emit zoomChanged(zoomPercent);
        update();
    }
}

// Vue d'ensemble de l'alignement (toutes les tuiles et leurs paires), ni paire isolée ni superposée.
bool ArtworkCanvas::isPairOverviewShown() const
{
    return modeValue == kModePair && !pairOverlayMode && !m_pairIsolated && !m_resultTiles.isEmpty();
}

QTransform ArtworkCanvas::viewTransform() const
{
    const qreal scale = zoomPercent / 100.0;
    const QPointF viewCenter(width() / 2.0, height() / 2.0);
    QTransform transform;
    transform.translate(viewCenter.x() + m_panOffset.x(),
        viewCenter.y() + m_panOffset.y());
    transform.scale(scale, scale);
    transform.translate(-viewCenter.x(), -viewCenter.y());
    return transform;
}

QSize ArtworkCanvas::contentSize() const
{
    if (modeValue == kModeExport || modeValue == MODE_SEAM) {
        if (!m_mosaicFullDimensions.isEmpty())
            return m_mosaicFullDimensions;
        if (!m_mosaicPreview.isNull())
            return m_mosaicPreview.size();
    } else if (modeValue == kModePair) {
        if (pairOverlayMode && !currentPair.tileSizeA.isEmpty() && !currentPair.tileSizeB.isEmpty()) {
            const QRectF bounds = QRectF(QPointF(0, 0), QSizeF(currentPair.tileSizeA)) |
                                  QRectF(QPointF(currentPair.dx, currentPair.dy), QSizeF(currentPair.tileSizeB));
            if (bounds.width() > 0 && bounds.height() > 0)
                return bounds.size().toSize();
        }
        if (!m_resultTiles.isEmpty()) {
            int rows = 1;
            int columns = 1;
            QSize cell(1, 1);
            for (const ResultTile &tile : m_resultTiles) {
                rows = qMax(rows, tile.row + 1);
                columns = qMax(columns, tile.column + 1);
                cell = cell.expandedTo(tile.size);
            }
            constexpr double kGapFraction = 0.04;
            constexpr int kBand = 20;
            const double gap = kGapFraction * qMax(cell.width(), cell.height());
            const int totalW = qRound(columns * cell.width() + (columns - 1) * gap);
            const int totalH = qRound(rows * cell.height() + (rows - 1) * gap + rows * kBand);
            if (totalW > 0 && totalH > 0)
                return QSize(totalW, totalH);
        }
    }

    if (!imagePaths.isEmpty()) {
        const QString firstPath = imagePaths.first();
        const QString pyr = FrontendUtils::findPyramidPathForSource(firstPath);
        const QString pathToRead = !pyr.isEmpty() ? pyr : firstPath;
        if (QFileInfo::exists(pathToRead)) {
            IONs::PyramidalTiffReaderClass reader(IONs::pathFromUtf8(pathToRead.toStdString()));
            int w = 0, h = 0;
            std::string err;
            if (reader.getLevelDimensions(0, w, h, err) && w > 0 && h > 0)
                return QSize(w, h);
        }
        QImageReader qreader(firstPath);
        const QSize sz = qreader.size();
        if (sz.isValid() && sz.width() > 0 && sz.height() > 0)
            return sz;
    }
    return QSize();
}

void ArtworkCanvas::fitToWindow()
{
    m_panOffset = QPointF(0.0, 0.0);
    qreal fitZoom = 100.0;

    if (modeValue != kModeGrid) {
        const QSize displaySize = contentSize();
        if (displaySize.width() > 0 && displaySize.height() > 0) {
            const QRect target = rect().adjusted(24, 24, -24, -24);
            const double scaleX = static_cast<double>(target.width()) / displaySize.width();
            const double scaleY = static_cast<double>(target.height()) / displaySize.height();
            const double fitScale = std::min(scaleX, scaleY);
            fitZoom = qBound(qreal(kMinZoomPercent), fitScale * 100.0, qreal(kMaxZoomPercent));
        }
    } else {
        fitZoom = 100;
    }

    zoomPercent = fitZoom;
    emit zoomChanged(zoomPercent);
    update();
}

void ArtworkCanvas::resetView()
{
    fitToWindow();
}

void ArtworkCanvas::setGridState(int rows, int columns,
    const QVector<GridTile>& tiles, int selectedCell)
{
    gridRows = rows;
    gridColumns = columns;
    gridTiles = tiles;
    selectedGridCell = selectedCell;
    update();
}

void ArtworkCanvas::setGridCallbacks(std::function<void(int)> selectionChanged,
                                     std::function<void(int, int)> cellsSwapped,
                                     std::function<void(int)> cellDoubleClicked,
                                     std::function<void()> cellDeleteRequested)
{
    selectionChangedCallback = std::move(selectionChanged);
    cellsSwappedCallback = std::move(cellsSwapped);
    cellDoubleClickedCallback = std::move(cellDoubleClicked);
    cellDeleteRequestedCallback = std::move(cellDeleteRequested);
}

bool ArtworkCanvas::hasActiveImages() const
{
    if (!imagePaths.isEmpty())
        return true;
    for (const GridTile &tile : gridTiles) {
        if (!tile.path.isEmpty())
            return true;
    }
    return false;
}

QRect ArtworkCanvas::emptyImportCardRect() const
{
    const int cardW = qMin(340, qMax(220, width() - 48));
    const int cardH = qMin(190, qMax(140, height() - 48));
    return QRect((width() - cardW) / 2, (height() - cardH) / 2, cardW, cardH);
}

ArtworkCanvas::CropHandle ArtworkCanvas::hitTestCropHandle(const QPoint &pos) const
{
    if (!m_cropSelectionRect.isValid() || m_cropSelectionRect.isEmpty()) {
        return CropHandle::None;
    }

    constexpr int margin = 12;
    const QRect &cropRect = m_cropSelectionRect;

    // Coins (prioritaires)
    if (QRect(cropRect.left() - margin, cropRect.top() - margin, 2 * margin, 2 * margin).contains(pos))
        return CropHandle::TopLeft;
    if (QRect(cropRect.right() - margin, cropRect.top() - margin, 2 * margin, 2 * margin).contains(pos))
        return CropHandle::TopRight;
    if (QRect(cropRect.left() - margin, cropRect.bottom() - margin, 2 * margin, 2 * margin).contains(pos))
        return CropHandle::BottomLeft;
    if (QRect(cropRect.right() - margin, cropRect.bottom() - margin, 2 * margin, 2 * margin).contains(pos))
        return CropHandle::BottomRight;

    // Bords
    if (qAbs(pos.y() - cropRect.top()) <= margin && pos.x() >= cropRect.left() && pos.x() <= cropRect.right())
        return CropHandle::Top;
    if (qAbs(pos.y() - cropRect.bottom()) <= margin && pos.x() >= cropRect.left() && pos.x() <= cropRect.right())
        return CropHandle::Bottom;
    if (qAbs(pos.x() - cropRect.left()) <= margin && pos.y() >= cropRect.top() && pos.y() <= cropRect.bottom())
        return CropHandle::Left;
    if (qAbs(pos.x() - cropRect.right()) <= margin && pos.y() >= cropRect.top() && pos.y() <= cropRect.bottom())
        return CropHandle::Right;

    // Déplacement complet à l'intérieur
    if (cropRect.contains(pos))
        return CropHandle::Move;

    return CropHandle::None;
}

void ArtworkCanvas::mousePressEvent(QMouseEvent *event)
{
    if (!hasActiveImages()) {
        if (event->button() == Qt::LeftButton && emptyImportCardRect().contains(event->pos())) {
            emit importTilesRequested();
            event->accept();
            return;
        }
    }
    setFocus();
    if (modeValue == kModeGrid && event->button() == Qt::LeftButton) {
        dragStartCell = gridCellAt(event->pos());
        if (dragStartCell >= 0) {
            dragTargetCell = dragStartCell;
            selectedGridCell = dragStartCell;
            m_panning = false;
            setCursor(Qt::ClosedHandCursor);
            if (selectionChangedCallback)
                selectionChangedCallback(selectedGridCell);
            update();
            event->accept();
            return;
        }

        // Clic hors tuile (sur le fond) : déplacement panoramique au maintien du clic gauche
        dragStartCell = -1;
        dragTargetCell = -1;
        m_panning = true;
        m_lastPanPos = event->pos();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }

    if (modeValue == kModeExport && m_activeTool == kCropTool && event->button() == Qt::LeftButton) {
        const QPoint scenePos = viewTransform().inverted().map(event->pos());   // repère de l'image non zoomée
        const QRect displayedImageRect = mosaicDisplayedRect();
        if (displayedImageRect.contains(scenePos)) {
            m_cropDragStart = scenePos;
            m_cropRectAtDragStart = m_cropSelectionRect;
            m_activeHandle = hitTestCropHandle(scenePos);
            m_isCropping = true;

            // Si clic hors poignée et hors cadre, démarre une nouvelle sélection
            if (m_activeHandle == CropHandle::None) {
                m_cropStartPos = scenePos;
                m_cropSelectionRect = QRect(m_cropStartPos, QSize(0, 0));
            }
            update();
            event->accept();
            return;
        }
    }

    if (modeValue == kModePair && m_pickingPoints && event->button() == Qt::RightButton) {
        undoLastPickedPoint();
        event->accept();
        return;
    }

    if (event->button() == Qt::LeftButton || event->button() == Qt::MiddleButton) {
        m_panning = true;
        m_lastPanPos = event->pos();
        m_pressPos = event->pos();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void ArtworkCanvas::mouseDoubleClickEvent(QMouseEvent *event)
{
    // Grille : double-clic sur une case pour y mettre (ou remplacer) une tuile.
    if (modeValue == kModeGrid && event->button() == Qt::LeftButton && cellDoubleClickedCallback) {
        const int cell = gridCellAt(event->pos());
        if (cell >= 0) {
            selectedGridCell = cell;
            if (selectionChangedCallback)
                selectionChangedCallback(cell);
            cellDoubleClickedCallback(cell);
            event->accept();
            return;
        }
    }
    if (modeValue == kModeExport && m_activeTool == kCropTool) {
        const QPoint scenePos = viewTransform().inverted().map(event->pos());   // repère de l'image non zoomée
        if (m_cropSelectionRect.isValid() && m_cropSelectionRect.contains(scenePos)) {
            applyCrop();
            event->accept();
            return;
        }
    }
    QWidget::mouseDoubleClickEvent(event);
}

void ArtworkCanvas::mouseMoveEvent(QMouseEvent *event)
{
    if (!hasActiveImages()) {
        const bool hovered = emptyImportCardRect().contains(event->pos());
        if (hovered != m_emptyCardHovered) {
            m_emptyCardHovered = hovered;
            if (hovered)
                setCursor(Qt::PointingHandCursor);
            else
                unsetCursor();
            update();
        }
        event->accept();
        return;
    }
    if (modeValue == kModeGrid && dragStartCell >= 0) {
        const int hovered = gridCellAt(event->pos());
        if (hovered != dragTargetCell) {
            dragTargetCell = hovered;
            update();
        }
        event->accept();
        return;
    }
    if (m_panning) {
        if (!(event->buttons() & (Qt::LeftButton | Qt::MiddleButton))) {
            m_panning = false;
            unsetCursor();
            update();
            return;
        }
        m_panOffset += event->pos() - m_lastPanPos;
        m_lastPanPos = event->pos();
        update();
        event->accept();
        return;
    }
    if (modeValue == kModePair && m_pickingPoints) {
        m_hoverScenePos = viewTransform().inverted().map(QPointF(event->pos()));
        setCursor(Qt::CrossCursor);
        if (m_pendingPointInA.has_value())
            update();
        event->accept();
        return;
    }
    if (isPairOverviewShown()) {   // main au survol d'une paire : on peut la choisir d'un clic
        const bool overPair = pairAt(viewTransform().inverted().map(QPointF(event->pos()))) >= 0;
        if (overPair)
            setCursor(Qt::PointingHandCursor);
        else
            unsetCursor();
        event->accept();
        return;
    }
    if (modeValue == kModeExport && m_activeTool == kCropTool) {
        const QPoint scenePos = viewTransform().inverted().map(event->pos());   // repère de l'image non zoomée
        const QRect displayedImageRect = mosaicDisplayedRect();
        const int clampedX = qBound(displayedImageRect.left(), scenePos.x(), displayedImageRect.right());
        const int clampedY = qBound(displayedImageRect.top(), scenePos.y(), displayedImageRect.bottom());
        const QPoint curPos(clampedX, clampedY);

        if (m_isCropping) {
            const QPoint delta = curPos - m_cropDragStart;
            if (m_activeHandle == CropHandle::None) {
                m_cropSelectionRect = QRect(m_cropStartPos, curPos).normalized();
            } else if (m_activeHandle == CropHandle::Move) {
                QRect moved = m_cropRectAtDragStart.translated(delta);
                if (moved.left() < displayedImageRect.left()) moved.moveLeft(displayedImageRect.left());
                if (moved.top() < displayedImageRect.top()) moved.moveTop(displayedImageRect.top());
                if (moved.right() > displayedImageRect.right()) moved.moveRight(displayedImageRect.right());
                if (moved.bottom() > displayedImageRect.bottom()) moved.moveBottom(displayedImageRect.bottom());
                m_cropSelectionRect = moved;
            } else {
                QRect adjustedCropRect = m_cropRectAtDragStart;
                switch (m_activeHandle) {
                    case CropHandle::TopLeft:
                        adjustedCropRect.setTop(qMin(curPos.y(), adjustedCropRect.bottom() - 15));
                        adjustedCropRect.setLeft(qMin(curPos.x(), adjustedCropRect.right() - 15));
                        break;
                    case CropHandle::TopRight:
                        adjustedCropRect.setTop(qMin(curPos.y(), adjustedCropRect.bottom() - 15));
                        adjustedCropRect.setRight(qMax(curPos.x(), adjustedCropRect.left() + 15));
                        break;
                    case CropHandle::BottomLeft:
                        adjustedCropRect.setBottom(qMax(curPos.y(), adjustedCropRect.top() + 15));
                        adjustedCropRect.setLeft(qMin(curPos.x(), adjustedCropRect.right() - 15));
                        break;
                    case CropHandle::BottomRight:
                        adjustedCropRect.setBottom(qMax(curPos.y(), adjustedCropRect.top() + 15));
                        adjustedCropRect.setRight(qMax(curPos.x(), adjustedCropRect.left() + 15));
                        break;
                    case CropHandle::Top:
                        adjustedCropRect.setTop(qMin(curPos.y(), adjustedCropRect.bottom() - 15));
                        break;
                    case CropHandle::Bottom:
                        adjustedCropRect.setBottom(qMax(curPos.y(), adjustedCropRect.top() + 15));
                        break;
                    case CropHandle::Left:
                        adjustedCropRect.setLeft(qMin(curPos.x(), adjustedCropRect.right() - 15));
                        break;
                    case CropHandle::Right:
                        adjustedCropRect.setRight(qMax(curPos.x(), adjustedCropRect.left() + 15));
                        break;
                    default:
                        break;
                }
                m_cropSelectionRect = adjustedCropRect.intersected(displayedImageRect);
            }
            update();
            event->accept();
            return;
        }

        // Survol : mise à jour du curseur selon la zone sous la souris
        if (m_cropSelectionRect.isValid() && !m_cropSelectionRect.isEmpty()) {
            const CropHandle handle = hitTestCropHandle(scenePos);
            switch (handle) {
                case CropHandle::TopLeft:
                case CropHandle::BottomRight:
                    setCursor(Qt::SizeFDiagCursor);
                    break;
                case CropHandle::TopRight:
                case CropHandle::BottomLeft:
                    setCursor(Qt::SizeBDiagCursor);
                    break;
                case CropHandle::Top:
                case CropHandle::Bottom:
                    setCursor(Qt::SizeVerCursor);
                    break;
                case CropHandle::Left:
                case CropHandle::Right:
                    setCursor(Qt::SizeHorCursor);
                    break;
                case CropHandle::Move:
                    setCursor(Qt::SizeAllCursor);
                    break;
                case CropHandle::None:
                    setCursor(Qt::CrossCursor);
                    break;
            }
        } else {
            setCursor(Qt::CrossCursor);
        }
    } else {
        unsetCursor();
    }

    QWidget::mouseMoveEvent(event);
}


void ArtworkCanvas::leaveEvent(QEvent *event)
{
    if (m_emptyCardHovered) {
        m_emptyCardHovered = false;
        unsetCursor();
        update();
    }
    QWidget::leaveEvent(event);
}

void ArtworkCanvas::mouseReleaseEvent(QMouseEvent *event)
{
    if (modeValue == kModeGrid && event->button() == Qt::LeftButton) {
        if (dragStartCell >= 0) {
            const int targetCell = gridCellAt(event->pos());
            if (targetCell >= 0 && targetCell != dragStartCell) {
                if (cellsSwappedCallback)
                    cellsSwappedCallback(dragStartCell, targetCell);
            }
            dragStartCell = -1;
            dragTargetCell = -1;
            unsetCursor();
            update();
            event->accept();
            return;
        }
        if (m_panning) {
            m_panning = false;
            unsetCursor();
            update();
            event->accept();
            return;
        }
    }

    if (m_panning && (event->button() == Qt::LeftButton || event->button() == Qt::MiddleButton)) {
        m_panning = false;
        unsetCursor();
        update();
        // Clic sans glisser dans la vue Alignement : place un point manuel ou isole la paire cliquée.
        const bool isClick = (event->pos() - m_pressPos).manhattanLength() < QApplication::startDragDistance();
        if (isClick && event->button() == Qt::LeftButton) {
            const QPointF scenePos = viewTransform().inverted().map(QPointF(event->pos()));
            if (modeValue == kModePair && m_pickingPoints) {
                handlePointPickingClick(scenePos);
            } else if (isPairOverviewShown()) {
                const int pairIndex = pairAt(scenePos);
                if (pairIndex >= 0) {
                    setPairIsolated(true);
                    emit pairClicked(pairIndex);
                }
            }
        }
        event->accept();
        return;
    }

    if (modeValue == kModeExport && m_activeTool == kCropTool && event->button() == Qt::LeftButton && m_isCropping) {
        m_isCropping = false;
        m_activeHandle = CropHandle::None;
        if (m_cropSelectionRect.width() < 15 || m_cropSelectionRect.height() < 15) {
            m_cropSelectionRect = QRect();
        }
        update();
        event->accept();
        return;
    }

    QWidget::mouseReleaseEvent(event);
}

void ArtworkCanvas::wheelEvent(QWheelEvent *event)
{
    const int delta = event->angleDelta().y();
    if (delta == 0) {
        QWidget::wheelEvent(event);
        return;
    }

    const qreal factor = (delta > 0) ? kZoomWheelFactor : (1.0 / kZoomWheelFactor);
    const qreal newZoom = qBound(qreal(kMinZoomPercent), zoomPercent * factor, qreal(kMaxZoomPercent));
    if (newZoom != zoomPercent) {
        const qreal oldScale = zoomPercent / 100.0;
        const qreal newScale = newZoom / 100.0;
        const QPointF center(width() / 2.0, height() / 2.0);
        const QPointF mousePos = event->position();
        m_panOffset = mousePos - center - (mousePos - center - m_panOffset) * (newScale / oldScale);
        zoomPercent = newZoom;
        emit zoomChanged(zoomPercent);
        update();
    }
    event->accept();
}

void ArtworkCanvas::keyPressEvent(QKeyEvent *event)
{
    // Grille : Suppr ou Retour arrière retire la tuile de la case sélectionnée (après confirmation).
    if (modeValue == kModeGrid && (event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace)
            && cellDeleteRequestedCallback) {
        cellDeleteRequestedCallback();
        event->accept();
        return;
    }
    if (modeValue == kModePair && event->key() == Qt::Key_Escape) {
        if (m_pickingPoints) {
            stopPointPicking();
            emit pointPickingCancelled();
            event->accept();
            return;
        }
        if (pairOverlayMode || m_pairIsolated) {
            setPairOverlayMode(false);
            setPairIsolated(false);
            event->accept();
            return;
        }
    }
    if (modeValue == kModeExport && m_activeTool == kCropTool) {
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            applyCrop();
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Escape) {
            cancelCropSelection();
            event->accept();
            return;
        }
    }
    QWidget::keyPressEvent(event);
}

int ArtworkCanvas::gridCellAt(const QPoint &point) const
{
    const QPoint scenePos = viewTransform().inverted().map(point);
    for (int index = 0; index < gridCellRects.size(); ++index)
        if (gridCellRects.at(index).contains(scenePos))
            return index;
    return -1;
}

// Dessine la zone de recouvrement (orange) et les points retenus (verts) / rejetés (rouges) de la paire courante.
// exemple avant la connection au backend : les positions (x, y) des points sont simulées en attendant la connexion avec Matches::pointsInA / pointsInB du backend.
void ArtworkCanvas::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(rect(), QColor("#484848"));
    p.setRenderHint(QPainter::SmoothPixmapTransform);

    const qreal scale = zoomPercent / 100.0;
    const QPointF viewCenter(width() / 2.0, height() / 2.0);
    auto beginViewTransform = [&]() {
        p.save();
        p.translate(viewCenter + m_panOffset);
        p.scale(scale, scale);
        p.translate(-viewCenter);
    };

    if (modeValue == kModeExport) {
        // Calques superposés (onglet Calques), sauf si la mosaïque fusionnée est demandée ou pendant un recadrage,
        // qui s'applique toujours à la mosaïque fusionnée.
        const bool cropping = m_activeTool == kCropTool || m_isCropped;
        if (!fusedMosaicVisible && !cropping) {
            beginViewTransform();
            const bool layersDrawn = drawAssemblyLayers(p);
            p.restore();
            if (layersDrawn) {
                p.setPen(QColor("#dddddd"));
                p.drawText(QRect(14, height() - 30, 160, 20), Qt::AlignLeft,
                           FrontendUtils::formatZoomPercent(zoomPercent) + QStringLiteral(" %"));
                return;
            }
        }
        if (!m_mosaicPreview.isNull() || !m_mosaicFilePath.isEmpty()) {
            const QRect displayedRect = mosaicDisplayedRect();
            beginViewTransform();
            drawMosaicPreview(p, seamVisible && !cropping);

            // Surcouche interactive de recadrage si l'outil est sélectionné
            if (m_activeTool == kCropTool) {
                drawCropOverlay(p, displayedRect);
            }
            p.restore();

            p.setPen(QColor("#dddddd"));
            p.drawText(QRect(14, height() - 30, 160, 20), Qt::AlignLeft,
                       FrontendUtils::formatZoomPercent(zoomPercent) + QStringLiteral(" %"));
            return;
        }

        // Si l'image n'est pas encore prête : message sobre centré
        QFont font = p.font();
        font.setPointSize(13);
        p.setFont(font);
        p.setPen(QColor("#b0b0b0"));
        p.drawText(rect(), Qt::AlignCenter,
                   tr("Un peu de patience : l'image n'est pas encore prête"));
        return;
    }

    if (!hasActiveImages()) {
        drawEmptyState(p);
        return;
    }

    // Ligne de couture : la mosaïque et ses coutures suivent le zoom, le message et le pourcentage non.
    if (modeValue == MODE_SEAM) {
        beginViewTransform();
        const bool drawn = drawMosaicPreview(p, true);
        p.restore();
        if (drawn) {
            p.setPen(QColor("#dddddd"));
            p.drawText(QRect(14, height() - 30, 160, 20), Qt::AlignLeft,
                       FrontendUtils::formatZoomPercent(zoomPercent) + QStringLiteral(" %"));
            return;
        }
    }
    if (modeValue == MODE_SEAM) {
        drawCenteredMessage(p, tr("Lancez l'assemblage pour afficher les lignes de couture calculées."));
        return;
    }

    if (modeValue == kModeGrid) {
        beginViewTransform();
        drawGrid(p);
        p.restore();
        p.setPen(QColor("#dddddd"));
        p.drawText(QRect(14, height() - 30, 160, 20), Qt::AlignLeft,
                   FrontendUtils::formatZoomPercent(zoomPercent) + QStringLiteral(" %"));
        return;
    }

    if (modeValue == kModePair) {
        beginViewTransform();
        drawPairView(p);
        p.restore();
        p.setPen(QColor("#dddddd"));
        p.drawText(QRect(14, height() - 30, 160, 20), Qt::AlignLeft,
                   FrontendUtils::formatZoomPercent(zoomPercent) + QStringLiteral(" %"));
        return;
    }

    const QSize nativeSize = contentSize();
    const int imageW = nativeSize.width() > 0 ? nativeSize.width() : 2000;
    const int imageH = nativeSize.height() > 0 ? nativeSize.height() : 1500;
    const int x0 = (width() - imageW) / 2;
    const int y0 = (height() - imageH) / 2;

    const QRect firstImageRect(x0, y0, imageW, imageH);
    beginViewTransform();

    if (!imagePaths.isEmpty())
        drawPhoto(p, firstImageRect, imagePaths.first());
    else
        drawPainting(p, firstImageRect);

    p.restore();
    p.setPen(QColor("#dddddd"));
    p.drawText(QRect(14, height() - 30, 160, 20), Qt::AlignLeft,
               FrontendUtils::formatZoomPercent(zoomPercent) + QStringLiteral(" %"));
}

void ArtworkCanvas::setSeamVisible(bool visible)
{
    if (seamVisible != visible) {
        seamVisible = visible;
        update();
    }
}

void ArtworkCanvas::setAlignmentErrorVisible(bool visible)
{
    if (alignmentErrorVisible != visible) {
        alignmentErrorVisible = visible;
        update();
    }
}

void ArtworkCanvas::setPairOverlayMode(bool enabled)
{
    if (pairOverlayMode != enabled) {
        pairOverlayMode = enabled;
        if (modeValue == kModePair)
            fitToWindow();
        else {
            zoomPercent = 100;
            m_panOffset = QPointF(0.0, 0.0);
            emit zoomChanged(100);
            update();
        }
        emit pairViewModeChanged();
    }
}

void ArtworkCanvas::setPairIsolated(bool isolated)
{
    if (m_pairIsolated != isolated) {
        m_pairIsolated = isolated;
        zoomPercent = 100;
        m_panOffset = QPointF(0.0, 0.0);
        emit zoomChanged(100);
        emit pairViewModeChanged();
        update();
    }
}

void ArtworkCanvas::startPointPicking(const QVector<QPointF> &initialPointsA,
                                      const QVector<QPointF> &initialPointsB)
{
    m_pickingPoints = true;
    m_pendingPointInA.reset();
    const int count = static_cast<int>(qMin(initialPointsA.size(), initialPointsB.size()));
    m_manualPointsA = initialPointsA.mid(0, count);
    m_manualPointsB = initialPointsB.mid(0, count);
    setPairOverlayMode(false);
    setPairIsolated(true);
    emit manualPointsChanged();
    update();
}

void ArtworkCanvas::undoLastPickedPoint()
{
    if (m_pendingPointInA.has_value()) {
        m_pendingPointInA.reset();
    } else if (!m_manualPointsA.isEmpty() && !m_manualPointsB.isEmpty()) {
        m_manualPointsA.removeLast();
        m_manualPointsB.removeLast();
    }
    emit manualPointsChanged();
    update();
}

void ArtworkCanvas::stopPointPicking()
{
    if (!m_pickingPoints && !m_pendingPointInA.has_value()
        && m_manualPointsA.isEmpty() && m_manualPointsB.isEmpty()) {
        return;
    }
    m_pickingPoints = false;
    m_pendingPointInA.reset();
    m_manualPointsA.clear();
    m_manualPointsB.clear();
    unsetCursor();
    update();
}

void ArtworkCanvas::setMosaicPreview(const QImage &image) {
    m_mosaicPreview = image;
    m_originalMosaicPreview = image;
    m_isCropped = false;
    m_cropNormalizedRect = QRectF(0, 0, 1, 1);
    m_cropSelectionRect = QRect();
    if (!image.isNull() && m_mosaicFullDimensions.isEmpty())
        m_mosaicFullDimensions = image.size();
    else if (image.isNull() && m_mosaicFilePath.isEmpty())
        m_mosaicFullDimensions = QSize();
    if (!image.isNull()) {
        fitToWindow();
    } else {
        update();
    }
}

void ArtworkCanvas::setMosaicFilePath(const QString &path)
{
    if (m_mosaicFilePath != path) {
        m_imageCache.clear();
        m_failedPreviewKey.clear();
        m_failedViewportKey.clear();
    }
    m_mosaicFilePath = path;
    m_mosaicFullDimensions = m_originalMosaicPreview.size();
    if (!path.isEmpty() && QFileInfo::exists(path)) {
        IONs::PyramidalTiffReaderClass reader(IONs::pathFromUtf8(path.toStdString()));
        int w = 0;
        int h = 0;
        std::string err;
        if (reader.getLevelDimensions(0, w, h, err) && w > 0 && h > 0) {
            m_mosaicFullDimensions = QSize(w, h);
        }
        // Préparer la pyramide multi-niveaux en tâche de fond si elle n'existe pas encore
        const QString pyr = FrontendUtils::findPyramidPathForSource(path);
        if (pyr.isEmpty() || pyr == path) {
            if (reader.getLevelCount() <= 1) {
                auto *watcher = new QFutureWatcher<bool>(this);
                connect(watcher, &QFutureWatcher<bool>::finished, this, [this, watcher]() {
                    if (watcher->result())
                        update();
                    watcher->deleteLater();
                });
                watcher->setFuture(QtConcurrent::run([path]() {
                    const std::filesystem::path src = IONs::pathFromUtf8(path.toStdString());
                    const std::filesystem::path cacheDir = IONs::pyramidCacheDirectory(src.parent_path());
                    IONs::PyramidCacheEntry entry;
                    std::string prepErr;
                    return IONs::preparePyramidCache(src, cacheDir, entry, prepErr);
                }));
            }
        }
    } else if (m_mosaicPreview.isNull()) {
        m_mosaicFullDimensions = QSize();
    }
    fitToWindow();
    update();
}

QRect ArtworkCanvas::mosaicDisplayedRect() const
{
    const QSize displaySize = !m_mosaicFullDimensions.isEmpty() ? m_mosaicFullDimensions : m_mosaicPreview.size();
    if (displaySize.isEmpty()) return QRect();
    return QRect((width() - displaySize.width()) / 2,
                 (height() - displaySize.height()) / 2,
                 displaySize.width(), displaySize.height());
}

void ArtworkCanvas::drawCropOverlay(QPainter &painter, const QRect &imageRect)
{
    if (!m_cropSelectionRect.isValid() || m_cropSelectionRect.isEmpty()) {
        painter.setPen(QColor(240, 240, 240, 180));
        painter.drawText(QRect(imageRect.left(), imageRect.top() + 10, imageRect.width(), 24),
                         Qt::AlignCenter, tr("Cliquez et glissez sur l'image pour définir la zone à recadrer"));
        return;
    }

    // Assombrissement semi-transparent de la zone située hors du rectangle de recadrage.
    const QRegion fullRegion(imageRect);
    const QRegion cropRegion(m_cropSelectionRect);
    painter.setClipRegion(fullRegion.subtracted(cropRegion));
    painter.fillRect(imageRect, QColor(0, 0, 0, 150));
    painter.setClipping(false);

    // Cadre de découpe en pointillés blancs.
    painter.setPen(QPen(QColor("#ffffff"), 1, Qt::DashLine));
    painter.drawRect(m_cropSelectionRect);

    // Poignées d'angle accentuées en jaune doré (cornières).
    painter.setPen(QPen(QColor("#f0cf36"), 3));
    constexpr int handleLength = 12;
    const auto &selection = m_cropSelectionRect;
    // Coin supérieur gauche
    painter.drawLine(selection.left(), selection.top(), selection.left() + handleLength, selection.top());
    painter.drawLine(selection.left(), selection.top(), selection.left(), selection.top() + handleLength);
    // Coin supérieur droit
    painter.drawLine(selection.right(), selection.top(), selection.right() - handleLength, selection.top());
    painter.drawLine(selection.right(), selection.top(), selection.right(), selection.top() + handleLength);
    // Coin inférieur gauche
    painter.drawLine(selection.left(), selection.bottom(), selection.left() + handleLength, selection.bottom());
    painter.drawLine(selection.left(), selection.bottom(), selection.left(), selection.bottom() - handleLength);
    // Coin inférieur droit
    painter.drawLine(selection.right(), selection.bottom(), selection.right() - handleLength, selection.bottom());
    painter.drawLine(selection.right(), selection.bottom(), selection.right(), selection.bottom() - handleLength);

    // Poignées carrées préhensiles (4 coins + 4 milieux des côtés)
    constexpr int squareSize = 8;
    painter.setBrush(QColor("#f0cf36"));
    painter.setPen(QPen(QColor("#222222"), 1));
    // 4 coins
    painter.drawRect(selection.left() - squareSize / 2, selection.top() - squareSize / 2, squareSize, squareSize);
    painter.drawRect(selection.right() - squareSize / 2, selection.top() - squareSize / 2, squareSize, squareSize);
    painter.drawRect(selection.left() - squareSize / 2, selection.bottom() - squareSize / 2, squareSize, squareSize);
    painter.drawRect(selection.right() - squareSize / 2, selection.bottom() - squareSize / 2, squareSize, squareSize);
    // 4 milieux de bordures
    painter.drawRect(selection.center().x() - squareSize / 2, selection.top() - squareSize / 2, squareSize, squareSize);
    painter.drawRect(selection.center().x() - squareSize / 2, selection.bottom() - squareSize / 2, squareSize, squareSize);
    painter.drawRect(selection.left() - squareSize / 2, selection.center().y() - squareSize / 2, squareSize, squareSize);
    painter.drawRect(selection.right() - squareSize / 2, selection.center().y() - squareSize / 2, squareSize, squareSize);
    painter.setBrush(Qt::NoBrush);

    // Guide contextuel rappelant les touches de raccourci.
    painter.setPen(QColor("#ffffff"));
    const QRect bannerRect(selection.left(), qMax(imageRect.top(), selection.bottom() + 6), selection.width(), 20);
    painter.drawText(bannerRect, Qt::AlignCenter, tr("Entrée : Valider | Échap : Annuler"));
}

void ArtworkCanvas::applyCrop()
{
    if (!m_cropSelectionRect.isValid() || m_cropSelectionRect.width() < 15 || m_cropSelectionRect.height() < 15)
        return;

    const QRect displayedImageRect = mosaicDisplayedRect();
    if (displayedImageRect.isEmpty()) return;

    // Coordonnées relatives [0..1] par rapport à l'image actuellement affichée.
    const double relativeX = static_cast<double>(m_cropSelectionRect.left() - displayedImageRect.left()) / displayedImageRect.width();
    const double relativeY = static_cast<double>(m_cropSelectionRect.top() - displayedImageRect.top()) / displayedImageRect.height();
    const double relativeWidth = static_cast<double>(m_cropSelectionRect.width()) / displayedImageRect.width();
    const double relativeHeight = static_cast<double>(m_cropSelectionRect.height()) / displayedImageRect.height();

    const double clampedX = qBound(0.0, relativeX, 1.0);
    const double clampedY = qBound(0.0, relativeY, 1.0);
    const double clampedWidth = qBound(0.0, relativeWidth, 1.0 - clampedX);
    const double clampedHeight = qBound(0.0, relativeHeight, 1.0 - clampedY);

    if (m_isCropped) {
        m_cropNormalizedRect = QRectF(
            m_cropNormalizedRect.x() + clampedX * m_cropNormalizedRect.width(),
            m_cropNormalizedRect.y() + clampedY * m_cropNormalizedRect.height(),
            clampedWidth * m_cropNormalizedRect.width(),
            clampedHeight * m_cropNormalizedRect.height()
        );
    } else {
        m_cropNormalizedRect = QRectF(clampedX, clampedY, clampedWidth, clampedHeight);
    }

    // Découpe effective de l'aperçu affiché.
    const int previewWidth = m_mosaicPreview.width();
    const int previewHeight = m_mosaicPreview.height();
    const int pixelX = qBound(0, qRound(clampedX * previewWidth), previewWidth - 1);
    const int pixelY = qBound(0, qRound(clampedY * previewHeight), previewHeight - 1);
    const int pixelWidth = qBound(1, qRound(clampedWidth * previewWidth), previewWidth - pixelX);
    const int pixelHeight = qBound(1, qRound(clampedHeight * previewHeight), previewHeight - pixelY);

    m_mosaicPreview = m_mosaicPreview.copy(pixelX, pixelY, pixelWidth, pixelHeight);
    m_isCropped = true;
    m_cropSelectionRect = QRect();
    update();
}

void ArtworkCanvas::cancelCropSelection()
{
    m_cropSelectionRect = QRect();
    m_isCropping = false;
    update();
}

void ArtworkCanvas::resetCrop()
{
    if (!m_originalMosaicPreview.isNull()) {
        m_mosaicPreview = m_originalMosaicPreview;
        m_isCropped = false;
        m_cropNormalizedRect = QRectF(0, 0, 1, 1);
        m_cropSelectionRect = QRect();
        update();
    }
}