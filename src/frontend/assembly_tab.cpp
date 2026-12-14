// src/frontend/assembly_tab.cpp
#include "assembly_tab.h"
#include "frontendutils.h"
#include "mainwindow.h"
#include "pipeline_option_combos.h"
#include "projectgrid.h"

#include <algorithm>
#include <QComboBox>
#include <QCoreApplication>
#include <QEvent>
#include <QFormLayout>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>

namespace {

QLabel *sectionTitle(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text, parent);
    QFont font = label->font();
    font.setBold(true);
    label->setFont(font);
    return label;
}

}

AssemblyTab::AssemblyTab(MainWindow *mainWindow, ProjectGrid *projectGrid, QWidget *parent)
    : QWidget(parent), m_mainWindow(mainWindow), m_projectGrid(projectGrid)
{
    auto *chainLayout = new QVBoxLayout(this);
    chainLayout->setContentsMargins(6, 8, 6, 8);
    setupMethodControls(chainLayout);
    chainLayout->addSpacing(12);
    setupStepList(chainLayout);
    chainLayout->addStretch(1);

    updateChoices(m_projectGrid->state().pipelineChoices);
}

QComboBox *AssemblyTab::addStage(FrontendNs::PipelineOption option)
{
    QComboBox *combo = PipelineOptionCombos::create(option, m_methodsForm->parentWidget());
    m_methodsForm->addRow(PipelineOptionCombos::title(option), combo);
    return combo;
}

// Une ligne par étape qui peut être remplie par plusieurs steps du registre (voir PipelineOptionCombos).
void AssemblyTab::setupMethodControls(QVBoxLayout *layout)
{
    using FrontendNs::PipelineOption;
    layout->addWidget(sectionTitle(tr("Méthodes"), layout->parentWidget()));
    m_methodsForm = FrontendUtils::makePanelFormLayout();
    layout->addLayout(m_methodsForm);
    m_isLightGlueAvailable = PipelineOptionCombos::isLightGlueAvailable();

    m_overlapCombo = addStage(PipelineOption::Overlap);
    m_matchingCombo = addStage(PipelineOption::Matching);

    // Le Vote 2D suit l'appariement (voir usesVote2D) : rien à choisir, seulement une note.
    m_voteNote = FrontendUtils::mutedLabel(tr("+ Vote 2D (automatique)"), m_methodsForm->parentWidget());
    m_voteNote->setToolTip(tr("Écarte les correspondances aberrantes. Pas avec la corrélation de phase."));
    m_methodsForm->addRow(QString(), m_voteNote);

    m_intensityCombo = addStage(PipelineOption::Intensity);
    m_seamCombo = addStage(PipelineOption::Seam);
    m_verificationCombo = addStage(PipelineOption::Verification);

    // Connectés une fois tous les menus remplis : ajouter une entrée change l'index courant.
    for (QComboBox *combo : {m_overlapCombo, m_matchingCombo, m_intensityCombo, m_seamCombo, m_verificationCombo})
        connect(combo, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this,
                &AssemblyTab::applyChoices);
}

void AssemblyTab::setupStepList(QVBoxLayout *layout)
{
    layout->addWidget(sectionTitle(tr("Étapes"), layout->parentWidget()));
    m_stepList = new QListWidget(layout->parentWidget());
    m_stepList->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_stepList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_stepList->setTextElideMode(Qt::ElideRight);
    m_stepList->setToolTip(tr("Double-clic : relancer à partir de cette étape"));
    layout->addWidget(m_stepList);
    auto *relaunch = FrontendUtils::makeButton(tr("Relancer à partir d'ici"), layout->parentWidget());
    layout->addWidget(relaunch);

    // Un double-clic sur une étape déclenche immédiatement la relance à partir de celle-ci.
    connect(m_stepList, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *item) {
        m_mainWindow->requestRun(item->data(Qt::UserRole).toInt());
    });
    // Relance le pipeline à partir de l'étape sélectionnée en exploitant les checkpoints existants.
    connect(relaunch, &QPushButton::clicked, this, [this]() {
        const int row = std::max(0, m_stepList->currentRow());
        m_mainWindow->requestRun(row + 1);
    });
}

std::array<std::pair<FrontendNs::PipelineOption, QComboBox *>, 5> AssemblyTab::optionCombos() const
{
    using FrontendNs::PipelineOption;
    return {{{PipelineOption::Overlap, m_overlapCombo},
             {PipelineOption::Matching, m_matchingCombo},
             {PipelineOption::Intensity, m_intensityCombo},
             {PipelineOption::Seam, m_seamCombo},
             {PipelineOption::Verification, m_verificationCombo}}};
}

