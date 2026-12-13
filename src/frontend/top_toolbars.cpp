// src/frontend/top_toolbars.cpp
#include "top_toolbars.h"

#include "frontendutils.h"
#include "mainwindow.h"
#include "pipeline_runner.h"
#include "projectgrid.h"

#include <QButtonGroup>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>
#include <QFrame>

TopToolbars::TopToolbars(MainWindow *mainWindow, ProjectGrid * /*projectGrid*/, PipelineRunnerClass *pipelineRunner, QWidget *parent)
    : QWidget(parent), m_mainWindow(mainWindow), m_pipelineRunner(pipelineRunner)
{
    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    createModesBar();
    createOptionsBar();

    // Synchronise dynamiquement le texte du bouton principal avec le cycle de vie du calcul.
    if (m_pipelineRunner) {
        connect(m_pipelineRunner, &PipelineRunnerClass::runDeferred, this, &TopToolbars::updateRunButtonState);
        connect(m_pipelineRunner, &PipelineRunnerClass::runDispatched, this, &TopToolbars::updateRunButtonState);
        connect(m_pipelineRunner, &PipelineRunnerClass::runFinished, this, &TopToolbars::updateRunButtonState);
        connect(m_pipelineRunner, &PipelineRunnerClass::runCancelled, this, &TopToolbars::updateRunButtonState);
        connect(m_pipelineRunner, &PipelineRunnerClass::pausedStateChanged, this, &TopToolbars::updateRunButtonState);

        // Masque le bouton dès le démarrage d'un nouveau calcul pour éviter d'exporter un résultat obsolète.
        // L'affichage du bouton à l'arrivée de mosaicReady est géré par MainWindow après vérification de péremption.
        connect(m_pipelineRunner, &PipelineRunnerClass::runStarted, this, [this]() {
            setExportVisible(false);
        });
    }
}

void TopToolbars::createModeButtons(QWidget *stages, QHBoxLayout *stageLayout)
{
    m_modeGroup = new QButtonGroup(stages);
    m_modeGroup->setExclusive(true);

    for (int i = 0; i < FrontendUtils::MODE_NAMES.size(); ++i) {
        const QString label = QStringLiteral("%1   %2").arg(i + 1).arg(FrontendUtils::MODE_NAMES.at(i));
        auto *button = FrontendUtils::makeButton(label, stages);
        button->setCheckable(true);
        button->setObjectName(QStringLiteral("mode%1").arg(i));

        // Seul le mode 0 (1 Projet) est actif au démarrage
        button->setEnabled(i == 0);

        m_modeGroup->addButton(button, i);
        stageLayout->addWidget(button);
        connect(button, &QPushButton::clicked, this, [this, i]() { m_mainWindow->setMode(i); });
    }
}

void TopToolbars::createActionButtons(
    QWidget* stages, QHBoxLayout* stageLayout)
{
    m_runButton =
        FrontendUtils::makeButton(tr("Tout lancer"), stages, true);
    m_runButton->setObjectName(QStringLiteral("runPipelineButton"));
    stageLayout->addWidget(m_runButton);

    connect(m_runButton, &QPushButton::clicked,
        this, &TopToolbars::handleRunButtonClicked);

    m_stopButton = FrontendUtils::makeButton(tr("Arrêter"), stages);
    m_stopButton->setObjectName(QStringLiteral("stopPipelineButton"));
    m_stopButton->setVisible(false);
    stageLayout->addWidget(m_stopButton);

    connect(m_stopButton, &QPushButton::clicked, this, [this]() {
        if (m_pipelineRunner)
            m_pipelineRunner->cancelRun();
    });

    auto* toolbar = m_toolbarLayout->parentWidget();

    auto* saveButton =
        FrontendUtils::makeButton(tr("Enregistrer"), toolbar);
    saveButton->setObjectName(QStringLiteral("saveProjectButton"));
    saveButton->setToolTip(tr("Enregistrer le projet (Ctrl+S)"));
    m_toolbarLayout->addWidget(saveButton, 0, 1);

    connect(saveButton, &QPushButton::clicked,
        m_mainWindow, &MainWindow::saveProject);

    m_exportButton =
        FrontendUtils::makeButton(tr("Exporter…"), toolbar);
    m_exportButton->setObjectName(QStringLiteral("exportPipelineButton"));
    m_exportButton->setVisible(false);
    m_toolbarLayout->addWidget(m_exportButton, 0, 2);

    connect(m_exportButton, &QPushButton::clicked,
        m_mainWindow, &MainWindow::showExportDialog);
}

void TopToolbars::createModesBar()
{
    auto* toolbar = new QWidget(this);
    m_toolbarLayout = new QGridLayout(toolbar);
    m_toolbarLayout->setContentsMargins(8, 10, 8, 5);
    m_toolbarLayout->setHorizontalSpacing(4);
    m_toolbarLayout->setVerticalSpacing(6);
    m_toolbarLayout->setColumnStretch(0, 1);

    auto* stages = new QWidget(toolbar);
    auto* stageLayout = new QHBoxLayout(stages);
    stageLayout->setContentsMargins(0, 0, 0, 0);
    stageLayout->setSpacing(4);

    createModeButtons(stages, stageLayout);
    stageLayout->addStretch();
    createActionButtons(stages, stageLayout);

    m_toolbarLayout->addWidget(stages, 0, 0);

    static_cast<QVBoxLayout*>(layout())->addWidget(toolbar);
}

