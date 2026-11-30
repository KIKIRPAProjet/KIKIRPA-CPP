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

#include "artworkcanvas.h"
#include "core/pipeline/pipeline_builder.h"
#include "dialog_helpers.h"
#include "frontendutils.h"
#include "homepage.h"
#include "left_toolbar.h"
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
#include "masks_tab.h"
#include "right_panel.h"
#include "top_toolbars.h"
#include "undo_commands.h"
#include "workspace_center.h"
#include "workspace_status_bar.h"

#include <iostream>
#include <nlohmann/json.hpp>

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFrame>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QMenuBar>
#include <QMessageBox>
#include <QPixmap>
#include <QProgressBar>
#include <QPushButton>
#include <QInputDialog>
#include <QShortcut>
#include <QStackedWidget>
#include <QStatusBar>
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
#include <stdexcept>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <wincodec.h>
#include <windows.h>
#include <dwmapi.h>
#endif

namespace {
constexpr int kModeExport = 6;   // Image finale (voir FrontendUtils::MODE_NAMES)
#ifdef Q_OS_WIN
void applyWindowsDarkTitleBar(QWidget *widget)
{
    auto *hwnd = reinterpret_cast<HWND>(widget->winId());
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
    m_undoAction = m_undoGroup->createUndoAction(this, tr("Annuler"));
    m_undoAction->setShortcut(QKeySequence::Undo);
    m_redoAction = m_undoGroup->createRedoAction(this, tr("Rétablir"));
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
        "QMenuBar::item:selected,QMenu::item:selected { background:#3d6e9d; }"
        "QToolBar { background:#2c2c2c; border:0; spacing:4px; }"
        "QPushButton,QToolButton,QComboBox,QSpinBox,QLineEdit { background:#3b3b3b;"
        " color:#dedede; border:1px solid #4a4a4a; border-radius:3px; padding:5px 8px; }"
        "QPushButton:hover,QToolButton:hover { background:#4a4a4a; }"
        "QPushButton[primary=\"true\"] { background:#397fb8; border-color:#438bca; color:white; }"
        "QPushButton[primary=\"true\"]:hover { background:#4b91cd; }"
        "QPushButton:checked,QToolButton:checked { background:#2c5273; border-color:#438bca; color:#ffffff; }"
        "QPushButton:disabled,QToolButton:disabled { background:#2b2b2b; border-color:#3a3a3a; color:#666666; }"
        "QTabWidget::pane { border:1px solid #424242; }"
        "QTabBar::tab { background:#303030; color:#aaa; padding:7px 12px; }"
        "QTabBar::tab:selected { background:#3b3b3b; color:white; border-bottom:2px solid #438bca; }"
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
        "QCheckBox { spacing:7px; }"
        // Un élément désactivé doit se voir : texte et bordure atténués, entrées de menu grisées.
        "QWidget:disabled { color:#6f6f6f; }"
        "QPushButton:disabled,QToolButton:disabled,QComboBox:disabled,QSpinBox:disabled,QLineEdit:disabled {"
        " background:#333; border-color:#3d3d3d; }"
        "QComboBox QAbstractItemView::item:disabled { color:#6f6f6f; }"));
}

