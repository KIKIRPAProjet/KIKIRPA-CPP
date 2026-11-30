#pragma once

#include <QWidget>

class MainWindow;
class ArtworkCanvas;
class QCheckBox;

class MasksTab : public QWidget
{
    Q_OBJECT
public:
    explicit MasksTab(MainWindow *mainWindow, ArtworkCanvas *canvas, QWidget *parent = nullptr);

    void setLayerVisibility(bool seamVisible, bool alignmentErrorVisible, bool maskVisible);

private:
    MainWindow *m_mainWindow;
    ArtworkCanvas *m_canvas;
    QCheckBox *m_seamCheck = nullptr;
    QCheckBox *m_alignmentErrorCheck = nullptr;
    QCheckBox *m_maskCheck = nullptr;
};
