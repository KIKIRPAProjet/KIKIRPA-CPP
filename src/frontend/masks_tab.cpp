#include "masks_tab.h"
#include "mainwindow.h"
#include "artworkcanvas.h"
#include "frontendutils.h"
#include "projectgrid.h"
#include "undo_commands.h"

#include <QVBoxLayout>
#include <QLabel>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFileInfo>
#include <QGroupBox>
#include <QImageReader>
#include <QSignalBlocker>
#include <QSlider>
#include <QPushButton>

#include <algorithm>

namespace {
constexpr int MAX_OPACITY_PERCENT = 100;
constexpr int LAYERS_LAYOUT_SPACING_PX = 8;
constexpr int LAYER_FORM_VERTICAL_SPACING_PX = 8;
constexpr double PERCENT_PER_UNIT = 100.0;
constexpr int REFERENCE_SCALE_DECIMALS = 2;   // sur une mosaïque de 20 000 px, 0,01 % vaut 2 px
constexpr double REFERENCE_SCALE_STEP_PERCENT = 0.5;
}

MasksTab::MasksTab(MainWindow *mainWindow, ArtworkCanvas *canvas, QWidget *parent)
    : QWidget(parent), m_mainWindow(mainWindow), m_canvas(canvas)
{
    auto *layersLayout = new QVBoxLayout(this);
    layersLayout->setSpacing(LAYERS_LAYOUT_SPACING_PX);
    layersLayout->addWidget(new QLabel(tr("Calques")));
    m_referenceCheck = new QCheckBox(tr("Image de référence"), this);
    m_referenceCheck->setObjectName(QStringLiteral("referenceLayerCheck"));
    m_tileOutlinesCheck = new QCheckBox(tr("Tuiles"), this);
    m_tileOutlinesCheck->setObjectName(QStringLiteral("tileOutlinesCheck"));
    m_maskCheck = new QCheckBox(tr("Masques"), this);
    m_maskCheck->setObjectName(QStringLiteral("excludedMaskCheck"));
    m_seamCheck = new QCheckBox(tr("Lignes de couture"), this);
    m_seamCheck->setObjectName(QStringLiteral("seamLinesCheck"));
    m_provenanceCheck = new QCheckBox(tr("Provenance"), this);
    m_provenanceCheck->setObjectName(QStringLiteral("tileProvenanceCheck"));
    m_brightnessCorrectionCheck = new QCheckBox(tr("Corrections de luminosité"), this);
    m_brightnessCorrectionCheck->setObjectName(QStringLiteral("brightnessCorrectionCheck"));

    for (QCheckBox *check : {m_referenceCheck, m_tileOutlinesCheck, m_maskCheck,
                             m_seamCheck, m_provenanceCheck, m_brightnessCorrectionCheck}) {
        // Conserve l'espacement corrigé sur main, pour tous les nouveaux calques aussi.
        check->setAttribute(Qt::WA_LayoutUsesWidgetRect);
        layersLayout->addWidget(check);
    }

    auto *moveReference = new QCheckBox(tr("Déplacer la référence"), this);
    moveReference->setObjectName(QStringLiteral("moveReferenceCheck"));
    moveReference->setToolTip(tr("Glissez avec le bouton gauche hors recadrage. Le bouton central déplace la vue."));
    auto *resetReference = FrontendUtils::makeButton(tr("Recentrer la référence"), this);
    resetReference->setObjectName(QStringLiteral("resetReferenceButton"));
    auto *referenceScaleRow = new QWidget(this);
    auto *referenceScaleForm = FrontendUtils::makePanelFormLayout(referenceScaleRow);
    referenceScaleForm->setContentsMargins(0, 0, 0, 0);
    auto *referenceScale = new QDoubleSpinBox(referenceScaleRow);
    referenceScale->setObjectName(QStringLiteral("referenceScaleSpin"));
    referenceScale->setRange(ProjectGrid::kMinReferenceScale * PERCENT_PER_UNIT,
                             ProjectGrid::kMaxReferenceScale * PERCENT_PER_UNIT);
    referenceScale->setDecimals(REFERENCE_SCALE_DECIMALS);
    referenceScale->setSingleStep(REFERENCE_SCALE_STEP_PERCENT);
    referenceScale->setAccelerated(true);
    referenceScale->setSuffix(tr(" %"));
    referenceScale->setValue(m_canvas->referenceScale() * PERCENT_PER_UNIT);
    referenceScale->setKeyboardTracking(false);
    referenceScale->setToolTip(tr("Taille de la référence par rapport à la mosaïque, proportions conservées. "
                                  "À 100 %, la référence est ajustée au cadre de la mosaïque."));
    FrontendNs::installSpinBoxUndoForwarder(referenceScale);
    FrontendUtils::applySpinBoxTextMargins(referenceScale);
    referenceScaleForm->addRow(tr("Échelle de la référence"), referenceScale);

    const int referenceRow = layersLayout->indexOf(m_referenceCheck);
    layersLayout->insertWidget(referenceRow + 1, referenceScaleRow);
    layersLayout->insertWidget(referenceRow + 2, moveReference);
    layersLayout->insertWidget(referenceRow + 3, resetReference);
    connect(referenceScale, &QDoubleSpinBox::valueChanged, m_canvas,
            [this](double percent) { m_canvas->editReferenceScale(percent / PERCENT_PER_UNIT); });
    connect(m_canvas, &ArtworkCanvas::referenceScaleChanged, referenceScale, [referenceScale](qreal scale) {
        const QSignalBlocker blocker(referenceScale);
        referenceScale->setValue(scale * PERCENT_PER_UNIT);
    });
    connect(moveReference, &QCheckBox::toggled, m_canvas, &ArtworkCanvas::setReferenceMoveEnabled);
    connect(resetReference, &QPushButton::clicked, m_canvas, &ArtworkCanvas::resetReferenceOffset);
    const auto syncReferenceActions = [this, referenceScaleRow, moveReference, resetReference]() {
        const bool visible = m_canvas->isReferenceVisible();
        if (!visible)
            moveReference->setChecked(false);
        referenceScaleRow->setVisible(visible);
        moveReference->setVisible(visible);
        resetReference->setVisible(visible);
    };
    connect(m_canvas, &ArtworkCanvas::layerVisibilityChanged, this, syncReferenceActions);
    syncReferenceActions();

    connect(m_referenceCheck, &QCheckBox::toggled, this, [this](bool visible) {
        m_canvas->setReferenceVisible(visible);
        m_mainWindow->updateStatus(visible ? tr("Image de référence affichée.")
                                           : tr("Image de référence masquée."));
    });
    connect(m_tileOutlinesCheck, &QCheckBox::toggled, this, [this](bool visible) {
        m_canvas->setTileOutlinesVisible(visible);
        m_mainWindow->updateStatus(visible ? tr("Contours et numéros des tuiles affichés.")
                                           : tr("Contours et numéros des tuiles masqués."));
    });
    connect(m_maskCheck, &QCheckBox::toggled, this, [this](bool visible) {
        m_canvas->setExcludedMaskVisible(visible);
        m_mainWindow->updateStatus(visible ? tr("Zones exclues affichées.") : tr("Zones exclues masquées."));
    });
    connect(m_provenanceCheck, &QCheckBox::toggled, this, [this](bool visible) {
        m_canvas->setTileProvenanceVisible(visible);
        m_mainWindow->updateStatus(visible ? tr("Provenance des tuiles affichée.")
                                           : tr("Provenance des tuiles masquée."));
    });
    connect(m_brightnessCorrectionCheck, &QCheckBox::toggled, this, [this](bool visible) {
        m_canvas->setBrightnessCorrectionVisible(visible);
        if (visible && fusedMosaicCheck->isChecked())
            fusedMosaicCheck->setChecked(false);
        m_mainWindow->updateStatus(visible ? tr("Corrections de luminosité affichées.")
                                           : tr("Corrections de luminosité masquées."));
    });
    connect(m_seamCheck, &QCheckBox::toggled, this, [this](bool checked) {
        m_canvas->setSeamVisible(checked);
        m_mainWindow->updateStatus(checked ? tr("Lignes de couture affichées.")
                                           : tr("Lignes de couture masquées."));
    });
    connect(m_canvas, &ArtworkCanvas::layerVisibilityChanged, this, &MasksTab::syncLayerVisibilityControls);

    imageLayerControls = new QGroupBox(tr("Images superposées"), this);
    auto *opacityForm = FrontendUtils::makePanelFormLayout(imageLayerControls);
    opacityForm->setVerticalSpacing(LAYER_FORM_VERTICAL_SPACING_PX);
    fusedMosaicCheck = new QCheckBox(tr("Afficher la mosaïque fusionnée"), imageLayerControls);
    fusedMosaicCheck->setObjectName(QStringLiteral("fusedMosaicCheck"));
    fusedMosaicCheck->setAttribute(Qt::WA_LayoutUsesWidgetRect);
    fusedMosaicCheck->setChecked(true);
    globalOpacitySlider = new QSlider(Qt::Horizontal, imageLayerControls);
    globalOpacitySlider->setObjectName(QStringLiteral("globalOpacitySlider"));
    globalOpacitySlider->setRange(0, MAX_OPACITY_PERCENT);
    globalOpacitySlider->setValue(MAX_OPACITY_PERCENT);
    layerSelector = new QComboBox(imageLayerControls);
    layerSelector->setObjectName(QStringLiteral("layerSelector"));
    layerSelector->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    layerSelector->setPlaceholderText(tr("Aucune tuile"));
    layerOpacitySlider = new QSlider(Qt::Horizontal, imageLayerControls);
    layerOpacitySlider->setObjectName(QStringLiteral("layerOpacitySlider"));
    layerOpacitySlider->setRange(0, MAX_OPACITY_PERCENT);
    layerVisibilityCheck = new QCheckBox(tr("Afficher la tuile"), imageLayerControls);
    layerVisibilityCheck->setObjectName(QStringLiteral("layerVisibilityCheck"));
    layerVisibilityCheck->setAttribute(Qt::WA_LayoutUsesWidgetRect);

    opacityForm->addRow(fusedMosaicCheck);
    opacityForm->addRow(tr("Opacité globale"), globalOpacitySlider);
    opacityForm->addRow(tr("Tuile"), layerSelector);
    opacityForm->addRow(tr("Opacité de la tuile"), layerOpacitySlider);
    opacityForm->addRow(layerVisibilityCheck);
    layersLayout->addWidget(imageLayerControls);
    layersLayout->addStretch();
    imageLayerControls->setEnabled(false);
    syncSelectedLayerControls();
    syncLayerVisibilityControls();

    connect(fusedMosaicCheck, &QCheckBox::toggled, this, [this](bool fused) {
        m_canvas->setFusedMosaicVisible(fused);
        if (fused && m_brightnessCorrectionCheck->isChecked()) {
            const QSignalBlocker brightnessBlocker(m_brightnessCorrectionCheck);
            m_brightnessCorrectionCheck->setChecked(false);
            m_canvas->setBrightnessCorrectionVisible(false);
        }
        syncSelectedLayerControls();
    });
    connect(globalOpacitySlider, &QSlider::valueChanged, this, [this](int percent) {
        m_canvas->setGlobalImageLayerOpacity(static_cast<qreal>(percent) / MAX_OPACITY_PERCENT);
    });
    connect(layerSelector, &QComboBox::currentIndexChanged, this, &MasksTab::syncSelectedLayerControls);
    connect(layerOpacitySlider, &QSlider::valueChanged, this, [this](int percent) {
        if (layerSelector->currentIndex() >= 0) {
            m_canvas->setImageLayerOpacity(layerSelector->currentData().toString(),
                                           static_cast<qreal>(percent) / MAX_OPACITY_PERCENT);
        }
    });
    connect(layerVisibilityCheck, &QCheckBox::toggled, this, [this](bool visible) {
        if (layerSelector->currentIndex() >= 0) {
            m_canvas->setImageLayerVisible(layerSelector->currentData().toString(), visible);
            layerOpacitySlider->setEnabled(visible);
        }
    });
}