void MainWindow::setupProjectGridConnections()
{
    connect(projectGrid, &ProjectGrid::gridUpdated, this, [this]() {
        if (!switchingProject)
            markProjectModified();
        refreshProjectInfo();
    });
    connect(projectGrid, &ProjectGrid::gridChanged, this, [this]() {
        if (!switchingProject && !m_restoringUndoState)
            invalidatePipelineResults();
    });
    connect(projectGrid, &ProjectGrid::gridValidated,
            this, [this](bool) {
                if (!switchingProject)
                    markProjectModified();
                refreshProjectInfo();
            });
    connect(projectGrid, &ProjectGrid::referenceImageLoaded,
            this, [this]() {
                if (!switchingProject)
                    markProjectModified();
                refreshProjectInfo();
            });
    connect(projectGrid, &ProjectGrid::messageRequested,
            this, &MainWindow::showGridMessage);
    connect(projectGrid, &ProjectGrid::statusRequested,
            this, &MainWindow::updateStatus);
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

void MainWindow::setupPipelineConnections()
{
    connect(pipelineRunner, &PipelineRunnerClass::runStarted,
            this, [this]() {
                pipelineResultsStale = false;
                updateActiveUndoStack();
            });
    connect(pipelineRunner, &PipelineRunnerClass::mosaicFileReady,
        this, [this](const QString& imagePath) {
            mosaicFilePath = imagePath;
        });

    // Au lancement du calcul, la préparation des vignettes s'arrête après son image en cours : l'import du backend
    // crée les pyramides manquantes, sans que deux images pleine résolution soient lues en même temps.
    connect(pipelineRunner, &PipelineRunnerClass::runStarted,
            this, [this]() {
                mosaicFilePath.clear();
                projectGrid->cancelBackgroundPyramidGeneration();
            });
    connect(pipelineRunner, &PipelineRunnerClass::runStarted, this, [this]() {
        workspaceUI->progressBar()->setValue(0);
        if (workspaceUI->logPanel())
            workspaceUI->logPanel()->setVisible(true);
        sideBarVisible = true;
    });
    connect(pipelineRunner, &PipelineRunnerClass::progressAdvanced,
            workspaceUI->progressBar(), &QProgressBar::setValue);
    connect(pipelineRunner, &PipelineRunnerClass::stepChanged,
            this, [this](int stepNumber, const QString &stepName) {
                workspaceUI->currentStepLabel()->setText(stepName);
                workspaceUI->setActiveStep(stepNumber);
    });
    connect(pipelineRunner, &PipelineRunnerClass::statusChanged,
            this, &MainWindow::updateStatus);
    connect(pipelineRunner, &PipelineRunnerClass::cancellationAvailable,
            this, &MainWindow::showCancelRunButton);
    connect(pipelineRunner, &PipelineRunnerClass::runFinished,
            this, &MainWindow::removeCancelRunButton);
    connect(pipelineRunner, &PipelineRunnerClass::runFinished,
            this, &MainWindow::updateActiveUndoStack);
    connect(pipelineRunner, &PipelineRunnerClass::runCancelled,
            this, &MainWindow::removeCancelRunButton);
    connect(pipelineRunner, &PipelineRunnerClass::runCancelled,
            this, &MainWindow::updateActiveUndoStack);
    connect(pipelineRunner, &PipelineRunnerClass::pausedStateChanged,
            this, [this](bool) { updateActiveUndoStack(); });
    connect(pipelineRunner, &PipelineRunnerClass::comparisonRequested,
            this, &MainWindow::showComparisonDialog);
    connect(pipelineRunner, &PipelineRunnerClass::comparisonVisibilityChanged,
            this, [this](bool visible) {
        static_cast<ArtworkCanvas *>(workspaceUI->canvas())->setComparisonVisible(visible);
    });
    connect(pipelineRunner, &PipelineRunnerClass::logMessage,
            workspaceUI, &WorkspaceUI::appendLog);
    connect(pipelineRunner, &PipelineRunnerClass::resultsReady,
            this, &MainWindow::applyPipelineResults);
    connect(pipelineRunner, &PipelineRunnerClass::mosaicReady,
            this, [this](const QImage &image) {
                if (auto *canvas = dynamic_cast<ArtworkCanvas*>(workspaceUI->canvas())) {
                    canvas->setMosaicPreview(image);
                    setMode(kModeExport); // Image finale : forcera l'affichage de l'image
                    updateStatus(tr("Mosaïque finale générée."));
                    // L'export est accessible via le bouton "Exporter…" dans la barre supérieure.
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
        workspaceUI->pages()->setCurrentIndex(0);
    });
    connect(menuBarManager, &MenuBarManager::quitRequested,
            qApp, &QApplication::quit);
    connect(menuBarManager, &MenuBarManager::toggleSideBar, this, [this]() {
        sideBarVisible = !sideBarVisible;
        workspaceUI->rightTabs()->setVisible(sideBarVisible);
    });
    connect(menuBarManager, &MenuBarManager::zoomInRequested, this, [this]() {
        zoomPercent = qMin(1600, zoomPercent + 10);
        workspaceUI->zoomLabel()->setText(QStringLiteral("%1 %").arg(zoomPercent));
        static_cast<ArtworkCanvas *>(workspaceUI->canvas())->setZoom(zoomPercent);
    });
    connect(menuBarManager, &MenuBarManager::zoomOutRequested, this, [this]() {
        zoomPercent = qMax(5, zoomPercent - 10);
        workspaceUI->zoomLabel()->setText(QStringLiteral("%1 %").arg(zoomPercent));
        static_cast<ArtworkCanvas *>(workspaceUI->canvas())->setZoom(zoomPercent);
    });
    connect(menuBarManager, &MenuBarManager::fitToWindowRequested, this, [this]() {
        zoomPercent = 100;
        workspaceUI->zoomLabel()->setText(QStringLiteral("100 %"));
        static_cast<ArtworkCanvas *>(workspaceUI->canvas())->resetView();
    });
   
    connect(menuBarManager, &MenuBarManager::runRequested,
            this, &MainWindow::requestRun);
    connect(menuBarManager, &MenuBarManager::comparisonRequested,
            pipelineRunner, &PipelineRunnerClass::showComparison);
    connect(menuBarManager, &MenuBarManager::toggleLog, this, [this]() {
        logVisible = !logVisible;
        workspaceUI->logPanel()->setVisible(logVisible);
    });
    connect(menuBarManager, &MenuBarManager::aboutRequested, this, [this]() {
        QMessageBox::about(this, tr("À propos"),
            tr("KIK-IRPA Assemblage, version 1.0.0\n\n"
               "Assemblage de photographies d'œuvres d'art en une image haute résolution.\n\n"
               "Réalisé pour l'Institut royal du Patrimoine artistique (KIK-IRPA) "
               "par des étudiants de l'Université de Mons "
               "(Faculté Polytechnique et Faculté des Sciences)."));
    });
    connect(menuBarManager, &MenuBarManager::creditsRequested, this, [this]() {
        DialogHelpers::showCreditsDialog(this);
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
            connect(alignTab, &AlignmentTab::pairIsolationRequested, this, [this](int pairIndex) {
                selectPair(pairIndex);
                if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas()))
                    canvasView->setPairIsolated(true);
            });
            connect(alignTab, &AlignmentTab::nextDubiousRequested,
                    this, &MainWindow::selectNextDubiousPair);
            connect(alignTab, &AlignmentTab::pairValidated,
                    this, &MainWindow::validatePair);
            connect(alignTab, &AlignmentTab::manualOffsetApplied,
                    this, &MainWindow::applyManualPairOffset);
            connect(alignTab, &AlignmentTab::manualPointsApplied,
                    this, &MainWindow::applyManualPairPoints);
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
    refreshPairViews();

    if (currentMode == 3 && workspaceUI->rightPanel()) {
        workspaceUI->rightPanel()->showPairTab();
    }

    const auto &pair = m_pairs.at(m_currentPairIndex);
    updateStatus(tr("Paire sélectionnée : %1 (%2)").arg(pair.pairLabel(), FrontendNs::describePairForOperator(pair).state));
}

//
void MainWindow::selectNextDubiousPair()
{
    if (m_pairs.isEmpty())
        return;
    setMode(3);
    for (int offset = 1; offset <= m_pairs.size(); ++offset) {
        const int idx = (m_currentPairIndex + offset) % m_pairs.size();
        // Paires à vérifier et paires en échec, comme le filtre « À vérifier seulement » de l'onglet Paire.
        if (m_pairs.at(idx).isDubious() || m_pairs.at(idx).status == FrontendUtils::PairStatus::Failed) {
            selectPair(idx);
            return;
        }
    }
    updateStatus(tr("Aucune paire à vérifier."));
}

//une fois une paire validée, mise à jour du status
void MainWindow::validatePair(int pairIndex)
{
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
                if (pairIndex >= 0 && pairIndex < m_pairs.size()) {
                    m_pairs[pairIndex] = beforePair;
                    m_currentPairIndex = pairIndex;
                    refreshPairViews();
                    updateStatus(tr("Annulé : %1").arg(label));
                }
            },
            [this, pairIndex, afterPair, label]() {
                if (pairIndex >= 0 && pairIndex < m_pairs.size()) {
                    m_pairs[pairIndex] = afterPair;
                    m_currentPairIndex = pairIndex;
                    refreshPairViews();
                    updateStatus(tr("Rétabli : %1").arg(label));
                }
            }));
    }
}

