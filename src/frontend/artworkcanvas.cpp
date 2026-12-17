// src/frontend/artworkcanvas.cpp
#include "artworkcanvas.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"
#include "frontendutils.h"

#include <QApplication>
#include <QtConcurrent>
#include <QContextMenuEvent>
#include <QEvent>
#include <QHideEvent>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QScrollBar>
#include <QTimer>
#include <QWheelEvent>

#include <algorithm>
#include <utility>

namespace {
constexpr int kMinimumWidth = 360;
constexpr int kMinimumHeight = 120;   // assez bas pour laisser grandir le panneau du bas ; le dessin est recadré
constexpr int kMinZoomPercent = 1;
constexpr int kMaxZoomPercent = 1600;
constexpr double kZoomWheelFactor = 1.15;
constexpr qsizetype kImageCacheMaxBytes = 64 * 1024 * 1024; // 64 Mio max pour le cache d'aperçus

using FrontendUtils::kModeExport;
using FrontendUtils::kModePair;
using FrontendUtils::kModeSeam;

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
        const QString path = m_pendingPreviewPath;
        const QString revision = m_pendingPreviewRevision;
        m_pendingPreviewKey.clear();
        m_pendingPreviewPath.clear();
        m_pendingPreviewRevision.clear();
        if (!image.isNull() && !key.isEmpty()) {
            const qsizetype cost = std::max<qsizetype>(1, image.sizeInBytes());
            m_imageCache.insert(key, new QImage(image), cost);
            if (!path.isEmpty() && !revision.isEmpty())
                m_lastPreviews.insert(path, CachedPreview{image, revision});
            m_failedPreviewKeys.clear();
        } else if (m_pendingPreviewGeneration == m_pyramidCacheGeneration) {
            m_failedPreviewKeys.insert(key);
        }
        update();
    });
    m_viewportWatcher = new QFutureWatcher<FrontendUtils::PyramidalViewport>(this);
    connect(m_viewportWatcher, &QFutureWatcher<FrontendUtils::PyramidalViewport>::finished,
            this, [this]() {
        const FrontendUtils::PyramidalViewport viewport = m_viewportWatcher->result();
        const QString key = m_pendingViewportKey;
        const QString path = m_pendingViewportPath;
        const QString revision = m_pendingViewportRevision;
        m_pendingViewportKey.clear();
        m_pendingViewportPath.clear();
        m_pendingViewportRevision.clear();
        if (!viewport.image.isNull() && !key.isEmpty()) {
            const qsizetype cost = std::max<qsizetype>(1, viewport.image.sizeInBytes());
            m_imageCache.insert(key, new QImage(viewport.image), cost);
            if (!viewport.fullResolutionRegion.isEmpty())
                m_viewportRegions.insert(key, viewport.fullResolutionRegion);
            if (!path.isEmpty() && !revision.isEmpty() && !viewport.fullResolutionRegion.isEmpty())
                m_lastViewports.insert(path, CachedViewport{viewport.image, viewport.fullResolutionRegion, revision});
            m_failedViewportKeys.clear();
        } else if (m_pendingViewportGeneration == m_pyramidCacheGeneration) {
            m_failedViewportKeys.insert(key);
        }
        update();
    });
    initializeGridNavigation();
}

ArtworkCanvas::~ArtworkCanvas()
{
    if (m_previewWatcher) {
        m_previewWatcher->disconnect(this);
        m_previewWatcher->cancel();
        if (m_previewWatcher->isRunning())
            m_previewWatcher->waitForFinished();
    }
    if (m_viewportWatcher) {
        m_viewportWatcher->disconnect(this);
        m_viewportWatcher->cancel();
        if (m_viewportWatcher->isRunning())
            m_viewportWatcher->waitForFinished();
    }
}

void ArtworkCanvas::setImagePaths(const QStringList &paths)
{
    const QString cacheDirectory = QString::fromStdString(IONs::pathToUtf8(FrontendUtils::projectCacheDirectory()));
    // Une actualisation de la grille est le moment où une source a pu être remplacée : on relit les dates sans
    // attendre, au lieu de les interroger à chaque dessin.
    forgetFileRevisions();
    // Sélectionner une case ou terminer une autre pyramide ne change pas les images déjà décodées.
    if (paths != imagePaths || cacheDirectory != m_projectCacheDirectory) {
        imagePaths = paths;
        m_projectCacheDirectory = cacheDirectory;
        m_imageCache.clear();
        m_lastPreviews.clear();
        m_lastViewports.clear();
        m_viewportRegions.clear();
        m_cachedFirstImagePath.clear();
        m_cachedFirstImageSize = QSize();
        refreshPyramidCache();
    }
    updateGridNavigation();
}

void ArtworkCanvas::refreshPyramidCache()
{
    // Un échec lancé avant la publication ne doit pas interdire la nouvelle tentative demandée ici.
    ++m_pyramidCacheGeneration;
    m_pyramidLevels.clear();
    m_lastViewports.clear();
    m_viewportRegions.clear();
    forgetFileRevisions();
    m_failedPreviewKeys.clear();
    m_failedViewportKeys.clear();
    update();
}

void ArtworkCanvas::forgetFileRevisions()
{
    m_fileRevisions.clear();
}

void ArtworkCanvas::resizeEvent(QResizeEvent* event)
{
    if (m_cropSelectionRect.isValid() && !m_cropSelectionRect.isEmpty() && event->oldSize().isValid()) {
        const QSize displaySize = mosaicDisplaySize();
        if (!displaySize.isEmpty()) {
            const int oldLeft = (event->oldSize().width() - displaySize.width()) / 2;
            const int oldTop = (event->oldSize().height() - displaySize.height()) / 2;
            const int newLeft = (event->size().width() - displaySize.width()) / 2;
            const int newTop = (event->size().height() - displaySize.height()) / 2;
            m_cropSelectionRect.translate(newLeft - oldLeft, newTop - oldTop);
        }
    }
    QWidget::resizeEvent(event);
    updateGridNavigation();
}

