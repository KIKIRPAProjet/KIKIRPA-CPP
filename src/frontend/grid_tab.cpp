/**
 * @brief implémentation de la grille de tuile
 */
#include "grid_tab.h"
#include "mainwindow.h"
#include "artworkcanvas.h"
#include "frontendutils.h"
#include "pipeline_runner.h"
#include "undo_commands.h"

#include "core/io/pyramid_cache.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <system_error>
#include <vector>
#include <QEvent>
#include <QFileDialog>
#include <QGuiApplication>
#include <QLocale>
#include <QMessageBox>
#include <QMouseEvent>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QLabel>
#include <QSpinBox>
#include <QDoubleSpinBox>
#include <QCheckBox>
#include <QGroupBox>
#include <QPushButton>
#include <QFileInfo>
#include <QSignalBlocker>
#include <QWheelEvent> 

namespace {
constexpr int kMaxGridSize = 20;
constexpr int kMaxOverlapPercent = 90;
constexpr double kMaxUncertainty = 1000000.0;
constexpr int kUncertaintyDecimals = 3;
constexpr int ADVANCED_TOP_MARGIN_PX = 4;
constexpr int ADVANCED_SPACING_PX = 6;
// Au-delà, le nom de la référence est raccourci en son milieu : il ne doit pas fixer la largeur du panneau.
constexpr int kMaxReferenceNameCharacters = 28;

// Identifiants de fusion QUndoCommand pour les champs numériques : les pas successifs sur une même spinbox
// fusionnent en une seule action Ctrl+Z.
constexpr int kMergeGridRows = 1001;
constexpr int kMergeGridColumns = 1002;
constexpr int kMergeHorizOverlap = 1003;
constexpr int kMergeVertOverlap = 1004;
constexpr int kMergeUncertainty = 1005;

// Met à jour un contrôle sans déclencher ses signaux (évite les mises à jour récursives).
template <typename Widget, typename Setter, typename Value>
void setSilently(Widget *widget, Setter setter, const Value &value)
{
    if (!widget)
        return;
    const QSignalBlocker blocker(widget);
    (widget->*setter)(value);
}

template <typename BaseSpinBox>
class NoWheelSpinBoxBase final : public BaseSpinBox
{
    public:
        using BaseSpinBox::BaseSpinBox;

    protected:
        void wheelEvent(QWheelEvent *event) override
        {
            event->ignore();
        }

        // Un clic sur une flèche peut ouvrir la confirmation de MainWindow::applyGridChange : le relâchement de la
        // souris part alors dans la boîte, et le champ continuerait à défiler une fois celle-ci fermée.
        void mousePressEvent(QMouseEvent *event) override
        {
            BaseSpinBox::mousePressEvent(event);
            if (QGuiApplication::mouseButtons().testFlag(Qt::LeftButton))
                return;
            QMouseEvent release(QEvent::MouseButtonRelease, event->position(), event->globalPosition(),
                                event->button(), Qt::NoButton, event->modifiers());
            BaseSpinBox::mouseReleaseEvent(&release);
        }
};

using NoWheelSpinBox = NoWheelSpinBoxBase<QSpinBox>;
using NoWheelDoubleSpinBox = NoWheelSpinBoxBase<QDoubleSpinBox>;
}

GridTab::GridTab(MainWindow *mainWindow, ProjectGrid *projectGrid, ArtworkCanvas *canvas, QWidget *parent)
    : QScrollArea(parent),
      m_mainWindow(mainWindow),
      m_projectGrid(projectGrid),
      m_canvas(canvas)
{
    setWidgetResizable(true);
    setFrameShape(QFrame::NoFrame);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    FrontendUtils::installAutoHideScrollBars(this);

    m_gridTabPage = new QWidget(this);
    auto *gridLayout = new QVBoxLayout(m_gridTabPage);
    gridLayout->setContentsMargins(7, 8, 7, 8);

    m_gridSummaryLabel = new QLabel;
    gridLayout->addWidget(m_gridSummaryLabel);

    gridLayout->addWidget(createGridDimensionsGroup(m_gridTabPage));

    m_selectedGridTileLabel = FrontendUtils::mutedLabel(QString(), m_gridTabPage);
    m_selectedGridTileLabel->setWordWrap(true);
    gridLayout->addWidget(m_selectedGridTileLabel);

    createTileActions(gridLayout);

    gridLayout->addWidget(createGridCaptureGroup(m_gridTabPage));

    createReferenceActions(gridLayout);
    createCacheActions(gridLayout);
    gridLayout->addStretch();

    setWidget(m_gridTabPage);
    setObjectName(QStringLiteral("gridTabScrollArea"));

    setupConnections();
    // Infobulle et état du bouton de comparaison : posés depuis l'état réel plutôt qu'en double à la construction.
    updateReferenceLabel(m_projectGrid->state());
}

