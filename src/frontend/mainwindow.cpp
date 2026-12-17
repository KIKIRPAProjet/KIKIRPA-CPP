/*
 * .cpp : le POURQUOI
 * - choix de conception : la fenêtre principale coordonne les composants sans déplacer leur logique dédiée ;
 * - cas limite : les actions doivent rester cohérentes lorsque le projet ou la page active change ;
 * - unité ou repère : les index de page correspondent aux étapes affichées dans le workspace ;
 * - raison non évidente : les connexions Qt maintiennent l'interface synchronisée avec les signaux métier.
 */
/*
 * Header : le QUOI
 * Implémente la fenêtre principale de l'application.
 * - ce que ça fait : assemble les pages, les menus, les contrôles et les actions de l'application ;
 * - ce que ça renvoie : aucune valeur directement, les interactions sont transmises par des signaux ;
 * - quand ça lève une exception : si l'initialisation d'un composant de la fenêtre échoue.
 */
//  implemente la fenetre principale de lapplication

// src/frontend/mainwindow.cpp
#include "mainwindow.h"
#include "assembly_report.h"

#include "artworkcanvas.h"
#include "core/pipeline/pipeline_builder.h"
#include "dialog_helpers.h"
#include "export_cache_utils.h"
#include "frontendutils.h"
#include "homepage.h"
#include "logpanel.h"
#include "menubar_manager.h"
#include "project_serializer.h"
#include "project_setup_model.h"
#include "projectgrid.h"
#include "pipeline_results.h"
#include "pipeline_runner.h"
#include "workspace_ui.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"
#include "alignment_tab.h"
#include "grid_tab.h"
#include "masks_tab.h"
#include "right_panel.h"
#include "top_toolbars.h"
#include "undo_commands.h"
#include "workspace_center.h"
#include "workspace_status_bar.h"

#include <iostream>
#include <nlohmann/json.hpp>

#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QAction>
#include <QCloseEvent>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFrame>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenuBar>
#include <QMessageBox>
#include <QPixmap>
#include <QProgressBar>
#include <QPushButton>
#include <QInputDialog>
#include <QScopeGuard>
#include <QShortcut>
#include <QStackedWidget>
#include <QStatusBar>
#include <QSplitter>
#include <QTimer>
#include <QUndoGroup>
#include <QUndoStack>
#include <QtMath>
#include <QProgressDialog>
#include <QDialog>
#include <QHBoxLayout>
#include <QStyle>
#include <QVBoxLayout>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <wincodec.h>
#include <windows.h>
#include <dwmapi.h>
#endif

namespace {
// Identifiant de fusion de l'historique ; ceux de l'onglet Grille vont de 1001 à 1005 (grid_tab.cpp).
constexpr int kMergeReferenceScale = 1006;

bool samePipelineConfiguration(const nlohmann::json &current, const nlohmann::json &saved)
{
    return PipelineNs::buildPipeline(current).exportConfig()
        == PipelineNs::buildPipeline(saved).exportConfig();
}
using FrontendUtils::kModeExport;
using FrontendUtils::kModeGrid;
using FrontendUtils::kModePair;
using FrontendUtils::kModeSeam;

bool hasVisibleParameterTab(const QTabWidget *tabs)
{
    if (!tabs)
        return false;
    for (int index = 0; index < tabs->count(); ++index) {
        if (tabs->isTabVisible(index))
            return true;
    }
    return false;
}

#ifdef Q_OS_WIN
void applyWindowsDarkTitleBar(QWidget *widget)
{
    // Qt exposes WId as an integer on Windows; DWM requires the original HWND.
    // NOLINTNEXTLINE(performance-no-int-to-ptr) -- Required Qt/Win32 handle conversion.
    auto* hwnd = reinterpret_cast<HWND>(widget->winId());
    if (!hwnd)
        return;
    constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
    constexpr DWORD kDwmwaCaptionColor = 35;
    constexpr DWORD kDwmwaTextColor = 36;
    // Active le mode sombre natif de la barre de titre (Windows 10 2004+ et Windows 11).
    const BOOL useDarkMode = TRUE;
    DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &useDarkMode, sizeof(useDarkMode));
    // Windows 11 uniquement (ignoré sans erreur sous Windows 10) : couleur exacte du QMenuBar (#242424).
    const COLORREF captionColor = RGB(0x24, 0x24, 0x24);
    const COLORREF textColor = RGB(0xDE, 0xDE, 0xDE);
    DwmSetWindowAttribute(hwnd, kDwmwaCaptionColor, &captionColor, sizeof(captionColor));
    DwmSetWindowAttribute(hwnd, kDwmwaTextColor, &textColor, sizeof(textColor));
}
#endif
}

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent)
{
    refreshWindowTitle();
    resize(1228, 780);
    setMinimumSize(920, 600);
    applyStyleSheet();
    #ifdef Q_OS_WIN
        applyWindowsDarkTitleBar(this);
    #endif

    projectGrid = new ProjectGrid(this);
    pipelineRunner = new PipelineRunnerClass(this);
    workspaceUI = new WorkspaceUI(this, new HomePage, projectGrid, pipelineRunner);

    m_undoGroup = new QUndoGroup(this);
    m_projectUndoStack = new QUndoStack(m_undoGroup);
    m_projectUndoStack->setUndoLimit(100);
    m_pickingUndoStack = new QUndoStack(m_undoGroup);
    m_pickingUndoStack->setUndoLimit(100);
    connect(m_projectUndoStack, &QUndoStack::cleanChanged, this, [this](bool) {
        if (switchingProject)
            return;
        refreshProjectModifiedState();
    });
    m_undoAction = m_undoGroup->createUndoAction(this, tr("Annuler"));
    m_undoAction->setShortcut(QKeySequence::Undo);
    m_redoAction = new QAction(tr("Rétablir"), this);
    connect(m_redoAction, &QAction::triggered, this, [this]() {
        if (auto *stack = redoStack())
            stack->redo();
    });
    connect(m_undoGroup, &QUndoGroup::canRedoChanged, this, &MainWindow::updateRedoAction);
    connect(m_undoGroup, &QUndoGroup::redoTextChanged, this, &MainWindow::updateRedoAction);
    connect(m_projectUndoStack, &QUndoStack::indexChanged, this, &MainWindow::updateRedoAction);
    QList<QKeySequence> redoShortcuts = QKeySequence::keyBindings(QKeySequence::Redo);
    const QKeySequence ctrlShiftZ(QStringLiteral("Ctrl+Shift+Z"));
    if (!redoShortcuts.contains(ctrlShiftZ))
        redoShortcuts.append(ctrlShiftZ);
    m_redoAction->setShortcuts(redoShortcuts);
    addAction(m_undoAction);
    addAction(m_redoAction);

    menuBarManager = new MenuBarManager(this);
    menuBarManager->setupMenus(menuBar(), m_undoAction, m_redoAction);
    refreshGrid();
    refreshProjectInfo();
    setupProjectGridConnections();
    setupPipelineConnections();
    setupHomePageConnections();
    setupMenuConnections();
    setupPageConnections();
    setupPairAlignmentConnections();
    setupUndoConnections();
    updateActiveUndoStack();

    if (auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        connect(canvasView, &ArtworkCanvas::pairClicked, this, &MainWindow::selectPair);
        connect(canvasView, &ArtworkCanvas::pairViewModeChanged, this, &MainWindow::refreshCurrentPairSelection);
        connect(canvasView, &ArtworkCanvas::importTilesRequested,
                this, &MainWindow::chooseTilesDirectory);
    }

    auto *nextDubiousShortcut = new QShortcut(QKeySequence(Qt::Key_N), this);
    connect(nextDubiousShortcut, &QShortcut::activated,
            this, &MainWindow::selectNextDubiousPair);
}

void MainWindow::applyStyleSheet()
{
    setStyleSheet(QStringLiteral(
        "QMainWindow,QWidget { background:#303030; color:#d5d5d5; font-size:12px; }"
        "QMenuBar,QMenu { background:#242424; color:#dedede; }"
        "QMenu::item { padding:5px 32px 5px 24px; }"
        "QMenuBar::item:selected,QMenu::item:selected { background:#3d6e9d; }"
        "QToolBar { background:#2c2c2c; border:0; spacing:4px; }"
        "QPushButton,QComboBox,QSpinBox,QDoubleSpinBox,QLineEdit { background:#3b3b3b;"
        " color:#dedede; border:1px solid #4a4a4a; border-radius:3px; padding:5px 8px; }"
        // Flèches des listes et champs numériques unifiées macOS/Windows/Linux (chevrons PNG via resources.qrc).
        "QComboBox,QSpinBox,QDoubleSpinBox { padding-right:24px; }"
        // Désactive le popup natif macOS (QComboBoxPrivateContainer) qui affiche des bandes blanches en thème sombre.
        "QComboBox { combobox-popup:0; }"
        "QComboBox QAbstractItemView { background:#2b2b2b; color:#dedede; border:1px solid #4a4a4a;"
        " selection-background-color:#3d6e9d; selection-color:#ffffff; outline:0; }"
        "QComboBox QAbstractItemView::item { padding:5px 8px; }"
        "QComboBox::drop-down { subcontrol-origin:border; subcontrol-position:top right; width:20px;"
        " margin:1px 1px 1px 0; border-left:1px solid #4a4a4a; border-top-right-radius:2px;"
        " border-bottom-right-radius:2px; background:#343434; }"
        "QComboBox::drop-down:hover { background:#4a4a4a; }"
        "QComboBox::drop-down:disabled { background:#2a2a2a; border-color:#3a3a3a; }"
        "QComboBox::down-arrow { image:url(:/icons/chevron_down.png); width:10px; height:10px; }"
        "QSpinBox::up-button,QDoubleSpinBox::up-button { subcontrol-origin:border; subcontrol-position:top right;"
        " width:20px; margin:1px 1px 0 0; border-left:1px solid #4a4a4a; border-bottom:1px solid #424242;"
        " border-top-right-radius:2px; background:#343434; }"
        "QSpinBox::down-button,QDoubleSpinBox::down-button { subcontrol-origin:border; subcontrol-position:bottom right;"
        " width:20px; margin:0 1px 1px 0; border-left:1px solid #4a4a4a;"
        " border-bottom-right-radius:2px; background:#343434; }"
        "QSpinBox::up-button:hover,QDoubleSpinBox::up-button:hover,"
        "QSpinBox::down-button:hover,QDoubleSpinBox::down-button:hover { background:#4a4a4a; }"
        "QSpinBox::up-button:pressed,QDoubleSpinBox::up-button:pressed,"
        "QSpinBox::down-button:pressed,QDoubleSpinBox::down-button:pressed { background:#397fb8; }"
        "QSpinBox::up-button:disabled,QDoubleSpinBox::up-button:disabled,"
        "QSpinBox::down-button:disabled,QDoubleSpinBox::down-button:disabled { background:#2a2a2a; border-color:#3a3a3a; }"
        "QSpinBox::up-arrow,QDoubleSpinBox::up-arrow { image:url(:/icons/chevron_up.png); width:10px; height:10px; }"
        "QSpinBox::down-arrow,QDoubleSpinBox::down-arrow { image:url(:/icons/chevron_down.png); width:10px; height:10px; }"
        "QToolButton { background:#3b3b3b; color:#dedede; border:1px solid #4a4a4a; border-radius:3px; padding:5px 5px; }"
        "TopToolbars QPushButton { padding:5px 12px; }"
        "QPushButton:hover,QToolButton:hover { background:#4a4a4a; }"
        "QPushButton[primary=\"true\"] { background:#397fb8; border-color:#438bca; color:white; }"
        "QPushButton[primary=\"true\"]:hover { background:#4b91cd; }"
        "QPushButton:checked,QToolButton:checked { background:#2c3a4a; border:1px solid #438bca; color:white; }"
        "QTabWidget::pane { border:1px solid #424242; }"
        "QTabBar::tab { background:#303030; color:#aaa; padding:7px 12px; }"
        "QTabBar::tab:selected { background:#3b3b3b; color:white; border-bottom:2px solid #438bca; }"
        "QTabBar::tab:disabled { background:#262626; color:#666; border-bottom:2px solid #262626; }"
        // Flèches de défilement des onglets (panneau étroit) : sans ces règles, le padding des QToolButton ne laisse
        // plus de place pour dessiner la flèche.
        "QTabBar::scroller { width:40px; }"
        "QTabBar QToolButton { padding:0px; border-radius:0px; }"
        "QTableWidget,QListWidget { background:#303030; alternate-background-color:#363636;"
        " gridline-color:#484848; selection-background-color:#36536d; }"
        "QHeaderView::section { background:#303030; color:#bdbdbd; border:0;"
        " border-bottom:1px solid #505050; padding:5px; }"
        "QProgressBar { background:#242424; border:0; border-radius:4px; height:8px; }"
        "QProgressBar::chunk { background:#43a56c; border-radius:4px; }"
        "QSplitter::handle { background:#202020; }"
        "QSplitter::handle:hover { background:#438bca; }"
        "QLabel[muted=\"true\"] { color:#999; }"
        // Transparence : évite que les labels, cases et curseurs peignent un fond #303030 par-dessus les QGroupBox.
        "QLabel,QCheckBox,QSlider,QWidget[transparent=\"true\"] { background:transparent; }"
        // QTipLabel, la bulle d'aide de Qt, dérive de QLabel : sans cette règle, la transparence ci-dessus
        // efface le fond que QStyle peignait (PE_PanelTipLabel) et laisse le texte sur du vide.
        "QToolTip { background:#242424; color:#dedede; border:1px solid #4a4a4a; padding:4px; }"
        // Cartes de section creusées (#272727) avec marge haute explicite pour éviter que le titre soit rogné sous macOS.
        "QGroupBox { background:#272727; border:1px solid #3f3f3f; border-radius:6px;"
        " margin-top:16px; padding:14px 10px 10px 10px; }"
        "QGroupBox::title { subcontrol-origin:margin; subcontrol-position:top left;"
        " left:10px; padding:0 6px; background:#303030; color:#c8c8c8; font-weight:600; }"
        // Coche PNG embarquée via resources.qrc (Qt est compilé sans le module SVG).
        "QCheckBox { spacing:7px; }"
        "QCheckBox::indicator { width:14px; height:14px; border:1px solid #5c5c5c;"
        " border-radius:3px; background:#2b2b2b; }"
        "QCheckBox::indicator:hover { border-color:#7ea8ce; }"
        "QCheckBox::indicator:checked { background:#397fb8; border:1px solid #438bca;"
        " image:url(:/icons/check.png); }"
        "QCheckBox::indicator:disabled { background:#2b2b2b; border:1px solid #4c4c4c; }"
        "QCheckBox::indicator:checked:disabled { background:#3c5368; border:1px solid #4c647a;"
        " image:url(:/icons/check.png); }"
        // Barres de défilement style VS Code : masquées hors survol quand autoHide="true", fines (4 px) au survol,
        // épaissies (8 px) et éclaircies au survol/clic de la poignée, sans saut de mise en page.
        "QWidget#qt_scrollarea_vcontainer,QWidget#qt_scrollarea_hcontainer,"
        "QAbstractScrollArea::corner { background:transparent; }"
        "QScrollBar:vertical { background:transparent; width:12px; margin:0; border:none; }"
        "QScrollBar:horizontal { background:transparent; height:12px; margin:0; border:none; }"
        "QScrollBar::add-line,QScrollBar::sub-line { width:0; height:0; border:none; background:none; }"
        "QScrollBar::add-page,QScrollBar::sub-page { background:none; }"
        "QScrollBar::handle:vertical { background:#585858; min-height:28px; margin:2px 4px; border-radius:2px; }"
        "QScrollBar::handle:horizontal { background:#585858; min-width:28px; margin:4px 2px; border-radius:2px; }"
        "QScrollBar[autoHide=\"true\"]::handle:vertical,"
        "QScrollBar[autoHide=\"true\"]::handle:horizontal { background:transparent; }"
        "QScrollBar[autoHide=\"true\"][hostHovered=\"true\"]::handle:vertical,"
        "QScrollBar[autoHide=\"true\"][hostHovered=\"true\"]::handle:horizontal { background:#585858; }"
        "QScrollBar::handle:vertical:hover,QScrollBar[autoHide=\"true\"]::handle:vertical:hover,"
        "QScrollBar[autoHide=\"true\"][hostHovered=\"true\"]::handle:vertical:hover {"
        " background:#787878; margin:2px 2px; border-radius:4px; }"
        "QScrollBar::handle:horizontal:hover,QScrollBar[autoHide=\"true\"]::handle:horizontal:hover,"
        "QScrollBar[autoHide=\"true\"][hostHovered=\"true\"]::handle:horizontal:hover {"
        " background:#787878; margin:2px 2px; border-radius:4px; }"
        "QScrollBar::handle:vertical:pressed,QScrollBar[autoHide=\"true\"]::handle:vertical:pressed,"
        "QScrollBar[autoHide=\"true\"][hostHovered=\"true\"]::handle:vertical:pressed {"
        " background:#909090; margin:2px 2px; border-radius:4px; }"
        "QScrollBar::handle:horizontal:pressed,QScrollBar[autoHide=\"true\"]::handle:horizontal:pressed,"
        "QScrollBar[autoHide=\"true\"][hostHovered=\"true\"]::handle:horizontal:pressed {"
        " background:#909090; margin:2px 2px; border-radius:4px; }"
        // Un élément désactivé doit rester lisible sur #272727 et #303030 tout en restant distinct de l'état actif.
        "QWidget:disabled { color:#868686; }"
        "QGroupBox::title:disabled { color:#7a7a7a; }"
        "QPushButton:disabled,QToolButton:disabled,QComboBox:disabled,QSpinBox:disabled,"
        "QDoubleSpinBox:disabled,QLineEdit:disabled { background:#2c2c2c; border-color:#3a3a3a; color:#7a7a7a; }"
        "QComboBox QAbstractItemView::item:disabled { color:#868686; }"));
}

