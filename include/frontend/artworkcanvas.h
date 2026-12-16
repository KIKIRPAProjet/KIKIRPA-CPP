// include/frontend/artworkcanvas.h
#pragma once

#include "projectgrid.h"
#include "image_layer.h"
#include "frontendutils.h"
#include "pipeline_results.h"

#include <QRect>
#include <QStringList>
#include <QVector>
#include <QWidget>
#include <QImage>
#include <QCache>
#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QSize>
#include <QFutureWatcher>
#include <QPoint>
#include <QPointF>
#include <QTransform>

#include <cstdint>
#include <functional>
#include <optional>

class QContextMenuEvent;
class QHideEvent;
class QKeyEvent;
class QMouseEvent;
class QPaintEvent;
class QPainter;
class QResizeEvent;
class QScrollBar;
class QTimer;
class QWheelEvent;

/**
 * Zone d'affichage centrale : œuvre, grille de tuiles, paire, couture et image finale.
 * Les événements sont dans artworkcanvas.cpp, le dessin dans
 * artworkcanvas_draw.cpp et la navigation de la grille dans
 * artworkcanvas_grid.cpp.
 */
class ArtworkCanvas final : public QWidget
{
    Q_OBJECT
    friend class UndoRedoTestFixture;
    friend class ArtworkCanvasCacheTest;

public:
    struct PointPickingState
    {
        QVector<QPointF> pointsInA;
        QVector<QPointF> pointsInB;
        std::optional<QPointF> pendingPointInA;

        bool operator==(const PointPickingState &other) const
        {
            return pointsInA == other.pointsInA
                   && pointsInB == other.pointsInB
                   && pendingPointInA == other.pendingPointInA;
        }

        bool operator!=(const PointPickingState &other) const
        {
            return !(*this == other);
        }
    };

    struct MosaicCropState
    {
        QImage mosaicPreview;
        bool isCropped = false;
        QRectF cropNormalizedRect = QRectF(0, 0, 1, 1);
        QRect cropSelectionRect;
        quint64 revision = 0;

        bool operator==(const MosaicCropState &other) const
        {
            return revision == other.revision
                   && isCropped == other.isCropped
                   && cropNormalizedRect == other.cropNormalizedRect
                   && cropSelectionRect == other.cropSelectionRect
                   && mosaicPreview.cacheKey() == other.mosaicPreview.cacheKey();
        }

        bool operator!=(const MosaicCropState &other) const
        {
            return !(*this == other);
        }
    };

    explicit ArtworkCanvas(QWidget *parent = nullptr);
    ~ArtworkCanvas() override;

    void setMode(int mode);
    void setZoom(qreal zoom);
    qreal zoom() const { return modeValue == GRID_MODE ? getGridZoomPercent() : zoomPercent; }
    // Recentre la vue et choisit le zoom qui fait tenir le contenu du mode dans le widget.
    void fitToWindow();
    // Centre la vue sur un point pleine résolution de la mosaïque avec un zoom donné.
    void centerOnMosaicPoint(const QPointF &fullResPos, const QSize &mosaicFullSize,
                             qreal targetZoomPercent = 200.0);
    void setImageLayers(const QVector<ImageLayer> &layers, const QRectF &bounds = {})
    {
        imageLayers = layers;
        imageLayerBounds = bounds;
        globalImageLayerOpacity = 1.0;
        update();
    }
    const QVector<ImageLayer> &imageLayersList() const { return imageLayers; }
    const QRectF &imageLayerBoundsRect() const { return imageLayerBounds; }
    bool hasBrightnessCorrection() const;
    void setReferenceImage(const QImage &image) { m_referenceImage = image; update(); }
    void setReferenceMoveEnabled(bool enabled) { m_referenceMoveEnabled = enabled; }
    void setReferenceOffset(const QPointF &offset) { m_referenceOffset = offset; update(); }
    void resetReferenceOffset();
    // Facteur appliqué à la référence autour de son centre ; 1 = ajustée au cadre de la mosaïque entière.
    // Borné à ProjectGrid::kMinReferenceScale et kMaxReferenceScale.
    void setReferenceScale(qreal scale);
    qreal referenceScale() const { return m_referenceScale; }
    // Même effet, pour une saisie de l'utilisateur : à enregistrer dans le projet et l'historique.
    void editReferenceScale(qreal scale);
    bool hasReferenceImage() const { return !m_referenceImage.isNull(); }
    void setReferenceVisible(bool visible);
    bool isReferenceVisible() const { return referenceVisible; }
    void setExcludedMaskOverlay(const QImage &image) { m_excludedMaskOverlay = image; update(); }
    const QImage &excludedMaskOverlay() const { return m_excludedMaskOverlay; }
    bool hasExcludedMaskOverlay() const { return !m_excludedMaskOverlay.isNull(); }
    void setExcludedMaskVisible(bool visible);
    bool isExcludedMaskVisible() const { return excludedMaskVisible; }
    void setTileOutlinesVisible(bool visible);
    bool areTileOutlinesVisible() const { return tileOutlinesVisible; }
    void setControlPointsVisible(bool visible);
    bool areControlPointsVisible() const { return controlPointsVisible; }
    void setBrightnessCorrectionVisible(bool visible);
    bool isBrightnessCorrectionVisible() const { return brightnessCorrectionVisible; }