/**
 * Construit les boutons d'action sur la tuile sélectionnée (ajout, retrait).
 */
void GridTab::createTileActions(QVBoxLayout *layout)
{
    m_importFolderButton = FrontendUtils::makeButton(tr("Importer un dossier de tuiles…"), m_gridTabPage);
    m_importFolderButton->setToolTip(tr("Ajoute à la grille toutes les tuiles d'un dossier (Ctrl+I)"));
    layout->addWidget(m_importFolderButton);
    auto *tileEditLayout = new QHBoxLayout;
    m_addTileButton = FrontendUtils::makeButton(tr("Ajouter tuile…"), m_gridTabPage);
    m_removeTileButton = FrontendUtils::makeButton(tr("Supprimer tuile"), m_gridTabPage);
    tileEditLayout->addWidget(m_addTileButton);
    tileEditLayout->addWidget(m_removeTileButton);
    layout->addLayout(tileEditLayout);
}

/**
 * Construit l'étiquette et les boutons liés à l'image de référence et à la validation.
 */
void GridTab::createReferenceActions(QVBoxLayout *layout)
{
    m_referencePathLabel = FrontendUtils::mutedLabel(tr("Aucune image de référence"), m_gridTabPage);
    m_referencePathLabel->setObjectName(QStringLiteral("referencePathLabel"));
    m_referencePathLabel->setWordWrap(true);
    layout->addWidget(m_referencePathLabel);

    m_importReferenceButton = FrontendUtils::makeButton(tr("Importer une image de référence…"), m_gridTabPage);
    m_compareReferenceButton = FrontendUtils::makeButton(tr("Comparer à l'image de référence"), m_gridTabPage);
    m_compareReferenceButton->setObjectName(QStringLiteral("compareReferenceButton"));
    // État et infobulle du bouton : une seule source, updateReferenceLabel, qui dit aussi ce qui manque.
    m_compareReferenceButton->setEnabled(false);
    m_validateGridButton = FrontendUtils::makeButton(tr("Valider la grille"), m_gridTabPage, true);
    m_validateGridButton->setObjectName(QStringLiteral("validateGridButton"));
    m_importReferenceButton->setToolTip(tr("Charge une image assemblée pour vérifier le placement des tuiles."));
    m_validateGridButton->setToolTip(
        tr("Vérifie les tuiles et les paramètres, puis prépare la configuration du calcul "
           "(effectué automatiquement au lancement)."));

    layout->addWidget(m_importReferenceButton);
    layout->addWidget(m_compareReferenceButton);

    m_emptyCellsLabel = new QLabel(m_gridTabPage);
    m_emptyCellsLabel->setWordWrap(true);
    layout->addWidget(m_emptyCellsLabel);
    layout->addWidget(m_validateGridButton);
}

/**
 * Construit le bouton qui vide le cache des pyramides du projet.
 */
void GridTab::createCacheActions(QVBoxLayout *layout)
{
    m_freeCacheButton = FrontendUtils::makeButton(tr("Libérer l'espace du cache"), m_gridTabPage);
    m_freeCacheButton->setToolTip(
        tr("Supprime les données calculées de ce projet. Les TIFF sources ne sont pas supprimés."));
    layout->addWidget(m_freeCacheButton);
}

/**
 * Vide le cache des pyramides du projet, après avoir annoncé la place récupérée et demandé confirmation.
 * Les pyramides sont des données dérivées : elles sont reconstruites au prochain calcul ou à la prochaine
 * ouverture du projet. Rien n'est supprimé pendant un calcul : ce serait provoquer une course avec le pipeline,
 * qui lit ces fichiers.
 */