void ArtworkCanvas::hideEvent(QHideEvent* event)
{
    m_panning = false;
    m_lastReferencePos.reset();
    m_referenceDragDelta = {};
    cancelGridDrag();
    QWidget::hideEvent(event);
}

void ArtworkCanvas::requestPreview(const QString &path, const QSize &size, const QString &cacheKey,
                                   const QString &revision)
{
    // Vérifie aussi m_pendingPreviewKey : entre la fin du thread worker (isRunning() == false) et la livraison du signal
    // finished() dans la boucle d'événements, un nouveau setFuture() annulerait l'événement en file et perdrait
    // l'aperçu tout juste lu. Les deux watchers (preview et viewport) tournent désormais indépendamment.
    if (path.isEmpty() || cacheKey.isEmpty() || m_failedPreviewKeys.contains(cacheKey)
        || !m_pendingPreviewKey.isEmpty()
        || m_imageCache.contains(cacheKey) || m_previewWatcher->isRunning()) {
        return;
    }

    m_pendingPreviewKey = cacheKey;
    m_pendingPreviewPath = path;
    m_pendingPreviewRevision = revision;
    m_pendingPreviewGeneration = m_pyramidCacheGeneration;
    // Une exception levée dans le fil de lecture (mémoire insuffisante, cv::Exception, TIFF corrompu) serait
    // relancée par result() dans le slot finished, hors de tout try : Qt appellerait std::terminate. On la
    // transforme ici en image nulle, traitée comme une lecture en échec.
    m_previewWatcher->setFuture(QtConcurrent::run([path, size]() -> QImage {
        try {
            return readPreviewImage(path, size);
        } catch (...) {
            return {};
        }
    }));
}