void TopToolbars::handleRunButtonClicked()
{
    if (!m_pipelineRunner || m_pipelineRunner->isWaitingForPyramids()) return;

    // Logique à 3 états :
    // 1. En cours d'exécution -> demande une mise en pause propre après l'étape active.
    // 2. En pause -> reprend l'exécution là où elle s'était arrêtée.
    // 3. Inactif -> démarre une exécution complète depuis l'étape 1.

    if (m_pipelineRunner->isRunning()) {
        m_pipelineRunner->pauseRun();
    } else if (m_pipelineRunner->isPaused()) {
        m_mainWindow->requestPausedRunContinuation();
    } else {
        m_mainWindow->requestRun(1);
    }
}

void TopToolbars::updateRunButtonState()
{
    if (!m_runButton || !m_pipelineRunner) return;

    // Met à jour l'icône et l'intitulé du bouton selon l'état réel du runner backend (+ afficher / masquer le bouton Stop).
    if (m_pipelineRunner->isRunning()) {
        m_runButton->setText(m_pipelineRunner->isWaitingForPyramids() ? tr("En attente…") : tr("Pause"));
        if (m_stopButton) m_stopButton->setVisible(true);
    } else if (m_pipelineRunner->isPaused()) {
        m_runButton->setText(tr("Reprendre"));
        if (m_stopButton) m_stopButton->setVisible(true);  // Affiché lorsque le calcul est en pause
    } else {
        m_runButton->setText(tr("Tout lancer"));
        if (m_stopButton) m_stopButton->setVisible(false); // Masqué au repos
    }
}

void TopToolbars::createOptionsBar()
{
    auto* toolbar = m_toolbarLayout->parentWidget();

    auto* modeLabel = new QLabel(
        tr("Calques : mosaïque, tuiles, coutures, erreur d'alignement"),
        toolbar);
    modeLabel->setObjectName(QStringLiteral("modeDescription"));
    modeLabel->setWordWrap(true);
    modeLabel->setStyleSheet(QStringLiteral(
        "font-size:13px; font-weight:500; color:#e0e0e0;"));
    m_toolbarLayout->addWidget(modeLabel, 1, 0);

    m_parametersButton =
        FrontendUtils::makeButton(tr("Paramètres"), toolbar);
    m_parametersButton->setObjectName(QStringLiteral("parametersButton"));
    m_parametersButton->setCheckable(true);

    // Style discret, distinct des actions principales.
    m_parametersButton->setStyleSheet(QStringLiteral(
        "QPushButton#parametersButton {"
        " background:#303030; color:#bdbdbd;"
        " border:1px solid #505050; border-radius:3px;"
        " padding:5px 8px;"
        "}"
        "QPushButton#parametersButton:checked {"
        " background:#414141; color:#ededed;"
        " border-color:#737373;"
        "}"
        "QPushButton#parametersButton:enabled:hover {"
        " background:#494949; color:#ffffff;"
        "}"
        "QPushButton#parametersButton:disabled {"
        " background:#282828; color:#777777; border-color:#383838;"
        "}"
    ));

    // Même colonne qu'Enregistrer : largeur et alignement communs.
    m_toolbarLayout->addWidget(m_parametersButton, 1, 1);
    setParametersState(false, false);

    connect(m_parametersButton, &QPushButton::clicked,
        this, [this](bool checked) {
            m_mainWindow->setParametersVisible(checked);
        });

    auto* separator = new QFrame(this);
    separator->setFrameShape(QFrame::HLine);
    separator->setFrameShadow(QFrame::Plain);
    separator->setFixedHeight(3);
    separator->setStyleSheet(QStringLiteral(
        "background-color:#202020; border:none;"));

    static_cast<QVBoxLayout*>(layout())->addWidget(separator);
}

void TopToolbars::updateTitle(const QString &/*projectName*/)
{
    // Conservé vide : le nom du projet est directement affiché dans la barre de titre de la fenêtre.
}

void TopToolbars::setExportVisible(bool visible)
{
    m_exportVisible = visible;
    if (m_exportButton) {
        m_exportButton->setVisible(visible);
    }
}

void TopToolbars::updateDubiousState(int dubiousCount)
{
    if (auto *alignBtn = findChild<QPushButton *>(QStringLiteral("mode2"))) {
        if (dubiousCount > 0) {
            alignBtn->setText(QStringLiteral("3   %1 (! %2)").arg(FrontendUtils::MODE_NAMES.at(2)).arg(dubiousCount));
        } else {
            alignBtn->setText(QStringLiteral("3   %1").arg(FrontendUtils::MODE_NAMES.at(2)));
        }
    }
}

void TopToolbars::setParametersState(bool available, bool visible)
{
    if (!m_parametersButton)
        return;

    m_parametersButton->setEnabled(available);
    m_parametersButton->setChecked(visible);
    if (!available)
        m_parametersButton->setToolTip(tr("Aucun paramètre dans ce mode"));
    else
        m_parametersButton->setToolTip(visible ? tr("Masquer les paramètres") : tr("Afficher les paramètres"));
}

void TopToolbars::setModeEnabled(int modeIndex, bool enabled)
{
    if (!m_modeGroup) {
        return;
    }
    if (QAbstractButton *button = m_modeGroup->button(modeIndex)) {
        button->setEnabled(enabled);
        if (enabled) {
            button->setToolTip(tr("Afficher la vue %1").arg(FrontendUtils::MODE_NAMES.at(modeIndex)));
        } else {
            button->setToolTip(QString());
        }
    }
}

bool TopToolbars::isModeEnabled(int modeIndex) const
{
    if (!m_modeGroup) {
        return false;
    }
    if (QAbstractButton *button = m_modeGroup->button(modeIndex)) {
        return button->isEnabled();
    }
    return false;
}

void TopToolbars::resetModesAvailability()
{
    if (!m_modeGroup) {
        return;
    }
    for (QAbstractButton *button : m_modeGroup->buttons()) {
        const int modeIndex = m_modeGroup->id(button);
        button->setEnabled(modeIndex == 0);
        button->setToolTip(QString());
    }
}