void MainWindow::setupProjectGridConnections()
{
    connect(projectGrid, &ProjectGrid::pyramidGenerationChanged, this, [this]() {
        if (auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas()))
            canvas->setPyramidLoading(projectGrid->isGeneratingPyramids());
    });
    connect(projectGrid, &ProjectGrid::gridUpdated, this, [this]() {
        if (!switchingProject)
            markProjectModified();
        refreshProjectInfo();
    });
    connect(projectGrid, &ProjectGrid::selectionUpdated, this, [this]() {
        refreshProjectInfo();
    });
    connect(projectGrid, &ProjectGrid::pyramidCacheUpdated, this, [this]() {
        if (auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas()))
            canvas->refreshPyramidCache();
        refreshProjectInfo();
    });
    connect(projectGrid, &ProjectGrid::gridChanged, this, [this]() {
        if (!switchingProject && !m_restoringUndoState) {
            invalidatePipelineResults();
            if (!pendingResumeScriptJson.isEmpty() || savedLoad.resume) {
                pendingResumeScriptJson.clear();
                savedLoad.resume = false;
                updateStatus(tr("La grille a changé : la reprise sauvegardée est annulée. "
                                "Vous pouvez lancer un nouveau calcul."));
            }
        }
    });
    connect(projectGrid, &ProjectGrid::pipelineChoicesChanged, this, [this]() {
        // Un choix modifié (point ajouté, méthode changée) ne périme pas les résultats : la mosaïque, les coutures et
        // l'export restent disponibles, à recalculer. Pendant un calcul, le TIFF qu'il produit est gardé de même, et
        // sa fin compare ses choix aux choix actuels (runSucceeded). Seul un changement de grille les invalide.
        // Revenir aux choix de l'image affichée ne laisse rien à recalculer (#289).
        resultsNeedRecalculation = !finalMosaicMatchesChoices();
        // Une reprise après pause doit repartir des choix actuels, pas de la reprise validée.
        continuingFromValidatedCheckpoint = false;
        if (hasFinalMosaic && !pipelineRunner->isRunning())
            updateStatus(resultsNeedRecalculation
                ? tr("Choix modifié : l'image affichée ne le prend pas encore en compte. "
                     "Relancez le calcul pour l'appliquer.")
                : tr("Les choix sont de nouveau ceux de l'image affichée : rien à recalculer."));
        pendingResumeScriptJson.clear();
        savedLoad.resume = false;
        refreshManualCorrectionState();
    });
    connect(projectGrid, &ProjectGrid::gridValidated,
            this, [this](bool) {
                refreshProjectInfo();
            });
    connect(projectGrid, &ProjectGrid::referenceImageLoaded,
            this, [this]() {
                if (!switchingProject)
                    markProjectModified();
                refreshProjectInfo(true);
            });
    connect(projectGrid, &ProjectGrid::messageRequested,
            this, &MainWindow::showGridMessage);
    connect(projectGrid, &ProjectGrid::statusRequested,
            this, &MainWindow::updateStatus);
    connect(projectGrid, &ProjectGrid::pyramidProgressChanged,
        this, [this](const QString& message, int percentage) {
            // Le pipeline garde la priorité sur la barre commune.
            if (m_exportInProgress || pipelineRunner->isRunning())
                return;

            updateProgress(message, percentage);
        });
    connect(projectGrid, &ProjectGrid::logRequested,
            workspaceUI, &WorkspaceUI::appendLog);
    connect(projectGrid, &ProjectGrid::tilesImported,
            this, &MainWindow::handleTilesImported);
    connect(projectGrid, &ProjectGrid::referenceImageImportRequested, this, [this]() {
        if (chooseReferenceImage())
            projectGrid->compareReferenceImage();
    });
    connect(projectGrid, &ProjectGrid::comparisonReady,
            this, &MainWindow::showReferenceComparison);
    connect(projectGrid, &ProjectGrid::gridValidationCompleted,
            this, &MainWindow::handleGridValidation);
}

void MainWindow::tryStartDeferredRun()
{
    if (!m_exportInProgress && !projectGrid->isGeneratingPyramids())
        pipelineRunner->startDeferredRun();
}

void MainWindow::setExportInProgress(bool inProgress)
{
    m_exportInProgress = inProgress;
    if (!inProgress)
        tryStartDeferredRun();
}

void MainWindow::setupPipelineConnections()
{
    setupSavedResultsConnections();
    connect(pipelineRunner, &PipelineRunnerClass::runDispatched, this, [this]() {
        // Un nouveau calcul peut remplacer les paires et écraser le TIFF au même chemin ;
        // une simple reprise après pause conserve l'historique d'annulation.
        if (!pipelineRunner->isResumingFromPause()) {
            if ((m_projectUndoStack && !m_projectUndoStack->isClean()) || m_activePickingModified)
                m_nonUndoableModified = true;
            clearUndoHistory();
            refreshProjectModifiedState();
        }
        if (!pipelineResultsStale) {
            // Le projet doit conserver le script qui réécrit les checkpoints du cache, même si le calcul est interrompu.
            resultsConfiguration = {runScript, runPipelineChoices};
            validResultStepCount = 0;
        }
        refreshManualCorrectionState();
    });
    connect(pipelineRunner, &PipelineRunnerClass::runScheduled, this, [this]() {
        pipelineResultsStale = false;
        updateActiveUndoStack();
        if (projectGrid->isGeneratingPyramids() || m_exportInProgress)
            pipelineRunner->deferScheduledRun();
        projectGrid->cancelBackgroundPyramidGeneration();
    });
    connect(projectGrid, &ProjectGrid::pyramidGenerationChanged, this, &MainWindow::tryStartDeferredRun);
    connect(pipelineRunner, &PipelineRunnerClass::runStarted,
            this, [this]() {
                if (workspaceUI->rightPanel() && workspaceUI->rightPanel()->alignmentTab())
                    workspaceUI->rightPanel()->alignmentTab()->cancelPointPickingUi();
                refreshManualCorrectionState();
                updateActiveUndoStack();
            });
    connect(pipelineRunner, &PipelineRunnerClass::mosaicFileReady,
        this, [this](const QString& imagePath) {
            if (pipelineResultsStale)
                return;
            if (mosaicFilePath != imagePath)
                m_exportedMosaicAssemblyId.clear();
            mosaicFilePath = imagePath;
            const QString displayPath = (!exportedMosaicFilePath.isEmpty() && QFileInfo::exists(exportedMosaicFilePath))
                ? exportedMosaicFilePath
                : imagePath;
            if (auto *canvas = dynamic_cast<ArtworkCanvas*>(workspaceUI->canvas())) {
                canvas->setMosaicFilePath(displayPath);
            }
        });
    connect(pipelineRunner, &PipelineRunnerClass::exportedMosaicFileReady,
        this, [this](const QString& imagePath) {
            if (pipelineResultsStale)
                return;
            exportedMosaicFilePath = imagePath;
            m_exportedMosaicAssemblyId.clear();
            if (!imagePath.isEmpty() && QFileInfo::exists(imagePath)) {
                if (!mosaicFilePath.isEmpty()) {
                    const std::string configJson =
                        resultsConfiguration.script.is_object() ? resultsConfiguration.script.dump() : std::string();
                    m_exportedMosaicAssemblyId = QString::fromStdString(FrontendUtils::computeAssemblyCacheId(
                        IONs::pathFromUtf8(mosaicFilePath.toStdString()), configJson));
                }
                if (auto *canvas = dynamic_cast<ArtworkCanvas*>(workspaceUI->canvas())) {
                    canvas->setMosaicFilePath(imagePath);
                }
            }
        });

    // Le worker ne démarre qu'après la fin des préparations de pyramides, même si la reprise saute l'import.
    connect(pipelineRunner, &PipelineRunnerClass::runStarted, this, [this]() {
        mosaicFilePath.clear();
        exportedMosaicFilePath.clear();
        m_exportedMosaicAssemblyId.clear();
        m_assemblyReportJson.clear();
        markProjectModified();
        hasFinalMosaic = false;
        refreshResultNavigation();
        if (auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas()))
            canvas->setMosaicFilePath(QString());
        workspaceUI->setImageLayers({});
        updateProgress(tr("Démarrage du calcul…"), 0);
        setLogVisible(true);
        });
    connect(pipelineRunner, &PipelineRunnerClass::progressAdvanced, this, [this](int percentage) {
        // Seul un calcul pilote la barre commune. Le chargement des résultats enregistrés ne change pas le libellé :
        // son pourcentage écraserait celui de la préparation des pyramides affichée à côté (ex. « prêts » à 0 %).
        if (!m_exportInProgress && pipelineRunner->isRunning())
            workspaceUI->progressBar()->setValue(percentage);
    });
    connect(pipelineRunner, &PipelineRunnerClass::stepChanged,
        this, [this](int stepNumber, const QString& stepName) {
            if (!m_exportInProgress)
                workspaceUI->currentStepLabel()->setText(stepName);

            workspaceUI->setActiveStep(stepNumber);
        });
    connect(pipelineRunner, &PipelineRunnerClass::statusChanged,
            this, &MainWindow::updateStatus);
    connect(pipelineRunner, &PipelineRunnerClass::runSucceeded, this, [this]() {
        if (pipelineResultsStale)
            return;
        // Le calcul a appliqué les choix de son script, que l'opérateur a pu modifier depuis (pendant le calcul ou
        // pendant une pause dont la reprise a gardé ce script).
        const FrontendNs::PipelineChoices &choices = runPipelineChoices;
        const auto steps = FrontendUtils::pipelineSteps(choices);
        const auto correctionStep = std::find_if(steps.cbegin(), steps.cend(), [&choices](const auto &step) {
            return step.technicalName == (choices.manualCorrections.empty() ? "absolute-pos" : "manual-matches");
        });
        if (correctionStep != steps.cend() && pipelineRunner->firstStep() <= correctionStep - steps.cbegin() + 1)
            appliedManualCorrections = choices.manualCorrections;
        // Un calcul relancé après manual-matches garde les corrections appliquées avant lui.
        resultsConfiguration.choices.manualCorrections = appliedManualCorrections;
        validResultStepCount = static_cast<int>(steps.size());
        // Des choix ajoutés puis retirés pendant le calcul reviennent à ceux du script : rien à recalculer.
        if (hasFinalMosaic)
            resultsNeedRecalculation = !(resultsConfiguration.choices == projectGrid->state().pipelineChoices);
        refreshManualCorrectionState();
    });
    connect(pipelineRunner, &PipelineRunnerClass::runFinished,
            this, [this]() {
                allowMissingOverlapsForNextRun = false;
                updateActiveUndoStack();
            });
    connect(pipelineRunner, &PipelineRunnerClass::runCancelled,
            this, [this]() {
                allowMissingOverlapsForNextRun = false;
                pendingResumeScriptJson.clear();
                continuingFromValidatedCheckpoint = false;
                updateActiveUndoStack();
            });
    // Un calcul échoué ou arrêté a effacé l'image finale sans la remplacer : il reste à refaire, même si les choix
    // n'ont pas changé depuis.
    const auto requireCalculationWithoutMosaic = [this]() {
        if (hasFinalMosaic)
            return;
        resultsNeedRecalculation = true;
        refreshManualCorrectionState();
    };
    connect(pipelineRunner, &PipelineRunnerClass::runFinished, this, requireCalculationWithoutMosaic);
    connect(pipelineRunner, &PipelineRunnerClass::runCancelled, this, requireCalculationWithoutMosaic);
    connect(pipelineRunner, &PipelineRunnerClass::runFailed,
            this, &MainWindow::showPipelineError);
    // Émis aussi à la fin, à l'arrêt et au chargement des résultats enregistrés : le bouton de relance suit l'état.
    connect(pipelineRunner, &PipelineRunnerClass::pausedStateChanged, this, [this](bool) {
        updateActiveUndoStack();
        refreshManualCorrectionState();
    });
    connect(pipelineRunner, &PipelineRunnerClass::logMessageWithSeverity,
            workspaceUI, &WorkspaceUI::appendLog);
    connect(pipelineRunner, &PipelineRunnerClass::intermediatePreviewReady,
            this, [this](const QImage &image) {
                if (pipelineResultsStale || image.isNull())
                    return;
                if (auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
                    canvas->setMosaicPreview(image);
                }
            });
    connect(pipelineRunner, &PipelineRunnerClass::imageLayersReady,
            this, [this](const QVector<ImageLayer> &layers, const QRectF &bounds) {
        if (!pipelineResultsStale || layers.isEmpty())
            workspaceUI->setImageLayers(layers, bounds);
    });
    connect(pipelineRunner, &PipelineRunnerClass::resultsReady,
            this, &MainWindow::applyPipelineResults);
    connect(pipelineRunner, &PipelineRunnerClass::mosaicReady,
            this, [this](const QImage &image) {
                if (pipelineResultsStale || image.isNull())
                    return;
                if (auto *top = workspaceUI->topToolbars())
                    top->setExportVisible(!mosaicFilePath.isEmpty());
                if (auto *canvas = dynamic_cast<ArtworkCanvas*>(workspaceUI->canvas())) {
                    canvas->setMosaicPreview(image);
                    hasFinalMosaic = !image.isNull();
                    refreshResultNavigation();
                    setMode(kModeExport); // Image finale : forcera l'affichage de l'image
                    updateStatus(tr("Mosaïque finale générée."));
                    // L'export est accessible via le bouton "Exporter…" dans la barre supérieure.
                }
    });
}

void MainWindow::setupSavedResultsConnections()
{
    connect(pipelineRunner, &PipelineRunnerClass::savedPreviewReady, this, [this](const QImage &image) {
        if (!pipelineResultsStale)
            static_cast<ArtworkCanvas *>(workspaceUI->canvas())->setMosaicPreview(image);
    });
    connect(pipelineRunner, &PipelineRunnerClass::savedResultsLoaded, this,
            [this](bool success, bool complete, const QString &error, int restoredSteps) {
        const SavedResultsLoad load = savedLoad;
        savedLoad = {};
        updateActiveUndoStack();
        // resultsConfiguration a été fixé au lancement de la lecture (applyLoadedProject) : une grille changée
        // entre-temps l'a vidé, et il ne doit pas être rétabli (pipelineResultsStale).
        if (pipelineResultsStale) {
            refreshManualCorrectionState();
            return;
        }
        validResultStepCount = success ? restoredSteps : 0;
        const auto *canvas = static_cast<ArtworkCanvas *>(workspaceUI->canvas());
        hasFinalMosaic = success && !mosaicFilePath.isEmpty() && !canvas->mosaicPreview().isNull();
        if (hasFinalMosaic && FrontendNs::matchAssemblyReport(m_assemblyReportJson, mosaicFilePath, load.scriptJson) ==
                                  FrontendNs::AssemblyReportMatch::Mismatch)
            m_assemblyReportJson.clear();
        if (success && load.resultsConfiguration.script.is_object()) {
            appliedManualCorrections = load.resultsConfiguration.choices.manualCorrections;
            resultsNeedRecalculation =
                !(load.resultsConfiguration.choices == projectGrid->state().pipelineChoices);
        }
        refreshManualCorrectionState();
        auto *top = workspaceUI->topToolbars();
        if (top)
            top->setExportVisible(hasFinalMosaic);
        refreshResultNavigation();
        // setMode afficherait l'espace de travail : pas si l'utilisateur est revenu à l'accueil.
        if (load.mode >= 0 && workspaceUI->pages()->currentWidget() == workspaceUI->workspace()) {
            switchingProject = true;
            setMode(top && top->isModeEnabled(load.mode) ? load.mode : 0);
            switchingProject = false;
        }
        if (!success)
            updateStatus(tr("Chargement des résultats impossible : %1").arg(error));
        else if (complete)
            updateStatus(tr("Projet terminé : résultats chargés sans recalcul."));
        else if (restoredSteps == 0)
            updateStatus(tr("Aucun résultat enregistré : validez la grille puis lancez le calcul."));
        else
            updateStatus(tr("Résultats disponibles chargés. Le calcul peut être repris."));
        if (isClosing)
            return;
        if (success && load.resume && resultsNeedRecalculation) {
            startPipeline(1, true);
            return;
        }
        if (!success || complete)
            return;
        // Une sortie illisible arrête la lecture avant ce qu'annonçaient les manifestes : les steps suivants seront
        // recalculés, la grille doit donc être validée. La reprise passe par le contrôle de grille de #287.
        const bool damaged = restoredSteps < load.expectedSteps;
        if (load.resume) {
            resumeLoadedProject(load.scriptJson, load.resumeValidated && !damaged);
        } else if (damaged && !resultsNeedRecalculation) {
            pendingResumeScriptJson = load.scriptJson;
            updateStatus(tr("Des résultats enregistrés sont illisibles : lancez le calcul ou validez la grille pour reprendre."));
        }
    });
}

void MainWindow::setupHomePageConnections()
{
    connect(workspaceUI->homePage(), &HomePage::projectCreationRequested,
            this, &MainWindow::initializeNewProject);
    connect(workspaceUI->homePage(), &HomePage::projectLoaded,
            this, &MainWindow::applyLoadedProject);
    connect(workspaceUI->homePage(), &HomePage::currentProjectRequested,
            this, &MainWindow::openCurrentProjectFromHome);
    connect(workspaceUI->homePage(), &HomePage::recentProjectDeletionRequested,
            this, &MainWindow::deleteRecentProject);
    // Tout retour à l'espace de travail reprend le projet (carte « Projet courant », fin d'un calcul…) :
    // la réponse « Ne pas enregistrer » donnée depuis l'accueil ne vaut plus.
    connect(workspaceUI->pages(), &QStackedWidget::currentChanged, this, [this]() {
        if (workspaceUI->pages()->currentWidget() != workspaceUI->homePage())
            unsavedChangesDiscarded = false;
    });
}

void MainWindow::setParametersVisible(bool visible)
{
    sideBarVisible = visible;
    refreshRightPanelVisibility();
}

void MainWindow::setupMenuConnections()
{
    connect(menuBarManager, &MenuBarManager::newProjectRequested,
            workspaceUI->homePage(), &HomePage::createProject);
    connect(menuBarManager, &MenuBarManager::openProjectRequested,
            workspaceUI->homePage(), &HomePage::openProject);
    connect(menuBarManager, &MenuBarManager::importTilesRequested,
            this, &MainWindow::chooseTilesDirectory);
    connect(menuBarManager, &MenuBarManager::saveProjectRequested,
            this, &MainWindow::saveProject);
    connect(menuBarManager, &MenuBarManager::exportRequested,
            this, &MainWindow::showExportDialog);
    connect(menuBarManager, &MenuBarManager::homeRequested, this, [this]() {
        if (workspaceUI->pages()->currentWidget() == workspaceUI->homePage())
            return;

        if (!confirmDiscardUnsavedChanges())
            return;

        auto goHome = [this]() {
            // Le projet reste ouvert derrière l'accueil : s'il n'a pas été enregistré, il est encore modifié.
            unsavedChangesDiscarded = projectModified;
            workspaceUI->pages()->setCurrentIndex(0);
        };

        // Un moteur occupé laissé derrière soi bloque la création et l'ouverture d'un projet, et leur refus
        // passe par la barre d'état, masquée sur l'accueil : le clic restait sans effet visible (#387).
        // Deux états l'occupent : un calcul, qu'on met en pause, et une lecture des résultats enregistrés,
        // qu'on laisse finir puisqu'elle ne s'interrompt pas.
        if (!pipelineRunner || !pipelineRunner->isBusy()) {
            goHome();
            return;
        }

        if (pipelineRunner->isRunning()) {
            const QMessageBox::StandardButton reply = QMessageBox::question(
                this,
                tr("Calcul en cours"),
                tr("Un calcul du pipeline est en cours d'exécution.\n"
                   "Voulez-vous le mettre en pause après l'étape en cours et revenir à l'accueil ?"),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No);

            if (reply != QMessageBox::Yes)
                return;

            // La question a sa propre boucle d'événements : le calcul a pu s'y terminer.
            if (!pipelineRunner->isBusy()) {
                goHome();
                return;
            }

            pipelineRunner->pauseRun();
            runWhenPipelineIdle(tr("Mise en pause du pipeline après l'étape en cours…\n"
                                   "Veuillez patienter."),
                                goHome);
            return;
        }

        // Lecture des résultats enregistrés : rien à mettre en pause, seulement à attendre.
        runWhenPipelineIdle(tr("Chargement des résultats enregistrés…\nVeuillez patienter."), goHome);
    });
    // Quitter passe par closeEvent, comme la croix de la fenêtre : demande d'enregistrement et arrêt propre du
    // pipeline. QApplication::quit sortirait sans aucune de ces protections.
    connect(menuBarManager, &MenuBarManager::quitRequested, this, &QWidget::close);
    connect(menuBarManager, &MenuBarManager::toggleSideBar, this, [this]() {
        setParametersVisible(!sideBarVisible);
    });
    connect(menuBarManager, &MenuBarManager::zoomInRequested, this, [this]() {
        auto *canvas = static_cast<ArtworkCanvas *>(workspaceUI->canvas());
        canvas->setZoom(FrontendUtils::nextZoomIn(canvas->zoom()));
    });
    connect(menuBarManager, &MenuBarManager::zoomOutRequested, this, [this]() {
        auto *canvas = static_cast<ArtworkCanvas *>(workspaceUI->canvas());
        canvas->setZoom(FrontendUtils::nextZoomOut(canvas->zoom()));
    });
    connect(menuBarManager, &MenuBarManager::fitToWindowRequested, this, [this]() {
        if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
            canvasView->fitToWindow();
        }
    });

    connect(menuBarManager, &MenuBarManager::runRequested,
            this, &MainWindow::requestRun);
    connect(menuBarManager, &MenuBarManager::toggleLog, this, &MainWindow::setLogVisible);
    connect(workspaceUI->logPanel(), &LogPanel::minimizeRequested, this,
            [this]() { setLogVisible(false); });
    if (WorkspaceStatusBar *bar = workspaceUI->workspaceStatusBar()) {
        connect(bar, &WorkspaceStatusBar::openLogRequested, this,
                [this]() { setLogVisible(true); });
    }
    connect(menuBarManager, &MenuBarManager::aboutRequested, this, [this]() {
        QMessageBox::about(this, tr("À propos"),
            tr("Polyptik, version 1.0.0\n\n"
               "Assemblage de photographies d'œuvres d'art en une image haute résolution.\n\n"
               "Réalisé pour l'Institut royal du Patrimoine artistique (KIK-IRPA) "
               "par des étudiants de l'Université de Mons "
               "(Faculté Polytechnique et Faculté des Sciences)."));
    });
    connect(menuBarManager, &MenuBarManager::creditsRequested, this, [this]() {
        DialogHelpers::showCreditsDialog(this);
    });
    connect(menuBarManager, &MenuBarManager::userGuideRequested, this, [this]() {
        DialogHelpers::showUserGuideDialog(this);
    });
}