bool GridTab::warnIfCacheIsInUse()
{
    if (m_mainWindow->pipelineRunner != nullptr && m_mainWindow->pipelineRunner->isRunning()) {
        QMessageBox::information(this, tr("Calcul en cours"),
                                 tr("Attendez la fin du calcul avant de supprimer le cache."));
        return true;
    }
    // Le pipeline n'est pas le seul à se servir du cache : l'interface y écrit elle aussi, en arrière-plan,
    // dès qu'une grille est chargée. Purger pendant cette tâche supprimerait des fichiers en cours d'écriture.
    if (m_projectGrid->isGeneratingPyramids()) {
        QMessageBox::information(this, tr("Préparation en cours"),
                                 tr("Les vignettes sont en cours de préparation. Réessayez quand elle sera "
                                    "terminée."));
        return true;
    }
    return false;
}

void GridTab::updateCacheButtonState()
{
    const bool pipelineRunning =
        m_mainWindow->pipelineRunner != nullptr && m_mainWindow->pipelineRunner->isRunning();
    m_freeCacheButton->setEnabled(!pipelineRunning && !m_projectGrid->isGeneratingPyramids() &&
                                  !m_projectGrid->state().tileDirectory.isEmpty());
}

void GridTab::freePyramidCache()
{
    // Le bouton grisé ne suffit pas : c'est de la signalisation, pas une garantie. L'état du bouton peut
    // dater, et un raccourci clavier ou un script de test appelle cette fonction directement.
    if (warnIfCacheIsInUse()) return;

    if (m_projectGrid->state().tileDirectory.isEmpty()) {
        QMessageBox::information(this, tr("Libérer l'espace"), tr("Aucun projet ouvert."));
        return;
    }
    // Un seul dossier : le cache du projet ouvert, sous le dossier de travail (core/io/work_directory.h). Les
    // caches des autres projets n'y sont pas touchés.
    const std::filesystem::path cacheDirectory = FrontendUtils::projectCacheDirectory();
    const QString shownDirectory = QString::fromStdString(IONs::pathToUtf8(cacheDirectory));
    // Garde de la suppression : seul un sous-dossier direct de <travail>/.cache, nommé par une clé valide et sans
    // lien vers ailleurs, peut être vidé. La clé vient d'un fichier .projPolyptik, que n'importe qui peut modifier.
    if (!IONs::isProjectCacheDirectory(cacheDirectory)) {
        QMessageBox::warning(this, tr("Libérer l'espace"),
                             tr("%1 n'est pas un dossier de cache de projet : rien n'a été supprimé.")
                                 .arg(shownDirectory));
        return;
    }

    // La place récupérée est annoncée avant de demander : l'utilisateur doit savoir ce qu'il échange.
    std::error_code errorCode;
    const std::uintmax_t total = FrontendUtils::cacheDirectorySize(cacheDirectory, errorCode);
    if (errorCode) {
        QMessageBox::warning(this, tr("Libérer l'espace"),
                             tr("Le cache n'a pas pu être parcouru : %1")
                                 .arg(QString::fromStdString(errorCode.message())));
        return;
    }
    if (total == 0) {
        QMessageBox::information(this, tr("Libérer l'espace"), tr("Le cache est déjà vide."));
        return;
    }

    const QString question = tr("Supprimer les %1 du cache de ce projet ?\n%2\n\nLes pyramides, la mosaïque "
                                "calculée et les points de reprise seront effacés : le prochain calcul repartira du "
                                "début, et l'image finale ne pourra plus être exportée avant ce calcul.")
                                 .arg(QLocale().formattedDataSize(static_cast<qint64>(total)), shownDirectory);
    if (QMessageBox::question(this, tr("Libérer l'espace"), question) != QMessageBox::Yes)
        return;

    // Encore une fois, et c'est celle qui compte : la boîte de confirmation fait tourner la boucle
    // d'événements, donc un calcul ou une préparation a pu démarrer pendant que la question était à l'écran.
    if (warnIfCacheIsInUse()) return;

    bool failed = false;
    const std::size_t removed = FrontendUtils::clearProjectCache(cacheDirectory, &failed);
    if (removed > 0) {
        if (m_canvas)
            m_canvas->refreshPyramidCache();
        if (m_mainWindow)
            m_mainWindow->handleProjectCacheCleared();
    }
    // Un ménage interrompu ne doit pas être annoncé comme terminé : il reste des fichiers, et c'est un deuxième
    // appui sur le bouton qui les emportera.
    if (failed) {
        QMessageBox::warning(this, tr("Libérer l'espace"),
                             tr("%n élément(s) supprimé(s), mais une partie du cache n'a pas pu l'être. "
                                "Réessayez pour supprimer le reste.",
                                "", static_cast<int>(removed)));
        return;
    }
    QMessageBox::information(this, tr("Libérer l'espace"),
                             tr("%n élément(s) supprimé(s) du cache.", "", static_cast<int>(removed)));
}

