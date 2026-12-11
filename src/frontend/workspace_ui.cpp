/*
 * .cpp : le POURQUOI
 * - choix de conception : regrouper la construction des pages facilite la navigation entre les étapes ;
 * - cas limite : les contrôles doivent rester synchronisés avec l'état courant du projet ;
 * - unité ou repère : les pages suivent l'ordre des étapes du workflow frontend ;
 * - raison non évidente : bloquer temporairement certains signaux évite les mises à jour récursives.
 */
/*
 * Header : le QUOI
 * Gère les pages et les contrôles de l'espace de travail.
 * - ce que ça fait : construit les vues de travail et relie les contrôles aux données du projet ;
 * - ce que ça renvoie : aucune valeur directement, les changements sont transmis à l'interface ;
 * - quand ça lève une exception : si la création ou la configuration d'un contrôle échoue.
 */
//  gere les pages et les controles de espace de travail
#include "workspace_ui.h"
#include "artworkcanvas.h"
#include "frontendutils.h"
#include "homepage.h"
#include "logpanel.h"
#include "mainwindow.h"
#include "projectgrid.h"
#include "pipeline_runner.h"
#include "grid_tab.h"
#include "workspace_status_bar.h"
#include "workspace_center.h"
#include "left_toolbar.h"
#include "right_panel.h"
#include "top_toolbars.h"

#include <QAbstractItemView>
#include <QButtonGroup>
#include <QChar>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QString>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QToolButton>
#include <QVBoxLayout>
#include <Qt>

#include <algorithm>

namespace {
constexpr int kSplitterHandleWidth = 3;
constexpr int kLeftToolbarWidth = 42;
constexpr int kCenterWidth = 760;
constexpr int kRightPanelWidth = 280;
constexpr int kBodyHeight = 560;
constexpr int kBottomTabsHeight = 165;
constexpr int RIGHT_PANEL_MAX_WIDTH_DIVISOR = 3;
}

WorkspaceUI::WorkspaceUI(MainWindow *mainWindow, HomePage *homePage,
                         ProjectGrid *projectGrid, PipelineRunnerClass *pipelineRunner)
    : QObject(mainWindow),
      m_mainWindow(mainWindow),
      m_projectGrid(projectGrid),
      m_pipelineRunner(pipelineRunner),
      m_homePage(homePage),
      m_pages(new QStackedWidget(mainWindow))
{
    m_pages->addWidget(m_homePage);
    createWorkspace();
    m_mainWindow->setCentralWidget(m_pages);
}

QWidget *WorkspaceUI::canvas() const
{
    return m_centerArea ? m_centerArea->canvas() : nullptr;
}

QWidget *WorkspaceUI::projectInfoPanel() const
{
    return m_centerArea ? m_centerArea->projectInfoPanel() : nullptr;
}

QLabel *WorkspaceUI::zoomLabel() const
{
    return m_centerArea ? m_centerArea->zoomLabel() : nullptr;
}

QTabWidget *WorkspaceUI::rightTabs() const { return m_rightPanel; }

GridTab *WorkspaceUI::gridtab() const
{
    return m_rightPanel ? m_rightPanel->gridTab() : nullptr;
}

QWidget *WorkspaceUI::gridTabPage() const { return gridtab(); }

QLabel *WorkspaceUI::statusLabel() const
{
    return m_statusBar ? m_statusBar->statusLabel() : nullptr;
}

QLabel *WorkspaceUI::currentStepLabel() const
{
    return m_statusBar ? m_statusBar->currentStepLabel() : nullptr;
}

QProgressBar *WorkspaceUI::progressBar() const
{
    return m_statusBar ? m_statusBar->progressBar() : nullptr;
}

/**
 * Met à jour l'interface utilisateur en fonction de l'état de la grille du projet.
 * @param projectName Le nom du projet.
 * @param gridState L'état de la grille.
 */
void WorkspaceUI::updateFromGridState(const QString &projectName,
                                      const ProjectGrid::State &gridState)
{
    updateProjectInfo(projectName, gridState);

    if (m_centerArea && m_centerArea->canvas()) {
        ArtworkCanvas *canvasView = m_centerArea->canvas();
        canvasView->setImagePaths(gridState.tilePaths);
        canvasView->setGridState(gridState.gridRows, gridState.gridColumns,
            gridState.gridTiles, gridState.selectedGridCell);
    }

    if (m_rightPanel) {
        m_rightPanel->updateGridState(gridState);
        // Le contenu des onglets vient de changer (résumé de la grille, nom de la référence, cases vides) :
        // sans ce recalcul, la largeur restait celle de la construction et rognait jusqu'au prochain
        // redimensionnement de la fenêtre.
        refreshRightPanelWidthBounds();
    }

    // Le titre de la fenêtre principale est géré par MainWindow (avec setWindowModified).
}

void WorkspaceUI::setImageLayers(const QVector<ImageLayer> &layers, const QRectF &bounds)
{
    if (m_rightPanel)
        m_rightPanel->setImageLayers(layers, bounds);
}

/**
 * Met à jour les informations du projet dans l'interface utilisateur.
 * @param projectName Le nom du projet.
 * @param gridState L'état de la grille.
 */
