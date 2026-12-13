// src/frontend/artworkcanvas_grid.cpp
#include "artworkcanvas.h"
#include "frontendutils.h"

#include <QApplication>
#include <QCursor>
#include <QScrollBar>
#include <QStyle>
#include <QTimer>
#include <QWheelEvent>
#include <QtGlobal>

#include <memory>

namespace {
    constexpr int SCROLL_STEP_PIXELS = 24;
    constexpr int AUTO_SCROLL_MARGIN = 36;
    constexpr int AUTO_SCROLL_INTERVAL_MS = 30;
    constexpr int WHEEL_NOTCH_ANGLE = 120;
    constexpr int WHEEL_SCROLL_STEPS = 3;
    constexpr int SCROLLBAR_LAYOUT_PASSES = 3;
    constexpr int GRID_ZOOM_STEP_PERCENT = 10;

    int getEdgeScrollStep(int position, int firstPixel, int lastPixel)
    {
        if (position < firstPixel + AUTO_SCROLL_MARGIN)
            return -SCROLL_STEP_PIXELS;
        if (position > lastPixel - AUTO_SCROLL_MARGIN)
            return SCROLL_STEP_PIXELS;
        return 0;
    }

}

void ArtworkCanvas::initializeGridNavigation()
{
    gridHorizontalScrollBar =
        std::make_unique<QScrollBar>(Qt::Horizontal, this).release();
    gridVerticalScrollBar =
        std::make_unique<QScrollBar>(Qt::Vertical, this).release();
    gridAutoScrollTimer = std::make_unique<QTimer>(this).release();

    gridAutoScrollTimer->setInterval(AUTO_SCROLL_INTERVAL_MS);
    connect(gridAutoScrollTimer, &QTimer::timeout,
        this, &ArtworkCanvas::autoScrollGrid);

    for (QScrollBar* scrollBar :
        { gridHorizontalScrollBar, gridVerticalScrollBar }) {
        scrollBar->setSingleStep(SCROLL_STEP_PIXELS);
        connect(scrollBar, &QScrollBar::valueChanged, this,
            [this](int) { update(); });
    }

    FrontendUtils::installAutoHideScrollBars(this);
    updateGridNavigation();
}

QSize ArtworkCanvas::getGridCellSize() const
{
    return QSize(gridTileWidth, qRound(gridTileWidth * GRID_HEIGHT_RATIO));
}

QSize ArtworkCanvas::getGridContentSize() const
{
    const int rowCount = qMax(1, gridRows);
    const int columnCount = qMax(1, gridColumns);
    const QSize cellSize = getGridCellSize();

    return QSize(
        columnCount * cellSize.width() +
        (columnCount - 1) * GRID_COLUMN_GAP + 2 * GRID_MARGIN,
        rowCount * cellSize.height() +
        (rowCount - 1) * GRID_ROW_GAP + 2 * GRID_MARGIN);
}

QRect ArtworkCanvas::getGridCellRect(int cellIndex) const
{
    const int columnCount = qMax(1, gridColumns);
    const int rowIndex = cellIndex / columnCount;
    const int columnIndex = cellIndex % columnCount;
    const QSize cellSize = getGridCellSize();

    return QRect(
        GRID_MARGIN + columnIndex * (cellSize.width() + GRID_COLUMN_GAP),
        GRID_MARGIN + rowIndex * (cellSize.height() + GRID_ROW_GAP),
        cellSize.width(), cellSize.height());
}

QTransform ArtworkCanvas::getGridTransform() const
{
    const QSize contentSize = getGridContentSize();
    const qreal centeredOffsetX = qMax(
        0.0, (gridViewportRect.width() -
            contentSize.width() * gridDisplayScale) / 2.0);
    const qreal centeredOffsetY = qMax(
        0.0, (gridViewportRect.height() -
            contentSize.height() * gridDisplayScale) / 2.0);

    QTransform transform;
    transform.translate(
        gridViewportRect.left() + centeredOffsetX -
        gridHorizontalScrollBar->value(),
        gridViewportRect.top() + centeredOffsetY -
        gridVerticalScrollBar->value());
    transform.scale(gridDisplayScale, gridDisplayScale);
    return transform;
}

void ArtworkCanvas::updateGridNavigation()
{
    if (modeValue != GRID_MODE || !hasActiveImages()) {
        gridHorizontalScrollBar->hide();
        gridVerticalScrollBar->hide();
        gridDisplayScale = 1.0;

        if (modeValue == GRID_MODE)
            emit zoomChanged(getGridZoomPercent());

        update();
        return;
    }

    updateGridScrollBars();

    const QSize contentSize = getGridContentSize();
    gridDisplayScale = gridFitsViewport
        ? qMin(1.0, qMin(
            static_cast<qreal>(gridViewportRect.width()) / contentSize.width(),
            static_cast<qreal>(gridViewportRect.height()) / contentSize.height()))
        : 1.0;

    emit zoomChanged(getGridZoomPercent());
    update();
}