void MainWindow::setupPageConnections()
{
    connect(workspaceUI->pages(), &QStackedWidget::currentChanged, this, [this](int index) {
        menuBar()->setVisible(index != 0);
        statusBar()->setVisible(index != 0);
        updateActiveUndoStack();
    });
    menuBar()->setVisible(false);
    statusBar()->setVisible(false);
}

void MainWindow::setupPairAlignmentConnections()
{
    // Aucune paire tant qu'aucun calcul n'a été fait : elles arrivent avec PipelineRunnerClass::resultsReady.
    m_pairs.clear();
    m_currentPairIndex = 0;

    if (RightPanel *right = workspaceUI->rightPanel()) {
        if (AlignmentTab *alignTab = right->alignmentTab()) {
            connect(alignTab, &AlignmentTab::pairSelectionRequested,
                    this, &MainWindow::selectPair);
            connect(alignTab, &AlignmentTab::nextDubiousRequested,
                    this, &MainWindow::selectNextDubiousPair);
            connect(alignTab, &AlignmentTab::pairValidated,
                    this, &MainWindow::validatePair);
            connect(alignTab, &AlignmentTab::manualOffsetApplied,
                    this, &MainWindow::applyManualPairOffset);
            connect(alignTab, &AlignmentTab::manualPointsUpdated,
                    this, &MainWindow::updateManualPairPoints);
            connect(alignTab, &AlignmentTab::manualPointsCleared,
                    this, &MainWindow::clearManualPairPoints);
            connect(alignTab, &AlignmentTab::manualPairEditReverted,
                    this, &MainWindow::revertManualPairEdit);
            connect(alignTab, &AlignmentTab::relaunchWithCorrectionsRequested,
                    this, &MainWindow::relaunchFromManualCorrections);
        }
    }

    refreshPairViews();
}

//permet la sélection d'une nouvelles paires et la mise à jour des affichages
void MainWindow::selectPair(int pairIndex)
{
    if (m_pairs.isEmpty())
        return;
    m_currentPairIndex = qBound(0, pairIndex, m_pairs.size() - 1);
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas()))
        canvasView->setPairIsolated(true);
    refreshCurrentPairSelection();

    if (currentMode == kModePair && workspaceUI->rightPanel()) {
        workspaceUI->rightPanel()->showPairTab();
    }

    const auto &pair = m_pairs.at(m_currentPairIndex);
    updateStatus(tr("Paire sélectionnée : %1 (%2)").arg(pair.pairLabel(), FrontendNs::describePairForOperator(pair).state));
}

//
void MainWindow::selectNextDubiousPair()
{
    if (!workspaceUI || !workspaceUI->pages() || workspaceUI->pages()->currentIndex() == 0)
        return;
    if (m_pairs.isEmpty())
        return;
    if (currentMode != kModePair)
        setMode(kModePair);
    for (int offset = 1; offset <= m_pairs.size(); ++offset) {
        const int idx = (m_currentPairIndex + offset) % m_pairs.size();
        const auto &pair = m_pairs.at(idx);
        if (pair.status == FrontendUtils::PairStatus::Failed
            || pair.status == FrontendUtils::PairStatus::Dubious
            || (pair.totalMatches == 0 && pair.status != FrontendUtils::PairStatus::Validated)) {
            selectPair(idx);
            return;
        }
    }
    updateStatus(tr("Aucune paire à vérifier."));
}

//une fois une paire validée, mise à jour du status
void MainWindow::validatePair(int pairIndex)
{
    if (pipelineRunner->isBusy()) {
        updateStatus(tr("Attendez la fin du calcul ou du chargement avant de valider une paire."));
        return;
    }
    if (pairIndex < 0 || pairIndex >= m_pairs.size())
        return;
    const FrontendUtils::PairAlignmentInfo beforePair = m_pairs.at(pairIndex);
    auto &pair = m_pairs[pairIndex];
    pair.status = FrontendUtils::PairStatus::Validated;
    pair.intervention = tr("validée par l'opérateur");
    const FrontendUtils::PairAlignmentInfo afterPair = pair;
    refreshPairViews();
    updateStatus(tr("Paire %1 validée par l'opérateur ; les étapes suivantes sont à refaire.")
                     .arg(pair.pairLabel()));

    if (!m_restoringUndoState && m_projectUndoStack) {
        const QString label = tr("Valider la paire %1").arg(afterPair.pairLabel());
        m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
            label,
            [this, pairIndex, beforePair, label]() {
                if (pairIndex >= 0 && pairIndex < m_pairs.size()
                    && m_pairs.at(pairIndex).tileIndexA == beforePair.tileIndexA
                    && m_pairs.at(pairIndex).tileIndexB == beforePair.tileIndexB) {
                    m_restoringUndoState = true;
                    const auto restoreGuard = qScopeGuard([this]() { m_restoringUndoState = false; });
                    m_pairs[pairIndex] = beforePair;
                    m_currentPairIndex = pairIndex;
                    refreshPairViews();
                    updateStatus(tr("Annulé : %1").arg(label));
                }
            },
            [this, pairIndex, afterPair, label]() {
                if (pairIndex >= 0 && pairIndex < m_pairs.size()
                    && m_pairs.at(pairIndex).tileIndexA == afterPair.tileIndexA
                    && m_pairs.at(pairIndex).tileIndexB == afterPair.tileIndexB) {
                    m_restoringUndoState = true;
                    const auto restoreGuard = qScopeGuard([this]() { m_restoringUndoState = false; });
                    m_pairs[pairIndex] = afterPair;
                    m_currentPairIndex = pairIndex;
                    refreshPairViews();
                    updateStatus(tr("Rétabli : %1").arg(label));
                }
            }));
    }
}

namespace {

FrontendNs::ManualCorrection manualCorrectionFromPoints(int tileIdA, int tileIdB,
                                                        const QVector<QPointF> &pointsInA,
                                                        const QVector<QPointF> &pointsInB)
{
    FrontendNs::ManualCorrection correction;
    correction.tileIdA = tileIdA;
    correction.tileIdB = tileIdB;
    const int count = static_cast<int>(qMin(pointsInA.size(), pointsInB.size()));
    correction.pointsInA.reserve(static_cast<std::size_t>(count));
    correction.pointsInB.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        const QPointF &ptA = pointsInA.at(i);
        const QPointF &ptB = pointsInB.at(i);
        correction.pointsInA.push_back({ptA.x(), ptA.y()});
        correction.pointsInB.push_back({ptB.x(), ptB.y()});
    }
    return correction;
}

std::vector<FrontendNs::ManualCorrection> restorePairCorrection(
    std::vector<FrontendNs::ManualCorrection> current,
    const std::vector<FrontendNs::ManualCorrection> &saved,
    const FrontendUtils::PairAlignmentInfo &pair)
{
    const auto matchesPair = [&pair](const FrontendNs::ManualCorrection &entry) {
        return (entry.tileIdA == pair.tileIndexA && entry.tileIdB == pair.tileIndexB)
            || (entry.tileIdA == pair.tileIndexB && entry.tileIdB == pair.tileIndexA);
    };
    const auto savedEntry = std::find_if(saved.cbegin(), saved.cend(), matchesPair);
    if (savedEntry == saved.cend())
        return FrontendNs::withoutCorrection(std::move(current), pair.tileIndexA, pair.tileIndexB);

    const auto currentEntry = std::find_if(current.cbegin(), current.cend(), matchesPair);
    if (currentEntry != current.cend() && *currentEntry == *savedEntry)
        return current;
    return FrontendNs::withCorrection(std::move(current), *savedEntry);
}

double medianValue(std::vector<double> values)
{
    const std::size_t mid = values.size() / 2;
    std::sort(values.begin(), values.end());
    return (values.size() % 2 == 1) ? values[mid] : (values[mid - 1] + values[mid]) / 2.0;
}

std::pair<int, int> pairIssueCounts(const QVector<FrontendUtils::PairAlignmentInfo> &pairs)
{
    int dubiousCount = 0;
    int failedCount = 0;
    for (const auto &p : pairs) {
        if (p.status == FrontendUtils::PairStatus::Failed
            || (p.totalMatches == 0 && p.status != FrontendUtils::PairStatus::Validated)) {
            ++failedCount;
        } else if (p.status == FrontendUtils::PairStatus::Dubious) {
            ++dubiousCount;
        }
    }
    return {dubiousCount, failedCount};
}

bool stepAllowsMissingOverlaps(const nlohmann::json &step)
{
    if (!step.contains("parameters") || !step["parameters"].is_array())
        return false;
    for (const auto &param : step["parameters"]) {
        if (param.value("name", std::string{}) == "allowMissingOverlaps" &&
            param.contains("value") && param["value"].is_boolean()) {
            return param["value"].get<bool>();
        }
    }
    return false;
}

bool scriptAllowsMissingOverlaps(const nlohmann::json &script)
{
    if (!script.is_object() || !script.contains("pipeline") || !script["pipeline"].is_object())
        return false;
    const auto &pipeline = script["pipeline"];
    if (!pipeline.contains("steps") || !pipeline["steps"].is_array())
        return false;
    for (const auto &step : pipeline["steps"]) {
        if (step.value("name", std::string{}) == "overlap-estimation")
            return stepAllowsMissingOverlaps(step);
    }
    return false;
}

bool pendingScriptAllowsMissingOverlaps(const QString &scriptJson)
{
    if (scriptJson.isEmpty())
        return false;
    try {
        return scriptAllowsMissingOverlaps(nlohmann::json::parse(scriptJson.toStdString()));
    } catch (const std::exception &) {
        return false;
    }
}

void setStepAllowMissingOverlaps(nlohmann::json &step, bool allowMissing)
{
    if (!step.contains("parameters") || !step["parameters"].is_array())
        return;
    for (auto &param : step["parameters"]) {
        if (param.value("name", std::string{}) == "allowMissingOverlaps") {
            param["value"] = allowMissing;
            return;
        }
    }
}

nlohmann::json scriptWithAllowMissingOverlaps(nlohmann::json script, bool allowMissing)
{
    if (!script.is_object() || !script.contains("pipeline") || !script["pipeline"].is_object())
        return script;
    auto &pipeline = script["pipeline"];
    if (!pipeline.contains("steps") || !pipeline["steps"].is_array())
        return script;
    for (auto &step : pipeline["steps"]) {
        if (step.value("name", std::string{}) == "overlap-estimation") {
            setStepAllowMissingOverlaps(step, allowMissing);
            break;
        }
    }
    return script;
}

int findPipelineStepNumber(const std::vector<FrontendUtils::PipelineStepInfo> &steps,
                           const std::string &technicalName)
{
    for (std::size_t index = 0; index < steps.size(); ++index) {
        if (steps[index].technicalName == technicalName)
            return static_cast<int>(index) + 1;
    }
    return 0;
}

} // namespace

//met à jours les variables après modification manuelle
// La correction devient une donnée du projet : elle est enregistrée tout de suite pour pouvoir corriger plusieurs
// paires d'affilée avant de relancer le calcul à partir de manual-matches.
void MainWindow::applyManualPairOffset(int pairIndex, double dx, double dy)
{
    if (pairIndex < 0 || pairIndex >= m_pairs.size())
        return;
    const ProjectGrid::State beforeGrid = projectGrid->state();
    const PipelineViewSnapshot beforeResults = capturePipelineViewSnapshot();

    auto &pair = m_pairs[pairIndex];
    pair.dx = dx;
    pair.dy = dy;
    pair.intervention = tr("manuelle (%1 ; %2 px)")
                            .arg(QString::number(dx, 'f', 1).replace('.', ','),
                                 QString::number(dy, 'f', 1).replace('.', ','));
    const FrontendNs::ManualCorrection correction = FrontendNs::manualCorrectionFor(pair, dx, dy);
    const QString pairLabel = pair.pairLabel();
    {
        const bool trackViaUndo = !m_restoringUndoState && m_projectUndoStack != nullptr;
        const bool previousInside = m_insideUndoableCommand;
        if (trackViaUndo)
            m_insideUndoableCommand = true;
        const auto guard = qScopeGuard([this, previousInside]() { m_insideUndoableCommand = previousInside; });
        submitManualCorrection(pairLabel, correction);
    }
    refreshEditedPairViews(pairIndex);

    if (!m_restoringUndoState && m_projectUndoStack) {
        auto beforeGridPtr = std::make_shared<ProjectGrid::State>(beforeGrid);
        auto beforeResultsPtr = std::make_shared<PipelineViewSnapshot>(beforeResults);
        auto afterGridPtr = std::make_shared<ProjectGrid::State>(projectGrid->state());
        auto afterResultsPtr = std::make_shared<PipelineViewSnapshot>(capturePipelineViewSnapshot());
        const QString label = tr("Corriger la paire %1").arg(pairLabel);
        m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
            label,
            [this, beforeGridPtr, beforeResultsPtr, label]() {
                restoreProjectSnapshot(*beforeGridPtr, *beforeResultsPtr, tr("Annulé : %1").arg(label));
            },
            [this, afterGridPtr, afterResultsPtr, label]() {
                restoreProjectSnapshot(*afterGridPtr, *afterResultsPtr, tr("Rétabli : %1").arg(label));
            }));
    }
}

void MainWindow::updateManualPairPoints(int pairIndex, const QVector<QPointF> &pointsInA,
                                          const QVector<QPointF> &pointsInB)
{
    if (pairIndex < 0 || pairIndex >= m_pairs.size())
        return;
    if (pointsInA.isEmpty() || pointsInA.size() != pointsInB.size())
        return;

    auto &pair = m_pairs[pairIndex];
    const FrontendNs::ManualCorrection correction =
        manualCorrectionFromPoints(pair.tileIndexA, pair.tileIndexB, pointsInA, pointsInB);
    const int count = static_cast<int>(pointsInA.size());
    std::vector<double> offsetsX;
    std::vector<double> offsetsY;
    offsetsX.reserve(static_cast<std::size_t>(count));
    offsetsY.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        offsetsX.push_back(pointsInA.at(i).x() - pointsInB.at(i).x());
        offsetsY.push_back(pointsInA.at(i).y() - pointsInB.at(i).y());
    }

    pair.dx = medianValue(std::move(offsetsX));
    pair.dy = medianValue(std::move(offsetsY));
    pair.pointsInA = pointsInA;
    pair.pointsInB = pointsInB;
    pair.isInlier = QVector<bool>(count, true);
    pair.totalMatches = count;
    pair.inlierCount = count;
    pair.shownInliers = count;
    pair.shownOutliers = 0;
    pair.optimizationErrorPx.reset();
    pair.status = FrontendUtils::PairStatus::Validated;
    pair.statusReason = tr("corrigée à la main");
    pair.intervention = tr("manuelle (%1 point(s))").arg(count);
    const QString pairLabel = pair.pairLabel();
    {
        const bool previousPicking = m_insidePickingSessionEdit;
        m_insidePickingSessionEdit = true;
        const auto guard = qScopeGuard([this, previousPicking]() { m_insidePickingSessionEdit = previousPicking; });
        submitManualCorrection(pairLabel, correction);
    }
    refreshEditedPairViews(pairIndex);
}

void MainWindow::clearManualPairPoints(int pairIndex, const FrontendUtils::PairAlignmentInfo &backupPair,
                                         bool hadManualBefore)
{
    if (pairIndex < 0 || pairIndex >= m_pairs.size())
        return;
    auto &pair = m_pairs[pairIndex];
    const int tileIdA = pair.tileIndexA;
    const int tileIdB = pair.tileIndexB;
    const QString pairLabel = pair.pairLabel();
    if (!hadManualBefore) {
        pair = backupPair;
    } else {
        pair.pointsInA.clear();
        pair.pointsInB.clear();
        pair.isInlier.clear();
        pair.totalMatches = 0;
        pair.inlierCount = 0;
        pair.shownInliers = 0;
        pair.shownOutliers = 0;
        pair.optimizationErrorPx.reset();
        pair.status = FrontendUtils::PairStatus::Failed;
        pair.statusReason = tr("points manuels retirés");
        pair.intervention = tr("aucune");
    }
    {
        const bool previousPicking = m_insidePickingSessionEdit;
        m_insidePickingSessionEdit = true;
        const auto guard = qScopeGuard([this, previousPicking]() { m_insidePickingSessionEdit = previousPicking; });
        removeManualCorrection(pairLabel, tileIdA, tileIdB);
    }
    refreshEditedPairViews(pairIndex);
}

void MainWindow::revertManualPairEdit(int pairIndex, const FrontendUtils::PairAlignmentInfo &backupPair,
                                   const std::vector<FrontendNs::ManualCorrection> &correctionsBefore)
{
    if (pairIndex < 0 || pairIndex >= m_pairs.size())
        return;
    m_pairs[pairIndex] = backupPair;
    auto choices = projectGrid->state().pipelineChoices;
    choices.manualCorrections = restorePairCorrection(std::move(choices.manualCorrections), correctionsBefore, backupPair);
    {
        const bool previousInside = m_insideUndoableCommand;
        m_insideUndoableCommand = true;
        const auto guard = qScopeGuard([this, previousInside]() { m_insideUndoableCommand = previousInside; });
        projectGrid->setPipelineChoices(choices);
    }
    m_activePickingModified = false;
    refreshProjectModifiedState();
    refreshEditedPairViews(pairIndex);
    updateStatus(tr("Modifications sur %1 annulées.").arg(backupPair.pairLabel()));
}