void MasksTab::setImageLayers(const QVector<ImageLayer> &layers, const QRectF &bounds)
{
    m_canvas->setImageLayers(layers, bounds);

    const QSignalBlocker blockSelection(layerSelector);
    const QSignalBlocker blockGlobalOpacity(globalOpacitySlider);
    const QSignalBlocker blockFused(fusedMosaicCheck);
    layerSelector->clear();
    for (const ImageLayer &layer : layers)
        layerSelector->addItem(layer.name, layer.id);

    fusedMosaicCheck->setChecked(true);
    m_canvas->setFusedMosaicVisible(true);
    m_canvas->setBrightnessCorrectionVisible(false);
    globalOpacitySlider->setValue(MAX_OPACITY_PERCENT);
    layerSelector->setCurrentIndex(layers.isEmpty() ? -1 : 0);
    imageLayerControls->setEnabled(!layers.isEmpty());
    syncSelectedLayerControls();
    syncLayerVisibilityControls();
}

void MasksTab::setReferenceImagePath(const QString &path)
{
    if (m_referenceImagePath == path && (path.isEmpty() || m_canvas->hasReferenceImage()))
        return;
    reloadReferenceImage(path);
}

void MasksTab::reloadReferenceImage(const QString &path)
{
    QImage image;
    if (!path.isEmpty()) {
        // readPreviewImage utilise la pyramide si elle existe et gère les TIFF 16 bits qu'un QImageReader brut refuse.
        image = readPreviewImage(path, QSize(1600, 1600));
        if (image.isNull() && m_mainWindow) {
            // Un rafraîchissement automatique ne doit pas ouvrir une boîte modale pour une ancienne référence.
            m_mainWindow->updateStatus(
                tr("L'image de référence « %1 » n'a pas pu être chargée.")
                    .arg(QFileInfo(path).fileName()));
        }
    }
    // Une lecture échouée n'est pas mise en cache ; un prochain import doit pouvoir réessayer.
    m_referenceImagePath = image.isNull() ? QString() : path;
    m_canvas->setReferenceImage(image);
    if (image.isNull())
        m_canvas->setReferenceVisible(false);
    syncLayerVisibilityControls();
}

