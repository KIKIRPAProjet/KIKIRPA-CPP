// src/frontend/menubar_manager.cpp
/*
 * .cpp : le POURQUOI
 * - choix de conception : isoler la barre de menus réduit le couplage avec la fenêtre principale ;
 * - cas limite : chaque action doit rester utilisable même si une page différente est affichée ;
 * - unité ou repère : les raccourcis suivent les conventions clavier de Qt ;
 * - raison non évidente : les signaux permettent à MainWindow de décider du traitement de chaque action.
 */
/*
 * Header : le QUOI
 * Construit la barre de menus et ses actions.
 * - ce que ça fait : crée les menus, associe les raccourcis et connecte les actions aux signaux ;
 * - ce que ça renvoie : aucune valeur directement, les demandes sont émises sous forme de signaux ;
 * - quand ça lève une exception : si la création d'un menu ou d'une action échoue.
 */
//  construit la barre de menus et ses actions
#include "menubar_manager.h"

#include <QAction>
#include <QKeySequence>
#include <QMenu>
#include <QMenuBar>
#include <QSignalBlocker>

MenuBarManager::MenuBarManager(QObject *parent)
    : QObject(parent)
{
}

void MenuBarManager::setLogVisible(bool visible)
{
    if (!logAction) return;
    // Une mise à jour de l'affichage ne doit pas émettre une seconde demande de visibilité.
    const QSignalBlocker blocker(logAction);
    logAction->setChecked(visible);
}

void MenuBarManager::setParametersState(bool available, bool visible)
{
    if (!parametersAction)
        return;

    const QSignalBlocker blocker(parametersAction);
    parametersAction->setEnabled(available);
    parametersAction->setChecked(visible);
}

void MenuBarManager::setupMenus(QMenuBar *menuBar, QAction *undoAction, QAction *redoAction)
{
    auto *fileMenu = menuBar->addMenu(tr("Fichier"));
    auto *newAction = fileMenu->addAction(tr("Nouveau projet…"));
    newAction->setShortcut(QKeySequence::New);
    connect(newAction, &QAction::triggered, this, &MenuBarManager::newProjectRequested);
    auto *openAction = fileMenu->addAction(tr("Ouvrir un projet…"));
    openAction->setShortcut(QKeySequence::Open);
    connect(openAction, &QAction::triggered, this, &MenuBarManager::openProjectRequested);
    auto *importAction = fileMenu->addAction(tr("Importer un dossier de tuiles…"));
    importAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+I")));
    connect(importAction, &QAction::triggered, this, &MenuBarManager::importTilesRequested);
    auto *saveAction = fileMenu->addAction(tr("Enregistrer le projet"));
    saveAction->setShortcut(QKeySequence::Save);
    connect(saveAction, &QAction::triggered, this, &MenuBarManager::saveProjectRequested);
    fileMenu->addSeparator();
    auto *exportAction = fileMenu->addAction(tr("Exporter / rapport…"));
    exportAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+E")));
    connect(exportAction, &QAction::triggered, this, &MenuBarManager::exportRequested);
    fileMenu->addSeparator();
    auto *homeAction = fileMenu->addAction(tr("Retour à l’accueil"));
    homeAction->setObjectName(QStringLiteral("homeAction"));
    connect(homeAction, &QAction::triggered, this, &MenuBarManager::homeRequested);
    auto *quitAction = fileMenu->addAction(tr("Quitter"));
    quitAction->setShortcut(QKeySequence::Quit);
    connect(quitAction, &QAction::triggered, this, &MenuBarManager::quitRequested);

    if (undoAction || redoAction) {
        auto *editMenu = menuBar->addMenu(tr("Édition"));
        if (undoAction)
            editMenu->addAction(undoAction);
        if (redoAction)
            editMenu->addAction(redoAction);
    }

    auto *viewMenu = menuBar->addMenu(tr("Affichage"));
    auto *pannelMenu = viewMenu->addMenu(tr("Panneaux"));
    parametersAction = pannelMenu->addAction(tr("Panneau latéral"));
    parametersAction->setCheckable(true);
    setParametersState(false, false);
    connect(parametersAction, &QAction::toggled,
        this, &MenuBarManager::toggleSideBar);
    logAction = pannelMenu->addAction(tr("Journal"));
    logAction->setObjectName(QStringLiteral("toggleLogAction"));
    logAction->setCheckable(true);
    logAction->setChecked(false);
    connect(logAction, &QAction::toggled, this, &MenuBarManager::toggleLog);
	viewMenu->addSeparator();
    auto *zoomIn = viewMenu->addAction(tr("Zoom avant"));
    zoomIn->setShortcut(QKeySequence::ZoomIn);
    connect(zoomIn, &QAction::triggered, this, &MenuBarManager::zoomInRequested);
    auto *zoomOut = viewMenu->addAction(tr("Zoom arrière"));
    zoomOut->setShortcut(QKeySequence::ZoomOut);
    connect(zoomOut, &QAction::triggered, this, &MenuBarManager::zoomOutRequested);
    auto *fit = viewMenu->addAction(tr("Ajuster à la fenêtre"));
    fit->setShortcut(QKeySequence(QStringLiteral("Ctrl+0")));
    connect(fit, &QAction::triggered, this, &MenuBarManager::fitToWindowRequested);

    auto *assemblyMenu = menuBar->addMenu(tr("Assemblage"));
    connect(assemblyMenu->addAction(tr("Tout lancer"), QKeySequence(Qt::Key_F5)),
            &QAction::triggered, this, [this]() { emit runRequested(1); });
    m_pauseAction = assemblyMenu->addAction(tr("Mettre en pause l'assemblage"));
    m_pauseAction->setEnabled(false);
    connect(m_pauseAction, &QAction::triggered, this, &MenuBarManager::pauseRunRequested);
    m_resumeAction = assemblyMenu->addAction(tr("Reprendre l'assemblage"));
    m_resumeAction->setEnabled(false);
    connect(m_resumeAction, &QAction::triggered, this, &MenuBarManager::resumeRequested);
    connect(assemblyMenu->addAction(tr("Relancer à partir de…")),
            &QAction::triggered, this, [this]() { emit runRequested(0); });
    connect(assemblyMenu->addAction(tr("Comparer deux exécutions…")),
            &QAction::triggered, this, &MenuBarManager::comparisonRequested);

    auto *helpMenu = menuBar->addMenu(tr("Aide"));
    connect(helpMenu->addAction(tr("À propos")),
            &QAction::triggered, this, &MenuBarManager::aboutRequested);
    connect(helpMenu->addAction(tr("Crédits…")),
            &QAction::triggered, this, &MenuBarManager::creditsRequested);
}

void MenuBarManager::setResumeAvailable(bool available)
{
    if (m_resumeAction)
        m_resumeAction->setEnabled(available);
}

void MenuBarManager::setPauseAvailable(bool available)
{
    if (m_pauseAction)
        m_pauseAction->setEnabled(available);
}
