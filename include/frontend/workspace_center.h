#pragma once

#include <QWidget>
#include "projectgrid.h"

class MainWindow;
class QLabel;
class ArtworkCanvas;
class QLineEdit;
class QComboBox;
class QDoubleSpinBox;

class WorkspaceCenter : public QWidget
{
    Q_OBJECT
public:
    explicit WorkspaceCenter(MainWindow *mainWindow, QWidget *parent = nullptr);

    ArtworkCanvas *canvas() const { return m_canvas; }
    QWidget *projectInfoPanel() const { return m_projectInfoPanel; }
    QLabel *zoomLabel() const { return m_zoomLabel; }

    void updateProjectInfo(const QString &projectName, const ProjectGrid::State &gridState);
    void setProjectNameText(const QString &projectName);

private:
    void createProjectMode();
    void createCanvasAndControls();

    MainWindow *m_mainWindow;
    ArtworkCanvas *m_canvas = nullptr;
    QWidget *m_projectInfoPanel = nullptr;

    QLineEdit *m_projectNameEdit = nullptr;
    QString m_lastSyncedProjectName;
    QLabel *m_projectFolderLabel = nullptr;
    QLabel *m_projectFormatLabel = nullptr;
    QLabel *m_zoomLabel = nullptr;
    QComboBox *m_modalityCombo = nullptr;
    QDoubleSpinBox *m_scaleSpin = nullptr;
};