    // Facteur de rendu commun aux couches TIFF en mode Image finale.
    void setGlobalImageLayerOpacity(qreal opacity)
    {
        globalImageLayerOpacity = qBound(qreal(0), opacity, qreal(1));
        update();
    }

    // Renvoie les réglages courants de la couche ou nullptr si elle n'existe plus.
    const ImageLayer *findImageLayer(const QString &id) const
    {
        for (const ImageLayer &layer : imageLayers) {
            if (layer.id == id)
                return &layer;
        }
        return nullptr;
    }

    void setImageLayerOpacity(const QString &id, qreal opacity)
    {
        for (ImageLayer &layer : imageLayers) {
            if (layer.id == id) {
                layer.opacity = qBound(qreal(0), opacity, qreal(1));
                update();
                return;
            }
        }
    }

    void setImageLayerVisible(const QString &id, bool visible)
    {
        for (ImageLayer &layer : imageLayers) {
            if (layer.id == id) {
                layer.visible = visible;
                update();
                return;
            }
        }
    }

    void setFusedMosaicVisible(bool visible) { fusedMosaicVisible = visible; update(); }
    void setGridState(int rows, int columns, const QVector<GridTile> &tiles,
                      int selectedCell);
        void setGridCallbacks(std::function<void(int)> selectionChanged,
                          std::function<void(int, int)> cellsSwapped,
                          std::function<void(int)> cellDoubleClicked = nullptr,
                          std::function<void(bool)> cellDeleteRequested = nullptr);
    void setPyramidLoading(bool loading)
    {
        m_pyramidLoading = loading;
        update();
    }
    // Actualise les lectures lorsque le cache a change.
    void refreshPyramidCache();
    // Définit et mémorise l'aperçu de la mosaïque assemblée pour le mode Image finale.
    void setMosaicPreview(const QImage &image);
    // TIFF de la mosaïque : ses dimensions servent à l'affichage, et sa zone visible y est relue quand on zoome.
    void setMosaicFilePath(const QString &path);