void MasksTab::setExcludedMaskOverlay(const QImage &overlay)
{
    m_canvas->setExcludedMaskOverlay(overlay);
    if (overlay.isNull())
        m_canvas->setExcludedMaskVisible(false);
    syncLayerVisibilityControls();
}

void MasksTab::syncSelectedLayerControls()
{
    const ImageLayer *layer = layerSelector->currentIndex() >= 0
        ? m_canvas->findImageLayer(layerSelector->currentData().toString())
        : nullptr;
    const QSignalBlocker blockOpacity(layerOpacitySlider);
    const QSignalBlocker blockVisibility(layerVisibilityCheck);
    const bool visible = layer && layer->visible;
    const bool adjustingLayers = !fusedMosaicCheck->isChecked();
    globalOpacitySlider->setEnabled(adjustingLayers);
    layerSelector->setEnabled(adjustingLayers);
    layerVisibilityCheck->setEnabled(adjustingLayers && layer != nullptr);
    layerVisibilityCheck->setChecked(visible);
    layerOpacitySlider->setEnabled(adjustingLayers && visible);
    const qreal opacity = layer ? qBound(qreal(0), layer->opacity, qreal(1)) : 1.0;
    layerOpacitySlider->setValue(qRound(opacity * MAX_OPACITY_PERCENT));
}