void WorkspaceUI::updateProjectInfo(const QString &projectName, const ProjectGrid::State &gridState)
{
    if (m_centerArea) {
        m_centerArea->updateProjectInfo(projectName, gridState);
    }

    if (m_topToolbars) {
        m_topToolbars->updateTitle(projectName);
    }
}

/**
 * Crée l'espace de travail principal avec les barres d'outils, les onglets et les panneaux.
 */
void WorkspaceUI::createWorkspace()
{
    m_workspace = new QWidget;
    auto *root = new QVBoxLayout(m_workspace);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    m_topToolbars = new TopToolbars(m_mainWindow, m_projectGrid, m_pipelineRunner, m_workspace);
    root->addWidget(m_topToolbars);

    auto *body = new QSplitter(Qt::Horizontal);
    body->setHandleWidth(kSplitterHandleWidth);
    body->setChildrenCollapsible(false);

    m_centerArea = new WorkspaceCenter(m_mainWindow);
    m_leftToolbar = new LeftToolbar;
    m_leftToolbar->setVisible(false);
    connect(m_leftToolbar, &LeftToolbar::toolSelected, this,
            [this](int index, const QString &name) {
        m_mainWindow->updateStatus(tr("Outil actif : %1").arg(name));
        if (m_centerArea && m_centerArea->canvas()) {
            m_centerArea->canvas()->setActiveTool(index);
        }
    });
    m_rightPanel = new RightPanel(m_mainWindow, m_projectGrid, m_centerArea);

    // La barre d'outils défile (molette) quand la hauteur manque, au lieu d'imposer la hauteur de ses 9 boutons à toute
    // la partie haute : sinon le panneau du bas ne peut pas être agrandi au-delà, sur un petit écran.
    auto *leftToolbarArea = new QScrollArea;
    leftToolbarArea->setWidget(m_leftToolbar);
    leftToolbarArea->setWidgetResizable(true);
    leftToolbarArea->setFrameShape(QFrame::NoFrame);
    leftToolbarArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    leftToolbarArea->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    leftToolbarArea->setFixedWidth(kLeftToolbarWidth);

    body->addWidget(leftToolbarArea);
    body->addWidget(m_centerArea);
    body->addWidget(m_rightPanel);

    body->setStretchFactor(0, 0);
    body->setStretchFactor(1, 1);
    body->setStretchFactor(2, 0);
    body->setSizes({kLeftToolbarWidth, kCenterWidth, kRightPanelWidth});

    m_logPanel = new LogPanel(m_mainWindow);
    m_logPanel->setVisible(false);

    auto *contentSplitter = new QSplitter(Qt::Vertical);
    contentSplitter->setHandleWidth(kSplitterHandleWidth);
    contentSplitter->setChildrenCollapsible(false);
    contentSplitter->addWidget(body);
    contentSplitter->addWidget(m_logPanel);

    contentSplitter->setStretchFactor(0, 1);
    contentSplitter->setStretchFactor(1, 0);
    contentSplitter->setSizes({kBodyHeight, kBottomTabsHeight});

    root->addWidget(contentSplitter, 1);

    auto *bottomSeparator = new QFrame(m_workspace);
    bottomSeparator->setFrameShape(QFrame::HLine);
    bottomSeparator->setFrameShadow(QFrame::Plain);
    bottomSeparator->setFixedHeight(3);
    bottomSeparator->setStyleSheet(QStringLiteral("background-color:#202020; border:none;"));
    root->addWidget(bottomSeparator);

    m_statusBar = new WorkspaceStatusBar(m_mainWindow);
    root->addWidget(m_statusBar);

    m_pages->addWidget(m_workspace);

    m_workspace->installEventFilter(this);
    refreshRightPanelWidthBounds();
}

void WorkspaceUI::appendLog(const QString &message, const QString &level)
{
    if (!m_logPanel) return;
    // Transmet le niveau tel quel afin que LogPanel applique la couleur et les filtres adaptés.
    m_logPanel->appendLog(message, level);
}

void WorkspaceUI::setActiveStep(int stepNumber)
{
    if (m_rightPanel) {
        m_rightPanel->setActiveStep(stepNumber);
    }
}

void WorkspaceUI::updateRightPanelMaxWidth()
{
    if (!m_workspace || !m_rightPanel)
        return;
    // Borne le panneau latéral à un tiers de la largeur utile (plafonné par RightPanel::kMaximumPanelWidthPx),
    // sans jamais descendre sous sa largeur minimale sur petit écran.
    const int thirdOfWorkspace = m_workspace->width() / RIGHT_PANEL_MAX_WIDTH_DIVISOR;
    m_rightPanel->setMaximumWidth(FrontendUtils::boundedPanelWidth(
        thirdOfWorkspace, m_rightPanel->minimumWidth(), RightPanel::kMaximumPanelWidthPx));
}

void WorkspaceUI::refreshRightPanelWidthBounds()
{
    if (!m_rightPanel)
        return;
    // Le minimum dépend du contenu des onglets : il ne se recalcule qu'ici, et pas à chaque redimensionnement,
    // où minimumSizeHint() relancerait la mise en page des quatre onglets à chaque pixel glissé.
    m_rightPanel->updateMinimumWidthFromContent();
    updateRightPanelMaxWidth();
}

bool WorkspaceUI::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_workspace && event->type() == QEvent::Resize)
        updateRightPanelMaxWidth();
    return QObject::eventFilter(watched, event);
}