//met à jours les variables après modification manuelle
// La correction devient une donnée du projet : le step manual-matches remplace les points de la paire, puis le calcul
// repart de ce step (l'import et l'appariement sont repris de leurs checkpoints).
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
    refreshPairViews();
    submitManualCorrection(pairLabel, correction);

    if (!m_restoringUndoState && m_projectUndoStack) {
        const ProjectGrid::State afterGrid = projectGrid->state();
        const PipelineViewSnapshot afterResults = capturePipelineViewSnapshot();
        const QString label = tr("Corriger la paire %1").arg(pairLabel);
        m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
            label,
            [this, beforeGrid, beforeResults, label]() {
                restoreProjectSnapshot(beforeGrid, beforeResults, tr("Annulé : %1").arg(label));
            },
            [this, afterGrid, afterResults, label]() {
                restoreProjectSnapshot(afterGrid, afterResults, tr("Rétabli : %1").arg(label));
            }));
    }
}

void MainWindow::applyManualPairPoints(int pairIndex, const QVector<QPointF> &pointsInA,
                                       const QVector<QPointF> &pointsInB)
{
    if (pairIndex < 0 || pairIndex >= m_pairs.size())
        return;
    if (pointsInA.isEmpty() || pointsInA.size() != pointsInB.size())
        return;

    const ProjectGrid::State beforeGrid = projectGrid->state();
    const PipelineViewSnapshot beforeResults = capturePipelineViewSnapshot();

    auto &pair = m_pairs[pairIndex];
    FrontendNs::ManualCorrection correction;
    correction.tileIdA = pair.tileIndexA;
    correction.tileIdB = pair.tileIndexB;
    std::vector<double> offsetsX;
    std::vector<double> offsetsY;
    const int count = static_cast<int>(pointsInA.size());
    offsetsX.reserve(count);
    offsetsY.reserve(count);
    for (int i = 0; i < count; ++i) {
        const QPointF &ptA = pointsInA.at(i);
        const QPointF &ptB = pointsInB.at(i);
        correction.pointsInA.push_back({ptA.x(), ptA.y()});
        correction.pointsInB.push_back({ptB.x(), ptB.y()});
        offsetsX.push_back(ptA.x() - ptB.x());
        offsetsY.push_back(ptA.y() - ptB.y());
    }
    const auto medianOf = [](std::vector<double> values) {
        const std::size_t mid = values.size() / 2;
        std::sort(values.begin(), values.end());
        return (values.size() % 2 == 1) ? values[mid] : (values[mid - 1] + values[mid]) / 2.0;
    };

    pair.dx = medianOf(std::move(offsetsX));
    pair.dy = medianOf(std::move(offsetsY));
    pair.pointsInA = pointsInA;
    pair.pointsInB = pointsInB;
    pair.isInlier = QVector<bool>(count, true);
    pair.totalMatches = count;
    pair.inlierCount = count;
    pair.shownInliers = count;
    pair.shownOutliers = 0;
    pair.status = FrontendUtils::PairStatus::Validated;
    pair.statusReason = tr("corrigée à la main");
    pair.intervention = tr("manuelle (%1 point(s))").arg(count);
    const QString pairLabel = pair.pairLabel();
    refreshPairViews();
    submitManualCorrection(pairLabel, correction);

    if (!m_restoringUndoState && m_projectUndoStack) {
        const ProjectGrid::State afterGrid = projectGrid->state();
        const PipelineViewSnapshot afterResults = capturePipelineViewSnapshot();
        const QString label = tr("Corriger manuellement la paire %1").arg(pairLabel);
        m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
            label,
            [this, beforeGrid, beforeResults, label]() {
                restoreProjectSnapshot(beforeGrid, beforeResults, tr("Annulé : %1").arg(label));
            },
            [this, afterGrid, afterResults, label]() {
                restoreProjectSnapshot(afterGrid, afterResults, tr("Rétabli : %1").arg(label));
            }));
    }
}

void MainWindow::submitManualCorrection(const QString &pairLabel, const FrontendNs::ManualCorrection &correction)
{
    FrontendNs::PipelineChoices choices = projectGrid->state().pipelineChoices;
    choices.manualCorrections = FrontendNs::withCorrection(choices.manualCorrections, correction);
    projectGrid->setPipelineChoices(choices);
    const auto steps = FrontendUtils::pipelineSteps(choices);
    const auto manualStep = std::find_if(steps.begin(), steps.end(), [](const FrontendUtils::PipelineStepInfo &step) {
        return step.technicalName == "manual-matches";
    });
    updateStatus(tr("Correction de %1 ajoutée au calcul : relancez-le pour l'appliquer.").arg(pairLabel));
    if (manualStep != steps.end())
        requestRun(static_cast<int>(manualStep - steps.begin()) + 1);
}