void MainWindow::submitManualCorrection(const QString &pairLabel, const FrontendNs::ManualCorrection &correction)
{
    FrontendNs::PipelineChoices choices = projectGrid->state().pipelineChoices;
    choices.manualCorrections = FrontendNs::withCorrection(choices.manualCorrections, correction);
    projectGrid->setPipelineChoices(choices);
    updateStatus(tr("Correction de %1 enregistrée (%2 paire(s) corrigée(s)).")
                     .arg(pairLabel)
                     .arg(choices.manualCorrections.size()));
}

void MainWindow::removeManualCorrection(const QString &pairLabel, int tileIdA, int tileIdB)
{
    FrontendNs::PipelineChoices choices = projectGrid->state().pipelineChoices;
    const std::size_t before = choices.manualCorrections.size();
    choices.manualCorrections = FrontendNs::withoutCorrection(choices.manualCorrections, tileIdA, tileIdB);
    if (choices.manualCorrections.size() == before)
        return;
    projectGrid->setPipelineChoices(choices);
    updateStatus(tr("Correction de %1 retirée.").arg(pairLabel));
}

void MainWindow::relaunchFromManualCorrections()
{
    const FrontendNs::PipelineChoices &choices = projectGrid->state().pipelineChoices;
    if (choices.manualCorrections.empty()) {
        if (resultsNeedRecalculation || !appliedManualCorrections.empty())
            requestRun(1);
        return;
    }
    const auto steps = FrontendUtils::pipelineSteps(choices);
    const auto manualStep = std::find_if(steps.begin(), steps.end(), [](const FrontendUtils::PipelineStepInfo &step) {
        return step.technicalName == "manual-matches";
    });
    if (manualStep == steps.end())
        return;
    // Le backend refuse de partir de manual-matches si un step qui le précède n'a pas de checkpoint valide (projet
    // rouvert dont une sortie est illisible, calcul interrompu) : le calcul reprend alors au premier step à refaire.
    const int manualIndex = static_cast<int>(manualStep - steps.begin());
    if (validResultStepCount >= manualIndex)
        requestRun(manualIndex + 1);
    else
        startPipeline(1, true);
}

void MainWindow::refreshPairStatusAndBanner()
{
    if (!workspaceUI)
        return;
    const auto [dubiousCount, failedCount] = pairIssueCounts(m_pairs);
    auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas());
    const bool hasSelectedPair = !m_pairs.isEmpty() && canvasView && canvasView->isSinglePairShown();

    if (WorkspaceStatusBar *status = workspaceUI->workspaceStatusBar()) {
        status->updatePairSummary(hasSelectedPair ? m_currentPairIndex + 1 : 0,
                                  m_pairs.size(), dubiousCount, failedCount);
    }

    if (auto *overlayBtn = workspaceUI->workspace()->findChild<QWidget *>(QStringLiteral("pairOverlayButton"))) {
        overlayBtn->setEnabled(hasSelectedPair);
    }

    if (currentMode == kModePair && !m_pairs.isEmpty()) {
        if (auto *label = workspaceUI->workspace()->findChild<QLabel *>(QStringLiteral("modeDescription"))) {
            if (hasSelectedPair) {
                const auto &currentPair = m_pairs.at(m_currentPairIndex);
                label->setText(tr("Vue Paire : %1 et %2 · zoom synchronisé · zone orange = recouvrement")
                                   .arg(currentPair.tileA, currentPair.tileB));
            } else {
                label->setText(tr("Vue d'ensemble : cliquez sur une paire dans le tableau ou sur le canevas pour l'inspecter"));
            }
        }
    }
}

void MainWindow::refreshCurrentPairSelection()
{
    if (!workspaceUI)
        return;
    m_currentPairIndex = m_pairs.isEmpty() ? 0 : qBound(0, m_currentPairIndex, static_cast<int>(m_pairs.size()) - 1);
    const FrontendUtils::PairAlignmentInfo currentPair =
        m_pairs.isEmpty() ? FrontendUtils::PairAlignmentInfo() : m_pairs.at(m_currentPairIndex);

    if (RightPanel *right = workspaceUI->rightPanel()) {
        if (AlignmentTab *alignTab = right->alignmentTab()) {
            alignTab->setCurrentPair(currentPair);
        }
    }

    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        canvasView->setCurrentPair(currentPair);
    }

    refreshPairStatusAndBanner();
}

void MainWindow::refreshEditedPairViews(int pairIndex)
{
    if (!workspaceUI || pairIndex < 0 || pairIndex >= m_pairs.size())
        return;

    const auto [dubiousCount, failedCount] = pairIssueCounts(m_pairs);

    if (RightPanel *right = workspaceUI->rightPanel()) {
        if (AlignmentTab *alignTab = right->alignmentTab()) {
            alignTab->updatePair(m_pairs.at(pairIndex));
        }
    }

    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        canvasView->setCurrentPair(m_pairs.at(m_currentPairIndex));
    }

    if (TopToolbars *top = workspaceUI->topToolbars()) {
        top->updateDubiousState(dubiousCount + failedCount);
    }

    refreshPairStatusAndBanner();
    refreshManualCorrectionState();
}

void MainWindow::refreshManualCorrectionState()
{
    if (RightPanel *right = workspaceUI ? workspaceUI->rightPanel() : nullptr) {
        if (AlignmentTab *alignTab = right->alignmentTab()) {
            const auto &corrections = projectGrid->state().pipelineChoices.manualCorrections;
            // requestRun refuse une relance tant qu'un calcul tourne ou attend en pause : le bouton est grisé.
            const bool canRelaunch = !pipelineRunner || (!pipelineRunner->isBusy() && !pipelineRunner->isPaused());
            alignTab->setManualCorrectionState(static_cast<int>(corrections.size()),
                                               resultsNeedRecalculation || corrections != appliedManualCorrections,
                                               canRelaunch);
        }
    }
}

//comptage du nombre de paire douteuse et en échec, mise à jour des tables 
void MainWindow::refreshPairViews()
{
    if (!workspaceUI)
        return;
    // Sans paire (aucun calcul fait), les vues sont vidées : le canevas invite à lancer l'assemblage.
    m_currentPairIndex = m_pairs.isEmpty() ? 0 : qBound(0, m_currentPairIndex, static_cast<int>(m_pairs.size()) - 1);
    const FrontendUtils::PairAlignmentInfo currentPair =
        m_pairs.isEmpty() ? FrontendUtils::PairAlignmentInfo() : m_pairs.at(m_currentPairIndex);

    const auto [dubiousCount, failedCount] = pairIssueCounts(m_pairs);

    if (RightPanel *right = workspaceUI->rightPanel()) {
        if (AlignmentTab *alignTab = right->alignmentTab()) {
            alignTab->setPairs(m_pairs, m_currentPairIndex);
        }
    }

    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        canvasView->setCurrentPair(currentPair);
    }

    if (TopToolbars *top = workspaceUI->topToolbars()) {
        top->updateDubiousState(dubiousCount + failedCount);
    }

    refreshPairStatusAndBanner();
    refreshManualCorrectionState();
}

void MainWindow::applyPipelineResults(const PipelineResults &results)
{
    if (pipelineResultsStale)
        return;
    // Les résultats intermédiaires ne contiennent pas de rapport.
    // Seule la fin réussie du calcul fournit cet historique.
    if (!results.assemblyReportJson.isEmpty()) {
        m_assemblyReportJson = results.assemblyReportJson;
        markProjectModified();
    }
    int preservedPairIndex = 0;
    bool selectedPairPreserved = false;
    if (!m_pairs.isEmpty() && m_currentPairIndex >= 0 && m_currentPairIndex < m_pairs.size() && !results.pairs.isEmpty()) {
        const auto &prevPair = m_pairs.at(m_currentPairIndex);
        for (int i = 0; i < results.pairs.size(); ++i) {
            const auto &candidate = results.pairs.at(i);
            if (candidate.tileIndexA == prevPair.tileIndexA && candidate.tileIndexB == prevPair.tileIndexB) {
                preservedPairIndex = i;
                selectedPairPreserved = true;
                break;
            }
        }
    }
    m_pairs = results.pairs;
    hasResultTiles = !results.tiles.isEmpty();
    hasSeamResults = !results.seams.isEmpty();
    m_currentPairIndex = selectedPairPreserved ? preservedPairIndex : 0;
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        canvasView->setSeamLines(results.seams);
        canvasView->setAlignmentOverview(results.tiles, results.pairs, selectedPairPreserved);
    }
    if (RightPanel *right = workspaceUI->rightPanel()) {
        right->updateVerificationReport(results);
        if (MasksTab *masks = right->masksTab())
            masks->setExcludedMaskOverlay(results.excludedMaskOverlay);
    }
    refreshPairViews();
    refreshResultNavigation();
}

void MainWindow::markPipelineResultsStale()
{
    pipelineResultsStale = true;
    resultsNeedRecalculation = true;
    hasSeamResults = false;
    hasFinalMosaic = false;
    continuingFromValidatedCheckpoint = false;
    pipelineRunner->invalidateImageLayers();
    workspaceUI->setImageLayers({}, {});
    mosaicFilePath.clear();
    exportedMosaicFilePath.clear();
    m_exportedMosaicAssemblyId.clear();
    m_assemblyReportJson.clear();
    if (auto *top = workspaceUI->topToolbars())
        top->setExportVisible(false);
    if (auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        canvas->setSeamLines(SeamLines());
        canvas->setMosaicPreview(QImage());
        canvas->setMosaicFilePath(QString());
    }
    if (RightPanel *right = workspaceUI->rightPanel()) {
        if (MasksTab *masks = right->masksTab())
            masks->setExcludedMaskOverlay(QImage());
    }
    refreshResultNavigation();
}

void MainWindow::invalidatePipelineResults()
{
    markPipelineResultsStale();
    appliedManualCorrections.clear();
    // Une autre grille rend caducs les résultats du cache : le projet enregistré ne les relira plus. Un choix du
    // pipeline modifié les garde au contraire, à recalculer (voir pipelineChoicesChanged).
    resultsConfiguration = {};
    validResultStepCount = 0;
    hasResultTiles = false;
    m_pairs.clear();
    refreshResultNavigation();
    m_currentPairIndex = 0;
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas()))
        canvasView->setAlignmentOverview({}, {});
    refreshPairViews();
    if (auto *top = workspaceUI->topToolbars()) {
        top->setExportVisible(false);
        top->resetModesAvailability();
        // Tuiles reste ouvert dès qu'un projet existe : c'est là qu'on importe ou ajoute les tuiles (#182).
        if (projectCreated) {
            top->setModeEnabled(1, true); // Tuiles
        }
        if (!top->isModeEnabled(currentMode)) {
            setMode(0);
        }
    }
    updateStatus(tr("Grille modifiée : les résultats précédents sont périmés."));
}

void MainWindow::initializeNewProject(const QString &name, const QString &selectedTileDirectory,
                                      const QStringList &newTilePaths)
{
    if (!confirmDiscardUnsavedChanges())
        return;
    if (pipelineRunner->isBusy()) {
        // Sur l'accueil, la barre d'état et le libellé de statut sont masqués : un updateStatus n'y serait
        // pas lu et le bouton paraîtrait mort (#387).
        QMessageBox::information(this, tr("Calcul en cours"),
            tr("Attendez la fin ou la mise en pause du calcul avant de créer un projet."));
        return;
    }
    if (pipelineRunner->isPaused())
        pipelineRunner->cancelRun();
    switchingProject = true;
    resultsConfiguration = {};
    validResultStepCount = 0;
    appliedManualCorrections.clear();
    pipelineResultsStale = false;
    resultsNeedRecalculation = false;
    hasFinalMosaic = false;
    pendingResumeScriptJson.clear();
    mosaicFilePath.clear();
    exportedMosaicFilePath.clear();
    m_exportedMosaicAssemblyId.clear();
    m_assemblyReportJson.clear();
    pipelineRunner->invalidateImageLayers();
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        canvasView->setMosaicPreview(QImage());
        canvasView->setMosaicFilePath(QString());
    }
    applyPipelineResults(PipelineResults());   // les paires et coutures du projet précédent ne s'appliquent plus
    if (LogPanel *log = workspaceUI->logPanel()) {
        // Efface le journal du projet précédent avant d'enregistrer les événements du nouveau projet.
        log->clearLog();
    }
    if (auto *top = workspaceUI->topToolbars()) {
        // Masque le bouton d'export tant qu'aucun calcul n'a généré de mosaïque pour ce nouveau projet.
        top->setExportVisible(false);
        top->resetModesAvailability(); // Verrouille tous les modes sauf le mode 0 (1 Projet)
    }

    projectName = name;
    workspaceUI->centerArea()->setProjectNameText(projectName);
    // Avant createNewProject, qui lance la préparation des pyramides : elles doivent aller dans ce cache-là.
    useProjectCache(QString::fromStdString(IONs::newProjectCacheKey(name.toStdString())));
    lastExportDirectory.clear();
    projectPath.clear();
    projectCreated = true;
    projectGrid->createNewProject(selectedTileDirectory, newTilePaths);

    workspaceUI->pages()->setCurrentWidget(workspaceUI->workspace());
    setMode(0);
    refreshProjectInfo();
    const int tileCount = projectGrid->state().tilePaths.size();
    if (workspaceUI->topToolbars()) {   // même vide : les tuiles s'importent dans ce mode (#182)
        workspaceUI->topToolbars()->setModeEnabled(1, true); // Tuiles
    }
    workspaceUI->homePage()->setCurrentProjectInfo(
        projectCreated, projectPath, projectName, tileCount);
    updateStatus(tr("Projet créé. Importez les tuiles dans le mode Tuiles."));
    switchingProject = false;
    m_nonUndoableModified = false;
    m_activePickingModified = false;
    projectModified = false;
    clearUndoHistory();
    refreshWindowTitle();
}

void MainWindow::applyLoadedProject(const QString &path)
{
    if (!confirmDiscardUnsavedChanges())
        return;
    if (pipelineRunner->isBusy()) {
        // Sur l'accueil, la barre d'état et le libellé de statut sont masqués : un updateStatus n'y serait
        // pas lu et le bouton paraîtrait mort (#387).
        QMessageBox::information(this, tr("Calcul en cours"),
            tr("Attendez la fin ou la mise en pause du calcul avant d'ouvrir un projet."));
        return;
    }
    ProjectData projectData;
    QString errorMessage;
    if (!ProjectSerializer::loadFromFile(path, &projectData, &errorMessage)) {
        QMessageBox::warning(this, tr("Ouverture impossible"), errorMessage);
        return;
    }
    // Avant le résumé : un projet sans cache valide, ou dont le script vise d'autres dossiers, ne peut pas être
    // repris, seulement recalculé dans son cache.
    const bool newCacheKey = ProjectSerializer::bindToProjectCache(projectData);

    const ProjectResumeSummary summary = ProjectSerializer::summarize(projectData);

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Ouvrir le projet"));
    dialog.setMinimumWidth(440);

    auto *mainLayout = new QVBoxLayout(&dialog);
    mainLayout->setContentsMargins(20, 20, 20, 16);
    mainLayout->setSpacing(18);

    // Contenu : icône d'information + résumé du projet
    auto *contentLayout = new QHBoxLayout;
    contentLayout->setSpacing(14);
    contentLayout->setAlignment(Qt::AlignTop);

    auto *iconLabel = new QLabel(&dialog);
    iconLabel->setPixmap(dialog.style()->standardPixmap(QStyle::SP_MessageBoxInformation));
    iconLabel->setAlignment(Qt::AlignTop);
    contentLayout->addWidget(iconLabel);

    auto *textLabel = new QLabel(summary.text(), &dialog);
    textLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    contentLayout->addWidget(textLabel, 1);
    mainLayout->addLayout(contentLayout);

    // Barre des boutons
    auto *btnLayout = new QHBoxLayout;
    btnLayout->setSpacing(10);

    // Bouton Annuler tout à gauche avec style discret
    auto *cancelBtn = new QPushButton(tr("Annuler"), &dialog);
    cancelBtn->setCursor(Qt::PointingHandCursor);
    cancelBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:transparent; border:1px solid #484848; color:#9e9e9e; }"
        "QPushButton:hover { background:#333333; color:#d5d5d5; border-color:#5a5a5a; }"));
    btnLayout->addWidget(cancelBtn);

    // Espace élastique qui repousse Annuler à gauche et les deux Ouvrir à droite
    btnLayout->addStretch(1);

    // Bouton Ouvrir classique
    auto *openBtn = new QPushButton(tr("Ouvrir"), &dialog);
    openBtn->setCursor(Qt::PointingHandCursor);
    btnLayout->addWidget(openBtn);

    // Bouton Ouvrir et reprendre (mis en valeur en bleu s'il est disponible)
    auto *resumeBtn = new QPushButton(tr("Ouvrir et reprendre"), &dialog);
    resumeBtn->setCursor(Qt::PointingHandCursor);
    resumeBtn->setEnabled(summary.canResume);
    resumeBtn->setVisible(!summary.isComplete || summary.resultsNeedRecalculation);
    if (summary.canResume) {
        resumeBtn->setProperty("primary", true);
    }
    btnLayout->addWidget(resumeBtn);

    mainLayout->addLayout(btnLayout);

    bool accepted = false;
    bool resume = false;

    connect(cancelBtn, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(openBtn, &QPushButton::clicked, &dialog, [&]() {
        accepted = true;
        resume = false;
        dialog.accept();
    });
    connect(resumeBtn, &QPushButton::clicked, &dialog, [&]() {
        accepted = true;
        resume = true;
        dialog.accept();
    });

    if (dialog.exec() != QDialog::Accepted || !accepted)
        return;

    if (pipelineRunner->isPaused())
        pipelineRunner->cancelRun();
    switchingProject = true;
    resultsConfiguration = {};
    validResultStepCount = 0;
    appliedManualCorrections = projectData.gridState.pipelineChoices.manualCorrections;
    pipelineResultsStale = false;
    resultsNeedRecalculation = false;
    hasFinalMosaic = false;
    pendingResumeScriptJson.clear();
    mosaicFilePath.clear();
    exportedMosaicFilePath.clear();
    m_exportedMosaicAssemblyId.clear();
    m_assemblyReportJson.clear();
    pipelineRunner->invalidateImageLayers();
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        canvasView->setMosaicPreview(QImage());
        canvasView->setMosaicFilePath(QString());
    }
    applyPipelineResults(PipelineResults());   // les paires et coutures du projet précédent ne s'appliquent plus
    if (LogPanel *log = workspaceUI->logPanel()) {
        // Efface le journal du projet précédent avant de charger et éventuellement reprendre celui-ci.
        log->clearLog();
    }
    if (auto *top = workspaceUI->topToolbars()) {
        // Masque le bouton d'export tant qu'aucun calcul n'a été exécuté dans la session.
        top->setExportVisible(false);
        top->resetModesAvailability();
    }
    projectName = projectData.projectName;
    workspaceUI->centerArea()->setProjectNameText(projectName);
    // Clé validée (ou tirée à nouveau) par bindToProjectCache : elle ne désigne qu'un sous-dossier du cache.
    useProjectCache(projectData.cacheKey);
    if (newCacheKey)
        workspaceUI->appendLog(tr("Projet sans cache valide : un nouveau cache est créé, le calcul précédent "
                                  "n'est pas repris."));
    lastExportDirectory = projectData.lastExportDirectory;
    const bool hasSavedGrid = !projectData.gridState.gridTiles.isEmpty();
    projectGrid->setState(projectData.gridState);
    if (!hasSavedGrid) {
        projectGrid->initializeGridFromPaths();
    } else if (!resume) {
        // Une grille sauvegardée peut avoir un cache absent ou purgé : on lance la même préparation
        // en tâche de fond qu'à la création. Pas en reprise : une pyramide manquante invalide le checkpoint
        // d'import (son empreinte en tient compte), et l'import refait du calcul affiche lui-même l'avancement.
        projectGrid->startBackgroundPyramidGeneration();
    }
    m_assemblyReportJson = projectData.assemblyReportJson;
    projectPath = path;
    projectCreated = true;
    refreshProjectInfo();

    if (workspaceUI->topToolbars()) {   // même vide : les tuiles s'importent dans ce mode (#182)
        workspaceUI->topToolbars()->setModeEnabled(1, true); // Tuiles
    }

    workspaceUI->pages()->setCurrentWidget(workspaceUI->workspace());
    const auto *top = workspaceUI->topToolbars();
    setMode((top && top->isModeEnabled(projectData.mode)) ? projectData.mode : 0);
    workspaceUI->homePage()->setCurrentProjectInfo(
        projectCreated, projectPath, projectName, projectGrid->state().tilePaths.size(), false);
    workspaceUI->homePage()->rememberRecentProject(path);
    updateStatus(tr("Projet ouvert sans recalcul. Vérifiez les chemins des tuiles."));
    savedLoad = {};
    if (resume) {
        bool hasValidatedCheckpoint = false;
        if (summary.upToDateSteps.contains(QStringLiteral("absolute-pos"))) {
            try {
                const nlohmann::json &savedReference =
                    summary.backendScript.is_object() ? summary.backendScript : projectData.backendScript;
                const auto currentScript = scriptWithAllowMissingOverlaps(
                    nlohmann::json::parse(generatePipelineScript(1).toStdString()),
                    scriptAllowsMissingOverlaps(savedReference));
                hasValidatedCheckpoint = samePipelineConfiguration(currentScript, savedReference);
            } catch (const std::exception &exception) {
                workspaceUI->appendLog(tr("Validation préalable du calcul sauvegardé impossible : %1")
                    .arg(QString::fromUtf8(exception.what())));
            }
        }
        // Lancée par resumeLoadedProject quand les résultats enregistrés sont chargés (voir savedResultsLoaded).
        savedLoad.resume = true;
        savedLoad.resumeValidated = hasValidatedCheckpoint;
    }
    switchingProject = false;
    m_nonUndoableModified = newCacheKey;
    m_activePickingModified = false;
    projectModified = newCacheKey;   // la clé tirée à l'ouverture doit être enregistrée
    clearUndoHistory();
    refreshWindowTitle();
    // Même « Ouvrir » recharge les données calculées ; seule la reprise exécute les étapes restantes.
    if (!summary.backendScript.is_null())
    {
        savedLoad.scriptJson = QString::fromStdString(summary.backendScript.dump());
        if (summary.usesResultsConfiguration)
            savedLoad.resultsConfiguration = projectData.resultsConfiguration;
        else
            savedLoad.resultsConfiguration = {summary.backendScript, projectData.gridState.pipelineChoices};
        // Ce sont les résultats du cache dès maintenant : un enregistrement pendant la lecture doit les garder.
        resultsConfiguration = savedLoad.resultsConfiguration;
        savedLoad.mode = projectData.mode;
        savedLoad.expectedSteps = summary.restoredStepCount;
        pipelineRunner->loadSavedResults(savedLoad.scriptJson);
        updateActiveUndoStack();
    }
}