/**
 * Construit le groupe de dimensions de la grille et l'ordre de prise de vue.
 */
QWidget *GridTab::createGridDimensionsGroup(QWidget *parent)
{
    QWidget *container = new QWidget(parent);
    auto *layout = new QVBoxLayout(container);
    layout->setContentsMargins(0, 0, 0, 0);

    auto *dimensions = FrontendUtils::makePanelFormLayout();
    m_gridRowsSpin = new NoWheelSpinBox(container);
    m_gridRowsSpin->setRange(1, kMaxGridSize);
    m_gridRowsSpin->setValue(m_projectGrid->state().gridRows);
    m_gridRowsSpin->setToolTip(tr("Nombre de rangées dans la grille des tuiles."));

    m_gridColumnsSpin = new NoWheelSpinBox(container);
    m_gridColumnsSpin->setRange(1, kMaxGridSize);
    m_gridColumnsSpin->setValue(m_projectGrid->state().gridColumns);
    m_gridColumnsSpin->setToolTip(tr("Nombre de colonnes dans la grille des tuiles."));

    dimensions->addRow(tr("Lignes"), m_gridRowsSpin);
    dimensions->addRow(tr("Colonnes"), m_gridColumnsSpin);
    layout->addLayout(dimensions);

    return container;
}

/**
 * construit le groupe gérant les dimensions physiques de la grille, le recouvrement et l'incertitude.
 */
