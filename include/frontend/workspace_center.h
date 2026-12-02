#pragma once

#include <QWidget>
#include "projectgrid.h"

class MainWindow;
class QLabel;
class ArtworkCanvas;
class QLineEdit;
class ProjectOnboardingPanel;

class WorkspaceCenter : public QWidget
{
    Q_OBJECT
public:
    explicit WorkspaceCenter(MainWindow *mainWindow, QWidget *parent = nullptr);

    ArtworkCanvas *canvas() const { return m_canvas; }
    QWidget *projectInfoPanel() const { return m_projectInfoPanel; }
    ProjectOnboardingPanel *onboardingPanel() const { return m_onboardingPanel; }
    QLabel *zoomLabel() const { return m_zoomLabel; }

    void updateProjectInfo(const QString &projectName, const ProjectGrid::State &gridState,
                           bool generatingPyramids = false);

private:
    void createProjectMode();
    void createCanvasAndControls();

    MainWindow *m_mainWindow;
    ArtworkCanvas *m_canvas = nullptr;
    QWidget *m_projectInfoPanel = nullptr;
    ProjectOnboardingPanel *m_onboardingPanel = nullptr;

    QLineEdit *m_projectNameEdit = nullptr;
    QLabel *m_projectFolderLabel = nullptr;
    QLabel *m_projectFormatLabel = nullptr;
    QLabel *m_zoomLabel = nullptr;
};