void MainWindow::resumeLoadedProject(const QString &scriptJson, bool hasValidatedCheckpoint)
{
    if (!projectGrid->state().gridValidated && !hasValidatedCheckpoint) {
        pendingResumeScriptJson = scriptJson;
        updateStatus(tr("Projet ouvert. Lancez le calcul ou validez la grille pour reprendre le calcul sauvegardé."));
        return;
    }

    pendingResumeScriptJson.clear();
    continuingFromValidatedCheckpoint = hasValidatedCheckpoint;
    setRunScript(scriptJson);
    pipelineRunner->setStartFromStepName(QString());
    pipelineRunner->startRun(1, true);
}

void MainWindow::openCurrentProjectFromHome()
{
    workspaceUI->pages()->setCurrentWidget(workspaceUI->workspace());
    setMode(1);
    updateStatus(tr("Projet courant : %1").arg(projectName));
}

void MainWindow::deleteRecentProject(const QString &path)
{
    // Avant la suppression : un chemin canonique n'existe que pour un fichier présent.
    const QString deletedPath = QFileInfo(path).canonicalFilePath();
    const bool deletesOpenProject = projectCreated && !projectPath.isEmpty() && !deletedPath.isEmpty()
                                    && QFileInfo(projectPath).canonicalFilePath() == deletedPath;
    // Projet ouvert : sa clé active, que le fichier n'a pas forcément (projet ancien ouvert, puis non enregistré).
    const QString deletedCacheKey = deletesOpenProject ? cacheKey : ProjectSerializer::readCacheKey(path);
    // Un .projPolyptik copié garde la clé de l'original : son cache est alors celui du projet ouvert.
    const bool usesOpenCache = deletesOpenProject || (!deletedCacheKey.isEmpty() && deletedCacheKey == cacheKey);
    if (usesOpenCache && pipelineRunner->isBusy()) {
        QMessageBox::warning(this, tr("Suppression impossible"),
                             tr("Un calcul est en cours sur ce projet. Attendez sa fin ou mettez-le en pause "
                                "avant de le supprimer."));
        return;
    }

    // Le fichier d'abord : s'il résiste, rien d'autre n'a changé, ni la liste, ni le projet ouvert, ni le cache.
    if (!QFile::remove(path)) {
        QMessageBox::warning(this, tr("Suppression impossible"),
                             tr("Le fichier du projet n'a pas pu être supprimé :\n%1")
                                 .arg(QDir::toNativeSeparators(path)));
        return;
    }
    workspaceUI->homePage()->forgetRecentProject(path);
    // Fermé, et non laissé ouvert sur un fichier disparu : un Ctrl+S le recréerait sans rien dire, et l'accueil
    // n'aurait plus de carte pour y revenir.
    if (deletesOpenProject)
        closeProject();

    if (deletedCacheKey.isEmpty()) {
        updateStatus(tr("Projet supprimé."));
        return;   // projet d'avant le dossier de travail, ou clé invalide : aucun cache ne lui appartient
    }
    if (usesOpenCache && !deletesOpenProject) {
        updateStatus(tr("Projet supprimé. Son cache, partagé avec le projet ouvert, est conservé."));
        return;
    }
    const std::filesystem::path cacheDirectory = IONs::cacheDirectoryForKey(deletedCacheKey.toStdString());
    std::error_code existsError;
    // Garde de la suppression, comme « Libérer l'espace » : seul un sous-dossier direct de <travail>/.cache.
    if (!std::filesystem::exists(cacheDirectory, existsError) || !IONs::isProjectCacheDirectory(cacheDirectory)) {
        updateStatus(tr("Projet supprimé."));
        return;
    }
    // Une préparation de pyramides annulée au changement de projet peut encore écrire dans ce cache.
    projectGrid->waitForCancelledPyramidTasks();
    bool failed = false;
    FrontendUtils::clearProjectCache(cacheDirectory, &failed);
    std::error_code removeError;
    if (!failed)
        std::filesystem::remove(cacheDirectory, removeError);   // vide : le dossier lui-même
    if (failed || removeError) {
        QMessageBox::warning(this, tr("Cache non vidé"),
                             tr("Le projet a été supprimé, mais une partie de son cache n'a pas pu l'être. "
                                "Vous pouvez supprimer ce dossier vous-même :\n%1")
                                 .arg(QDir::toNativeSeparators(
                                     QString::fromStdString(IONs::pathToUtf8(cacheDirectory)))));
        return;
    }
    updateStatus(tr("Projet supprimé, son cache de calcul est vidé."));
}

void MainWindow::closeProject()
{
    allowMissingOverlapsForNextRun = false;
    // Plus rien ne doit écrire dans le cache du projet : il va être vidé.
    projectGrid->stopBackgroundPyramidGeneration();
    if (pipelineRunner->isPaused())
        pipelineRunner->cancelRun();
    switchingProject = true;
    appliedManualCorrections.clear();
    pipelineResultsStale = false;
    resultsNeedRecalculation = false;
    hasFinalMosaic = false;
    pendingResumeScriptJson.clear();
    savedLoad = {};
    mosaicFilePath.clear();
    exportedMosaicFilePath.clear();
    m_exportedMosaicAssemblyId.clear();
    m_assemblyReportJson.clear();
    pipelineRunner->invalidateImageLayers();
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        canvasView->setMosaicPreview(QImage());
        canvasView->setMosaicFilePath(QString());
    }
    applyPipelineResults(PipelineResults());
    if (LogPanel *log = workspaceUI->logPanel())
        log->clearLog();
    if (auto *top = workspaceUI->topToolbars()) {
        top->setExportVisible(false);
        top->resetModesAvailability();
    }
    projectName = QStringLiteral("Polyptik");
    workspaceUI->centerArea()->setProjectNameText(projectName);
    useProjectCache(QString());
    lastExportDirectory.clear();
    projectPath.clear();
    projectCreated = false;
    projectGrid->setState(ProjectGrid::State{});
    refreshProjectInfo();
    workspaceUI->homePage()->setCurrentProjectInfo(false, QString(), QString(), 0);
    switchingProject = false;
    m_nonUndoableModified = false;
    m_activePickingModified = false;
    projectModified = false;
    unsavedChangesDiscarded = false;
    clearUndoHistory();
    refreshWindowTitle();
}

void MainWindow::setMode(int mode)
{
    if (workspaceUI->topToolbars() && !workspaceUI->topToolbars()->isModeEnabled(mode)) {
        return; // Le mode n'a pas encore de résultats calculés : on bloque la navigation
    }

    if (!switchingProject)
        savedLoad.mode = -1;   // navigation de l'utilisateur : le mode enregistré ne la remplace plus
    currentMode = qBound(0, mode, static_cast<int>(FrontendUtils::MODE_NAMES.size()) - 1);
    workspaceUI->pages()->setCurrentWidget(workspaceUI->workspace());
    if (QTabWidget *tabs = workspaceUI->rightTabs()) {
        // Onglets par mode : Tuiles -> Grille et Chaîne, Alignement -> Paire et Affichage,
        // Ligne de couture -> Affichage, Image finale -> Calques et Vérification.
        const auto isShown = [this](int index) {
            if (currentMode == kModeGrid)
                return index == 0 || index == 1;
            if (currentMode == kModePair)
                return index == 2 || index == workspaceUI->rightPanel()->canvasControlsTabIndex();
            if (currentMode == kModeSeam)
                return index == workspaceUI->rightPanel()->canvasControlsTabIndex();
            if (currentMode == kModeExport)
                return index == 3 || index == 4;
            return false;
        };
        for (int index = 0; index < tabs->count(); ++index) {
            tabs->setTabVisible(index, isShown(index));
            tabs->setTabEnabled(index, isShown(index));
        }
        if (tabs->currentIndex() < 0 || !isShown(tabs->currentIndex())) {
            for (int index = 0; index < tabs->count(); ++index) {
                if (isShown(index)) {
                    tabs->setCurrentIndex(index);
                    break;
                }
            }
        }
    }
    refreshRightPanelVisibility();
    if (auto *button = workspaceUI->workspace()->findChild<QPushButton *>(QStringLiteral("mode%1").arg(currentMode)))
        button->setChecked(true);

    const QStringList descriptions = {
        tr("Projet : aperçu général"), tr("Vue Grille de tuiles : organiser et vérifier l'import"),
        tr("Vue Paire : points de contrôle et correction"),
        tr("Ligne de couture : frontières entre les tuiles, calculées par l'assemblage"),
        tr("Image finale : TIFF 16 bits, profil ICC conservé")
    };
    if (auto *label = workspaceUI->workspace()->findChild<QLabel *>(QStringLiteral("modeDescription")))
        label->setText(descriptions.at(currentMode));
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas()))
        canvasView->setMode(currentMode);
    if (workspaceUI->projectInfoPanel())
        workspaceUI->projectInfoPanel()->setVisible(currentMode == 0);
    if (workspaceUI->canvas())
        workspaceUI->canvas()->setVisible(currentMode != 0);
    if (auto *canvasControls = workspaceUI->workspace()->findChild<QWidget *>(
                QStringLiteral("canvasControls"))) {
        canvasControls->setVisible(currentMode != 0);
    }
    const bool isPairMode = (currentMode == kModePair);
    if (workspaceUI->rightPanel())
        workspaceUI->rightPanel()->setCanvasControlsMode(currentMode);
    if (auto* overlayBtn = workspaceUI->workspace()->findChild<QWidget*>(
        QStringLiteral("pairOverlayButton"))) {
        overlayBtn->setVisible(isPairMode);
    }
    if (!isPairMode && workspaceUI->rightPanel() && workspaceUI->rightPanel()->alignmentTab()) {
        workspaceUI->rightPanel()->alignmentTab()->commitPointPickingIfNeeded(false);
        workspaceUI->rightPanel()->alignmentTab()->cancelPointPickingUi();
    }
    // Boutons d'export et de recadrage uniquement en mode Image finale (kModeExport)
    const bool isExportMode = (currentMode == kModeExport);
    if (auto* cropBtn = workspaceUI->workspace()->findChild<QPushButton*>(
        QStringLiteral("cropButton"))) {
        cropBtn->setVisible(isExportMode);
    }
    if (auto *applyCropBtn = workspaceUI->workspace()->findChild<QPushButton *>(
                QStringLiteral("applyCropButton"))) {
        applyCropBtn->setVisible(isExportMode);
    }
    if (auto *resetCropBtn = workspaceUI->workspace()->findChild<QPushButton *>(
                QStringLiteral("resetCropButton"))) {
        resetCropBtn->setVisible(isExportMode);
    }
    if (auto *exportBtn = workspaceUI->workspace()->findChild<QPushButton *>(
                QStringLiteral("exportImageButton"))) {
        exportBtn->setVisible(isExportMode);
    }
    if (currentMode == kModePair) {
        if (workspaceUI->rightPanel())
            workspaceUI->rightPanel()->showPairTab();
        refreshPairViews();
    }
    updateStatus(tr("Mode : %1").arg(FrontendUtils::MODE_NAMES.at(currentMode)));
}

void MainWindow::refreshRightPanelVisibility()
{
    QTabWidget *tabs = workspaceUI->rightTabs();
    if (!tabs)
        return;
    const bool hasShownTab = hasVisibleParameterTab(tabs);
    const bool showPanel = sideBarVisible && hasShownTab;
    workspaceUI->topToolbars()->setParametersState(hasShownTab, showPanel);
    menuBarManager->setParametersState(hasShownTab, showPanel);
    if (showPanel == !tabs->isHidden())
        return;

    if (!showPanel) {
        m_parametersPanelWidth = tabs->width();
        tabs->hide();
        return;
    }

    tabs->show();
    auto *splitter = qobject_cast<QSplitter *>(tabs->parentWidget());
    if (!splitter || m_parametersPanelWidth <= 0)
        return;

    auto sizes = splitter->sizes();
    const int panelIndex = splitter->indexOf(tabs);
    if (panelIndex <= 0 || panelIndex >= sizes.size())
        return;

    const int centerIndex = panelIndex - 1;
    const int availableWidth = sizes.at(centerIndex) + sizes.at(panelIndex);
    sizes[panelIndex] = qMax(tabs->minimumWidth(), m_parametersPanelWidth);
    sizes[centerIndex] = qMax(0, availableWidth - sizes.at(panelIndex));
    splitter->setSizes(sizes);
}

void MainWindow::refreshProjectInfo(bool reloadReference)
{
    refreshWindowTitle();
    if (!workspaceUI)
        return;
    workspaceUI->updateFromGridState(projectName, projectGrid->state());
    if (RightPanel *right = workspaceUI->rightPanel()) {
        if (MasksTab *masks = right->masksTab()) {
            if (reloadReference)
                masks->reloadReferenceImage(projectGrid->state().referenceImagePath);
            else
                masks->setReferenceImagePath(projectGrid->state().referenceImagePath);
            if (auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
                canvasView->setReferenceOffset(projectGrid->state().referenceOffset);
                canvasView->setReferenceScale(projectGrid->state().referenceScale);
            }
        }
    }

    const bool hasTiles = !projectGrid->state().tilePaths.isEmpty();
    const QString lockedTip = hasTiles ? QString() : tr("Importez d'abord un dossier de tuiles");
    refreshResultNavigation();
    if (auto *runBtn = workspaceUI->workspace()->findChild<QPushButton *>(QStringLiteral("runPipelineButton"))) {
        runBtn->setEnabled(hasTiles);
        runBtn->setToolTip(lockedTip);
    }
}

void MainWindow::refreshResultNavigation()
{
    if (auto *top = workspaceUI ? workspaceUI->topToolbars() : nullptr) {
        // Tuiles reste ouvert dès qu'un projet existe : c'est là qu'on importe les tuiles (#182).
        top->setModeEnabled(kModeGrid, projectCreated || hasResultTiles);
        top->setModeEnabled(kModePair, !m_pairs.isEmpty());
        top->setModeEnabled(kModeSeam, hasSeamResults);
        top->setModeEnabled(kModeExport, hasFinalMosaic);
    }
}

void MainWindow::refreshGrid()
{
    workspaceUI->updateFromGridState(projectName, projectGrid->state());
}

void MainWindow::refreshGridControls()
{
    workspaceUI->updateFromGridState(projectName, projectGrid->state());
}

