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
    void setReferenceImagePath(const QString &path);
    // Un nouvel import explicite peut remplacer le fichier sans changer son chemin.
    void reloadReferenceImage(const QString &path);
    void setExcludedMaskOverlay(const QImage &overlay);
    void setLayerVisibility(bool seamVisible, bool alignmentErrorVisible);

private:
    void syncSelectedLayerControls();
    void syncLayerVisibilityControls();

    MainWindow *m_mainWindow;
    ArtworkCanvas *m_canvas;
    QString m_referenceImagePath;
    QCheckBox *m_referenceCheck = nullptr;
    QCheckBox *m_tileOutlinesCheck = nullptr;
    QCheckBox *m_maskCheck = nullptr;
    QCheckBox *m_controlPointsCheck = nullptr;
    QCheckBox *m_seamCheck = nullptr;
    QCheckBox *m_alignmentErrorCheck = nullptr;
    QCheckBox *m_provenanceCheck = nullptr;
    QCheckBox *m_brightnessCorrectionCheck = nullptr;
    QGroupBox *imageLayerControls = nullptr;
    QSlider *globalOpacitySlider = nullptr;
    QComboBox *layerSelector = nullptr;
    QSlider *layerOpacitySlider = nullptr;
    QCheckBox *fusedMosaicCheck = nullptr;
    QCheckBox *layerVisibilityCheck = nullptr;
};
