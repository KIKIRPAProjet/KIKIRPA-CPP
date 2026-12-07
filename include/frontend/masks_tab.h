#pragma once

#include "image_layer.h"

#include <QVector>
#include <QWidget>

class MainWindow;
class ArtworkCanvas;
class QCheckBox;
class QComboBox;
class QGroupBox;
class QSlider;

class MasksTab : public QWidget
{
    Q_OBJECT
public:
    explicit MasksTab(MainWindow *mainWindow, ArtworkCanvas *canvas, QWidget *parent = nullptr);
    void setImageLayers(const QVector<ImageLayer> &layers, const QRectF &bounds = {});

    void setLayerVisibility(bool seamVisible, bool alignmentErrorVisible);

private:
    void syncSelectedLayerControls();

    MainWindow *m_mainWindow;
    ArtworkCanvas *m_canvas;
    QCheckBox *m_seamCheck = nullptr;
    QCheckBox *m_alignmentErrorCheck = nullptr;
    QGroupBox *imageLayerControls = nullptr;
    QSlider *globalOpacitySlider = nullptr;
    QComboBox *layerSelector = nullptr;
    QSlider *layerOpacitySlider = nullptr;
    QCheckBox *fusedMosaicCheck = nullptr;
    QCheckBox *layerVisibilityCheck = nullptr;
};