void MainWindow::chooseTilesDirectory()
{
    const QString directoryPath = QFileDialog::getExistingDirectory(
        this, tr("Sélectionner un dossier de tuiles"), QString(),
        QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
    if (!directoryPath.isEmpty()) {
        applyGridChange(tr("Importer des tuiles"), [this, directoryPath]() {
            projectGrid->importTiles(directoryPath);
        });
    }
}

bool MainWindow::chooseReferenceImage()
{
    const QString path = QFileDialog::getOpenFileName(
        this, tr("Importer une image de référence"), QString(),
        tr("Images (*.tif *.tiff *.png *.jpg *.jpeg *.bmp);;Tous les fichiers (*)"));
    if (!path.isEmpty()) {
        applyGridChange(
            tr("Importer une image de référence"),
            [this, path]() { projectGrid->importReferenceImage(path); },
            false);
    }
    return !projectGrid->state().referenceImagePath.isEmpty();
}

void MainWindow::showReferenceComparison(const QString &referencePath, const QString &tilePath,
                                         const QImage &referenceImage,
                                         const QImage &tileImage)
{
    DialogHelpers::showReferenceComparisonDialog(
        this, referencePath, tilePath, referenceImage, tileImage);
    updateStatus(tr("Comparaison visuelle terminée."));
}

void MainWindow::showGridMessage(const QString &title, const QString &message, bool warning)
{
    if (warning)
        QMessageBox::warning(this, title, message);
    else
        QMessageBox::information(this, title, message);
}

void MainWindow::focusGridValidation()
{
    workspaceUI->pages()->setCurrentWidget(workspaceUI->workspace());
    if (workspaceUI->topToolbars() && workspaceUI->topToolbars()->isModeEnabled(kModeGrid)) {
        setMode(kModeGrid);
    }
    sideBarVisible = true;
    refreshRightPanelVisibility();
    if (RightPanel *right = workspaceUI->rightPanel()) {
        right->showGridTab();
        if (GridTab *gridTab = right->gridTab()) {
            gridTab->focusValidationControls();
        }
    }
}

bool MainWindow::finalizeGridValidation(bool valid, int activeTileCount,
                                        const QStringList &errors, bool interactive,
                                        nlohmann::json *validatedScript)
{
    const ProjectGrid::State &gridState = projectGrid->state();
    if (!valid) {
        if (!interactive)
            focusGridValidation();
        QMessageBox::warning(this, tr("Grille à corriger"), errors.join(QLatin1Char('\n')));
        updateStatus(tr("La grille n'est pas valide : %1 problème(s).").arg(errors.size()));
        return false;
    }

    FrontendNs::ProjectSetupModelClass model;
    nlohmann::json currentScript;
    try {
        model.setSetup(buildCurrentProjectSetup());
        currentScript = model.createBackendScript();
    } catch (const std::exception &exception) {
        projectGrid->invalidateGrid();
        if (!interactive)
            focusGridValidation();
        QMessageBox::warning(this, tr("Configuration invalide"),
            tr("La configuration du pipeline est invalide : %1")
                .arg(QString::fromUtf8(exception.what())));
        updateStatus(tr("La validation de la configuration du pipeline a échoué."));
        return false;
    }

    QString validationMessage = tr("La grille et ses paramètres sont valides.");
    try {
        const auto scriptPath = model.writeBackendScript(currentScript);
        validationMessage += tr("\n\nJSON backend généré :\n%1")
            .arg(QString::fromStdString(IONs::pathToUtf8(scriptPath)));
    } catch (const std::exception &exception) {
        const QString message = tr("Écriture du JSON backend impossible : %1")
            .arg(QString::fromUtf8(exception.what()));
        workspaceUI->appendLog(message);
        projectGrid->invalidateGrid();
        if (!interactive)
            focusGridValidation();
        updateStatus(message);
        QMessageBox::warning(this, tr("Validation de la grille impossible"), message);
        return false;
    }

    updateStatus(tr("Grille validée : %1 tuile(s), %2 × %3.")
        .arg(activeTileCount)
        .arg(gridState.gridRows)
        .arg(gridState.gridColumns));
    if (interactive) {
        QMessageBox::information(this, tr("Grille validée"), validationMessage);
    }
    if (validatedScript) {
        *validatedScript = std::move(currentScript);
    }
    return true;
}

bool MainWindow::tryResumePendingProject(const nlohmann::json &currentScript)
{
    const QString savedScript = std::exchange(pendingResumeScriptJson, QString{});
    if (savedScript.isEmpty())
        return false;

    try {
        const auto savedJson = nlohmann::json::parse(savedScript.toStdString());
        const auto alignedCurrent = scriptWithAllowMissingOverlaps(
            currentScript, scriptAllowsMissingOverlaps(savedJson));
        if (samePipelineConfiguration(alignedCurrent, savedJson)) {
            resumeLoadedProject(savedScript, false);
            return true;
        }
    } catch (const std::exception &exception) {
        workspaceUI->appendLog(tr("Vérification du calcul sauvegardé impossible : %1")
            .arg(QString::fromUtf8(exception.what())));
    }
    const QString message = tr("La reprise sauvegardée est annulée : sa configuration ne correspond pas "
                               "à la grille validée. Vous pouvez lancer un nouveau calcul.");
    workspaceUI->appendLog(message);
    updateStatus(message);
    return false;
}

void MainWindow::handleGridValidation(bool valid, int activeTileCount,
                                      const QStringList &errors)
{
    allowMissingOverlapsForNextRun = pendingScriptAllowsMissingOverlaps(pendingResumeScriptJson);
    const auto resetAllowMissing = qScopeGuard([this]() { allowMissingOverlapsForNextRun = false; });

    nlohmann::json currentScript;
    if (!finalizeGridValidation(valid, activeTileCount, errors, true, &currentScript))
        return;

    tryResumePendingProject(currentScript);
}

void MainWindow::handleTilesImported(const QString &directory, int importedCount)
{
    pipelineRunner->invalidateImageLayers();
    if (importedCount > 0 && workspaceUI->topToolbars()) {
        workspaceUI->topToolbars()->setModeEnabled(1, true); // Tuiles
    }
    setMode(1);
    const QString msg = tr("%1 tuile(s) importée(s) depuis « %2 ».")
        .arg(importedCount).arg(QFileInfo(directory).fileName());
    updateStatus(msg);
    workspaceUI->appendLog(msg, QStringLiteral("success"));
}

void MainWindow::saveProject()
{
    saveProjectToFile();
}

bool MainWindow::saveProjectToFile()
{
    QString path = projectPath;
    if (path.isEmpty()) {
        // Proposé dans <travail>/<projet>/, que l'utilisateur peut quitter : le cache suit la clé, pas le fichier.
        const QString proposedDirectory =
            QString::fromStdString(IONs::pathToUtf8(IONs::projectDirectory(projectName.toStdString())));
        QDir().mkpath(proposedDirectory);
        path = QFileDialog::getSaveFileName(this, tr("Enregistrer le projet"),
            QDir(proposedDirectory).filePath(projectFileStem() + QStringLiteral(".projPolyptik")),
            tr("Projet Polyptik (*.projPolyptik);;JSON (*.json)"));
    }
    if (path.isEmpty())
        return false;
    // Finalise toute saisie de points active avant de sérialiser et de marquer la pile undo propre,
    // afin que l'annulation ultérieure de cette correction rende bien le projet modifié.
    if (workspaceUI && workspaceUI->rightPanel() && workspaceUI->rightPanel()->alignmentTab()) {
        workspaceUI->rightPanel()->alignmentTab()->commitPointPickingIfNeeded(true);
        workspaceUI->rightPanel()->alignmentTab()->cancelPointPickingUi();
    }
    const ProjectGrid::State &gridState = projectGrid->state();
    QString errorMessage;
    nlohmann::json backendScript;
    try {
        backendScript = nlohmann::json::parse(generatePipelineScript(1).toStdString());
    } catch (const std::exception &exception) {
        // Un projet en cours de configuration reste enregistrable sans script exécutable.
        workspaceUI->appendLog(tr("Projet enregistré sans script exécutable : %1")
                                   .arg(QString::fromUtf8(exception.what())),
                               QStringLiteral("warning"));
    }
    if (!ProjectSerializer::saveToFile(
            path, projectName, cacheKey, lastExportDirectory, currentMode, gridState, &errorMessage,
            backendScript, resultsConfiguration, m_assemblyReportJson)) {
        QMessageBox::warning(this, tr("Enregistrement impossible"),
            tr("Le projet n'a pas pu être enregistré : %1").arg(errorMessage));
        return false;
    }
    projectPath = path;
    projectCreated = true;
    workspaceUI->homePage()->setCurrentProjectInfo(
        projectCreated, projectPath, projectName, gridState.tilePaths.size(), false);
    workspaceUI->homePage()->rememberRecentProject(path);
    updateStatus(tr("Projet enregistré : %1").arg(QFileInfo(path).fileName()));
    m_nonUndoableModified = false;
    m_activePickingModified = false;
    if (m_projectUndoStack)
        m_projectUndoStack->setClean();
    projectModified = false;
    refreshWindowTitle();
    return true;
}

bool MainWindow::confirmDiscardUnsavedChanges()
{
    if (!projectModified)
        return true;
    if (unsavedChangesDiscarded) {
        unsavedChangesDiscarded = false;
        return true;
    }

    QMessageBox question(this);
    question.setIcon(QMessageBox::Question);
    question.setWindowTitle(tr("Projet modifié"));
    question.setText(tr("Le projet contient des modifications non enregistrées."));
    question.setInformativeText(tr("Voulez-vous enregistrer les modifications avant de continuer ?"));
    QPushButton *saveButton = question.addButton(tr("Enregistrer"), QMessageBox::AcceptRole);
    QPushButton *discardButton = question.addButton(tr("Ne pas enregistrer"), QMessageBox::DestructiveRole);
    question.addButton(tr("Annuler"), QMessageBox::RejectRole);
    question.setDefaultButton(saveButton);
    question.exec();

    if (question.clickedButton() == saveButton)
        return saveProjectToFile();
    if (question.clickedButton() == discardButton)
        return true;
    return false;
}

void MainWindow::refreshProjectModifiedState()
{
    const bool undoDirty = m_projectUndoStack && !m_projectUndoStack->isClean();
    projectModified = undoDirty || m_nonUndoableModified || m_activePickingModified;
    if (projectModified)
        unsavedChangesDiscarded = false;
    refreshWindowTitle();
}

void MainWindow::markProjectModified()
{
    if (switchingProject || m_insideUndoableCommand)
        return;
    if (m_insidePickingSessionEdit) {
        m_activePickingModified = true;
        refreshProjectModifiedState();
        return;
    }
    m_nonUndoableModified = true;
    refreshProjectModifiedState();
}

void MainWindow::refreshWindowTitle()
{
    const QString baseTitle = tr("Polyptik");
    const QString title = projectCreated
        ? projectName + QStringLiteral("[*] - ") + baseTitle
        : baseTitle + QStringLiteral("[*]");
    setWindowTitle(title);
    setWindowModified(projectModified);
}

std::filesystem::path MainWindow::projectCacheDirectory() const
{
    // Sans projet (fenêtre tout juste ouverte), pas de clé : le cache par défaut, jamais le dossier des photos.
    if (cacheKey.isEmpty())
        return IONs::defaultCacheDirectory();
    return IONs::cacheDirectoryForKey(cacheKey.toStdString());
}

void MainWindow::useProjectCache(const QString &key)
{
    cacheKey = key;
    FrontendUtils::setProjectCacheDirectory(projectCacheDirectory());
}

QString MainWindow::defaultExportDirectory() const
{
    if (!lastExportDirectory.isEmpty())
        return lastExportDirectory;
    return QString::fromStdString(IONs::pathToUtf8(IONs::projectDirectory(projectName.toStdString())));
}

QString MainWindow::projectFileStem() const
{
    return QString::fromStdString(IONs::safeFileStem(projectName.toStdString()));
}

FrontendNs::ProjectSetup MainWindow::buildCurrentProjectSetup() const
{
    const auto& gridState = projectGrid->state();
    FrontendNs::ProjectSetup setup;
    setup.projectName = projectName.toStdString();
    setup.inputDirectory = gridState.tileDirectory.isEmpty()
        ? std::filesystem::current_path()
        : IONs::pathFromUtf8(gridState.tileDirectory.toStdString());
    setup.cacheDirectory = projectCacheDirectory();
    setup.gridRows = gridState.gridRows;
    setup.gridColumns = gridState.gridColumns;
    setup.overlap = qBound(0.01, static_cast<double>(gridState.horizontalOverlap) / 100.0, 0.99);
    setup.verticalOverlap = qBound(0.01, static_cast<double>(gridState.verticalOverlap) / 100.0, 0.99);
    // « Automatique » coché : 0, chaque step applique sa propre règle (5 % de la tuile, 10 % pour overlap-estimation)
    setup.railMargin = gridState.automaticUncertainty ? 0.0 : qMax(0.0, gridState.uncertaintyMargin);
    setup.pipelineChoices = gridState.pipelineChoices;   // méthodes de l'onglet Chaîne
    setup.allowMissingOverlaps = allowMissingOverlapsForNextRun;
    setup.lightGlueModelPath = FrontendUtils::lightGlueModelPath();   // absolu : le script ne dépend pas du dossier courant

    for (int index = 0; index < gridState.gridRows * gridState.gridColumns; ++index) {
        if (index >= gridState.gridTiles.size()) continue;
        const GridTile &tile = gridState.gridTiles.at(index);
        if (tile.empty || tile.path.isEmpty()) continue;
        setup.tiles.push_back({IONs::pathFromUtf8(tile.path.toStdString()),
                               index / gridState.gridColumns,
                               index % gridState.gridColumns});
    }
    return setup;
}

QString MainWindow::generatePipelineScript(int firstStep) const
{
    FrontendNs::ProjectSetupModelClass model;
    model.setSetup(buildCurrentProjectSetup());

    nlohmann::json script = model.createBackendScript();

    const auto steps = FrontendUtils::pipelineSteps(projectGrid->state().pipelineChoices);
    if (firstStep > 1 && firstStep <= static_cast<int>(steps.size())) {
        nlohmann::json completedStepsArray = nlohmann::json::array();
        for (int i = 0; i < firstStep - 1; ++i) {
            completedStepsArray.push_back(steps[static_cast<std::size_t>(i)].technicalName);
        }
        script["run"]["completedSteps"] = completedStepsArray;
        script["run"]["startFromStep"] = steps[static_cast<std::size_t>(firstStep - 1)].technicalName;
    }

    return QString::fromStdString(script.dump(2));
}

void MainWindow::requestPausedRunContinuation()
{
    if (pipelineRunner->isBusy() || !pipelineRunner->isPaused())
        return;

    if (continuingFromValidatedCheckpoint) {
        pipelineRunner->resumeRun();
        return;
    }
    if (projectGrid->state().tilePaths.isEmpty()) {
        QMessageBox::warning(this, tr("Aucune tuile importée"),
            tr("Veuillez importer des tuiles avant de reprendre le pipeline de calcul."));
        return;
    }
    if (!projectGrid->state().gridValidated) {
        QMessageBox::warning(this, tr("Grille non validée"),
            tr("Veuillez valider la grille (onglet Grille, « Valider la grille ») avant de reprendre le calcul."));
        return;
    }
    if (!pipelineRunner->getStartFromStepName().isEmpty()) {
        pipelineRunner->resumeRun();
        return;
    }
    QString scriptJson;
    try {
        scriptJson = generatePipelineScript(1);
    } catch (const std::exception &exception) {
        QMessageBox::critical(this, tr("Erreur de configuration"),
            tr("Impossible de reprendre : pipeline invalide : %1").arg(exception.what()));
        return;
    }
    if (scriptJson.isEmpty())
        return;
    setRunScript(scriptJson);
    pipelineRunner->resumeRun();
}

void MainWindow::requestRun(int firstStep)
{
    startPipeline(firstStep, false);
}

void MainWindow::startPipeline(int firstStep, bool reuseCheckpoints)
{
    allowMissingOverlapsForNextRun = false;
    if (pipelineRunner->isBusy()) {
        updateStatus(tr("Une exécution du pipeline est déjà en cours."));
        return;
    }
    if (pipelineRunner->isPaused()) {
        updateStatus(tr("Un pipeline est en pause. Reprenez-le ou arrêtez-le avant d'en lancer un autre."));
        return;
    }
    // Vérification préalable : au moins une tuile doit être chargée dans la grille.
    if (projectGrid->state().tilePaths.isEmpty()) {
        QMessageBox::warning(this, tr("Aucune tuile importée"),
            tr("Veuillez importer des tuiles avant de lancer le pipeline de calcul."));
        return;
    }
    // Validation automatique de la grille au lancement ; en cas d'erreur, l'utilisateur est redirigé vers l'onglet Grille.
    nlohmann::json validatedScript;
    if (!projectGrid->state().gridValidated) {
        const ProjectGrid::ValidationResult validation = projectGrid->checkAndMarkGridValidated();
        if (!finalizeGridValidation(validation.valid, validation.activeTileCount,
                                    validation.errors, false, &validatedScript)) {
            return;
        }
    }

    auto steps = FrontendUtils::pipelineSteps(projectGrid->state().pipelineChoices);
    if (firstStep == 0) {
        QStringList stepNames;
        stepNames.reserve(static_cast<int>(steps.size()));
        for (const auto &step : steps)
            stepNames.append(step.displayName);
        if (stepNames.isEmpty())
            return;

        bool selected = false;
        const QString chosen = QInputDialog::getItem(
            this, tr("Relancer à partir de…"),
            tr("Étape de départ :"), stepNames, 0, false, &selected);
        if (!selected)
            return;

        const int stepIndex = stepNames.indexOf(chosen);
        if (stepIndex < 0)
            return;
        firstStep = stepIndex + 1;
    }

    if (firstStep < 1 || firstStep > static_cast<int>(steps.size())) {
        updateStatus(tr("Étape de relance invalide."));
        return;
    }
    // Demande confirmation si l'opérateur relance le calcul à partir d'une étape ultérieure. La fenêtre laisse changer
    // les options des étapes recalculées : elles sont enregistrées dans le projet (annulables) avant le lancement.
    if (firstStep > 1) {
        const FrontendNs::PipelineChoices currentChoices = projectGrid->state().pipelineChoices;
        const std::optional<FrontendNs::PipelineChoices> restartChoices =
            DialogHelpers::confirmRunRestart(this, firstStep, currentChoices);
        if (!restartChoices)
            return;
        if (!(*restartChoices == currentChoices)) {
            applyGridChange(tr("Modifier les méthodes de la chaîne"), [this, &restartChoices]() {
                projectGrid->setPipelineChoices(*restartChoices);
            }, false);
            if (!(projectGrid->state().pipelineChoices == *restartChoices))
                return;
            steps = FrontendUtils::pipelineSteps(*restartChoices);
            if (firstStep > static_cast<int>(steps.size())) {
                updateStatus(tr("Étape de relance invalide."));
                return;
            }
        }
    }

    if (pipelineRunner->isBusy()) {
        updateStatus(tr("Une exécution du pipeline est déjà en cours."));
        return;
    }

    // Finalise toute saisie de points active avant la capture du script et la purge d'historique dans runDispatched.
    if (workspaceUI && workspaceUI->rightPanel() && workspaceUI->rightPanel()->alignmentTab()) {
        workspaceUI->rightPanel()->alignmentTab()->commitPointPickingIfNeeded(false);
        workspaceUI->rightPanel()->alignmentTab()->cancelPointPickingUi();
        steps = FrontendUtils::pipelineSteps(projectGrid->state().pipelineChoices);
        if (firstStep > static_cast<int>(steps.size())) {
            updateStatus(tr("Étape de relance invalide."));
            return;
        }
    }

    if (firstStep == 1 && !pendingResumeScriptJson.isEmpty()) {
        if (validatedScript.is_null()) {
            try {
                FrontendNs::ProjectSetupModelClass model;
                model.setSetup(buildCurrentProjectSetup());
                validatedScript = model.createBackendScript();
            } catch (const std::exception& exception) {
                QMessageBox::critical(this, tr("Erreur de configuration"),
                    tr("Pipeline invalide : %1").arg(exception.what()));
                return;
            }
        }
        if (tryResumePendingProject(validatedScript))
            return;
    }

    const int overlapStepNumber = findPipelineStepNumber(steps, "overlap-estimation");
    allowMissingOverlapsForNextRun =
        overlapStepNumber > 0 &&
        (firstStep > overlapStepNumber || reuseCheckpoints) &&
        scriptAllowsMissingOverlaps(resultsConfiguration.script);
    const auto resetAllowMissing = qScopeGuard([this]() { allowMissingOverlapsForNextRun = false; });

    QString scriptJson;
    try {
        scriptJson = generatePipelineScript(firstStep);
    } catch (const std::exception& exception) {
        QMessageBox::critical(this, tr("Erreur de configuration"),
            tr("Pipeline invalide : %1").arg(exception.what()));
        return;
    }
    if (scriptJson.isEmpty()) return;

    // firstStep est déjà borné à [1, steps.size()] plus haut : l'étape de départ existe toujours.
    const QString startStep = QString::fromStdString(steps[static_cast<std::size_t>(firstStep - 1)].technicalName);

    // Transmet la configuration à la façade asynchrone puis démarre le calcul.
    pendingResumeScriptJson.clear();
    setRunScript(scriptJson);
    pipelineRunner->setStartFromStepName(reuseCheckpoints ? QString() : startStep);
    continuingFromValidatedCheckpoint = false;
    pipelineRunner->startRun(firstStep, reuseCheckpoints);
}

void MainWindow::setRunScript(const QString &scriptJson)
{
    // Les scripts transmis ici sont tirés des choix actuels : celui d'un projet rouvert a été comparé à la
    // configuration validée (tryResumePendingProject), et toute modification des choix annule la reprise.
    runPipelineChoices = projectGrid->state().pipelineChoices;
    try {
        runScript = nlohmann::json::parse(scriptJson.toStdString());
    } catch (const std::exception &) {
        runScript = nullptr;
    }
    pipelineRunner->setScriptJson(scriptJson);
}

void MainWindow::showPipelineError(int stepNumber, const QString &stepTechnicalName, const QString &explanation)
{
    // Lors d'une fermeture volontaire de la fenêtre, ne pas bloquer la sortie par une boîte modale.
    if (isClosing)
        return;

    const QString stepLabel = stepTechnicalName.isEmpty()
        ? QString()
        : FrontendUtils::stepDisplayName(stepTechnicalName.toStdString());

    const bool isMissingOverlaps =
        stepTechnicalName == QLatin1String("overlap-estimation") &&
        explanation.contains(QStringLiteral("le recouvrement n'a pas été trouvé"), Qt::CaseInsensitive);
    QString continueWarning;
    if (isMissingOverlaps) {
        const FrontendNs::PipelineChoices &currentChoices = projectGrid->state().pipelineChoices;
        const bool hasOverlapStep =
            findPipelineStepNumber(FrontendUtils::pipelineSteps(currentChoices), "overlap-estimation") > 0;
        if (currentChoices.matchingStep == "lightglue") {
            continueWarning = hasOverlapStep
                ? tr("En continuant, les recouvrements déjà mesurés sont conservés et LightGlue "
                     "tentera d'apparier les paires manquantes à partir du recouvrement nominal de la "
                     "grille (calcul un peu plus long sur ces paires).")
                : tr("En continuant avec le réglage actuel de la grille, LightGlue tentera d'apparier "
                     "les paires à partir du recouvrement nominal (sans estimation préalable du recouvrement).");
        } else {
            continueWarning = tr("Avertissement : avec cette méthode d'appariement, l'absence d'estimation de "
                                 "recouvrement sur ces paires risque de faire échouer l'appariement ou de fausser "
                                 "l'assemblage. Vérifiez attentivement le résultat dans l'onglet Alignement.");
        }
    }

    const DialogHelpers::PipelineErrorInfo info{
        stepNumber,
        stepLabel,
        explanation,
        !m_pairs.isEmpty(),
        isMissingOverlaps,
        continueWarning
    };

    const DialogHelpers::PipelineErrorAction action = DialogHelpers::showPipelineErrorDialog(this, info);
    if (action == DialogHelpers::PipelineErrorAction::OpenLog && workspaceUI->logPanel()) {
        workspaceUI->pages()->setCurrentWidget(workspaceUI->workspace());
        setLogVisible(true);
        workspaceUI->logPanel()->setFocus();
    } else if (action == DialogHelpers::PipelineErrorAction::OpenAlignment) {
        setMode(kModePair);
    } else if (action == DialogHelpers::PipelineErrorAction::ContinueWithNominalOverlap) {
        continueAfterMissingOverlaps();
    }
}

void MainWindow::continueAfterMissingOverlaps()
{
    if (!pipelineRunner || pipelineRunner->isBusy() || pipelineRunner->isPaused())
        return;

    const auto steps = FrontendUtils::pipelineSteps(projectGrid->state().pipelineChoices);
    const int overlapStepNumber = findPipelineStepNumber(steps, "overlap-estimation");
    int startStepNumber = overlapStepNumber;
    if (overlapStepNumber <= 0) {
        if (steps.size() < 2 || steps[0].technicalName != "import") {
            updateStatus(tr("Impossible de poursuivre : la chaîne actuelle ne contient pas d'étape de reprise valide."));
            return;
        }
        startStepNumber = 2;
    }

    allowMissingOverlapsForNextRun = overlapStepNumber > 0;
    const auto resetAllowMissing = qScopeGuard([this]() { allowMissingOverlapsForNextRun = false; });
    QString scriptJson;
    try {
        scriptJson = generatePipelineScript(startStepNumber);
    } catch (const std::exception &exception) {
        QMessageBox::critical(this, tr("Erreur de configuration"),
            tr("Pipeline invalide : %1").arg(exception.what()));
        return;
    }
    if (scriptJson.isEmpty())
        return;

    const QString startStepName =
        QString::fromStdString(steps[static_cast<std::size_t>(startStepNumber - 1)].technicalName);
    pendingResumeScriptJson.clear();
    setRunScript(scriptJson);
    pipelineRunner->setStartFromStepName(startStepName);
    continuingFromValidatedCheckpoint = false;
    pipelineRunner->startRun(startStepNumber, false);
}

void MainWindow::runWhenPipelineIdle(const QString &waitMessage, const std::function<void()> &action)
{
    auto *waitDialog = new QProgressDialog(waitMessage, tr("Rester dans l'espace de travail"), 0, 0, this);
    waitDialog->setWindowTitle(tr("Retour à l'accueil"));
    waitDialog->setWindowModality(Qt::WindowModal);
    waitDialog->setMinimumDuration(0);
    waitDialog->setAttribute(Qt::WA_DeleteOnClose);

    // La boîte est le contexte des connexions. Sa fermeture annule la navigation et sa destruction
    // déconnecte les signaux du moteur.
    connect(waitDialog, &QProgressDialog::canceled, waitDialog, &QWidget::close);

    const auto finish = [this, waitDialog, action]() {
        if (!waitDialog->isVisible() || pipelineRunner->isBusy())
            return;
        waitDialog->hide();
        waitDialog->deleteLater();
        action();
    };

    connect(pipelineRunner, &PipelineRunnerClass::pausedStateChanged, waitDialog,
            [finish](bool isPaused) {
                if (isPaused)
                    finish();
            });
    connect(pipelineRunner, &PipelineRunnerClass::runCancelled, waitDialog, finish);
    connect(pipelineRunner, &PipelineRunnerClass::runFinished, waitDialog, finish);
    connect(pipelineRunner, &PipelineRunnerClass::savedResultsLoaded, waitDialog,
            [this, waitDialog, finish]() {
                if (!waitDialog->isVisible())
                    return;
                // Le gestionnaire de restauration peut avoir déclenché une reprise automatique.
                if (pipelineRunner->isRunning()) {
                    waitDialog->setLabelText(tr("Mise en pause du pipeline après l'étape en cours…\n"
                                                "Veuillez patienter."));
                    pipelineRunner->pauseRun();
                    return;
                }
                finish();
            });
    waitDialog->show();
}

void MainWindow::setLogVisible(bool visible)
{
    // Un changement explicite (menu, « − », bouton Journal, lancement d'un calcul) annule la restauration attendue par Tab.
    logHiddenByTab = false;
    if (!visible) {
        if (QWidget *focused = focusWidget(); focused && workspaceUI->logPanel()->isAncestorOf(focused))
            focused->clearFocus();
    }
    workspaceUI->logPanel()->setVisible(visible);
    menuBarManager->setLogVisible(visible);
    if (WorkspaceStatusBar *bar = workspaceUI->workspaceStatusBar())
        bar->setLogOpenButtonVisible(!visible);
}

void MainWindow::updateStatus(const QString &message)
{
    if (workspaceUI && workspaceUI->statusLabel())
        workspaceUI->statusLabel()->setText(message);
    statusBar()->showMessage(message, 5000);
}

void MainWindow::updateProgress(
    const QString& stepName,
    int percentage)
{
    if (!workspaceUI)
        return;
    if (QLabel *stepLabel = workspaceUI->currentStepLabel())
        stepLabel->setText(stepName);

    QProgressBar* bar = workspaceUI->progressBar();
    if (!bar)
        return;

    QWidget *barParent = bar->parentWidget();
    QLabel* percentLabel = barParent
        ? barParent->findChild<QLabel*>(QStringLiteral("progressPercentLabel"))
        : nullptr;

    // Une valeur négative indique une opération dont la durée
    // ou le nombre d'éléments restants n'est pas connu.
    if (percentage < 0 && m_exportInProgress) {
        bar->setRange(0, 0);

        if (percentLabel)
            percentLabel->setText(QStringLiteral("…"));

        return;
    }

    const int boundedPercentage = qBound(0, percentage, 100);

    bar->setRange(0, 100);
    bar->setValue(boundedPercentage);

    if (percentLabel)
        percentLabel->setText(
            QStringLiteral("%1 %").arg(boundedPercentage));
}


bool MainWindow::toggleParametersWithTab()
{
    if (!workspaceUI || !workspaceUI->pages() || workspaceUI->pages()->currentIndex() == 0)
        return false;
    if (!hasVisibleParameterTab(workspaceUI->rightTabs()))
        return false;
    setParametersVisible(!sideBarVisible);

    // Tab restaure uniquement un journal qu'il avait lui-même masqué.
    if (!sideBarVisible) {
        // Conserver une restauration en attente si le journal
        // est déjà masqué par un précédent appui sur Tab.
        if (!workspaceUI->logPanel()->isHidden()) {
            setLogVisible(false);
            logHiddenByTab = true;
        }
    }
    else if (logHiddenByTab) {
        setLogVisible(true);
    }
    return true;
}

bool MainWindow::focusNextPrevChild(bool next)
{
    // Les contrôles remontent Tab jusqu'à la fenêtre ; dans un champ de saisie, il passe au champ suivant.
    QWidget *focused = focusWidget();
    const bool editing = qobject_cast<QLineEdit *>(focused) || qobject_cast<QAbstractSpinBox *>(focused);
    if (next && !editing && toggleParametersWithTab())
        return true;
    return QMainWindow::focusNextPrevChild(next);
}

void MainWindow::keyPressEvent(QKeyEvent *event)
{
    // Tab avec modificateur (Ctrl+Tab) n'est pas détourné par la navigation du focus et arrive ici.
    if (event->key() == Qt::Key_Tab && toggleParametersWithTab()) {
        event->accept();
        return;
    }
    // Raccourci clavier (touche C) : active l'outil de recadrage uniquement en mode Image finale (kModeExport).
    if (event->key() == Qt::Key_C &&
        event->modifiers() == Qt::NoModifier &&
        currentMode == kModeExport &&
        workspaceUI) {
        if (auto* cropBtn =
            workspaceUI->workspace()->findChild<QPushButton*>(
                QStringLiteral("cropButton"))) {
            cropBtn->setChecked(true);
            event->accept();
            return;
        }
    }
    // La sélection est exprimée dans le repère du mode Image finale.
    if (currentMode == kModeExport &&
        (event->key() == Qt::Key_Return ||
            event->key() == Qt::Key_Enter)) {
        if (auto* canvas = dynamic_cast<ArtworkCanvas*>(
            workspaceUI ? workspaceUI->canvas() : nullptr)) {
            if (canvas->canApplyCrop()) {
                canvas->applyCrop();
                updateStatus(tr("Recadrage validé et appliqué à l'image."));
                event->accept();
                return;
            }
        }
    }
    // Échap quitte la saisie ou la paire sélectionnée en Alignement,
// ou annule une sélection visible en Image finale.
    if (event->key() == Qt::Key_Escape) {
        if (auto* canvas = dynamic_cast<ArtworkCanvas*>(
            workspaceUI ? workspaceUI->canvas() : nullptr)) {

            if (currentMode == kModePair) {
                if (canvas->isPickingPoints()) {
                    emit canvas->pointPickingCancelled();
                    canvas->stopPointPicking();
                    event->accept();
                    return;
                }

                if (canvas->isSinglePairShown()) {
                    canvas->setPairOverlayMode(false);
                    canvas->setPairIsolated(false);
                    updateStatus(
                        tr("Vue Alignement : toutes les tuiles et leurs paires."));
                    event->accept();
                    return;
                }
            }
            if (currentMode == kModeExport && canvas->canApplyCrop()) {
                canvas->cancelCropSelection();
                updateStatus(tr("Sélection de recadrage annulée."));
                event->accept();
                return;
            }
        }
    }
    QMainWindow::keyPressEvent(event);
}

// Sécurise la fermeture : si un calcul est en cours dans le QThread secondaire,
// demande confirmation à l'opérateur avant d'ordonner l'arrêt du worker pour éviter
// un arrêt brutal en pleine écriture de fichier ou une fuite de ressources.
void MainWindow::closeEvent(QCloseEvent *event)
{
    // Si la fermeture a déjà été ordonnée, on n'accepte qu'une fois le worker arrêté.
    if (isClosing) {
        if (pipelineRunner && pipelineRunner->isBusy()) {
            event->ignore();
            return;
        }
        event->accept();
        return;
    }

    if (!confirmDiscardUnsavedChanges()) {
        event->ignore();
        return;
    }

    if (pipelineRunner && pipelineRunner->isBusy()) {
        const bool wasRunning = pipelineRunner->isRunning();
        if (wasRunning) {
            const QMessageBox::StandardButton reply = QMessageBox::question(
                this,
                tr("Calcul en cours"),
                tr("Un calcul du pipeline est en cours d'exécution.\n"
                   "Voulez-vous vraiment l'interrompre et quitter l'application ?"),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No);

            if (reply != QMessageBox::Yes) {
                event->ignore();
                return;
            }
        }

        // La boîte modale a sa propre boucle d'événements : le pipeline a pu s'y terminer entre-temps.
        if (!pipelineRunner->isBusy()) {
            event->accept();
            return;
        }

        // Empêche la fermeture immédiate de la fenêtre
        event->ignore();
        isClosing = true;
        setEnabled(false); // Bloque les entrées utilisateur sur la fenêtre

        // Affiche une boîte de dialogue indiquant que l'opération en cours doit se terminer
        const QString waitText = pipelineRunner->isRunning()
            ? tr("Arrêt du pipeline après l'étape en cours...\nVeuillez patienter.")
            : tr("Chargement des résultats enregistrés en cours...\nVeuillez patienter.");
        auto *progressDialog = new QProgressDialog(waitText, QString(), 0, 0, this);
        progressDialog->setWindowTitle(tr("Fermeture"));
        progressDialog->setWindowModality(Qt::WindowModal);
        progressDialog->setCancelButton(nullptr);
        progressDialog->setAttribute(Qt::WA_DeleteOnClose);
        progressDialog->show();

        // Ferme définitivement la fenêtre dès que le thread backend s'est arrêté (une seule fois).
        auto finalized = std::make_shared<bool>(false);
        auto finalizeClose = [this, progressDialog, finalized]() {
            if (*finalized || (pipelineRunner && pipelineRunner->isBusy()))
                return;
            *finalized = true;
            progressDialog->close();
            this->close();
        };

        connect(pipelineRunner, &PipelineRunnerClass::runCancelled, progressDialog, finalizeClose);
        connect(pipelineRunner, &PipelineRunnerClass::runFinished, progressDialog, finalizeClose);
        connect(pipelineRunner, &PipelineRunnerClass::savedResultsLoaded, progressDialog, finalizeClose);

        if (pipelineRunner->isRunning())
            pipelineRunner->cancelRun();
        if (!pipelineRunner->isBusy())
            finalizeClose();
        return;
    }

    event->accept();
}

void MainWindow::setupUndoConnections()
{
    if (auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr)) {
        connect(canvasView, &ArtworkCanvas::pointPickingStarted, this, [this]() {
            m_redoPickingCancellation = false;
            if (m_pickingUndoStack)
                m_pickingUndoStack->clear();
            updateActiveUndoStack();
        });
        connect(canvasView, &ArtworkCanvas::pointPickingStopped, this, [this]() {
            m_redoPickingCancellation = false;
            m_activePickingModified = false;
            if (m_pickingUndoStack)
                m_pickingUndoStack->clear();
            updateActiveUndoStack();
            if (!switchingProject)
                refreshProjectModifiedState();
        });
        connect(canvasView, &ArtworkCanvas::pointPickingEdited, this,
                [this, canvasView](const QString &description,
                                   const ArtworkCanvas::PointPickingState &before,
                                   const ArtworkCanvas::PointPickingState &after) {
                    if (m_restoringUndoState || !m_pickingUndoStack)
                        return;
                    m_redoPickingCancellation = false;
                    m_pickingUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
                        description,
                        [this, canvasView, before, description]() {
                            if (!canvasView->isPickingPoints())
                                return;
                            canvasView->setPointPickingState(before);
                            updateStatus(tr("Annulé : %1").arg(description));
                        },
                        [this, canvasView, after, description]() {
                            if (!canvasView->isPickingPoints())
                                return;
                            canvasView->setPointPickingState(after);
                            updateStatus(tr("Rétabli : %1").arg(description));
                        }));
                });
        connect(canvasView, &ArtworkCanvas::referenceOffsetEdited, this, [this, canvasView](QPointF after) {
            const QPointF before = projectGrid->state().referenceOffset;
            if (before == after)
                return;
            const auto apply = [this, canvasView](QPointF offset) {
                projectGrid->setReferenceOffset(offset);
                canvasView->setReferenceOffset(offset);
                if (!m_projectUndoStack)
                    markProjectModified();
            };
            apply(after);
            if (m_projectUndoStack)
                m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
                    tr("Déplacer la référence"), [apply, before]() { apply(before); },
                    [apply, after]() { apply(after); }));
        });
        connect(canvasView, &ArtworkCanvas::referenceScaleEdited, this, [this, canvasView](qreal after) {
            const double before = projectGrid->state().referenceScale;
            if (before == after)
                return;
            const auto apply = [this, canvasView](double scale) {
                projectGrid->setReferenceScale(scale);
                canvasView->setReferenceScale(scale);
                if (!m_projectUndoStack)
                    markProjectModified();
            };
            apply(after);
            // Les pas successifs du champ forment une seule entrée d'historique.
            if (m_projectUndoStack)
                m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
                    tr("Modifier l'échelle de la référence"), [apply, before]() { apply(before); },
                    [apply, after]() { apply(after); }, true, nullptr, kMergeReferenceScale));
        });
        connect(canvasView, &ArtworkCanvas::cropStateEdited, this,
                [this, canvasView](const QString &description,
                                   const ArtworkCanvas::MosaicCropState &before,
                                   const ArtworkCanvas::MosaicCropState &after) {
                    if (m_restoringUndoState || !m_projectUndoStack || (pipelineRunner && pipelineRunner->isBusy()))
                        return;
                    m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
                        description,
                        [this, canvasView, before, description]() {
                            m_restoringUndoState = true;
                            const auto restoreGuard = qScopeGuard([this]() { m_restoringUndoState = false; });
                            canvasView->setMosaicCropState(before);
                            updateStatus(tr("Annulé : %1").arg(description));
                        },
                        [this, canvasView, after, description]() {
                            m_restoringUndoState = true;
                            const auto restoreGuard = qScopeGuard([this]() { m_restoringUndoState = false; });
                            canvasView->setMosaicCropState(after);
                            updateStatus(tr("Rétabli : %1").arg(description));
                        }));
                });
    }
}

