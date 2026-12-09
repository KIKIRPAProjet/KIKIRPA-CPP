#include "masks_tab.h"
#include "mainwindow.h"
#include "artworkcanvas.h"
#include "frontendutils.h"

#include <QVBoxLayout>
#include <QLabel>
#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QSignalBlocker>
#include <QSlider>
#include <QStringList>

namespace {
constexpr int MAX_OPACITY_PERCENT = 100;
constexpr int LAYERS_LAYOUT_SPACING_PX = 8;
constexpr int LAYER_FORM_VERTICAL_SPACING_PX = 8;
}

MasksTab::MasksTab(MainWindow *mainWindow, ArtworkCanvas *canvas, QWidget *parent)
    : QWidget(parent), m_mainWindow(mainWindow), m_canvas(canvas)
{
    auto *layersLayout = new QVBoxLayout(this);
    layersLayout->setSpacing(LAYERS_LAYOUT_SPACING_PX);
    layersLayout->addWidget(new QLabel(tr("Calques")));
    const QStringList layerNames = {tr("Lignes de couture"), tr("Erreur d'alignement")};
    for (const QString &name : layerNames) {
        auto *check = new QCheckBox(name);
        // Sous macOS, QMacStyle retire une marge de focus Aqua autour des QCheckBox, ce qui écrase l'espacement entre deux cases consécutives.
        check->setAttribute(Qt::WA_LayoutUsesWidgetRect);
        if (name == tr("Lignes de couture")) {
            m_seamCheck = check;
            check->setChecked(m_canvas ? m_canvas->isSeamVisible() : false);
        } else if (name == tr("Erreur d'alignement")) {
            m_alignmentErrorCheck = check;
            check->setChecked(m_canvas ? m_canvas->isAlignmentErrorVisible() : true);
        }
        layersLayout->addWidget(check);
        connect(check, &QCheckBox::toggled, this, [this, name](bool checked) {
            const bool seam = (name == tr("Lignes de couture")) ? checked : m_canvas->isSeamVisible();
            const bool alignError = (name == tr("Erreur d'alignement")) ? checked : m_canvas->isAlignmentErrorVisible();
            const QString actionLabel = checked
                ? tr("Afficher le calque « %1 »").arg(name)
                : tr("Masquer le calque « %1 »").arg(name);
            m_mainWindow->applyLayerVisibilityChange(actionLabel, seam, alignError);
        });
    }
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

    connect(fusedMosaicCheck, &QCheckBox::toggled, this, [this](bool fused) {
        m_canvas->setFusedMosaicVisible(fused);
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
    layerSelector->clear();
    for (const ImageLayer &layer : layers)
        layerSelector->addItem(layer.name, layer.id);

    fusedMosaicCheck->setChecked(true);
    globalOpacitySlider->setValue(MAX_OPACITY_PERCENT);
    layerSelector->setCurrentIndex(layers.isEmpty() ? -1 : 0);
    imageLayerControls->setEnabled(!layers.isEmpty());
    syncSelectedLayerControls();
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

void MasksTab::setLayerVisibility(bool seamVisible, bool alignmentErrorVisible)
{
    if (m_seamCheck) {
        const QSignalBlocker blocker(m_seamCheck);
        m_seamCheck->setChecked(seamVisible);
    }
    if (m_alignmentErrorCheck) {
        const QSignalBlocker blocker(m_alignmentErrorCheck);
        m_alignmentErrorCheck->setChecked(alignmentErrorVisible);
    }
}