void MasksTab::syncLayerVisibilityControls()
{
    const QSignalBlocker referenceBlocker(m_referenceCheck);
    const QSignalBlocker tileBlocker(m_tileOutlinesCheck);
    const QSignalBlocker maskBlocker(m_maskCheck);
    const QSignalBlocker seamBlocker(m_seamCheck);
    const QSignalBlocker provenanceBlocker(m_provenanceCheck);
    const QSignalBlocker brightnessBlocker(m_brightnessCorrectionCheck);

    const bool hasPositionedTiles = std::any_of(
        m_canvas->resultTiles().cbegin(), m_canvas->resultTiles().cend(),
        [](const ResultTile &tile) { return !tile.mosaicRect.isEmpty(); });
    if (!hasPositionedTiles) {
        m_canvas->setTileOutlinesVisible(false);
        m_canvas->setTileProvenanceVisible(false);
        m_canvas->setSeamModeProvenanceVisible(false);
    }
    if (!m_canvas->hasExcludedMaskOverlay())
        m_canvas->setExcludedMaskVisible(false);
    if (!m_canvas->hasBrightnessCorrection())
        m_canvas->setBrightnessCorrectionVisible(false);

    m_referenceCheck->setEnabled(m_canvas->hasReferenceImage());
    m_tileOutlinesCheck->setEnabled(hasPositionedTiles);
    m_maskCheck->setEnabled(m_canvas->hasExcludedMaskOverlay());
    m_provenanceCheck->setEnabled(hasPositionedTiles);
    m_brightnessCorrectionCheck->setEnabled(m_canvas->hasBrightnessCorrection());

    m_referenceCheck->setChecked(m_canvas->isReferenceVisible());
    m_tileOutlinesCheck->setChecked(m_canvas->areTileOutlinesVisible());
    m_maskCheck->setChecked(m_canvas->isExcludedMaskVisible());
    m_seamCheck->setChecked(m_canvas->isSeamVisible());
    m_provenanceCheck->setChecked(m_canvas->isTileProvenanceVisible());
    m_brightnessCorrectionCheck->setChecked(m_canvas->isBrightnessCorrectionVisible());
}