void MainWindow::updateActiveUndoStack()
{
    if (!m_undoGroup)
        return;
    const bool inWorkspace = workspaceUI && workspaceUI->pages() && workspaceUI->pages()->currentIndex() != 0;
    const bool pipelineBusy = pipelineRunner && pipelineRunner->isBusy();
    if (!inWorkspace || pipelineBusy) {
        m_undoGroup->setActiveStack(nullptr);
        updateRedoAction();
        return;
    }
    auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr);
    if (canvasView && canvasView->isPickingPoints()) {
        m_undoGroup->setActiveStack(m_pickingUndoStack);
    } else {
        m_undoGroup->setActiveStack(m_projectUndoStack);
    }
    updateRedoAction();
}

QUndoStack *MainWindow::redoStack() const
{
    auto *activeStack = m_undoGroup->activeStack();
    if (activeStack == m_pickingUndoStack && m_redoPickingCancellation)
        return m_projectUndoStack;
    return activeStack;
}

void MainWindow::updateRedoAction()
{
    const auto *stack = redoStack();
    const QString text = stack ? stack->redoText() : QString();
    m_redoAction->setEnabled(stack && stack->canRedo());
    m_redoAction->setText(text.isEmpty() ? tr("Rétablir") : tr("Rétablir %1").arg(text));
}