QWidget *GridTab::createGridCaptureGroup(QWidget *parent)
{
    auto *captureGroup = new QGroupBox(tr("Prise de vue"), parent);
    auto *groupLayout = new QVBoxLayout(captureGroup);
    auto *captureForm = FrontendUtils::makePanelFormLayout();

    m_horizontalOverlapSpin = new NoWheelSpinBox(captureGroup);
    m_horizontalOverlapSpin->setRange(1, kMaxOverlapPercent);
    m_horizontalOverlapSpin->setSuffix(QStringLiteral(" %"));
    m_horizontalOverlapSpin->setValue(m_projectGrid->state().horizontalOverlap);
    m_horizontalOverlapSpin->setToolTip(tr("Part de l'image qui se retrouve entre deux tuiles côte à côte."));

    m_verticalOverlapSpin = new NoWheelSpinBox(captureGroup);
    m_verticalOverlapSpin->setRange(1, kMaxOverlapPercent);
    m_verticalOverlapSpin->setSuffix(QStringLiteral(" %"));
    m_verticalOverlapSpin->setValue(m_projectGrid->state().verticalOverlap);
    m_verticalOverlapSpin->setToolTip(tr("Part de l'image qui se retrouve entre deux tuiles superposées verticalement."));

    m_linkedOverlapCheck = new QCheckBox(tr("Lier les deux valeurs"), captureGroup);
    // Sous macOS, QMacStyle réserve une marge de focus Aqua autour des QCheckBox, qui écrase l'espacement du
    // formulaire. Même traitement que dans MasksTab.
    m_linkedOverlapCheck->setAttribute(Qt::WA_LayoutUsesWidgetRect);
    m_linkedOverlapCheck->setChecked(m_projectGrid->state().overlapsLinked);
    m_linkedOverlapCheck->setToolTip(tr("Garde le même pourcentage de recouvrement horizontal et vertical."));

    captureForm->addRow(tr("Recouvrement horizontal"), m_horizontalOverlapSpin);
    captureForm->addRow(tr("Recouvrement vertical"), m_verticalOverlapSpin);
    captureForm->addRow(m_linkedOverlapCheck);
    groupLayout->addLayout(captureForm);

    auto *advancedToggle = new QPushButton(tr("Afficher les paramètres avancés"), captureGroup);
    advancedToggle->setCheckable(true);
    advancedToggle->setFlat(true);
    advancedToggle->setToolTip(tr("Affiche la marge autorisée autour du recouvrement prévu."));
    advancedToggle->setStyleSheet(QStringLiteral("text-align:left; border:0; background:transparent; color:#9bb6d0; padding:2px 0;"));
    groupLayout->addWidget(advancedToggle);

    auto *advancedWidget = new QWidget(captureGroup);
    advancedWidget->setProperty("transparent", true);
    advancedWidget->setVisible(false);
    // Formulaire comme les autres groupes, mais sans WrapLongRows : c'est le repli des lignes qui faussait le
    // calcul de hauteur à l'affichage, pas le QFormLayout lui-même.
    auto *advancedForm = FrontendUtils::makePanelFormLayout(advancedWidget);
    advancedForm->setContentsMargins(0, ADVANCED_TOP_MARGIN_PX, 0, 0);
    advancedForm->setVerticalSpacing(ADVANCED_SPACING_PX);

    m_automaticUncertaintyCheck = new QCheckBox(tr("Automatique"), advancedWidget);
    m_automaticUncertaintyCheck->setAttribute(Qt::WA_LayoutUsesWidgetRect);
    m_automaticUncertaintyCheck->setChecked(m_projectGrid->state().automaticUncertainty);
    m_automaticUncertaintyCheck->setToolTip(tr("Laisse chaque étape calculer automatiquement sa marge d'incertitude."));

    m_uncertaintySpin = new NoWheelDoubleSpinBox(advancedWidget);
    m_uncertaintySpin->setRange(0.0, kMaxUncertainty);
    m_uncertaintySpin->setDecimals(kUncertaintyDecimals);
    m_uncertaintySpin->setSuffix(tr(" px"));
    m_uncertaintySpin->setEnabled(!m_projectGrid->state().automaticUncertainty);
    m_uncertaintySpin->setToolTip(tr("Écart maximal autorisé autour de la position attendue, en pixels."));

    advancedForm->addRow(tr("Marge d'incertitude"), m_uncertaintySpin);
    advancedForm->addRow(m_automaticUncertaintyCheck);
    groupLayout->addWidget(advancedWidget);

    connect(advancedToggle, &QPushButton::toggled, advancedWidget, [advancedToggle, advancedWidget](bool checked) {
        advancedWidget->setVisible(checked);
        advancedToggle->setText(checked ? tr("Masquer les paramètres avancés") : tr("Afficher les paramètres avancés"));
    });

    return captureGroup;
}

/**
 * Relie les signaux des boutons et des contrôles de la vue de la grille de tuiles aux slots correspondants.
 */
