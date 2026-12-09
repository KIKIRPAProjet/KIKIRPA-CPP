#pragma once

#include "image_layer.h"
#include "projectgrid.h"

#include <QObject>
#include <QString>
#include <QVector>

class QComboBox;
class QEvent;
class QLabel;
class QProgressBar;
class QPushButton;
class QStackedWidget;
class QTabWidget;
class QWidget;
class HomePage;
class MainWindow;
class PipelineRunnerClass;
class ArtworkCanvas;
class LogPanel;
class GridTab;
class WorkspaceStatusBar;
class WorkspaceCenter;
class LeftToolbar;
class RightPanel;
class TopToolbars;

class WorkspaceUI : public QObject
{
    Q_OBJECT

public:
    WorkspaceUI(MainWindow *mainWindow, HomePage *homePage, ProjectGrid *projectGrid,
                PipelineRunnerClass *pipelineRunner);

    void updateFromGridState(const QString &projectName,
                             const ProjectGrid::State &gridState);
    void setImageLayers(const QVector<ImageLayer> &layers, const QRectF &bounds = {});

    HomePage *homePage() const { return m_homePage; }
    QStackedWidget *pages() const { return m_pages; }
    QWidget *workspace() const { return m_workspace; }

    // Les accesseurs ci-dessous déléguent aux sous-composants.
    QWidget *canvas() const;
    QWidget *projectInfoPanel() const;
    QLabel *zoomLabel() const;
    QTabWidget *rightTabs() const;
    LogPanel *logPanel() const { return m_logPanel; }
    RightPanel *rightPanel() const { return m_rightPanel; }
    WorkspaceCenter *centerArea() const { return m_centerArea; }
    TopToolbars *topToolbars() const { return m_topToolbars; }
    LeftToolbar *leftToolbar() const { return m_leftToolbar; }
    WorkspaceStatusBar *workspaceStatusBar() const { return m_statusBar; }
    QWidget *gridTabPage() const;
    GridTab *gridtab() const;
    QLabel *statusLabel() const;
    QLabel *currentStepLabel() const;
    QProgressBar *progressBar() const;

    QPushButton *cancelRunButton() const { return m_cancelRunButton; }
    void setCancelRunButton(QPushButton *button) { m_cancelRunButton = button; }
    // Transmet un message horodaté et son niveau de gravité ("info", "success", "warning", "error") au journal.
    void appendLog(const QString &message, const QString &level = QStringLiteral("info"));
    void setActiveStep(int stepNumber);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void updateProjectInfo(const QString &projectName, const ProjectGrid::State &gridState);
    void createWorkspace();
    // Plafond du panneau droit : dépend de la largeur disponible, donc recalculé à chaque redimensionnement.
    void updateRightPanelMaxWidth();
    // Plancher et plafond : le plancher relit le contenu des onglets, à n'appeler que lorsqu'il a changé.
    void refreshRightPanelWidthBounds();

    MainWindow *m_mainWindow = nullptr;
    ProjectGrid *m_projectGrid = nullptr;
    PipelineRunnerClass *m_pipelineRunner = nullptr;
    HomePage *m_homePage = nullptr;
    QStackedWidget *m_pages = nullptr;
    QWidget *m_workspace = nullptr;
    LogPanel *m_logPanel = nullptr;
    WorkspaceStatusBar *m_statusBar = nullptr;
    WorkspaceCenter *m_centerArea = nullptr;
    LeftToolbar *m_leftToolbar = nullptr;
    RightPanel *m_rightPanel = nullptr;
    TopToolbars *m_topToolbars = nullptr;
    QPushButton *m_cancelRunButton = nullptr;
};