void MainWindow::clearUndoHistory()
{
    m_redoPickingCancellation = false;
    if (m_pickingUndoStack)
        m_pickingUndoStack->clear();
    if (m_projectUndoStack)
        m_projectUndoStack->clear();
    updateActiveUndoStack();
}

MainWindow::PipelineViewSnapshot MainWindow::capturePipelineViewSnapshot() const
{
    PipelineViewSnapshot snapshot;
    snapshot.pairs = m_pairs;
    snapshot.currentPairIndex = m_currentPairIndex;
    snapshot.mosaicFilePath = mosaicFilePath;
    snapshot.exportedMosaicFilePath = exportedMosaicFilePath;
    snapshot.exportedMosaicAssemblyId = m_exportedMosaicAssemblyId;
    snapshot.assemblyReportJson = m_assemblyReportJson;
    snapshot.pipelineResultsStale = pipelineResultsStale;
    snapshot.hasFinalMosaic = hasFinalMosaic;
    snapshot.resultsNeedRecalculation = resultsNeedRecalculation;
    snapshot.validResultStepCount = validResultStepCount;
    snapshot.pendingResumeScriptJson = pendingResumeScriptJson;
    snapshot.savedLoadResume = savedLoad.resume;
    snapshot.continuingFromValidatedCheckpoint = continuingFromValidatedCheckpoint;
    snapshot.appliedManualCorrections = appliedManualCorrections;
    snapshot.resultsConfiguration = resultsConfiguration;
    if (auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr)) {
        snapshot.seams = canvasView->seamLines();
        snapshot.resultTiles = canvasView->resultTiles();
        snapshot.cropState = canvasView->mosaicCropState();
        snapshot.originalMosaicPreview = canvasView->originalMosaicPreview();
        snapshot.excludedMaskOverlay = canvasView->excludedMaskOverlay();
        snapshot.excludedMaskVisible = canvasView->isExcludedMaskVisible();
        snapshot.imageLayers = canvasView->imageLayersList();
        snapshot.imageLayerBounds = canvasView->imageLayerBoundsRect();
    }
    if (TopToolbars *top = workspaceUI ? workspaceUI->topToolbars() : nullptr) {
        snapshot.exportVisible = top->isExportVisible();
    }
    return snapshot;
}

void MainWindow::restoreProjectSnapshot(const ProjectGrid::State &gridState,
                                        const PipelineViewSnapshot &results,
                                        const QString &statusMessage)
{
    m_restoringUndoState = true;
    m_insideUndoableCommand = true;
    const auto restoreGuard = qScopeGuard([this]() {
        m_restoringUndoState = false;
        m_insideUndoableCommand = false;
    });
    projectGrid->setState(gridState, true);
    m_pairs = results.pairs;
    m_currentPairIndex = results.currentPairIndex;
    pipelineResultsStale = results.pipelineResultsStale;
    resultsNeedRecalculation = results.resultsNeedRecalculation;
    validResultStepCount = results.validResultStepCount;
    appliedManualCorrections = results.appliedManualCorrections;
    resultsConfiguration = results.resultsConfiguration;
    hasResultTiles = !results.resultTiles.isEmpty();
    hasSeamResults = !results.seams.isEmpty();
    hasFinalMosaic = results.hasFinalMosaic || !results.originalMosaicPreview.isNull();
    pendingResumeScriptJson = results.pendingResumeScriptJson;
    savedLoad.resume = results.savedLoadResume;
    continuingFromValidatedCheckpoint = results.continuingFromValidatedCheckpoint;
    mosaicFilePath = results.mosaicFilePath;
    exportedMosaicFilePath = results.exportedMosaicFilePath;
    m_exportedMosaicAssemblyId = results.exportedMosaicAssemblyId;
    m_assemblyReportJson = results.assemblyReportJson;
    if (workspaceUI) {
        if (auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
            canvasView->setSeamLines(results.seams);
            canvasView->setAlignmentOverview(results.resultTiles, results.pairs, !results.pairs.isEmpty());
            canvasView->restoreMosaicPreview(results.originalMosaicPreview, results.cropState);
            const QString displayPath =
                (!exportedMosaicFilePath.isEmpty() && QFileInfo::exists(exportedMosaicFilePath))
                    ? exportedMosaicFilePath
                    : mosaicFilePath;
            canvasView->setMosaicFilePath(displayPath);
            workspaceUI->setImageLayers(results.imageLayers, results.imageLayerBounds);
            if (RightPanel *right = workspaceUI->rightPanel()) {
                if (MasksTab *masks = right->masksTab()) {
                    masks->setExcludedMaskOverlay(results.excludedMaskOverlay);
                    canvasView->setExcludedMaskVisible(results.excludedMaskVisible);
                }
            }
        }
        if (TopToolbars *top = workspaceUI->topToolbars()) {
            top->setExportVisible(results.exportVisible);
        }
    }
    refreshPairViews();
    refreshProjectInfo();
    updateStatus(statusMessage);
}

void MainWindow::restoreGridOnlySnapshot(const ProjectGrid::State &gridState,
                                         const QString &statusMessage,
                                         bool reloadReference)
{
    m_restoringUndoState = true;
    m_insideUndoableCommand = true;
    const auto restoreGuard = qScopeGuard([this]() {
        m_restoringUndoState = false;
        m_insideUndoableCommand = false;
    });
    projectGrid->setState(gridState, true);
    resultsNeedRecalculation = !finalMosaicMatchesChoices();
    refreshManualCorrectionState();
    refreshProjectInfo(reloadReference);
    updateStatus(statusMessage);
}

void MainWindow::handleProjectCacheCleared()
{
    // Le cache du projet vient d'être vidé : les TIFF intermédiaires/finaux et checkpoints ne sont plus sur disque.
    mosaicFilePath.clear();
    exportedMosaicFilePath.clear();
    m_exportedMosaicAssemblyId.clear();
    m_assemblyReportJson.clear();
    validResultStepCount = 0;
    resultsConfiguration = {};
    pendingResumeScriptJson.clear();
    savedLoad = {};
    continuingFromValidatedCheckpoint = false;
    hasFinalMosaic = false;
    resultsNeedRecalculation = false;
    pipelineRunner->invalidateImageLayers();
    if (auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr)) {
        canvasView->setMosaicPreview(QImage());
        canvasView->setMosaicFilePath(QString());
        canvasView->refreshPyramidCache();
    }
    if (TopToolbars *top = workspaceUI ? workspaceUI->topToolbars() : nullptr) {
        top->setExportVisible(false);
    }
    refreshResultNavigation();
    if (TopToolbars *top = workspaceUI ? workspaceUI->topToolbars() : nullptr) {
        if (!top->isModeEnabled(currentMode)) {
            setMode(projectCreated ? kModeGrid : 0);
        }
    }
    if ((m_projectUndoStack && !m_projectUndoStack->isClean()) || m_activePickingModified)
        m_nonUndoableModified = true;
    clearUndoHistory();
    refreshProjectModifiedState();
    refreshManualCorrectionState();
}

bool MainWindow::hasResultsToInvalidate() const
{
    // Résultats d'un projet rouvert encore en lecture : une grille modifiée avant la fin les ferait ignorer.
    const bool savedResultsLoading = savedLoad.expectedSteps > 0 && !pipelineResultsStale;
    return hasResultTiles || !m_pairs.isEmpty() || hasSeamResults || hasFinalMosaic ||
           !pendingResumeScriptJson.isEmpty() || savedLoad.resume || savedResultsLoading;
}

bool MainWindow::finalMosaicMatchesChoices() const
{
    return hasFinalMosaic && resultsConfiguration.script.is_object() &&
           resultsConfiguration.choices == projectGrid->state().pipelineChoices;
}

void MainWindow::applyGridChange(const QString &description, const std::function<void()> &operation,
                                 bool invalidatesResults, int mergeId)
{
    allowMissingOverlapsForNextRun = false;
    if (m_restoringUndoState) {
        if (operation)
            operation();
        return;
    }
    if (invalidatesResults && pipelineRunner && pipelineRunner->isBusy()) {
        refreshGridControls();
        updateStatus(tr("Attendez la fin du calcul ou du chargement avant de modifier la grille."));
        return;
    }
    if (invalidatesResults && hasResultsToInvalidate()) {
        const bool confirmed = m_invalidationConfirmer
            ? m_invalidationConfirmer(description)
            : DialogHelpers::confirmPipelineInvalidation(this, description);
        if (!confirmed) {
            // Rétablit visuellement les contrôles (champs, cases à cocher) à leur valeur précédente.
            refreshGridControls();
            updateStatus(tr("Modification annulée : les résultats du pipeline sont conservés."));
            return;
        }
    }
    const ProjectGrid::State beforeGrid = projectGrid->state();
    if (!invalidatesResults) {
        {
            m_insideUndoableCommand = true;
            const auto guard = qScopeGuard([this]() { m_insideUndoableCommand = false; });
            if (operation)
                operation();
        }
        const ProjectGrid::State afterGrid = projectGrid->state();
        if (afterGrid == beforeGrid)
            return;
        const bool referenceChanged = (afterGrid.referenceImagePath != beforeGrid.referenceImagePath);
        if (m_projectUndoStack) {
            auto beforeGridPtr = std::make_shared<ProjectGrid::State>(beforeGrid);
            auto afterGridPtr = std::make_shared<ProjectGrid::State>(afterGrid);
            m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
                description,
                [this, beforeGridPtr, description, referenceChanged]() {
                    restoreGridOnlySnapshot(*beforeGridPtr, tr("Annulé : %1").arg(description), referenceChanged);
                },
                [this, afterGridPtr, description, referenceChanged]() {
                    restoreGridOnlySnapshot(*afterGridPtr, tr("Rétabli : %1").arg(description), referenceChanged);
                },
                true, nullptr, mergeId));
        }
        return;
    }

    const PipelineViewSnapshot beforeResults = capturePipelineViewSnapshot();
    {
        m_insideUndoableCommand = true;
        const auto guard = qScopeGuard([this]() { m_insideUndoableCommand = false; });
        if (operation)
            operation();
    }
    const ProjectGrid::State afterGrid = projectGrid->state();
    const PipelineViewSnapshot afterResults = capturePipelineViewSnapshot();
    if (afterGrid == beforeGrid)
        return;

    if (m_projectUndoStack) {
        auto beforeGridPtr = std::make_shared<ProjectGrid::State>(beforeGrid);
        auto beforeResultsPtr = std::make_shared<PipelineViewSnapshot>(beforeResults);
        auto afterGridPtr = std::make_shared<ProjectGrid::State>(afterGrid);
        auto afterResultsPtr = std::make_shared<PipelineViewSnapshot>(afterResults);
        m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
            description,
            [this, beforeGridPtr, beforeResultsPtr, description]() {
                restoreProjectSnapshot(*beforeGridPtr, *beforeResultsPtr, tr("Annulé : %1").arg(description));
            },
            [this, afterGridPtr, afterResultsPtr, description]() {
                restoreProjectSnapshot(*afterGridPtr, *afterResultsPtr, tr("Rétabli : %1").arg(description));
            },
            true, nullptr, mergeId));
    }
}

void MainWindow::renameProject(const QString &newName)
{
    if (pipelineRunner && pipelineRunner->isBusy()) {
        updateStatus(tr("Attendez la fin du calcul ou du chargement avant de renommer le projet."));
        if (workspaceUI && workspaceUI->centerArea())
            workspaceUI->centerArea()->setProjectNameText(projectName);
        return;
    }
    const QString trimmed = newName.trimmed();
    if (trimmed.isEmpty() || trimmed == projectName)
        return;
    const QString oldName = projectName;
    const auto applyName = [this](const QString &name, const QString &status) {
        projectName = name;
        if (workspaceUI && workspaceUI->centerArea()) {
            workspaceUI->centerArea()->setProjectNameText(name);
        }
        if (workspaceUI && workspaceUI->homePage()) {
            workspaceUI->homePage()->setCurrentProjectInfo(
                projectCreated, projectPath, projectName, projectGrid->state().tilePaths.size());
        }
        refreshProjectInfo();
        updateStatus(status);
    };

    applyName(trimmed, tr("Projet renommé : %1").arg(trimmed));
    if (!m_restoringUndoState && m_projectUndoStack) {
        const QString label = tr("Renommer le projet");
        m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
            label,
            [this, applyName, oldName, label]() {
                m_restoringUndoState = true;
                const auto restoreGuard = qScopeGuard([this]() { m_restoringUndoState = false; });
                applyName(oldName, tr("Annulé : %1 (%2)").arg(label, oldName));
            },
            [this, applyName, trimmed, label]() {
                m_restoringUndoState = true;
                const auto restoreGuard = qScopeGuard([this]() { m_restoringUndoState = false; });
                applyName(trimmed, tr("Rétabli : %1 (%2)").arg(label, trimmed));
            }));
    }
}

void MainWindow::recordCompletedPointPicking(int pairIndex, const FrontendUtils::PairAlignmentInfo &beforePair,
                                             const std::vector<FrontendNs::ManualCorrection> &beforeCorrections)
{
    if (m_restoringUndoState || !m_projectUndoStack || pairIndex < 0 || pairIndex >= m_pairs.size())
        return;
    m_activePickingModified = false;
    const auto afterCorrections = projectGrid->state().pipelineChoices.manualCorrections;
    if (beforeCorrections == afterCorrections) {
        refreshProjectModifiedState();
        return;
    }

    const auto afterPair = m_pairs.at(pairIndex);
    const auto apply = [this, pairIndex](const FrontendUtils::PairAlignmentInfo &pair,
                                        const std::vector<FrontendNs::ManualCorrection> &corrections) {
        if (pairIndex >= m_pairs.size() || m_pairs.at(pairIndex).tileIndexA != pair.tileIndexA
            || m_pairs.at(pairIndex).tileIndexB != pair.tileIndexB)
            return;
        m_restoringUndoState = true;
        m_insideUndoableCommand = true;
        const auto restoreGuard = qScopeGuard([this]() {
            m_restoringUndoState = false;
            m_insideUndoableCommand = false;
        });
        auto choices = projectGrid->state().pipelineChoices;
        choices.manualCorrections = restorePairCorrection(std::move(choices.manualCorrections), corrections, pair);
        m_pairs[pairIndex] = pair;
        projectGrid->setPipelineChoices(choices);
        refreshEditedPairViews(pairIndex);
    };
    using ManualCorrectionList = std::decay_t<decltype(beforeCorrections)>;
    auto beforeCorrPtr = std::make_shared<ManualCorrectionList>(beforeCorrections);
    auto afterCorrPtr = std::make_shared<ManualCorrectionList>(afterCorrections);
    m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
        tr("Corriger manuellement la paire %1").arg(afterPair.pairLabel()),
        [apply, beforePair, beforeCorrPtr]() { apply(beforePair, *beforeCorrPtr); },
        [apply, afterPair, afterCorrPtr]() { apply(afterPair, *afterCorrPtr); }));
}

void MainWindow::recordCancelledPointPicking(int pairIndex,
                                             const QVector<QPointF> &pointsInA,
                                             const QVector<QPointF> &pointsInB,
                                             const std::optional<QPointF> &pendingPointInA)
{
    if (m_restoringUndoState || !m_projectUndoStack || pairIndex < 0 || pairIndex >= m_pairs.size())
        return;
    // L'appelant a déjà annulé la saisie : ces valeurs représentent l'état d'origine,
    // même si tous les points de la version éditée avaient été retirés.
    const auto originalPair = m_pairs.at(pairIndex);
    const auto originalCorrections = projectGrid->state().pipelineChoices.manualCorrections;
    auto originalCorrPtr =
        std::make_shared<std::decay_t<decltype(originalCorrections)>>(originalCorrections);
    const QString label = tr("Annuler le placement de points");
    m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
        label,
        [this, pairIndex, pointsInA, pointsInB, pendingPointInA, label]() {
            resumePointPicking(pairIndex, pointsInA, pointsInB, pendingPointInA);
            m_redoPickingCancellation = m_undoGroup->activeStack() == m_pickingUndoStack;
            updateRedoAction();
            updateStatus(tr("Annulé : %1").arg(label));
        },
        [this, pairIndex, originalPair, originalCorrPtr, label]() {
            if (pairIndex >= m_pairs.size() || m_pairs.at(pairIndex).tileIndexA != originalPair.tileIndexA
                || m_pairs.at(pairIndex).tileIndexB != originalPair.tileIndexB)
                return;
            if (auto *alignTab = workspaceUI->rightPanel()->alignmentTab())
                alignTab->cancelPointPickingUi();
            revertManualPairEdit(pairIndex, originalPair, *originalCorrPtr);
            updateStatus(tr("Rétabli : %1").arg(label));
        }));
}

void MainWindow::resumePointPicking(int pairIndex,
                                      const QVector<QPointF> &pointsInA,
                                      const QVector<QPointF> &pointsInB,
                                      const std::optional<QPointF> &pendingPointInA)
{
    if (pairIndex < 0 || pairIndex >= m_pairs.size())
        return;
    setMode(kModePair);
    selectPair(pairIndex);
    if (RightPanel *right = workspaceUI ? workspaceUI->rightPanel() : nullptr) {
        if (AlignmentTab *alignTab = right->alignmentTab()) {
            alignTab->resumeInteractiveCorrection(pointsInA, pointsInB, pendingPointInA);
        }
    }
}