void GridTab::setupConnections()
{
    for (QAbstractSpinBox *spinBox :
         {static_cast<QAbstractSpinBox *>(m_gridRowsSpin),
          static_cast<QAbstractSpinBox *>(m_gridColumnsSpin),
          static_cast<QAbstractSpinBox *>(m_horizontalOverlapSpin),
          static_cast<QAbstractSpinBox *>(m_verticalOverlapSpin),
          static_cast<QAbstractSpinBox *>(m_uncertaintySpin)}) {
        spinBox->setKeyboardTracking(false);
        FrontendNs::installSpinBoxUndoForwarder(spinBox);
        FrontendUtils::applySpinBoxTextMargins(spinBox);
    }

    // Dimensions de la grille
    connect(m_gridRowsSpin, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this,
            [this](int value) {
                m_mainWindow->applyGridChange(tr("Modifier le nombre de lignes (%1)").arg(value), [this, value]() {
                    m_projectGrid->setGridRows(value);
                }, true, kMergeGridRows);
            });
    connect(m_gridColumnsSpin, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this,
            [this](int value) {
                m_mainWindow->applyGridChange(tr("Modifier le nombre de colonnes (%1)").arg(value), [this, value]() {
                    m_projectGrid->setGridColumns(value);
                }, true, kMergeGridColumns);
            });
    // Recouvrement
    connect(m_horizontalOverlapSpin, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this,
            [this](int value) {
                m_mainWindow->applyGridChange(tr("Modifier le recouvrement horizontal (%1 %)").arg(value),
                                              [this, value]() { m_projectGrid->setHorizontalOverlap(value); },
                                              true, kMergeHorizOverlap);
            });
    connect(m_verticalOverlapSpin, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this,
            [this](int value) {
                m_mainWindow->applyGridChange(tr("Modifier le recouvrement vertical (%1 %)").arg(value),
                                              [this, value]() { m_projectGrid->setVerticalOverlap(value); },
                                              true, kMergeVertOverlap);
            });
    connect(m_linkedOverlapCheck, &QCheckBox::toggled, this,
            [this](bool linked) {
                m_mainWindow->applyGridChange(
                    linked ? tr("Lier les recouvrements") : tr("Délier les recouvrements"),
                    [this, linked]() { m_projectGrid->setOverlapsLinked(linked); });
            });

    // Incertitude
    connect(m_automaticUncertaintyCheck, &QCheckBox::toggled, this,
            [this](bool automatic) {
                m_mainWindow->applyGridChange(
                    automatic ? tr("Activer l'incertitude automatique") : tr("Désactiver l'incertitude automatique"),
                    [this, automatic]() { m_projectGrid->setAutomaticUncertainty(automatic); });
            });
    connect(m_uncertaintySpin, static_cast<void (QDoubleSpinBox::*)(double)>(&QDoubleSpinBox::valueChanged), this,
            [this](double value) {
                m_mainWindow->applyGridChange(tr("Modifier la marge d'incertitude"),
                                              [this, value]() { m_projectGrid->setUncertaintyMargin(value); },
                                              true, kMergeUncertainty);
            });

    // Actions sur la tuile et la grille
    connect(m_importFolderButton, &QPushButton::clicked, this, [this]() { m_mainWindow->chooseTilesDirectory(); });
    // Ajouter, remplacer ou retirer une tuile efface toutes les corrections manuelles (onglet Paire) :
    // on prévient quand il y en a.
    const auto keepsCorrections = [this](const QString &title) {
        const qulonglong count = m_projectGrid->state().pipelineChoices.manualCorrections.size();
        return count == 0 || QMessageBox::question(this, title,
                   tr("Les %1 correction(s) manuelle(s) de paires seront effacées. Continuer ?").arg(count))
                   == QMessageBox::Yes;
    };
    connect(m_addTileButton, &QPushButton::clicked, this, [this, keepsCorrections]() {
        const QString path = QFileDialog::getOpenFileName(
            this, tr("Choisir une tuile pour la case"), QString(), tr("Images TIFF (*.tif *.tiff)"));
        if (path.isEmpty())
            return;
        const int cell = m_projectGrid->state().selectedGridCell;
        if (cell >= 0 && cell < m_projectGrid->state().gridTiles.size()
            && QFileInfo(m_projectGrid->state().gridTiles.at(cell).path).absoluteFilePath()
                   == QFileInfo(path).absoluteFilePath()) {
            return;
        }
        if (keepsCorrections(tr("Ajouter la tuile")))
            m_mainWindow->applyGridChange(tr("Ajouter ou remplacer la tuile"),
                                          [this, path]() { m_projectGrid->addTileToSelectedCell(path); });
    });
    auto removeTile = [this](bool compact) {
        if (!m_removeTileButton->isEnabled())
            return;

        const ProjectGrid::State &state = m_projectGrid->state();
        const int cell = state.selectedGridCell;

        if (cell < 0 || cell >= state.gridTiles.size()
            || (state.gridTiles.at(cell).path.isEmpty()
                && !state.gridTiles.at(cell).empty)) {
            return;
        }

        const qulonglong correctionCount =
            state.pipelineChoices.manualCorrections.size();

        QString question = compact
            ? tr("Retirer la tuile et décaler les suivantes ?")
            : tr("Retirer la tuile de la case sélectionnée (en laissant la case vide) ?");

        if (correctionCount > 0) {
            question += tr("\n\nLes %1 correction(s) manuelle(s) de paires seront également effacées.")
                            .arg(correctionCount);
        }

        if (QMessageBox::question(this, tr("Supprimer la tuile"), question)
            == QMessageBox::Yes)
            m_mainWindow->applyGridChange(tr("Retirer la tuile"),
                                          [this, compact]() { m_projectGrid->removeSelectedTile(compact); });
    };
    // Le retrait est toujours confirmé : il perd aussi la validation de la grille.
    connect(m_removeTileButton, &QPushButton::clicked, this, [removeTile]() { removeTile(true); });
    connect(m_importReferenceButton, &QPushButton::clicked, this,
            [this]() { m_mainWindow->chooseReferenceImage(); });
    connect(m_compareReferenceButton, &QPushButton::clicked,
            m_projectGrid, &ProjectGrid::compareReferenceImage);
    connect(m_validateGridButton, &QPushButton::clicked,
            m_projectGrid, &ProjectGrid::validateGrid);
    connect(m_freeCacheButton, &QPushButton::clicked, this, &GridTab::freePyramidCache);

    // L'état de la grille ne change pas quand un calcul démarre : sans ces quatre signaux, le bouton
    // resterait actif pendant tout le run.
    if (m_mainWindow->pipelineRunner != nullptr) {
        for (void (PipelineRunnerClass::*signal)() :
             {&PipelineRunnerClass::runStarted, &PipelineRunnerClass::runFinished,
              &PipelineRunnerClass::runCancelled})
            connect(m_mainWindow->pipelineRunner, signal, this, &GridTab::updateCacheButtonState);
        connect(m_mainWindow->pipelineRunner, &PipelineRunnerClass::pausedStateChanged, this,
                [this](bool) { updateCacheButtonState(); });
    }
    // La préparation des pyramides en arrière-plan écrit dans le même dossier : le bouton suit son état aussi.
    connect(m_projectGrid, &ProjectGrid::pyramidGenerationChanged, this, &GridTab::updateCacheButtonState);

    m_canvas->setGridCallbacks(
        [this](int cell) { m_projectGrid->setSelectedGridCell(cell); },
        [this](int first, int second) {
            m_mainWindow->applyGridChange(tr("Permuter deux tuiles"),
                                          [this, first, second]() { m_projectGrid->swapGridTiles(first, second); });
        },
        [this](int) { if (m_addTileButton->isEnabled()) m_addTileButton->click(); }, // double-clic sur une case
        [removeTile](bool compact) { removeTile(compact); });                         // touche Suppr et clic droit
}