//comptage du nombre de paire douteuse et en échec, mise à jour des tables 
void MainWindow::refreshPairViews()
{
    // Sans paire (aucun calcul fait), les vues sont vidées : le canevas invite à lancer l'assemblage.
    m_currentPairIndex = m_pairs.isEmpty() ? 0 : qBound(0, m_currentPairIndex, static_cast<int>(m_pairs.size()) - 1);
    const FrontendUtils::PairAlignmentInfo currentPair =
        m_pairs.isEmpty() ? FrontendUtils::PairAlignmentInfo() : m_pairs.at(m_currentPairIndex);

    int dubiousCount = 0;
    int failedCount = 0;
    for (const auto &p : m_pairs) {
        if (p.status == FrontendUtils::PairStatus::Dubious)
            ++dubiousCount;
        else if (p.status == FrontendUtils::PairStatus::Failed)
            ++failedCount;
    }

    if (RightPanel *right = workspaceUI->rightPanel()) {
        if (AlignmentTab *alignTab = right->alignmentTab()) {
            alignTab->setPairs(m_pairs, m_currentPairIndex);
        }
    }

    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        canvasView->setCurrentPair(currentPair);
    }

    if (TopToolbars *top = workspaceUI->topToolbars()) {
        top->updateDubiousState(dubiousCount);
    }

    if (WorkspaceStatusBar *status = workspaceUI->workspaceStatusBar()) {
        status->updatePairSummary(m_pairs.isEmpty() ? 0 : m_currentPairIndex + 1, m_pairs.size(), dubiousCount, failedCount);
    }

    if (currentMode == 3 && !m_pairs.isEmpty()) {
        if (auto *label = workspaceUI->workspace()->findChild<QLabel *>(QStringLiteral("modeDescription"))) {
            label->setText(tr("Vue Paire : %1 (gauche) et %2 (droite) · zoom synchronisé · zone orange = recouvrement")
                               .arg(currentPair.tileA, currentPair.tileB));
        }
    }
}

void MainWindow::applyPipelineResults(const PipelineResults &results)
{
    if (pipelineResultsStale)
        return;
    m_pairs = results.pairs;
    m_currentPairIndex = 0;
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        canvasView->setSeamLines(results.seams);
        canvasView->setAlignmentOverview(results.tiles, results.pairs);
    }
    refreshPairViews();
}

void MainWindow::invalidatePipelineResults()
{
    pipelineResultsStale = true;
    m_pairs.clear();
    m_currentPairIndex = 0;
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas())) {
        canvasView->setSeamLines(SeamLines());
        canvasView->setAlignmentOverview({}, {});
    }
    refreshPairViews();
    mosaicFilePath.clear();
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas()))
        canvasView->setMosaicPreview(QImage());
    updateStatus(tr("Grille modifiée : les résultats précédents sont périmés."));
}

void MainWindow::initializeNewProject(const QString &name, const QString &selectedTileDirectory,
                                      const QStringList &newTilePaths)
{
    if (!confirmDiscardUnsavedChanges())
        return;
    switchingProject = true;
    mosaicFilePath.clear();
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas()))
        canvasView->setMosaicPreview(QImage());
    applyPipelineResults(PipelineResults());   // les paires et coutures du projet précédent ne s'appliquent plus
    if (auto *top = workspaceUI->topToolbars()) {
        // Masque le bouton d'export tant qu'aucun calcul n'a généré de mosaïque pour ce nouveau projet.
        top->setExportVisible(false);
    }
    projectName = name;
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
    workspaceUI->homePage()->setCurrentProjectInfo(
        projectCreated, projectPath, projectName, tileCount);
    if (tileCount == 0) {
        updateStatus(tr("Projet créé. Aucun fichier image reconnu dans le dossier des tuiles."));
    } else {
        updateStatus(tr("Projet créé avec %1 tuile(s) trouvée(s).").arg(tileCount));
    }
    switchingProject = false;
    projectModified = false;
    clearUndoHistory();
    refreshWindowTitle();
}