void ArtworkCanvas::updateGridScrollBars()
{
    // Utilise la largeur QSS réelle de la barre plutôt que PM_ScrollBarExtent (plus large sous macOS).
    const int hintExtent = gridVerticalScrollBar->sizeHint().width();
    const int extent = hintExtent > 0
        ? hintExtent
        : style()->pixelMetric(QStyle::PM_ScrollBarExtent);
    const int top = GRID_SUMMARY_HEIGHT;
    const QSize contentSize = getGridContentSize();
    bool horizontalVisible = false;
    bool verticalVisible = false;

    // Une barre peut réduire l'espace et rendre l'autre nécessaire.
    for (int passIndex = 0; passIndex < SCROLLBAR_LAYOUT_PASSES; ++passIndex) {
        const int availableWidth =
            qMax(1, width() - (verticalVisible ? extent : 0));
        const int availableHeight =
            qMax(1, height() - top - (horizontalVisible ? extent : 0));
        horizontalVisible =
            !gridFitsViewport && contentSize.width() > availableWidth;
        verticalVisible =
            !gridFitsViewport && contentSize.height() > availableHeight;
    }

    gridViewportRect = QRect(
        0, top,
        qMax(1, width() - (verticalVisible ? extent : 0)),
        qMax(1, height() - top - (horizontalVisible ? extent : 0)));

    gridHorizontalScrollBar->setGeometry(
        0, gridViewportRect.bottom() + 1, gridViewportRect.width(), extent);
    gridVerticalScrollBar->setGeometry(
        gridViewportRect.right() + 1, top, extent, gridViewportRect.height());

    gridHorizontalScrollBar->setPageStep(gridViewportRect.width());
    gridVerticalScrollBar->setPageStep(gridViewportRect.height());
    gridHorizontalScrollBar->setRange(
        0, horizontalVisible
        ? qMax(0, contentSize.width() - gridViewportRect.width()) : 0);
    gridVerticalScrollBar->setRange(
        0, verticalVisible
        ? qMax(0, contentSize.height() - gridViewportRect.height()) : 0);
    gridHorizontalScrollBar->setVisible(horizontalVisible);
    gridVerticalScrollBar->setVisible(verticalVisible);
}

void ArtworkCanvas::setGridTileWidth(int widthPixels)
{
    cancelGridDrag();
    gridTileWidth = qBound(
        GRID_MIN_TILE_WIDTH, widthPixels, GRID_MAX_TILE_WIDTH);
    gridFitsViewport = false;

    updateGridNavigation();
    ensureGridSelectionVisible();
}

void ArtworkCanvas::fitGridToViewport()
{
    cancelGridDrag();
    gridFitsViewport = true;
    updateGridNavigation();
}
int ArtworkCanvas::getGridZoomPercent() const
{
    const qreal displayedWidth = gridTileWidth * gridDisplayScale;
    return qMax(1, qRound(
        100.0 * displayedWidth / GRID_DEFAULT_TILE_WIDTH));
}

void ArtworkCanvas::ensureGridSelectionVisible()
{
    if (modeValue != GRID_MODE || gridFitsViewport ||
        selectedGridCell < 0 ||
        selectedGridCell >= qMax(1, gridRows) * qMax(1, gridColumns))
        return;

    const QRectF selectedRect = getGridTransform().mapRect(
        QRectF(getGridCellRect(selectedGridCell)));
    if (QRectF(gridViewportRect).contains(selectedRect))
        return;

    const QPointF displacement =
        selectedRect.center() - QRectF(gridViewportRect).center();
    gridHorizontalScrollBar->setValue(
        gridHorizontalScrollBar->value() + qRound(displacement.x()));
    gridVerticalScrollBar->setValue(
        gridVerticalScrollBar->value() + qRound(displacement.y()));
}

void ArtworkCanvas::cancelGridDrag()
{
    gridAutoScrollTimer->stop();
    gridDragActive = false;
    dragStartCell = -1;
    dragTargetCell = -1;
    unsetCursor();
    update();
}

void ArtworkCanvas::autoScrollGrid()
{
    if (modeValue != GRID_MODE || !isVisible() ||
        !(QApplication::mouseButtons() & Qt::LeftButton)) {
        cancelGridDrag();
        return;
    }
    if (!gridDragActive || gridFitsViewport)
        return;

    const QPoint pointerPosition = mapFromGlobal(QCursor::pos());
    if (!gridViewportRect.contains(pointerPosition))
        return;

    gridHorizontalScrollBar->setValue(
        gridHorizontalScrollBar->value() +
        getEdgeScrollStep(pointerPosition.x(),
            gridViewportRect.left(), gridViewportRect.right()));
    gridVerticalScrollBar->setValue(
        gridVerticalScrollBar->value() +
        getEdgeScrollStep(pointerPosition.y(),
            gridViewportRect.top(), gridViewportRect.bottom()));

    dragTargetCell = gridCellAt(pointerPosition);
    update();
}

void ArtworkCanvas::handleGridWheel(QWheelEvent* event)
{
    if (event->modifiers() & Qt::ControlModifier) {
        const int wheelDelta = event->angleDelta().y() != 0
            ? event->angleDelta().y() : event->pixelDelta().y();

        if (wheelDelta != 0) {
            const int zoomStep = wheelDelta > 0
                ? GRID_ZOOM_STEP_PERCENT : -GRID_ZOOM_STEP_PERCENT;
            setZoom(getGridZoomPercent() + zoomStep);
        }

        event->accept();
        return;
    }

    QPoint scrollDelta = event->pixelDelta();
    if (scrollDelta.isNull()) {
        const qreal multiplier =
            static_cast<qreal>(SCROLL_STEP_PIXELS * WHEEL_SCROLL_STEPS) /
            WHEEL_NOTCH_ANGLE;
        scrollDelta = QPoint(qRound(event->angleDelta().x() * multiplier),
            qRound(event->angleDelta().y() * multiplier));
    }

    if ((event->modifiers() & Qt::ShiftModifier) ||
        gridVerticalScrollBar->maximum() == 0) {
        scrollDelta = QPoint(scrollDelta.x() + scrollDelta.y(), 0);
    }

    gridHorizontalScrollBar->setValue(
        gridHorizontalScrollBar->value() - scrollDelta.x());
    gridVerticalScrollBar->setValue(
        gridVerticalScrollBar->value() - scrollDelta.y());
    event->accept();
}