    // Retourne l'aperçu actuel de la mosaïque (recadré ou original).
    const QImage &mosaicPreview() const { return m_mosaicPreview; }
    const QImage &originalMosaicPreview() const { return m_originalMosaicPreview; }
    QRect mosaicDisplayedRect() const;
    // Calque des lignes de couture calculées (même taille que l'aperçu), affiché en modes Ligne de couture et Image finale.
    void setSeamLines(const SeamLines &seams);
    const SeamLines &seamLines() const { return m_seamLines; }
    const QVector<ResultTile> &resultTiles() const { return m_resultTiles; }
    // Toutes les tuiles et toutes les paires du dernier calcul, pour la vue d'ensemble du mode Alignement.
    void setAlignmentOverview(const QVector<ResultTile> &tiles, const QVector<FrontendUtils::PairAlignmentInfo> &pairs,
                              bool preserveViewState = false)
    {
        if (!preserveViewState) {
            stopPointPicking();
            setPairOverlayMode(false);
            setPairIsolated(false);
        }
        m_resultTiles = tiles;
        m_allPairs = pairs;
        if (!preserveViewState && modeValue == FrontendUtils::kModePair)
            fitToWindow();
        else
            update();
        emit layerVisibilityChanged();
    }
    void setSeamVisible(bool visible); //afficher ou masquer la ligne de couture en mode Image finale
    void setSeamModeLineVisible(bool visible); // afficher ou masquer la ligne de couture en mode Ligne de couture
    bool isSeamModeLineVisible() const { return seamModeLineVisible; }
    void setSeamModeProvenanceVisible(bool visible); // colorer les pixels selon leur tuile d'origine en mode Ligne de couture
    bool isSeamModeProvenanceVisible() const {return seamModeProvenanceVisible;}
    void setTileProvenanceVisible(bool visible); // colorer les pixels selon leur tuile d'origine
    bool isTileProvenanceVisible() const { return tileProvenanceVisible; }
    void setAlignmentErrorVisible(bool visible); //afficher ou masquer l'erreur d'alignement par paire
    bool isSeamVisible() const { return seamVisible; }
    bool isAlignmentErrorVisible() const { return alignmentErrorVisible; }
    void setPairOverlayMode(bool enabled); //superposer les deux tuiles (différence) en vue Paire
    void setPairIsolated(bool isolated);   // afficher uniquement les 2 tuiles de la paire courante
    bool isPairIsolated() const { return m_pairIsolated; }
    bool isPairOverlayMode() const { return pairOverlayMode; }
    // Vrai quand le canevas n'affiche qu'une paire (isolée ou superposée) : c'est la paire sélectionnée. Faux en vue
    // d'ensemble, où aucune paire n'est sélectionnée.
    bool isSinglePairShown() const { return m_pairIsolated || pairOverlayMode; }
    void startPointPicking(const QVector<QPointF> &initialPointsA = {}, const QVector<QPointF> &initialPointsB = {});
    void undoLastPickedPoint();
    // Retire la paire de points manuels à l'indice donné (sans toucher aux autres).
    void removePickedPoint(int index);
    // Vide tous les points manuels saisis pour repartir de zéro (annulable par Ctrl+Z).
    void clearPickedPoints();
    // Indice de la paire de points manuels sélectionnée (-1 si aucune).
    int selectedPickedPointIndex() const { return m_selectedManualPairIndex; }
    // Sélectionne une paire de points manuels (-1 pour désélectionner).
    void selectPickedPoint(int index);
    void stopPointPicking();
    bool isPickingPoints() const { return m_pickingPoints; }
    void setAutoRefineManualPoints(bool enabled) { m_autoRefineManualPoints = enabled; }
    bool autoRefineManualPoints() const { return m_autoRefineManualPoints; }
    PointPickingState pointPickingState() const;
    void setPointPickingState(const PointPickingState &state);
    const QVector<QPointF> &pickedPointsInA() const { return m_manualPointsA; }
    const QVector<QPointF> &pickedPointsInB() const { return m_manualPointsB; }
    bool hasPendingPointInA() const { return m_pendingPointInA.has_value(); }
    void setCurrentPair(const FrontendUtils::PairAlignmentInfo &pair);

    // Active ou désactive le tracé d'une sélection de recadrage.
    void setCropToolActive(bool active)
    {
        if (m_cropToolActive == active)
            return;

        m_cropToolActive = active;

        if (!active)
            m_isCropping = false;

        emit cropToolActiveChanged(active);
        update();
    }

    // Indique si l'utilisateur peut tracer une zone de recadrage.
    bool isCropToolActive() const
    {
        return m_cropToolActive;
    }

    // Indique si un recadrage a été appliqué sur la mosaïque affichée.
    bool isCropped() const { return m_isCropped; }