void MainWindow::applyLoadedProject(const QString &path)
{
    if (!confirmDiscardUnsavedChanges())
        return;
    if (pipelineRunner->isRunning()) {
        updateStatus(tr("Attendez la fin ou la mise en pause du calcul avant d'ouvrir un projet."));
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
    
    switchingProject = true;
    mosaicFilePath.clear();
    if (auto *canvasView = dynamic_cast<ArtworkCanvas *>(workspaceUI->canvas()))
        canvasView->setMosaicPreview(QImage());
    applyPipelineResults(PipelineResults());   // les paires et coutures du projet précédent ne s'appliquent plus
    if (auto *top = workspaceUI->topToolbars()) {
        // Masque le bouton d'export tant qu'aucun calcul n'a été exécuté dans la session.
        top->setExportVisible(false);
    }
    projectName = projectData.projectName;
    // Clé validée (ou tirée à nouveau) par bindToProjectCache : elle ne désigne qu'un sous-dossier du cache.
    useProjectCache(projectData.cacheKey);
    if (newCacheKey)
        workspaceUI->appendLog(tr("Projet sans cache valide : un nouveau cache est créé, le calcul précédent "
                                  "n'est pas repris."));
    lastExportDirectory = projectData.lastExportDirectory;
    const bool hasSavedGrid = !projectData.gridState.gridTiles.isEmpty();
    projectGrid->setState(projectData.gridState);
    if (!hasSavedGrid)
        projectGrid->initializeGridFromPaths();
    projectPath = path;
    projectCreated = true;
    refreshProjectInfo();
    workspaceUI->pages()->setCurrentWidget(workspaceUI->workspace());
    setMode(projectData.mode);
    workspaceUI->homePage()->setCurrentProjectInfo(
        projectCreated, projectPath, projectName, projectGrid->state().tilePaths.size());
    workspaceUI->homePage()->rememberRecentProject(path);
    updateStatus(tr("Projet ouvert sans recalcul. Vérifiez les chemins des tuiles."));
    if (resume) {
        pipelineRunner->setScriptJson(QString::fromStdString(projectData.backendScript.dump()));
        pipelineRunner->setStartFromStepName(QString());
        pipelineRunner->startRun(1, true);
    }
    switchingProject = false;
    projectModified = newCacheKey;   // la clé tirée à l'ouverture doit être enregistrée
    clearUndoHistory();
    refreshWindowTitle();
}

void MainWindow::openCurrentProjectFromHome()
{
    workspaceUI->pages()->setCurrentWidget(workspaceUI->workspace());
    setMode(1);
    updateStatus(tr("Projet courant : %1").arg(projectName));
}

void MainWindow::setMode(int mode)
{
    if (!switchingProject && currentMode != mode)
        markProjectModified();
    currentMode = qBound(0, mode, static_cast<int>(FrontendUtils::MODE_NAMES.size()) - 1);
    workspaceUI->pages()->setCurrentWidget(workspaceUI->workspace());
    if (QTabWidget *tabs = workspaceUI->rightTabs()) {
        const bool isGridMode = (currentMode == 1);
        const bool isPairMode = (currentMode == 3);
        const bool isLayersMode = (currentMode != 1);

        if (tabs->count() >= 4) {
            tabs->setTabEnabled(0, isGridMode);
            tabs->setTabToolTip(0, isGridMode ? QString() : tr("Disponible uniquement en mode Tuiles"));

            tabs->setTabEnabled(1, true); // Chaîne toujours accessible

            tabs->setTabEnabled(2, isPairMode);
            tabs->setTabToolTip(2, isPairMode ? QString() : tr("Disponible uniquement en mode Alignement"));

            tabs->setTabEnabled(3, isLayersMode);
            tabs->setTabToolTip(3, isLayersMode ? QString() : tr("Indisponible en mode Tuiles"));
        }

        if (isGridMode) {
            tabs->setCurrentIndex(0);
        } else if (currentMode == 2) {
            tabs->setCurrentIndex(3);
        } else if (isPairMode) {
            tabs->setCurrentIndex(2);
        } else if (tabs->currentIndex() >= 0 && !tabs->isTabEnabled(tabs->currentIndex())) {
            tabs->setCurrentIndex(1); // Chaîne par défaut
        }
    }
    if (auto *button = workspaceUI->workspace()->findChild<QPushButton *>(QStringLiteral("mode%1").arg(currentMode)))
        button->setChecked(true);

    const QStringList descriptions = {
        tr("Projet : aperçu général"), tr("Vue Grille de tuiles : organiser et vérifier l'import"),
        tr("Tuile r00_c00 : rouge : bords sombres proposés · bleu : lasso en cours"),
        tr("Vue Paire : points de contrôle et correction"),
        tr("Ligne de couture : frontières entre les tuiles, calculées par l'assemblage"),
        tr("Calques : mosaïque, tuiles, coutures, erreur d'alignement"),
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
    if (workspaceUI->leftToolbar())
        workspaceUI->leftToolbar()->setVisible(currentMode == 2 || currentMode == 3 || currentMode == kModeExport);
    if (auto *canvasControls = workspaceUI->workspace()->findChild<QWidget *>(
                QStringLiteral("canvasControls"))) {
        canvasControls->setVisible(currentMode != 0);
    }
    const bool isPairMode = (currentMode == 3);
    if (auto *overviewBtn = workspaceUI->workspace()->findChild<QWidget *>(
            QStringLiteral("pairOverviewButton"))) {
        overviewBtn->setVisible(isPairMode);
    }
    if (auto* overlayBtn = workspaceUI->workspace()->findChild<QWidget*>(
        QStringLiteral("pairOverlayButton"))) {
        overlayBtn->setVisible(isPairMode);
    }
    if (!isPairMode && workspaceUI->rightPanel() && workspaceUI->rightPanel()->alignmentTab())
        workspaceUI->rightPanel()->alignmentTab()->cancelPointPickingUi();
    // Boutons d'export et de recadrage uniquement en mode Image finale (kModeExport)
    const bool isExportMode = (currentMode == kModeExport);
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
    // Outil de recadrage dans la barre latérale uniquement visible en mode Image finale (kModeExport)
    if (workspaceUI && workspaceUI->leftToolbar()) {
        workspaceUI->leftToolbar()->setToolVisible(LeftToolbar::kCropToolIndex, isExportMode);
    }
    // Si l'on quitte le mode Image finale alors que l'outil de recadrage était actif, on désactive l'outil
    if (!isExportMode) {
        if (auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr)) {
            if (canvas->activeTool() == LeftToolbar::kCropToolIndex) {
                canvas->setActiveTool(-1);
            }
        }
    }
    if (currentMode == 3) {
        if (workspaceUI->rightPanel())
            workspaceUI->rightPanel()->showPairTab();
        refreshPairViews();
    }
    updateStatus(tr("Mode : %1").arg(FrontendUtils::MODE_NAMES.at(currentMode)));
}

void MainWindow::refreshProjectInfo()
{
    refreshWindowTitle();
    workspaceUI->updateFromGridState(projectName, projectGrid->state());

    const bool hasTiles = !projectGrid->state().tilePaths.isEmpty();
    const QString lockedTip = hasTiles ? QString() : tr("Importez d'abord un dossier de tuiles");
    for (int m = 2; m <= 5; ++m) {
        if (auto *btn = workspaceUI->workspace()->findChild<QPushButton *>(QStringLiteral("mode%1").arg(m))) {
            btn->setEnabled(hasTiles);
            btn->setToolTip(lockedTip);
        }
    }
    if (auto *runBtn = workspaceUI->workspace()->findChild<QPushButton *>(QStringLiteral("runPipelineButton"))) {
        runBtn->setEnabled(hasTiles);
        runBtn->setToolTip(lockedTip);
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
        this, tr("Sélectionner un dossier de photos"), QString(),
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
        applyGridChange(tr("Importer une image de référence"), [this, path]() {
            projectGrid->importReferenceImage(path);
        });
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

void MainWindow::handleGridValidation(bool valid, int activeTileCount,
                                      const QStringList &errors)
{
    const ProjectGrid::State &gridState = projectGrid->state();
    if (!valid) {
        QMessageBox::warning(this, tr("Grille à corriger"), errors.join(QLatin1Char('\n')));
        updateStatus(tr("La grille n'est pas valide : %1 problème(s).").arg(errors.size()));
        return;
    }

    FrontendNs::ProjectSetup setup = buildCurrentProjectSetup();

    std::filesystem::path scriptPath;
    try {
        FrontendNs::ProjectSetupModelClass model;
        model.setSetup(std::move(setup));
        scriptPath = model.writeBackendScript();
    } catch (const std::exception &exception) {
        QMessageBox::warning(this, tr("JSON non généré"),
            tr("La grille est valide, mais le JSON backend n'a pas pu être généré :\n%1")
                .arg(QString::fromUtf8(exception.what())));
        updateStatus(tr("La génération du JSON backend a échoué."));
        return;
    }

    updateStatus(tr("Grille validée : %1 tuile(s), %2 × %3.")
        .arg(activeTileCount)
        .arg(gridState.gridRows)
        .arg(gridState.gridColumns));
    QMessageBox::information(this, tr("Grille validée"),
        tr("La grille et ses paramètres sont valides.\n\nJSON backend généré :\n%1")
            .arg(QString::fromStdString(IONs::pathToUtf8(scriptPath))));
}

void MainWindow::handleTilesImported(const QString &directory, int importedCount)
{
    setMode(1);
    const QString msg = tr("%1 photo(s) importée(s) depuis « %2 ».")
        .arg(importedCount).arg(QFileInfo(directory).fileName());
    updateStatus(msg);
    workspaceUI->appendLog(msg);
}

void MainWindow::saveProject()
{
    saveProjectToFile();
}

bool MainWindow::saveProjectToFile()
{
    const ProjectGrid::State &gridState = projectGrid->state();
    QString path = projectPath;
    if (path.isEmpty()) {
        // Proposé dans <travail>/<projet>/, que l'utilisateur peut quitter : le cache suit la clé, pas le fichier.
        const QString proposedDirectory =
            QString::fromStdString(IONs::pathToUtf8(IONs::projectDirectory(projectName.toStdString())));
        QDir().mkpath(proposedDirectory);
        path = QFileDialog::getSaveFileName(this, tr("Enregistrer le projet"),
            QDir(proposedDirectory).filePath(projectName + QStringLiteral(".kikproj")),
            tr("Projet KIK-IRPA (*.kikproj);;JSON (*.json)"));
    }
    if (path.isEmpty())
        return false;
    QString errorMessage;
    nlohmann::json backendScript;
    try {
        backendScript = nlohmann::json::parse(generatePipelineScript(1).toStdString());
    } catch (const std::exception &exception) {
        // Un projet en cours de configuration reste enregistrable sans script exécutable.
        workspaceUI->appendLog(tr("Projet enregistré sans script exécutable : %1")
                                   .arg(QString::fromUtf8(exception.what())));
    }
    if (!ProjectSerializer::saveToFile(
            path, projectName, cacheKey, lastExportDirectory, currentMode, gridState, &errorMessage,
            backendScript)) {
        QMessageBox::warning(this, tr("Enregistrement impossible"),
            tr("Le projet n'a pas pu être enregistré : %1").arg(errorMessage));
        return false;
    }
    projectPath = path;
    projectCreated = true;
    workspaceUI->homePage()->setCurrentProjectInfo(
        projectCreated, projectPath, projectName, gridState.tilePaths.size());
    workspaceUI->homePage()->rememberRecentProject(path);
    updateStatus(tr("Projet enregistré : %1").arg(QFileInfo(path).fileName()));
    projectModified = false;
    refreshWindowTitle();
    return true;
}

bool MainWindow::confirmDiscardUnsavedChanges()
{
    if (!projectModified)
        return true;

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

void MainWindow::markProjectModified()
{
    if (switchingProject)
        return;
    projectModified = true;
    refreshWindowTitle();
}

void MainWindow::refreshWindowTitle()
{
    const QString baseTitle = tr("KIK-IRPA Assemblage");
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

void MainWindow::requestRun(int firstStep)
{
    if (pipelineRunner->isRunning()) {
        updateStatus(tr("Une exécution du pipeline est déjà en cours."));
        return;
    }
    // Vérification préalable : au moins une tuile doit être chargée dans la grille.
    if (projectGrid->state().tilePaths.isEmpty()) {
        QMessageBox::warning(this, tr("Aucune tuile importée"),
            tr("Veuillez importer des tuiles avant de lancer le pipeline de calcul."));
        return;
    }

    const auto steps = FrontendUtils::pipelineSteps(projectGrid->state().pipelineChoices);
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
    // Demande confirmation si l'opérateur relance le calcul à partir d'une étape ultérieure.
    if (firstStep > 1 && !DialogHelpers::confirmRunRestart(this, firstStep, static_cast<int>(steps.size()))) {
        return;
    }

    QString scriptJson;
    try {
        scriptJson = generatePipelineScript(firstStep);
    } catch (const std::exception& exception) {
        QMessageBox::critical(this, tr("Erreur de configuration"),
            tr("Pipeline invalide : %1").arg(exception.what()));
        return;
    }
    if (scriptJson.isEmpty()) return;

    const QString startStep = (firstStep > 1 && firstStep <= static_cast<int>(steps.size()))
        ? QString::fromStdString(steps[static_cast<std::size_t>(firstStep - 1)].technicalName)
        : QString();

    // Transmet la configuration à la façade asynchrone puis démarre le calcul.
    pipelineRunner->setScriptJson(scriptJson);
    pipelineRunner->setStartFromStepName(startStep);
    pipelineRunner->startRun(firstStep);
}

void MainWindow::showComparisonDialog()
{
    DialogHelpers::showComparisonDialog(this, pipelineRunner);
}

void MainWindow::showCancelRunButton()
{
    if (workspaceUI->cancelRunButton())
        return;
    auto *cancelRunButton = FrontendUtils::makeButton(tr("Annuler"), this);
    workspaceUI->setCancelRunButton(cancelRunButton);
    cancelRunButton->setObjectName(QStringLiteral("cancelRunButton"));
    statusBar()->addPermanentWidget(cancelRunButton);
    connect(cancelRunButton, &QPushButton::clicked,
            pipelineRunner, &PipelineRunnerClass::cancelRun);
}

void MainWindow::removeCancelRunButton()
{
    QPushButton *cancelRunButton = workspaceUI->cancelRunButton();
    if (!cancelRunButton)
        return;
    statusBar()->removeWidget(cancelRunButton);
    cancelRunButton->deleteLater();
    workspaceUI->setCancelRunButton(nullptr);
}

void MainWindow::updateStatus(const QString &message)
{
    if (workspaceUI && workspaceUI->statusLabel())
        workspaceUI->statusLabel()->setText(message);
    statusBar()->showMessage(message, 5000);
}

void MainWindow::updateProgress(const QString &stepName, int percentage)
{
    workspaceUI->currentStepLabel()->setText(stepName);
    workspaceUI->progressBar()->setValue(qBound(0, percentage, 100));
}


void MainWindow::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Tab) {
        sideBarVisible = !sideBarVisible;
        workspaceUI->rightTabs()->setVisible(sideBarVisible);
        workspaceUI->logPanel()->setVisible(sideBarVisible);
        event->accept();
        return;
    }
    // Raccourci clavier (touche C) : active l'outil de recadrage uniquement en mode Image finale (kModeExport).
    if (event->key() == Qt::Key_C && currentMode == kModeExport) {
        if (workspaceUI && workspaceUI->leftToolbar()) {
            workspaceUI->leftToolbar()->selectTool(LeftToolbar::kCropToolIndex);
            event->accept();
            return;
        }
    }
    // Raccourci clavier (touches Entrée / Return) : valide le recadrage si une sélection existe.
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        if (auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr)) {
            if (canvas->hasActiveCropSelection()) {
                canvas->applyCrop();
                updateStatus(tr("Recadrage validé et appliqué à l'image."));
                event->accept();
                return;
            }
        }
    }
    // Raccourci clavier (touche Échap) : annule la boîte de sélection de recadrage en cours.
    if (event->key() == Qt::Key_Escape) {
        if (auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr)) {
            if (canvas->hasActiveCropSelection()) {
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
    // Si la fermeture a déjà été ordonnée et que le worker s'est arrêté, on accepte la fermeture
    if (isClosing) {
        event->accept();
        return;
    }

    if (!confirmDiscardUnsavedChanges()) {
        event->ignore();
        return;
    }

    if (pipelineRunner && pipelineRunner->isRunning()) {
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

        // Empêche la fermeture immédiate de la fenêtre
        event->ignore();
        isClosing = true;
        setEnabled(false); // Bloque les entrées utilisateur sur la fenêtre

        // Affiche une boîte de dialogue indiquant que l'étape courante doit se terminer
        auto *progressDialog = new QProgressDialog(
            tr("Arrêt du pipeline après l'étape en cours...\nVeuillez patienter."),
            QString(), 0, 0, this);
        progressDialog->setWindowTitle(tr("Fermeture"));
        progressDialog->setWindowModality(Qt::WindowModal);
        progressDialog->setCancelButton(nullptr);
        progressDialog->show();

        // Ferme définitivement la fenêtre dès que le thread backend s'est arrêté
        auto finalizeClose = [this, progressDialog]() {
            progressDialog->close();
            this->close();
        };

        connect(pipelineRunner, &PipelineRunnerClass::runCancelled, this, finalizeClose);
        connect(pipelineRunner, &PipelineRunnerClass::runFinished, this, finalizeClose);

        pipelineRunner->cancelRun();
        return;
    }

    event->accept();
}

void MainWindow::setupUndoConnections()
{
    if (auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr)) {
        connect(canvasView, &ArtworkCanvas::pointPickingStarted, this, [this]() {
            if (m_pickingUndoStack)
                m_pickingUndoStack->clear();
            updateActiveUndoStack();
        });
        connect(canvasView, &ArtworkCanvas::pointPickingStopped, this, [this]() {
            if (m_pickingUndoStack)
                m_pickingUndoStack->clear();
            updateActiveUndoStack();
        });
        connect(canvasView, &ArtworkCanvas::pointPickingEdited, this,
                [this, canvasView](const QString &description,
                                   const ArtworkCanvas::PointPickingState &before,
                                   const ArtworkCanvas::PointPickingState &after) {
                    if (m_restoringUndoState || !m_pickingUndoStack)
                        return;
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
        connect(canvasView, &ArtworkCanvas::cropStateEdited, this,
                [this, canvasView](const QString &description,
                                   const ArtworkCanvas::MosaicCropState &before,
                                   const ArtworkCanvas::MosaicCropState &after) {
                    if (m_restoringUndoState || !m_projectUndoStack)
                        return;
                    m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
                        description,
                        [this, canvasView, before, description]() {
                            canvasView->setMosaicCropState(before);
                            updateStatus(tr("Annulé : %1").arg(description));
                        },
                        [this, canvasView, after, description]() {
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
    const bool pipelineRunning = pipelineRunner && pipelineRunner->isRunning();
    if (!inWorkspace || pipelineRunning) {
        m_undoGroup->setActiveStack(nullptr);
        return;
    }
    auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr);
    if (canvasView && canvasView->isPickingPoints()) {
        m_undoGroup->setActiveStack(m_pickingUndoStack);
    } else {
        m_undoGroup->setActiveStack(m_projectUndoStack);
    }
}

void MainWindow::clearUndoHistory()
{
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
    snapshot.pipelineResultsStale = pipelineResultsStale;
    if (auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr)) {
        snapshot.seams = canvasView->seamLines();
        snapshot.resultTiles = canvasView->resultTiles();
        snapshot.cropState = canvasView->mosaicCropState();
        snapshot.originalMosaicPreview = canvasView->originalMosaicPreview();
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
    projectGrid->setState(gridState);
    m_pairs = results.pairs;
    m_currentPairIndex = results.currentPairIndex;
    pipelineResultsStale = results.pipelineResultsStale;
    mosaicFilePath = results.mosaicFilePath;
    if (auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr)) {
        canvasView->setSeamLines(results.seams);
        canvasView->setAlignmentOverview(results.resultTiles, results.pairs);
        canvasView->restoreMosaicPreview(results.originalMosaicPreview, results.cropState);
    }
    if (TopToolbars *top = workspaceUI ? workspaceUI->topToolbars() : nullptr) {
        top->setExportVisible(results.exportVisible);
    }
    refreshPairViews();
    refreshProjectInfo();
    m_restoringUndoState = false;
    updateStatus(statusMessage);
}

void MainWindow::applyGridChange(const QString &description, const std::function<void()> &operation)
{
    if (m_restoringUndoState) {
        if (operation)
            operation();
        return;
    }
    const ProjectGrid::State beforeGrid = projectGrid->state();
    const PipelineViewSnapshot beforeResults = capturePipelineViewSnapshot();
    if (operation)
        operation();
    const ProjectGrid::State afterGrid = projectGrid->state();
    const PipelineViewSnapshot afterResults = capturePipelineViewSnapshot();
    if (afterGrid == beforeGrid)
        return;

    if (m_projectUndoStack) {
        m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
            description,
            [this, beforeGrid, beforeResults, description]() {
                restoreProjectSnapshot(beforeGrid, beforeResults, tr("Annulé : %1").arg(description));
            },
            [this, afterGrid, afterResults, description]() {
                restoreProjectSnapshot(afterGrid, afterResults, tr("Rétabli : %1").arg(description));
            }));
    }
}

void MainWindow::renameProject(const QString &newName)
{
    const QString trimmed = newName.trimmed();
    if (trimmed.isEmpty() || trimmed == projectName)
        return;
    const QString oldName = projectName;
    const auto applyName = [this](const QString &name, const QString &status) {
        projectName = name;
        if (workspaceUI && workspaceUI->centerArea()) {
            workspaceUI->centerArea()->setProjectNameText(name);
        }
        markProjectModified();
        refreshProjectInfo();
        updateStatus(status);
    };

    applyName(trimmed, tr("Projet renommé : %1").arg(trimmed));
    if (!m_restoringUndoState && m_projectUndoStack) {
        const QString label = tr("Renommer le projet");
        m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
            label,
            [this, applyName, oldName, label]() {
                applyName(oldName, tr("Annulé : %1 (%2)").arg(label, oldName));
            },
            [this, applyName, trimmed, label]() {
                applyName(trimmed, tr("Rétabli : %1 (%2)").arg(label, trimmed));
            }));
    }
}

void MainWindow::applyLayerVisibilityChange(const QString &description,
                                            bool seamVisible,
                                            bool alignmentErrorVisible,
                                            bool nextMaskVisible)
{
    auto *canvasView = qobject_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr);
    if (!canvasView)
        return;
    const bool beforeSeam = canvasView->isSeamVisible();
    const bool beforeAlign = canvasView->isAlignmentErrorVisible();
    const bool beforeMask = canvasView->isMaskVisible();
    if (beforeSeam == seamVisible && beforeAlign == alignmentErrorVisible && beforeMask == nextMaskVisible)
        return;

    const auto applyLayers = [this, canvasView](bool seam, bool alignError, bool mask, const QString &status) {
        maskVisible = mask;
        canvasView->setSeamVisible(seam);
        canvasView->setAlignmentErrorVisible(alignError);
        canvasView->setMaskVisible(mask);
        if (RightPanel *right = workspaceUI ? workspaceUI->rightPanel() : nullptr) {
            if (MasksTab *masks = right->masksTab()) {
                masks->setLayerVisibility(seam, alignError, mask);
            }
        }
        updateStatus(status);
    };

    applyLayers(seamVisible, alignmentErrorVisible, nextMaskVisible, description);
    if (!m_restoringUndoState && m_projectUndoStack) {
        m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
            description,
            [applyLayers, beforeSeam, beforeAlign, beforeMask, description]() {
                applyLayers(beforeSeam, beforeAlign, beforeMask, tr("Annulé : %1").arg(description));
            },
            [applyLayers, seamVisible, alignmentErrorVisible, nextMaskVisible, description]() {
                applyLayers(seamVisible, alignmentErrorVisible, nextMaskVisible, tr("Rétabli : %1").arg(description));
            }));
    }
}