/**
 * Met à jour les paramètres de la grille dans l'interface utilisateur.
 * @param gridState L'état de la grille.
 */
void GridTab::updateParameters(const ProjectGrid::State &gridState)
{
    setSilently(m_gridRowsSpin, &QSpinBox::setValue, gridState.gridRows);
    setSilently(m_gridColumnsSpin, &QSpinBox::setValue, gridState.gridColumns);
    setSilently(m_horizontalOverlapSpin, &QSpinBox::setValue, gridState.horizontalOverlap);
    setSilently(m_verticalOverlapSpin, &QSpinBox::setValue, gridState.verticalOverlap);
    setSilently(m_linkedOverlapCheck, &QCheckBox::setChecked, gridState.overlapsLinked);
    setSilently(m_automaticUncertaintyCheck, &QCheckBox::setChecked, gridState.automaticUncertainty);
    setSilently(m_uncertaintySpin, &QDoubleSpinBox::setValue, gridState.uncertaintyMargin);

    if (m_uncertaintySpin)
        m_uncertaintySpin->setEnabled(!gridState.automaticUncertainty);
}

/**
 * Met à jour le résumé de la grille dans l'interface utilisateur.
 * @param gridState L'état de la grille.
 */
void GridTab::updateSummary(const ProjectGrid::State &gridState)
{
    int activeTiles = 0;
    const int visibleCells = std::min(gridState.gridRows * gridState.gridColumns,
                                  static_cast<int>(gridState.gridTiles.size()));
    for (int index = 0; index < visibleCells; ++index) {
        const GridTile &tile = gridState.gridTiles.at(index);
        if (!tile.path.isEmpty() && !tile.empty)
            ++activeTiles;
    }

    const QString validationStatus = gridState.gridValidated ? tr(" · grille validée") : QString();
    m_gridSummaryLabel->setText(tr("%1 tuile(s) active(s) · %2 lignes × %3 colonnes%4")
                .arg(activeTiles).arg(gridState.gridRows).arg(gridState.gridColumns).arg(validationStatus));

    // Le backend exige une tuile par case : validation bloquée tant qu'il reste des cases vides.
    const int emptyCells = gridState.gridRows * gridState.gridColumns - activeTiles;
    m_validateGridButton->setEnabled(emptyCells == 0);
    m_emptyCellsLabel->setVisible(emptyCells > 0);
    m_emptyCellsLabel->setText(ProjectGrid::emptyCellsMessage(emptyCells));

    updateSelectionLabel(gridState);
    updateReferenceLabel(gridState);
}