    // Indique si une zone de sélection de recadrage valide est activement tracée.
    bool hasActiveCropSelection() const {
        return m_cropSelectionRect.isValid() && m_cropSelectionRect.width() >= 15 && m_cropSelectionRect.height() >= 15;
    }

    // Une sélection ne peut être appliquée que lorsqu'elle est visible
    // dans le mode Image finale.
    bool canApplyCrop() const
    {
        return modeValue == FrontendUtils::kModeExport &&
            m_cropToolActive &&
            hasActiveCropSelection();
    }

    // Retourne le rectangle de recadrage normalisé entre 0.0 et 1.0 par rapport à l'image pleine résolution.
    QRectF cropNormalizedRect() const { return m_cropNormalizedRect; }
    MosaicCropState mosaicCropState() const;
    void setMosaicCropState(const MosaicCropState &state);
    void restoreMosaicPreview(const QImage &original, const MosaicCropState &cropState);
    quint64 mosaicRevision() const { return m_mosaicRevision; }

    // Valide et applique la sélection de recadrage actuelle sur l'image affichée.
    void applyCrop();

    // Annule la boîte de sélection en cours sans modifier le recadrage déjà appliqué.
    void cancelCropSelection();

    // Rétablit l'image originale non recadrée.
    void resetCrop();

    // Conserve les aperçus si les chemins et le cache du projet ouvert sont inchangés.
    void setImagePaths(const QStringList &paths);