void AssemblyTab::applyChoices()
{
    FrontendNs::PipelineChoices choices = m_projectGrid->state().pipelineChoices;   // garde les corrections manuelles
    for (const auto &[option, combo] : optionCombos())
        PipelineOptionCombos::apply(combo, option, choices);
    if (choices == m_projectGrid->state().pipelineChoices)
        return;
    // Les résultats sont gardés, à recalculer (#404) : pas de confirmation. Avec une image finale, la fenêtre indique
    // déjà si elle correspond aux nouveaux choix (pipelineChoicesChanged).
    m_mainWindow->applyGridChange(tr("Modifier les méthodes de la chaîne"), [this, choices]() {
        m_projectGrid->setPipelineChoices(choices);   // le projet prévient l'interface, qui rappelle updateChoices
    }, false);
    if (!m_mainWindow->hasFinalMosaic)
        m_mainWindow->updateStatus(tr("Méthodes modifiées : elles seront appliquées au prochain calcul."));
}

void AssemblyTab::updateChoices(const FrontendNs::PipelineChoices &requestedChoices)
{
    FrontendNs::PipelineChoices choices = requestedChoices;
    // Un projet rouvert peut avoir choisi LightGlue sur un poste où le modèle manque : on revient à la méthode par
    // défaut, dans le projet aussi, pour que le menu affiché et le script envoyé restent d'accord.
    if (choices.matchingStep == "lightglue" && !m_isLightGlueAvailable) {
        choices.matchingStep = FrontendNs::PipelineChoices{}.matchingStep;
        m_projectGrid->setPipelineChoices(choices);   // peut rappeler updateChoices avec ces choix : sans effet de plus
        m_mainWindow->updateStatus(tr("Modèle LightGlue introuvable : appariement par corrélation de phase."));
    }
    for (const auto &[option, combo] : optionCombos())
        PipelineOptionCombos::select(combo, option, choices);
    refreshVoteNote(choices);
    refreshStepList(choices);
    // La note du Vote 2D ou une étape a pu apparaître : la zone de défilement du panneau (RightPanel) recalcule la
    // hauteur de l'onglet, ce qu'elle ne fait pas d'elle-même quand le contenu change de taille.
    for (QWidget *ancestor = parentWidget(); ancestor; ancestor = ancestor->parentWidget()) {
        if (auto *scrollArea = qobject_cast<QScrollArea *>(ancestor)) {
            QCoreApplication::postEvent(scrollArea, new QEvent(QEvent::LayoutRequest));
            break;
        }
    }
}

void AssemblyTab::refreshVoteNote(const FrontendNs::PipelineChoices &choices)
{
    m_methodsForm->setRowVisible(m_voteNote, FrontendNs::usesVote2D(choices));
}

void AssemblyTab::refreshStepList(const FrontendNs::PipelineChoices &choices)
{
    const auto steps = FrontendUtils::pipelineSteps(choices);
    // Mêmes étapes : la liste est gardée telle quelle, avec l'étape sélectionnée pour « Relancer à partir d'ici ».
    bool isUnchanged = m_stepList->count() == static_cast<int>(steps.size());
    for (int row = 0; isUnchanged && row < m_stepList->count(); ++row)
        isUnchanged = m_stepList->item(row)->text() == steps[static_cast<std::size_t>(row)].displayName;
    if (isUnchanged)
        return;
    m_stepList->clear();
    for (std::size_t i = 0; i < steps.size(); ++i) {
        auto *item = new QListWidgetItem(steps[i].displayName, m_stepList);
        item->setData(Qt::UserRole, static_cast<int>(i + 1));
    }
    // Toutes les étapes visibles sans barre de défilement : c'est l'onglet entier qui défile.
    int height = 2 * m_stepList->frameWidth();
    for (int row = 0; row < m_stepList->count(); ++row)
        height += m_stepList->sizeHintForRow(row);
    m_stepList->setFixedHeight(height + 4);
    setActiveStep(m_activeStep);
}

void AssemblyTab::setActiveStep(int stepNumber)
{
    m_activeStep = stepNumber;
    if (!m_stepList) return;

    // Si aucune étape n'est active (ex. calcul terminé ou inactif), désélectionne la liste.
    if (stepNumber <= 0 || stepNumber > m_stepList->count()) {
        m_stepList->clearSelection();
        m_stepList->setCurrentRow(-1);
        return;
    }

    // Sélectionne et fait défiler automatiquement jusqu'à l'étape active.
    m_stepList->setCurrentRow(stepNumber - 1);
    m_stepList->scrollToItem(m_stepList->item(stepNumber - 1));
}