/**
 * Met à jour l'étiquette de la case sélectionnée ».
 */
void GridTab::updateSelectionLabel(const ProjectGrid::State &gridState)
{
    const int selected = gridState.selectedGridCell;
    const bool hasSelection = selected >= 0 && selected < gridState.gridTiles.size();
    const int row = selected / std::max(1, gridState.gridColumns);
    const int column = selected % std::max(1, gridState.gridColumns);
    const GridTile tile = hasSelection ? gridState.gridTiles.at(selected) : GridTile{};
    const QString label = QStringLiteral("r%1_c%2")
            .arg(row, 2, 10, QLatin1Char('0')).arg(column, 2, 10, QLatin1Char('0'));

    if (tile.path.isEmpty()) {
        m_selectedGridTileLabel->setText(
            tile.empty ? tr("Case sélectionnée : %1 (vide)").arg(label)
                       : tr("Case sélectionnée : %1").arg(label));
        m_selectedGridTileLabel->setToolTip(QString());
    } else {
        // Raccourci comme le nom de la référence : sans cela, un nom de tuile long fixe la largeur du panneau.
        const QString fileName =
            FrontendUtils::elideMiddle(QFileInfo(tile.path).fileName(), kMaxReferenceNameCharacters);
        m_selectedGridTileLabel->setText(
            tile.empty ? tr("Sélection : %1 · %2 (vide)").arg(label,fileName)
            :tr("Sélection : %1 · %2").arg(label, fileName));
        m_selectedGridTileLabel->setToolTip(tile.path);
    }

    m_addTileButton->setEnabled(selected >= 0 && selected < gridState.gridRows * gridState.gridColumns);
    m_removeTileButton->setEnabled(hasSelection && (!tile.path.isEmpty() || tile.empty));
}

/**
 * Met à jour l'étiquette de l'image de référence.
 */
void GridTab::updateReferenceLabel(const ProjectGrid::State &gridState)
{
    const bool hasReference = !gridState.referenceImagePath.isEmpty();
    // Nom raccourci : un nom de fichier n'a pas d'espaces, donc ce label en retour à la ligne réservait toute
    // sa largeur et élargissait le panneau avec lui (issue #339). Le chemin complet passe dans l'infobulle.
    const QString referenceName = QFileInfo(gridState.referenceImagePath).fileName();
    m_referencePathLabel->setText(hasReference
            ? tr("Référence : %1").arg(FrontendUtils::elideMiddle(referenceName, kMaxReferenceNameCharacters))
            : tr("Aucune image de référence"));
    m_referencePathLabel->setToolTip(hasReference ? gridState.referenceImagePath : QString());

    const int selected = gridState.selectedGridCell;
    const bool hasActiveSelectedTile = selected >= 0 && selected < gridState.gridTiles.size()
            && !gridState.gridTiles.at(selected).path.isEmpty()
            && !gridState.gridTiles.at(selected).empty;
    m_compareReferenceButton->setEnabled(hasReference && hasActiveSelectedTile);
    if (!hasReference) {
        m_compareReferenceButton->setToolTip(tr("Importez d'abord une image de référence."));
    } else if (!hasActiveSelectedTile) {
        m_compareReferenceButton->setToolTip(tr("Sélectionnez une tuile non vide dans la grille."));
    } else {
        m_compareReferenceButton->setToolTip(tr("Compare la tuile sélectionnée à l'image de référence."));
    }
}

void GridTab::updateState(const ProjectGrid::State &gridState)
{
    // Pas de suppression pendant un calcul : le pipeline lit ces mêmes fichiers.
    updateCacheButtonState();

    updateParameters(gridState);
    updateSummary(gridState);
}

void GridTab::focusValidationControls()
{
    if (m_emptyCellsLabel && m_emptyCellsLabel->isVisible())
        ensureWidgetVisible(m_emptyCellsLabel);
    if (m_validateGridButton) {
        ensureWidgetVisible(m_validateGridButton);
        if (m_validateGridButton->isEnabled())
            m_validateGridButton->setFocus();
    }
}