    signals:
        void referenceOffsetEdited(QPointF offset);
        void referenceScaleEdited(qreal scale);
        // Toute nouvelle valeur, y compris annulée ou chargée : tient le champ de l'onglet Calques à jour.
        void referenceScaleChanged(qreal scale);
        void zoomChanged(qreal zoomPercent);
        void importTilesRequested();
        // Clic (sans glisser) sur un lien, une zone de recouvrement ou une jonction de la vue d'ensemble de l'alignement.
        void pairClicked(int pairIndex);
        void pairViewModeChanged();
        void manualPointsChanged();
        void selectedManualPointChanged(int index);
        void pointPickingStarted();
        void pointPickingStopped();
        void pointPickingCancelled();
        void manualPointRefined(bool refined, double shiftX, double shiftY, double nccScore);
        void layerVisibilityChanged();
        void pointPickingEdited(const QString &description,
                                const ArtworkCanvas::PointPickingState &before,
                                const ArtworkCanvas::PointPickingState &after);
        // Synchronise le bouton Recadrer avec l'état réel du canvas.
        void cropToolActiveChanged(bool active);
        void cropStateEdited(const QString &description,
                             const ArtworkCanvas::MosaicCropState &before,
                             const ArtworkCanvas::MosaicCropState &after);

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void paintEvent(QPaintEvent *) override;
    void leaveEvent(QEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void resizeEvent(QResizeEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    // artworkcanvas_draw.cpp
    void drawEmptyState(QPainter &p);
    void drawGrid(QPainter &p);
    void drawPainting(QPainter &p, const QRect &r);
    void drawPhoto(QPainter &p, const QRect &r, const QString &path);
    bool drawAssemblyLayers(QPainter &p);
    // Lignes de couture calculées, ajustées au rectangle où la mosaïque entière est dessinée.
    void drawSeamOverlay(QPainter &p, const QRectF &imageRect);
    void drawSeamLines(QPainter &p, const QRectF &imageRect) const;
    // Mosaïque à sa taille réelle, avec ou sans le calque des coutures ; false s'il n'y a pas de mosaïque.
    bool drawMosaicPreview(QPainter &p, bool withSeams);
    QRectF mosaicSourceDisplayRect(const QRectF& displayedRect) const;
    // Surcouches communes à la mosaïque fusionnée et aux calques, dans leur cadre d'affichage respectif.
    void drawMosaicOverlays(QPainter &p, const QRectF &imageRect, const QSize &previewSize);
    void drawMosaicTiles(QPainter &p, const QRectF &imageRect, const QTransform &toScreen);
    void drawTileOutlines(QPainter &p, const QRectF &imageRect, const QTransform &toScreen);
    // Relit en arrière-plan la zone visible de `path` au niveau de pyramide adapté au zoom et la dessine sur `target`,
    // quand l'aperçu déjà dessiné (`previewWidth` pixels de large) est trop petit pour l'affichage.
    void drawVisibleRegion(QPainter &p, const QString &path, const QRectF &target, int previewWidth,
                           const QRectF &normalizedSourceRegion = QRectF(0.0, 0.0, 1.0, 1.0));
    // Mode Alignement avec les données du backend : toutes les tuiles à leur case et les points de toutes les paires,
    // ou, en mode superposé, la paire sélectionnée en grand.
    void drawPairView(QPainter &p);
    // Pourcentage réellement affiché, ajustement à la fenêtre compris.
    int getGridZoomPercent() const;
    void drawTilesOverview(QPainter &p);
    void drawFocusedPair(QPainter &p);
    void drawSuperposedPair(QPainter &p);
    void drawManualPickingOverlay(QPainter &p, const QRectF &rectA, double scaleA,
                                  const QRectF &rectB, double scaleB);
    bool handlePointPickingClick(const QPointF &scenePos);
    // Teste si scenePos touche un point manuel A ou B ; renseigne pairIndex et isTileB.
    bool hitTestManualPoint(const QPointF &scenePos, int &pairIndex, bool &isTileB) const;
    // Indice de la paire dont la barre (segment A-B) passe sous scenePos, ou -1.
    int hitTestManualLink(const QPointF &scenePos) const;
    // Vrai si scenePos se trouve à l'intérieur de la tuile A ou de la tuile B affichées.
    bool isOverPairTile(const QPointF &scenePos) const;
    // Déplace uniquement le point A ou B en cours de glisser-déposer, borné à sa tuile.
    void updateDraggedManualPoint(const QPointF &scenePos);
    void drawCenteredMessage(QPainter &p, const QString &message);

    bool hasActiveImages() const;
    // Contenu du mode à l'échelle 1, centré dans le widget (repère non zoomé) ; vide si la vue est déjà ajustée au
    // widget (paire isolée) ou n'a rien à montrer.
    QRect contentRect() const;
    QRect emptyImportCardRect() const;
    int gridCellAt(const QPoint &point) const;
    // Taille et date du fichier, mémorisées (voir m_fileRevisions) : elles périment les clés de lecture.
    QString fileRevision(const QString &path) const;
    void forgetFileRevisions();
    void requestPreview(const QString &path, const QSize &size, const QString &cacheKey,
                        const QString &revision = QString());
    void requestViewport(const QString &path, const QString &sourcePath, const QPointF &origin, const QSize &size,
                         qreal zoom, const QString &cacheKey, const QString &revision = QString());
    void drawCropOverlay(QPainter &painter, const QRect &imageRect);
    QSize mosaicDisplaySize() const;

    // Navigation propre à la grille, indépendante du zoom des autres vues.
    void initializeGridNavigation();
    void updateGridNavigation();
    void updateGridScrollBars();
    void setGridTileWidth(int widthPixels);
    void fitGridToViewport();
    void ensureGridSelectionVisible();
    void cancelGridDrag();
    void autoScrollGrid();
    void handleGridWheel(QWheelEvent* event);

    // Géométrie en pixels logiques, avant le défilement et l'ajustement global.
    QSize getGridCellSize() const;
    QSize getGridContentSize() const;
    QRect getGridCellRect(int cellIndex) const;
    QTransform getGridTransform() const;

    void drawGridCell(QPainter& painter, int cellIndex);
    void drawGridCellLabel(QPainter& painter, const QRect& cellRect,
        int cellIndex);

    enum class CropHandle : std::uint8_t {
        None,
        TopLeft,
        TopRight,
        BottomLeft,
        BottomRight,
        Top,
        Bottom,
        Left,
        Right,
        Move
    };

    CropHandle hitTestCropHandle(const QPoint &scenePos) const;

    int modeValue = FrontendUtils::kModePair;
    qreal zoomPercent = 100.0;
    QStringList imagePaths;
    QVector<ImageLayer> imageLayers;
    QRectF imageLayerBounds;
    qreal globalImageLayerOpacity = 1.0;
    bool fusedMosaicVisible = true;
    QVector<GridTile> gridTiles;
    std::function<void(int)> selectionChangedCallback;
    std::function<void(int, int)> cellsSwappedCallback;
    std::function<void(int)> cellDoubleClickedCallback;
    std::function<void(bool)> cellDeleteRequestedCallback;
    int gridRows = 3;
    int gridColumns = 2;
    int selectedGridCell = 0;
    int dragStartCell = -1;
    int dragTargetCell = -1;
    bool m_pyramidLoading = false;
    QImage m_mosaicPreview;
    QImage m_referenceImage;
    QPointF m_referenceOffset;
    qreal m_referenceScale = 1.0;
    bool m_referenceMoveEnabled = false;
    std::optional<QPointF> m_lastReferencePos;
    QPointF m_referenceDragDelta;
    void updateReferenceDrag(const QPointF &position);
    QImage m_excludedMaskOverlay;
    QString m_mosaicFilePath;
    QSize m_mosaicFullDimensions;
    struct CachedSeamPath {
        QRectF bounds;
        QPainterPath path;
    };

    SeamLines m_seamLines;
    QVector<CachedSeamPath> m_seamCache;
    QVector<ResultTile> m_resultTiles;
    QVector<FrontendUtils::PairAlignmentInfo> m_allPairs;
    bool seamVisible = false;
    bool seamModeLineVisible = true;
    bool seamModeProvenanceVisible = false;
    bool tileProvenanceVisible = false;
    bool tileOutlinesVisible = false;
    bool controlPointsVisible = true;
    bool referenceVisible = false;
    bool excludedMaskVisible = false;
    bool brightnessCorrectionVisible = false;
    bool alignmentErrorVisible = true;
    bool pairOverlayMode = false;
    bool m_pairIsolated = false;
    bool m_pickingPoints = false;
    bool m_autoRefineManualPoints = true;
    std::optional<QPointF> m_pendingPointInA;
    QPointF m_hoverScenePos;
    QVector<QPointF> m_manualPointsA;
    QVector<QPointF> m_manualPointsB;
    int m_selectedManualPairIndex = -1;
    int m_hoveredManualPairIndex = -1;
    bool m_draggingManualPoint = false;
    int m_draggedPairIndex = -1;
    bool m_draggedInTileB = false;
    PointPickingState m_dragStateBefore;
    FrontendUtils::PairAlignmentInfo currentPair;

    QPointF m_panOffset;
    QPoint m_lastPanPos;
    bool m_panning = false;
    bool m_emptyCardHovered = false;
    QCache<QString, QImage> m_imageCache;
    // Cache du projet ouvert : il entre dans les clés, deux projets ne partagent pas leurs lectures.
    QString m_projectCacheDirectory;
    // Une publication peut précéder le finished d'une ancienne tentative en échec.
    quint64 m_pyramidCacheGeneration = 0;
    quint64 m_pendingPreviewGeneration = 0;
    quint64 m_pendingViewportGeneration = 0;
    QFutureWatcher<QImage> *m_previewWatcher = nullptr;
    QString m_pendingPreviewKey;
    QString m_pendingPreviewPath;
    QString m_pendingPreviewRevision;
    // Un ensemble, et non une seule clé : avec deux images illisibles, la seconde chassait la première, qui
    // repartait en lecture à chaque dessin. Vidé dès qu'une lecture réussit ou qu'une pyramide est publiée.
    QSet<QString> m_failedPreviewKeys;
    QFutureWatcher<FrontendUtils::PyramidalViewport> *m_viewportWatcher = nullptr;
    QString m_pendingViewportKey;
    QString m_pendingViewportPath;
    QString m_pendingViewportRevision;
    QSet<QString> m_failedViewportKeys;
    // Dernier aperçu / viewport valide par chemin (même révision) : évite les flashs « Chargement… » ou flous
    // pendant la lecture asynchrone d'un nouveau niveau de zoom ou d'un bloc voisin.
    struct CachedPreview { QImage image; QString revision; };
    struct CachedViewport { QImage image; QRectF fullResRegion; QString revision; };
    QHash<QString, CachedPreview> m_lastPreviews;
    QHash<QString, CachedViewport> m_lastViewports;
    QHash<QString, QRectF> m_viewportRegions;
    // Dimensions de imagePaths.first() mémorisées pour éviter QImageReader::size() dans contentRect().
    mutable QString m_cachedFirstImagePath;
    mutable QSize m_cachedFirstImageSize;
    // Pour chaque image : fichier lu (pyramide ou source) et tailles de ses niveaux, vides si illisible.
    // Les dimensions sont relues si la source ou le TIFF a changé, ou si une pyramide vient d'être publiée.
    struct PyramidLevels { QString path; QString sourcePath; QVector<QSize> sizes; QString revision; };
    QHash<QString, PyramidLevels> m_pyramidLevels;

    // Taille et date d'un fichier, relues au plus toutes les kFileRevisionTtlMs. Sans ce cache, chaque dessin
    // interrogeait le disque une fois par tuile visible : un survol ou un glisser de tuile sur une grille 9 × 9
    // en demandait 162, et les photos sont souvent sur le partage en lecture seule d'un musée. Oubliées à chaque
    // actualisation de la grille et à chaque pyramide publiée, pour voir tout de suite un fichier remplacé.
    struct FileRevision { QString value; qint64 readAtMs = 0; };
    mutable QHash<QString, FileRevision> m_fileRevisions;
    mutable QElapsedTimer m_fileRevisionClock;

    // Zoom et déplacement de la vue : repère de l'image non zoomée -> écran (paintEvent, recadrage).
    QTransform viewTransform() const;
    // Paire de la vue d'ensemble sous ce point du repère non zoomé, -1 si aucune (artworkcanvas_draw.cpp).
    int pairAt(const QPointF &scenePos) const;
    bool isPairOverviewShown() const;
    QPoint m_pressPos;   // pour distinguer un clic d'un glisser (déplacement de la vue)
    bool m_cropToolActive = false;
    QImage m_originalMosaicPreview;
    bool m_isCropping = false;
    bool m_isCropped = false;
    QRect m_cropSelectionRect;
    QRectF m_cropNormalizedRect = QRectF(0, 0, 1, 1);
    QPoint m_cropStartPos;
    CropHandle m_activeHandle = CropHandle::None;
    QPoint m_cropDragStart;
    QRect m_cropRectAtDragStart;
    MosaicCropState m_cropStateAtPress;
    quint64 m_mosaicRevision = 0;

    static constexpr int GRID_MODE = 1;
    static constexpr int GRID_DEFAULT_TILE_WIDTH = 240;
    static constexpr int GRID_MIN_ZOOM_PERCENT = 70;
    static constexpr int GRID_MAX_ZOOM_PERCENT = 200;
    static constexpr int GRID_MIN_TILE_WIDTH = GRID_DEFAULT_TILE_WIDTH * GRID_MIN_ZOOM_PERCENT / 100;
    static constexpr int GRID_MAX_TILE_WIDTH = GRID_DEFAULT_TILE_WIDTH * GRID_MAX_ZOOM_PERCENT / 100;
    static constexpr int GRID_MARGIN = 24;
    static constexpr int GRID_COLUMN_GAP = 18;
    static constexpr int GRID_ROW_GAP = 20;
    static constexpr int GRID_LABEL_HEIGHT = 24;
    static constexpr int GRID_SUMMARY_HEIGHT = 32;
    static constexpr qreal GRID_HEIGHT_RATIO = 0.75;

    // Les widgets sont possédés par leur parent Qt.
    QScrollBar* gridHorizontalScrollBar = nullptr;
    QScrollBar* gridVerticalScrollBar = nullptr;
    QTimer* gridAutoScrollTimer = nullptr;

    QRect gridViewportRect;
    int gridTileWidth = GRID_DEFAULT_TILE_WIDTH;
    qreal gridDisplayScale = 1.0;
    bool gridFitsViewport = false;
    bool gridDragActive = false;
    QPoint gridPressPosition;
};