void MainWindow::recordCancelledPointPicking(int pairIndex,
                                             const QVector<QPointF> &pointsInA,
                                             const QVector<QPointF> &pointsInB,
                                             const std::optional<QPointF> &pendingPointInA)
{
    if (m_restoringUndoState || !m_projectUndoStack)
        return;
    if (pointsInA.isEmpty() && pointsInB.isEmpty() && !pendingPointInA.has_value())
        return;
    const QString label = tr("Annuler le placement de points");
    m_projectUndoStack->push(new FrontendNs::CallbackUndoCommandClass(
        label,
        [this, pairIndex, pointsInA, pointsInB, pendingPointInA, label]() {
            resumePointPicking(pairIndex, pointsInA, pointsInB, pendingPointInA);
            updateStatus(tr("Annulé : %1").arg(label));
        },
        [this, label]() {
            if (RightPanel *right = workspaceUI ? workspaceUI->rightPanel() : nullptr) {
                if (AlignmentTab *alignTab = right->alignmentTab()) {
                    alignTab->cancelPointPickingUi();
                }
            }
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
    setMode(3);
    selectPair(pairIndex);
    if (RightPanel *right = workspaceUI ? workspaceUI->rightPanel() : nullptr) {
        if (AlignmentTab *alignTab = right->alignmentTab()) {
            alignTab->resumeInteractiveCorrection(pointsInA, pointsInB, pendingPointInA);
        }
    }
}