void ArtworkCanvas::requestViewport(const QString &path, const QString &sourcePath, const QPointF &origin,
                                    const QSize &size, qreal zoom, const QString &cacheKey, const QString &revision)
{
    if (path.isEmpty() || cacheKey.isEmpty() || m_failedViewportKeys.contains(cacheKey)
        || !m_pendingViewportKey.isEmpty()
        || m_imageCache.contains(cacheKey) || m_viewportWatcher->isRunning()) {
        return;
    }

    m_pendingViewportKey = cacheKey;
    m_pendingViewportPath = path;
    m_pendingViewportRevision = revision;
    m_pendingViewportGeneration = m_pyramidCacheGeneration;
    m_viewportWatcher->setFuture(QtConcurrent::run([path, sourcePath, origin, size, zoom]() -> FrontendUtils::PyramidalViewport {
        try {
            return FrontendUtils::readPyramidalViewport(path, origin, size, zoom, sourcePath);
        } catch (...) {
            return {};   // même traitement qu'une lecture en échec (voir requestPreview)
        }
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
        m_panning = false;
        cancelGridDrag();
        m_lastReferencePos.reset();
        m_referenceDragDelta = {};
        modeValue = mode;

        // Une sélection en attente doit redevenir visible
        // lorsque l'utilisateur revient dans Image finale.
        setCropToolActive(
            modeValue == kModeExport && hasActiveCropSelection());

        updateGridNavigation();

        if (modeValue != GRID_MODE)
            fitToWindow();
    }
}

void ArtworkCanvas::setZoom(qreal zoom)
{
    if (modeValue == GRID_MODE) {
        const qreal boundedZoom = qBound(qreal(GRID_MIN_ZOOM_PERCENT), zoom, qreal(GRID_MAX_ZOOM_PERCENT));
        setGridTileWidth(qRound(GRID_DEFAULT_TILE_WIDTH * boundedZoom / 100.0));
        return;
    }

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

void ArtworkCanvas::fitToWindow()
{
    if (modeValue == GRID_MODE) {
        fitGridToViewport();
        return;
    }

    m_panOffset = QPointF(0.0, 0.0);
    const QSize content = contentRect().size();
    zoomPercent = 100.0;
    if (!content.isEmpty()) {
        const QRect target = rect().adjusted(24, 24, -24, -24);
        const double fitScale = std::min(static_cast<double>(target.width()) / content.width(),
                                         static_cast<double>(target.height()) / content.height());
        zoomPercent = qBound(qreal(kMinZoomPercent), fitScale * 100.0, qreal(kMaxZoomPercent));
    }
    emit zoomChanged(zoomPercent);
    update();
}

void ArtworkCanvas::centerOnMosaicPoint(const QPointF &fullResPos, const QSize &mosaicFullSize,
                                        qreal targetZoomPercent)
{
    const QRectF displayed =
        mosaicSourceDisplayRect(QRectF(mosaicDisplayedRect()));
    const QSize fullSize = !mosaicFullSize.isEmpty() ? mosaicFullSize : m_mosaicFullDimensions;
    if (displayed.isEmpty() || fullSize.isEmpty())
        return;

    const QPointF scenePoint(
        displayed.left() + (fullResPos.x() / fullSize.width()) * displayed.width(),
        displayed.top() + (fullResPos.y() / fullSize.height()) * displayed.height());

    zoomPercent = qBound(qreal(kMinZoomPercent), targetZoomPercent, qreal(kMaxZoomPercent));
    const qreal scale = zoomPercent / 100.0;
    const QPointF viewCenter(width() / 2.0, height() / 2.0);
    m_panOffset = (viewCenter - scenePoint) * scale;

    emit zoomChanged(zoomPercent);
    update();
}

void ArtworkCanvas::setGridState(int rows, int columns,
    const QVector<GridTile>& tiles,
    int selectedCell)
{
    const bool dimensionsChanged =
        gridRows != rows || gridColumns != columns;
    const bool selectionChanged = selectedGridCell != selectedCell;

    if (dimensionsChanged)
        cancelGridDrag();

    gridRows = rows;
    gridColumns = columns;
    gridTiles = tiles;
    selectedGridCell = selectedCell;
    updateGridNavigation();

    if ((dimensionsChanged || selectionChanged) && dragStartCell < 0)
        ensureGridSelectionVisible();
}

void ArtworkCanvas::setGridCallbacks(std::function<void(int)> selectionChanged,
                                     std::function<void(int, int)> cellsSwapped,
                                     std::function<void(int)> cellDoubleClicked,
                                     std::function<void(bool)> cellDeleteRequested)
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

ArtworkCanvas::CropHandle ArtworkCanvas::hitTestCropHandle(const QPoint &scenePos) const
{
    if (!m_cropSelectionRect.isValid() || m_cropSelectionRect.isEmpty()) {
        return CropHandle::None;
    }

    // Comparaison à l'écran : la marge de 12 px ne dépend pas du zoom.
    constexpr int margin = 12;
    const QRect cropRect = viewTransform().mapRect(m_cropSelectionRect);
    const QPoint screenPos = viewTransform().map(scenePos);

    // Coins (prioritaires)
    if (QRect(cropRect.left() - margin, cropRect.top() - margin, 2 * margin, 2 * margin).contains(screenPos))
        return CropHandle::TopLeft;
    if (QRect(cropRect.right() - margin, cropRect.top() - margin, 2 * margin, 2 * margin).contains(screenPos))
        return CropHandle::TopRight;
    if (QRect(cropRect.left() - margin, cropRect.bottom() - margin, 2 * margin, 2 * margin).contains(screenPos))
        return CropHandle::BottomLeft;
    if (QRect(cropRect.right() - margin, cropRect.bottom() - margin, 2 * margin, 2 * margin).contains(screenPos))
        return CropHandle::BottomRight;

    // Bords
    if (qAbs(screenPos.y() - cropRect.top()) <= margin && screenPos.x() >= cropRect.left() && screenPos.x() <= cropRect.right())
        return CropHandle::Top;
    if (qAbs(screenPos.y() - cropRect.bottom()) <= margin && screenPos.x() >= cropRect.left() && screenPos.x() <= cropRect.right())
        return CropHandle::Bottom;
    if (qAbs(screenPos.x() - cropRect.left()) <= margin && screenPos.y() >= cropRect.top() && screenPos.y() <= cropRect.bottom())
        return CropHandle::Left;
    if (qAbs(screenPos.x() - cropRect.right()) <= margin && screenPos.y() >= cropRect.top() && screenPos.y() <= cropRect.bottom())
        return CropHandle::Right;

    // Déplacement complet à l'intérieur
    if (cropRect.contains(screenPos))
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
    if (modeValue == GRID_MODE) {
        if (event->button() == Qt::LeftButton || event->button() == Qt::MiddleButton) {
            cancelGridDrag();
            m_panning = false;
            dragStartCell = event->button() == Qt::LeftButton ? gridCellAt(event->pos()) : -1;
            if (dragStartCell >= 0) {
                gridPressPosition = event->pos();
                dragTargetCell = dragStartCell;
                selectedGridCell = dragStartCell;
                setCursor(Qt::ClosedHandCursor);
                if (selectionChangedCallback)
                    selectionChangedCallback(selectedGridCell);
                update();
            } else if (gridViewportRect.contains(event->pos())) {
                m_panning = true;
                m_lastPanPos = event->pos();
                setCursor(Qt::ClosedHandCursor);
            }
        }
        event->accept();
        return;
    }

    if (modeValue == kModeExport && m_cropToolActive && event->button() == Qt::LeftButton) {
        const QPoint scenePos = viewTransform().inverted().map(event->pos());   // repère de l'image non zoomée
        const QRect displayedImageRect = mosaicDisplayedRect();
        if (displayedImageRect.contains(scenePos)) {
            m_cropStateAtPress = mosaicCropState();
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

    if (modeValue == kModeExport && !m_cropToolActive && m_referenceMoveEnabled
        && referenceVisible && hasReferenceImage() && !mosaicDisplayedRect().isEmpty()
        && event->button() == Qt::LeftButton) {
        m_referenceDragDelta = {};
        m_lastReferencePos = event->position();
        event->accept();
        return;
    }

    if (modeValue == kModePair && m_pickingPoints) {
        const QPointF scenePos = viewTransform().inverted().map(QPointF(event->pos()));
        int hitIndex = -1;
        bool hitIsB = false;
        if (event->button() == Qt::RightButton) {
            int targetIndex = -1;
            if (!m_pendingPointInA.has_value()) {
                if (hitTestManualPoint(scenePos, hitIndex, hitIsB))
                    targetIndex = hitIndex;
                else
                    targetIndex = hitTestManualLink(scenePos);
            }
            if (targetIndex >= 0)
                removePickedPoint(targetIndex);
            else
                undoLastPickedPoint();
            event->accept();
            return;
        }
        if (event->button() == Qt::LeftButton && !m_pendingPointInA.has_value()) {
            if (hitTestManualPoint(scenePos, hitIndex, hitIsB)) {
                setFocus();
                selectPickedPoint(hitIndex);
                m_draggingManualPoint = true;
                m_draggedPairIndex = hitIndex;
                m_draggedInTileB = hitIsB;
                m_dragStateBefore = pointPickingState();
                setCursor(Qt::ClosedHandCursor);
                event->accept();
                return;
            }
            if (const int linkIndex = hitTestManualLink(scenePos); linkIndex >= 0) {
                setFocus();
                selectPickedPoint(linkIndex);
                event->accept();
                return;
            }
        }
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
    if (modeValue == GRID_MODE && event->button() == Qt::LeftButton && cellDoubleClickedCallback) {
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
    if (modeValue == kModeExport && m_cropToolActive) {
        const QPoint scenePos = viewTransform().inverted().map(event->pos());   // repère de l'image non zoomée
        if (m_cropSelectionRect.isValid() && m_cropSelectionRect.contains(scenePos)) {
            applyCrop();
            event->accept();
            return;
        }
    }
    QWidget::mouseDoubleClickEvent(event);
}

void ArtworkCanvas::updateReferenceDrag(const QPointF &position)
{
    if (!m_lastReferencePos)
        return;

    // Les deux positions passent par la même transformation, même après un zoom.
    const QTransform toScene = viewTransform().inverted();
    m_referenceDragDelta += toScene.map(position) - toScene.map(*m_lastReferencePos);
    m_lastReferencePos = position;
    update();
}

void ArtworkCanvas::mouseMoveEvent(QMouseEvent *event)
{
    if (m_lastReferencePos && (event->buttons() & Qt::LeftButton)) {
        updateReferenceDrag(event->position());
        event->accept();
        return;
    }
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
    if (modeValue == GRID_MODE) {
        if (m_panning) {
            if (event->buttons() & (Qt::LeftButton | Qt::MiddleButton)) {
                const QPoint delta = event->pos() - m_lastPanPos;
                gridHorizontalScrollBar->setValue(gridHorizontalScrollBar->value() - delta.x());
                gridVerticalScrollBar->setValue(gridVerticalScrollBar->value() - delta.y());
                m_lastPanPos = event->pos();
            } else {
                m_panning = false;
                unsetCursor();
            }
        } else if (dragStartCell >= 0) {
            if (!(event->buttons() & Qt::LeftButton)) {
                cancelGridDrag();
                event->accept();
                return;
            }

            const int distance =
                (event->pos() - gridPressPosition).manhattanLength();
            if (!gridDragActive && distance >= QApplication::startDragDistance()) {
                gridDragActive = true;
                gridAutoScrollTimer->start();
            }

            dragTargetCell = gridCellAt(event->pos());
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
        const QPointF scenePos = viewTransform().inverted().map(QPointF(event->pos()));
        m_hoverScenePos = scenePos;
        if (m_draggingManualPoint) {
            updateDraggedManualPoint(scenePos);
            event->accept();
            return;
        }
        int hitIndex = -1;
        bool hitIsB = false;
        const bool overPoint = !m_pendingPointInA.has_value() && hitTestManualPoint(scenePos, hitIndex, hitIsB);
        const int linkIndex = (!overPoint && !m_pendingPointInA.has_value()) ? hitTestManualLink(scenePos) : -1;
        const int nextHovered = overPoint ? hitIndex : linkIndex;
        if (nextHovered != m_hoveredManualPairIndex) {
            m_hoveredManualPairIndex = nextHovered;
            update();
        }
        if (overPoint)
            setCursor(Qt::OpenHandCursor);
        else if (linkIndex >= 0)
            setCursor(Qt::PointingHandCursor);
        else if (isOverPairTile(scenePos))
            setCursor(Qt::CrossCursor);
        else
            unsetCursor();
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
    if (modeValue == kModeExport && m_cropToolActive) {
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
    if (m_lastReferencePos && event->button() == Qt::LeftButton) {
        updateReferenceDrag(event->position());
        m_referenceOffset += m_referenceDragDelta;
        m_referenceDragDelta = {};
        m_lastReferencePos.reset();
        emit referenceOffsetEdited(m_referenceOffset);
        event->accept();
        return;
    }
    if (modeValue == GRID_MODE) {
        const int sourceCell = dragStartCell;
        const int targetCell = gridCellAt(event->pos());
        const bool shouldSwap =
            event->button() == Qt::LeftButton &&
            gridDragActive && sourceCell >= 0 &&
            targetCell >= 0 && targetCell != sourceCell;

        m_panning = false;
        cancelGridDrag();

        if (shouldSwap && cellsSwappedCallback)
            cellsSwappedCallback(sourceCell, targetCell);

        event->accept();
        return;
    }

    if (m_draggingManualPoint && event->button() == Qt::LeftButton) {
        const bool movedInB = m_draggedInTileB;
        m_draggingManualPoint = false;
        m_draggedPairIndex = -1;
        setCursor(Qt::OpenHandCursor);
        const PointPickingState after = pointPickingState();
        if (after != m_dragStateBefore) {
            emit manualPointsChanged();
            emit pointPickingEdited(movedInB ? tr("Déplacer un point dans B") : tr("Déplacer un point dans A"),
                                    m_dragStateBefore, after);
        }
        update();
        event->accept();
        return;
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
                if (!handlePointPickingClick(scenePos))
                    selectPickedPoint(-1);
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

    if (modeValue == kModeExport && m_cropToolActive && event->button() == Qt::LeftButton && m_isCropping) {
        m_isCropping = false;
        m_activeHandle = CropHandle::None;
        if (m_cropSelectionRect.width() < 15 || m_cropSelectionRect.height() < 15) {
            m_cropSelectionRect = QRect();
        }
        const MosaicCropState after = mosaicCropState();
        if (after != m_cropStateAtPress) {
            emit cropStateEdited(tr("Sélection de recadrage"), m_cropStateAtPress, after);
        }
        update();
        event->accept();
        return;
    }

    QWidget::mouseReleaseEvent(event);
}

void ArtworkCanvas::wheelEvent(QWheelEvent *event)
{
    if (modeValue == GRID_MODE) {
        handleGridWheel(event);
        return;
    }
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
    if (modeValue == GRID_MODE && event->key() == Qt::Key_Escape) {
        m_panning = false;
        cancelGridDrag();
        event->accept();
        return;
    }
    // Grille : Suppr ou Retour arrière retire la tuile de la case sélectionnée (après confirmation).
    if (modeValue == GRID_MODE && (event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace)
            && cellDeleteRequestedCallback) {
        cellDeleteRequestedCallback(true);
        event->accept();
        return;
    }
    if (modeValue == kModePair && event->key() == Qt::Key_Escape) {
        if (m_pickingPoints) {
            emit pointPickingCancelled();
            stopPointPicking();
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
    if (modeValue == kModePair && m_pickingPoints
        && (event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace)
        && m_selectedManualPairIndex >= 0) {
        removePickedPoint(m_selectedManualPairIndex);
        event->accept();
        return;
    }
    if (modeValue == kModeExport && m_cropToolActive) {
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

int ArtworkCanvas::gridCellAt(const QPoint& point) const
{
    if (!hasActiveImages() || !gridViewportRect.contains(point))
        return -1;

    const QPointF scenePosition =
        getGridTransform().inverted().map(QPointF(point));
    const QPointF relativePosition =
        scenePosition - QPointF(GRID_MARGIN, GRID_MARGIN);
    if (relativePosition.x() < 0.0 || relativePosition.y() < 0.0)
        return -1;

    const QSize cellSize = getGridCellSize();
    const int columnIndex = static_cast<int>(
        relativePosition.x() / (cellSize.width() + GRID_COLUMN_GAP));
    const int rowIndex = static_cast<int>(
        relativePosition.y() / (cellSize.height() + GRID_ROW_GAP));

    if (columnIndex >= qMax(1, gridColumns) ||
        rowIndex >= qMax(1, gridRows))
        return -1;

    const int cellIndex = rowIndex * qMax(1, gridColumns) + columnIndex;
    return QRectF(getGridCellRect(cellIndex)).contains(scenePosition)
        ? cellIndex : -1;
}

// Dessine la zone de recouvrement (orange) et les points retenus (verts) / rejetés (rouges) de la paire courante.
// exemple avant la connection au backend : les positions (x, y) des points sont simulées en attendant la connexion avec Matches::pointsInA / pointsInB du backend.
void ArtworkCanvas::contextMenuEvent(QContextMenuEvent *event)
{
    if (modeValue != GRID_MODE || !cellDeleteRequestedCallback) {
        QWidget::contextMenuEvent(event);
        return;
    }
    const int cell = gridCellAt(event->pos());
    if (cell < 0 || cell >= gridTiles.size()
            || (gridTiles.at(cell).path.isEmpty() && !gridTiles.at(cell).empty)) {
        event->ignore();
        return;
    }
    selectedGridCell = cell;
    if (selectionChangedCallback)
        selectionChangedCallback(cell);
    update();

    QMenu menu(this);
    QAction *compactAction = menu.addAction(tr("Supprimer et décaler les suivantes"));
    QAction *leaveEmptyAction = menu.addAction(tr("Retirer de la case (laisser vide)"));
    QAction *chosen = menu.exec(event->globalPos());
    if (chosen == compactAction)
        cellDeleteRequestedCallback(true);
    else if (chosen == leaveEmptyAction)
        cellDeleteRequestedCallback(false);
    event->accept();
}

void ArtworkCanvas::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(rect(), QColor("#484848"));
    p.setRenderHint(QPainter::SmoothPixmapTransform, !m_panning);

    const qreal scale = zoomPercent / 100.0;
    const QPointF viewCenter(width() / 2.0, height() / 2.0);
    // Dessine `content` dans le repère zoomé et déplacé de la vue.
    const auto drawInView = [&](const auto &content) {
        p.save();
        p.translate(viewCenter + m_panOffset);
        p.scale(scale, scale);
        p.translate(-viewCenter);
        const bool drawn = content();
        p.restore();
        return drawn;
    };

    if (modeValue == kModeExport) {
        // Calques superposés (onglet Calques), sauf si la mosaïque fusionnée est demandée. Les deux vues partagent le
        // repère de mosaicDisplayedRect : un recadrage, en cours ou validé, ne change pas celle qui est affichée.
        const bool drawn = drawInView([&] {
            return (!fusedMosaicVisible && drawAssemblyLayers(p)) || drawMosaicPreview(p, seamVisible);
        });
        if (drawn) {
            // Surcouche de recadrage dessinée à l'écran : poignées et textes gardent leur taille à tout zoom.
            const QRect displayedRect = mosaicDisplayedRect();
            if (m_cropToolActive && !displayedRect.isEmpty())
                drawCropOverlay(p, viewTransform().mapRect(displayedRect));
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
    if (modeValue == kModeSeam) {
        if (!drawInView([&] { return drawMosaicPreview(p, seamModeLineVisible); }))
            drawCenteredMessage(p, tr("Lancez l'assemblage pour afficher les lignes de couture calculées."));
        return;
    }

    if (modeValue == GRID_MODE) {
        drawGrid(p);
        return;
    }

    if (modeValue == kModePair) {
        drawInView([&] { drawPairView(p); return true; });
        return;
    }

    QRect firstImageRect = contentRect();
    if (firstImageRect.isEmpty())
        firstImageRect = QRect(width() / 2 - 1000, height() / 2 - 750, 2000, 1500);
    drawInView([&] {
        if (!imagePaths.isEmpty())
            drawPhoto(p, firstImageRect, imagePaths.first());
        else
            drawPainting(p, firstImageRect);
        return true;
    });
}

void ArtworkCanvas::setSeamLines(const SeamLines &seams)
{
    m_seamLines = seams;
    m_seamCache.clear();
    m_seamCache.reserve(seams.lines.size());
    for (const QPolygonF &line : seams.lines) {
        if (line.isEmpty()) continue;
        QPainterPath path;
        path.addPolygon(line);
        m_seamCache.append({line.boundingRect(), path});
    }
    update();
}

void ArtworkCanvas::setSeamVisible(bool visible)
{
    if (seamVisible != visible) {
        seamVisible = visible;
        update();
        emit layerVisibilityChanged();
    }
}

void ArtworkCanvas::setSeamModeLineVisible(bool visible)
{
    if (seamModeLineVisible != visible) {
        seamModeLineVisible = visible;
        update();
    }
}

void ArtworkCanvas::setSeamModeProvenanceVisible(bool visible)
{
    if (seamModeProvenanceVisible != visible) {
        seamModeProvenanceVisible = visible;
        update();
        emit layerVisibilityChanged();
    }
}

void ArtworkCanvas::setTileProvenanceVisible(bool visible)
{
    if (tileProvenanceVisible != visible) {
        tileProvenanceVisible = visible;
        update();
        emit layerVisibilityChanged();
    }
}

void ArtworkCanvas::setAlignmentErrorVisible(bool visible)
{
    if (alignmentErrorVisible != visible) {
        alignmentErrorVisible = visible;
        update();
        emit layerVisibilityChanged();
    }
}

bool ArtworkCanvas::hasBrightnessCorrection() const
{
    return std::any_of(imageLayers.cbegin(), imageLayers.cend(),
                       [](const ImageLayer &layer) { return !layer.correctedImage.isNull(); });
}

void ArtworkCanvas::resetReferenceOffset()
{
    setReferenceOffset({});
    emit referenceOffsetEdited(m_referenceOffset);
}

void ArtworkCanvas::setReferenceScale(qreal scale)
{
    const qreal boundedScale = qBound(ProjectGrid::kMinReferenceScale, scale, ProjectGrid::kMaxReferenceScale);
    if (m_referenceScale == boundedScale)
        return;
    m_referenceScale = boundedScale;
    update();
    emit referenceScaleChanged(m_referenceScale);
}

void ArtworkCanvas::editReferenceScale(qreal scale)
{
    setReferenceScale(scale);
    emit referenceScaleEdited(m_referenceScale);
}

void ArtworkCanvas::setReferenceVisible(bool visible)
{
    if (referenceVisible != visible) {
        referenceVisible = visible;
        update();
        emit layerVisibilityChanged();
    }
}

void ArtworkCanvas::setExcludedMaskVisible(bool visible)
{
    if (excludedMaskVisible != visible) {
        excludedMaskVisible = visible;
        update();
        emit layerVisibilityChanged();
    }
}

void ArtworkCanvas::setTileOutlinesVisible(bool visible)
{
    if (tileOutlinesVisible != visible) {
        tileOutlinesVisible = visible;
        update();
        emit layerVisibilityChanged();
    }
}

void ArtworkCanvas::setControlPointsVisible(bool visible)
{
    if (controlPointsVisible != visible) {
        controlPointsVisible = visible;
        update();
        emit layerVisibilityChanged();
    }
}

void ArtworkCanvas::setBrightnessCorrectionVisible(bool visible)
{
    if (brightnessCorrectionVisible != visible) {
        brightnessCorrectionVisible = visible;
        update();
        emit layerVisibilityChanged();
    }
}

void ArtworkCanvas::setPairOverlayMode(bool enabled)
{
    if (pairOverlayMode != enabled) {
        pairOverlayMode = enabled;
        if (modeValue == kModePair)
            fitToWindow();
        emit pairViewModeChanged();
    }
}

void ArtworkCanvas::setPairIsolated(bool isolated)
{
    if (m_pairIsolated != isolated) {
        m_pairIsolated = isolated;
        if (modeValue == kModePair)
            fitToWindow();
        emit pairViewModeChanged();
    }
}

void ArtworkCanvas::startPointPicking(const QVector<QPointF> &initialPointsA,
                                      const QVector<QPointF> &initialPointsB)
{
    m_pickingPoints = true;
    m_pendingPointInA.reset();
    m_selectedManualPairIndex = -1;
    m_hoveredManualPairIndex = -1;
    m_draggingManualPoint = false;
    m_draggedPairIndex = -1;
    const int count = static_cast<int>(qMin(initialPointsA.size(), initialPointsB.size()));
    m_manualPointsA = initialPointsA.mid(0, count);
    m_manualPointsB = initialPointsB.mid(0, count);
    setPairOverlayMode(false);
    setPairIsolated(true);
    emit selectedManualPointChanged(-1);
    emit pointPickingStarted();
    emit manualPointsChanged();
    update();
}

void ArtworkCanvas::undoLastPickedPoint()
{
    if (m_draggingManualPoint) {
        // Annule le glisser-déposer en cours avant de modifier la liste pour éviter d'altérer un autre point au relâchement.
        m_manualPointsA = m_dragStateBefore.pointsInA;
        m_manualPointsB = m_dragStateBefore.pointsInB;
        m_draggingManualPoint = false;
        m_draggedPairIndex = -1;
        unsetCursor();
    }
    const PointPickingState before = pointPickingState();
    if (m_pendingPointInA.has_value()) {
        m_pendingPointInA.reset();
    } else if (!m_manualPointsA.isEmpty() && !m_manualPointsB.isEmpty()) {
        m_manualPointsA.removeLast();
        m_manualPointsB.removeLast();
        const int count = static_cast<int>(qMin(m_manualPointsA.size(), m_manualPointsB.size()));
        if (m_selectedManualPairIndex >= count) {
            m_selectedManualPairIndex = -1;
            emit selectedManualPointChanged(-1);
        }
    }
    const PointPickingState after = pointPickingState();
    emit manualPointsChanged();
    update();
    if (after != before) {
        emit pointPickingEdited(tr("Retirer un point"), before, after);
    }
}

void ArtworkCanvas::removePickedPoint(int index)
{
    if (m_draggingManualPoint) {
        m_manualPointsA = m_dragStateBefore.pointsInA;
        m_manualPointsB = m_dragStateBefore.pointsInB;
        m_draggingManualPoint = false;
        m_draggedPairIndex = -1;
        unsetCursor();
    }
    const int count = static_cast<int>(qMin(m_manualPointsA.size(), m_manualPointsB.size()));
    if (index < 0 || index >= count)
        return;
    const PointPickingState before = pointPickingState();
    m_manualPointsA.removeAt(index);
    m_manualPointsB.removeAt(index);
    if (m_selectedManualPairIndex == index)
        m_selectedManualPairIndex = -1;
    else if (m_selectedManualPairIndex > index)
        --m_selectedManualPairIndex;
    m_hoveredManualPairIndex = -1;
    const PointPickingState after = pointPickingState();
    emit selectedManualPointChanged(m_selectedManualPairIndex);
    emit manualPointsChanged();
    update();
    if (after != before)
        emit pointPickingEdited(tr("Supprimer la paire de points #%1").arg(index + 1), before, after);
}

void ArtworkCanvas::clearPickedPoints()
{
    if (!m_pendingPointInA.has_value() && m_manualPointsA.isEmpty() && m_manualPointsB.isEmpty())
        return;
    const PointPickingState before = pointPickingState();
    m_pendingPointInA.reset();
    m_manualPointsA.clear();
    m_manualPointsB.clear();
    m_selectedManualPairIndex = -1;
    m_hoveredManualPairIndex = -1;
    m_draggingManualPoint = false;
    m_draggedPairIndex = -1;
    const PointPickingState after = pointPickingState();
    emit selectedManualPointChanged(-1);
    emit manualPointsChanged();
    update();
    if (after != before)
        emit pointPickingEdited(tr("Effacer tous les points manuels"), before, after);
}

void ArtworkCanvas::selectPickedPoint(int index)
{
    const int count = static_cast<int>(qMin(m_manualPointsA.size(), m_manualPointsB.size()));
    const int nextIndex = (index >= 0 && index < count) ? index : -1;
    if (nextIndex == m_selectedManualPairIndex)
        return;
    m_selectedManualPairIndex = nextIndex;
    emit selectedManualPointChanged(m_selectedManualPairIndex);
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
    m_selectedManualPairIndex = -1;
    m_hoveredManualPairIndex = -1;
    m_draggingManualPoint = false;
    m_draggedPairIndex = -1;
    unsetCursor();
    emit selectedManualPointChanged(-1);
    emit pointPickingStopped();
    update();
}

ArtworkCanvas::PointPickingState ArtworkCanvas::pointPickingState() const
{
    return {m_manualPointsA, m_manualPointsB, m_pendingPointInA};
}

void ArtworkCanvas::setPointPickingState(const PointPickingState &state)
{
    m_manualPointsA = state.pointsInA;
    m_manualPointsB = state.pointsInB;
    m_pendingPointInA = state.pendingPointInA;
    const int count = static_cast<int>(qMin(m_manualPointsA.size(), m_manualPointsB.size()));
    if (m_selectedManualPairIndex >= count) {
        m_selectedManualPairIndex = -1;
        emit selectedManualPointChanged(-1);
    }
    m_hoveredManualPairIndex = -1;
    m_draggingManualPoint = false;
    m_draggedPairIndex = -1;
    emit manualPointsChanged();
    update();
}

void ArtworkCanvas::setMosaicPreview(const QImage &image) {
    ++m_mosaicRevision;
    m_mosaicPreview = image;
    m_originalMosaicPreview = image;
    m_isCropped = false;
    m_cropNormalizedRect = QRectF(0, 0, 1, 1);
    m_cropSelectionRect = QRect();
    // Sans TIFF, la mosaïque s'affiche à la taille de son aperçu ; avec, à la taille du TIFF (setMosaicFilePath).
    if (m_mosaicFilePath.isEmpty())
        m_mosaicFullDimensions = image.size();
    if (image.isNull() || modeValue == GRID_MODE)
        update();
    else
        fitToWindow();
}

void ArtworkCanvas::setMosaicFilePath(const QString &path)
{
    if (m_mosaicFilePath == path && (path.isEmpty() || !m_mosaicFullDimensions.isEmpty()))
        return;
    if (m_mosaicFilePath != path) {
        m_imageCache.clear();
        m_lastPreviews.clear();
        m_lastViewports.clear();
        m_viewportRegions.clear();
        m_pyramidLevels.clear();
        m_failedPreviewKeys.clear();
        m_failedViewportKeys.clear();
    }
    m_mosaicFilePath = path;
    m_mosaicFullDimensions = m_originalMosaicPreview.size();
    int width = 0;
    int height = 0;
    std::string error;
    if (!path.isEmpty() && IONs::PyramidalTiffReaderClass(IONs::pathFromUtf8(path.toStdString()))
                               .getLevelDimensions(0, width, height, error))
        m_mosaicFullDimensions = QSize(width, height);
    if (modeValue == GRID_MODE)
        update();
    else
        fitToWindow();
}

ArtworkCanvas::MosaicCropState ArtworkCanvas::mosaicCropState() const
{
    return {m_mosaicPreview, m_isCropped, m_cropNormalizedRect, m_cropSelectionRect, m_mosaicRevision};
}

void ArtworkCanvas::setMosaicCropState(const MosaicCropState& state)
{
    if (state.revision != m_mosaicRevision)
        return;

    const bool cropChanged =
        m_isCropped != state.isCropped ||
        m_cropNormalizedRect != state.cropNormalizedRect;

    m_mosaicPreview = state.mosaicPreview;
    m_isCropped = state.isCropped;
    m_cropNormalizedRect = state.cropNormalizedRect;
    m_cropSelectionRect = state.cropSelectionRect;

    // Une annulation qui restaure une sélection doit également
    // restaurer son affichage et permettre sa modification.
    setCropToolActive(
        modeValue == kModeExport && hasActiveCropSelection());

    if (cropChanged && modeValue == kModeExport)
        fitToWindow();
    else
        update();
}

void ArtworkCanvas::restoreMosaicPreview(const QImage &original, const MosaicCropState &cropState)
{
    m_originalMosaicPreview = original;
    m_mosaicPreview = cropState.mosaicPreview;
    m_isCropped = cropState.isCropped;
    m_cropNormalizedRect = cropState.cropNormalizedRect;
    m_cropSelectionRect = cropState.cropSelectionRect;
    m_mosaicRevision = cropState.revision;

    setCropToolActive(
        modeValue == kModeExport && hasActiveCropSelection());

    update();
}

QSize ArtworkCanvas::mosaicDisplaySize() const
{
    const bool showCropped = (modeValue == kModeExport && m_isCropped);
    if (showCropped) {
        if (!m_mosaicFullDimensions.isEmpty()) {
            return QSize(qMax(1, qRound(m_mosaicFullDimensions.width() * m_cropNormalizedRect.width())),
                         qMax(1, qRound(m_mosaicFullDimensions.height() * m_cropNormalizedRect.height())));
        }
        return m_mosaicPreview.size();
    }
    return !m_mosaicFullDimensions.isEmpty() ? m_mosaicFullDimensions : m_originalMosaicPreview.size();
}

QRect ArtworkCanvas::mosaicDisplayedRect() const
{
    const QSize displaySize = mosaicDisplaySize();
    if (displaySize.isEmpty()) return QRect();
    return QRect((width() - displaySize.width()) / 2,
                 (height() - displaySize.height()) / 2,
                 displaySize.width(), displaySize.height());
}

void ArtworkCanvas::drawCropOverlay(QPainter &painter, const QRect &imageRect)
{
    const QRect selection = viewTransform().mapRect(m_cropSelectionRect);   // repère de l'écran, comme imageRect
    if (!m_cropSelectionRect.isValid() || m_cropSelectionRect.isEmpty()) {
        painter.setPen(QColor(240, 240, 240, 180));
        painter.drawText(QRect(imageRect.left(), imageRect.top() + 10, imageRect.width(), 24),
                         Qt::AlignCenter, tr("Cliquez et glissez sur l'image pour définir la zone à recadrer"));
        return;
    }

    // Assombrissement semi-transparent de la zone située hors du rectangle de recadrage.
    const QRegion fullRegion(imageRect);
    const QRegion cropRegion(selection);
    painter.setClipRegion(fullRegion.subtracted(cropRegion));
    painter.fillRect(imageRect, QColor(0, 0, 0, 150));
    painter.setClipping(false);

    // Cadre de découpe en pointillés blancs.
    painter.setPen(QPen(QColor("#ffffff"), 1, Qt::DashLine));
    painter.drawRect(selection);

    // Poignées d'angle accentuées en jaune doré (cornières).
    painter.setPen(QPen(QColor("#f0cf36"), 3));
    constexpr int handleLength = 12;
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
    if (!canApplyCrop())
        return;

    const QRect displayedImageRect = mosaicDisplayedRect();
    if (displayedImageRect.isEmpty()) return;

    const MosaicCropState before = mosaicCropState();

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

    m_mosaicPreview = m_mosaicPreview.copy(
        pixelX, pixelY, pixelWidth, pixelHeight);
    m_isCropped = true;
    m_cropSelectionRect = QRect();
    setCropToolActive(false);

    const MosaicCropState after = mosaicCropState();
    fitToWindow();
    if (after != before) {
        emit cropStateEdited(tr("Valider le recadrage"), before, after);
    }
}

void ArtworkCanvas::cancelCropSelection()
{
    const MosaicCropState before = mosaicCropState();
    m_cropSelectionRect = QRect();
    m_isCropping = false;
    const MosaicCropState after = mosaicCropState();
    update();
    if (after != before) {
        emit cropStateEdited(tr("Effacer la sélection de recadrage"), before, after);
    }
}

void ArtworkCanvas::resetCrop()
{
    if (!m_originalMosaicPreview.isNull()) {
        const MosaicCropState before = mosaicCropState();
        m_mosaicPreview = m_originalMosaicPreview;
        m_isCropped = false;
        m_cropNormalizedRect = QRectF(0, 0, 1, 1);
        m_cropSelectionRect = QRect();
        setCropToolActive(false);

        const MosaicCropState after = mosaicCropState();
        fitToWindow();
        if (after != before) {
            emit cropStateEdited(tr("Annuler le recadrage"), before, after);
        }
    }
}
