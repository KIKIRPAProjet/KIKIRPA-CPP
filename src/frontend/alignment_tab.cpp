/*
 * .cpp : le POURQUOI
 * - choix de conception : un tableau pour voir toutes les paires d'un coup et les trier, une fiche pour la paire choisie ;
 *   seules deux actions, celles qui changent le calcul (« Corriger… ») ou son suivi (« Valider ») ;
 * - cas limite : le tableau est reconstruit à chaque mise à jour des paires, signaux bloqués pour ne pas renvoyer de
 *   sélection pendant le remplissage ;
 * - unité ou repère : décalages et écarts en pixels pleine résolution (px) ;
 * - raison non évidente : les termes techniques (confiance, NCC, raison brute du calcul) restent en infobulle pour que
 *   la fiche se lise sans connaître les algorithmes.
 */
/*
 * Header : le QUOI
 * Affiche le panneau latéral « Paire » : tableau des paires, fiche de la paire choisie et ses actions.
 * - ce que ça fait : présente l'état, une explication en clair, le décalage, les points et l'écart après positionnement ;
 * - ce que ça renvoie : émet des signaux lors de la sélection, de la validation ou de la correction manuelle d'une paire ;
 * - quand ça lève une exception : si l'allocation d'un widget Qt échoue.
 */
#include "alignment_tab.h"
#include "mainwindow.h"
#include "artworkcanvas.h"
#include "frontendutils.h"
#include "pipeline_results.h"
#include "projectgrid.h"

#include <algorithm>

#include <QAbstractItemView>
#include <QCheckBox>
#include <QColor>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFont>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QListWidget>
#include <QMap>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStringList>
#include <QStyle>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QUndoStack>
#include <QVBoxLayout>

namespace {

constexpr int COLUMN_PAIR = 0;
constexpr int COLUMN_POINTS = 1;
constexpr int COLUMN_ERROR = 2;
constexpr int COLUMN_COUNT = 3;
constexpr int PAIR_INDEX_ROLE = Qt::UserRole;
constexpr int SORT_KEY_ROLE = Qt::UserRole + 1;
constexpr int TABLE_MINIMUM_HEIGHT = 105;
constexpr int PICKED_LIST_MAXIMUM_HEIGHT = 110;
// Au-delà de ce seuil (SIFT / LightGlue denses), on n'importe pas les points auto pour éviter un écran illisible.
constexpr int MAXIMUM_PRELOADED_AUTO_POINTS = 50;
constexpr double MAXIMUM_OFFSET_PX = 100000.0;

// Cellule triée sur une valeur (ordre des états, nombre, écart) plutôt que sur son texte.
class SortableItem : public QTableWidgetItem
{
public:
    SortableItem(const QString &text, double sortKey) : QTableWidgetItem(text) { setData(SORT_KEY_ROLE, sortKey); }
    bool operator<(const QTableWidgetItem &other) const override
    {
        return data(SORT_KEY_ROLE).toDouble() < other.data(SORT_KEY_ROLE).toDouble();
    }
};

QColor stateColor(FrontendUtils::PairStatus status)
{
    switch (status) {
    case FrontendUtils::PairStatus::Failed: return {239, 81, 73};
    case FrontendUtils::PairStatus::Dubious: return {240, 160, 60};
    case FrontendUtils::PairStatus::Validated: return {95, 179, 232};
    case FrontendUtils::PairStatus::Reliable: return {78, 201, 120};
    }
    return {200, 200, 200};
}

// Les paires en échec, marquées « À vérifier » (Dubious) ou sans point non validées doivent être contrôlées.
bool needsCheck(const FrontendUtils::PairAlignmentInfo &pair)
{
    return pair.status == FrontendUtils::PairStatus::Failed
        || pair.status == FrontendUtils::PairStatus::Dubious
        || (pair.totalMatches == 0 && pair.status != FrontendUtils::PairStatus::Validated);
}

QString formatPixels(double value)
{
    return QString::number(value, 'f', 1).replace('.', ',');
}

// Longueur du début (ou de la fin, si fromEnd) commun à tous les noms.
int commonLength(const QStringList &names, bool fromEnd)
{
    int length = 0;
    const QString &first = names.first();
    while (length < first.size()) {
        const QChar character = fromEnd ? first.at(first.size() - 1 - length) : first.at(length);
        for (const QString &name : names)
            if (length >= name.size() || (fromEnd ? name.at(name.size() - 1 - length) : name.at(length)) != character)
                return length;
        ++length;
    }
    return length;
}

// Noms de tuiles sans la partie commune à toutes (« 06_no filter f16 » et « 05_no filter f16 » donnent « 06 » et
// « 05 »), pour que le tableau reste lisible dans un panneau étroit. Les noms gardés tels quels si le raccourci en
// viderait un ou en rendrait deux identiques.
QMap<QString, QString> shortTileNames(const QVector<FrontendUtils::PairAlignmentInfo> &pairs)
{
    QStringList names;
    for (const auto &pair : pairs)
        names << pair.tileA << pair.tileB;
    names.removeDuplicates();
    QMap<QString, QString> shortNames;
    if (names.size() < 2)
        return shortNames;
    // Coupe seulement sur un séparateur : « 10_x » et « 11_x » ne doivent pas devenir « 0 » et « 1 ».
    const QString &first = names.first();
    const auto isSeparator = [](QChar character) { return character == '_' || character == '-' || character.isSpace(); };
    int prefix = commonLength(names, false);
    while (prefix > 0 && !isSeparator(first.at(prefix - 1)))
        --prefix;
    int suffix = commonLength(names, true);
    while (suffix > 0 && !isSeparator(first.at(first.size() - suffix)))
        --suffix;
    for (const QString &name : names) {
        QString shortName = name.mid(prefix, name.size() - prefix - suffix);
        while (!shortName.isEmpty() && isSeparator(shortName.back()))
            shortName.chop(1);
        if (shortName.isEmpty() || shortNames.key(shortName, QString()) != QString())
            return {};
        shortNames.insert(name, shortName);
    }
    return shortNames;
}

}

AlignmentTab::AlignmentTab(MainWindow *mainWindow, ArtworkCanvas *canvas, QWidget *parent)
    : QWidget(parent), m_mainWindow(mainWindow), m_canvas(canvas)
{
    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(6, 6, 6, 6);
    mainLayout->setSpacing(6);
    createSummary(mainLayout);
    auto *controlPoints = new QCheckBox(tr("Points de contrôle"), this);
    controlPoints->setObjectName(QStringLiteral("controlPointsCheck"));
    controlPoints->setAttribute(Qt::WA_LayoutUsesWidgetRect);
    mainLayout->addWidget(controlPoints);

    auto *alignmentErrors = new QCheckBox(tr("Erreur d'alignement"), this);
    alignmentErrors->setObjectName(QStringLiteral("alignmentErrorCheck"));
    alignmentErrors->setAttribute(Qt::WA_LayoutUsesWidgetRect);
    mainLayout->addWidget(alignmentErrors);

    if (m_mainWindow && m_canvas) {
        const auto syncVisibility = [this, controlPoints, alignmentErrors]() {
            const QSignalBlocker pointsBlocker(controlPoints);
            const QSignalBlocker errorsBlocker(alignmentErrors);
            controlPoints->setChecked(m_canvas->areControlPointsVisible());
            alignmentErrors->setChecked(m_canvas->isAlignmentErrorVisible());
        };
        syncVisibility();
        connect(m_canvas, &ArtworkCanvas::layerVisibilityChanged, this, syncVisibility);
        connect(controlPoints, &QCheckBox::toggled, this, [this](bool visible) {
            m_canvas->setControlPointsVisible(visible);
            m_mainWindow->updateStatus(visible ? tr("Points de contrôle affichés.")
                                               : tr("Points de contrôle masqués."));
        });
        connect(alignmentErrors, &QCheckBox::toggled, this, [this](bool visible) {
            m_canvas->setAlignmentErrorVisible(visible);
            m_mainWindow->updateStatus(visible ? tr("Erreurs d'alignement affichées.")
                                               : tr("Erreurs d'alignement masquées."));
        });
    } else {
        controlPoints->setEnabled(false);
        alignmentErrors->setEnabled(false);
    }
    createTable(mainLayout);
    createDetails(mainLayout);
    setPairs({}, 0);   // les paires arrivent avec le premier calcul (MainWindow::applyPipelineResults)
}

// Résumé des états, filtre « à vérifier » et passage à la prochaine paire à vérifier (touche N).
void AlignmentTab::createSummary(QVBoxLayout *layout)
{
    m_summaryLabel = FrontendUtils::mutedLabel(QString(), this);
    m_summaryLabel->setWordWrap(true);
    layout->addWidget(m_summaryLabel);

    auto *filterRow = new QHBoxLayout;
    m_toCheckOnly = new QCheckBox(tr("À vérifier seulement"), this);
    m_toCheckOnly->setToolTip(tr("N'afficher que les paires à vérifier ou en échec"));
    m_nextToCheckButton = FrontendUtils::makeButton(tr("Suivante à vérifier"), this);
    m_nextToCheckButton->setToolTip(tr("Aller à la prochaine paire à vérifier ou en échec (N)"));
    filterRow->addWidget(m_toCheckOnly);
    filterRow->addStretch();
    filterRow->addWidget(m_nextToCheckButton);
    layout->addLayout(filterRow);

    connect(m_toCheckOnly, &QCheckBox::toggled, this, [this](bool) { rebuildTable(); });
    connect(m_nextToCheckButton, &QPushButton::clicked, this, &AlignmentTab::nextDubiousRequested);

    m_relaunchBar = new QWidget(this);
    auto *relaunchLayout = new QHBoxLayout(m_relaunchBar);
    relaunchLayout->setContentsMargins(0, 0, 0, 0);
    relaunchLayout->setSpacing(6);
    m_relaunchLabel = FrontendUtils::mutedLabel(QString(), m_relaunchBar);
    m_relaunchLabel->setWordWrap(true);
    m_relaunchButton = FrontendUtils::makeButton(tr("Appliquer et recalculer"), m_relaunchBar, true);
    m_relaunchButton->setObjectName(QStringLiteral("recalculatePairsButton"));
    relaunchLayout->addWidget(m_relaunchLabel, 1);
    relaunchLayout->addWidget(m_relaunchButton);
    m_relaunchBar->setVisible(false);
    layout->addWidget(m_relaunchBar);

    connect(m_relaunchButton, &QPushButton::clicked, this, [this]() {
        commitPointPickingIfNeeded(true);
        cancelPointPickingUi();
        emit relaunchWithCorrectionsRequested();
    });
}

void AlignmentTab::createTable(QVBoxLayout *layout)
{
    m_table = new QTableWidget(0, COLUMN_COUNT, this);
    m_table->setObjectName(QStringLiteral("pairTable"));
    m_table->setHorizontalHeaderLabels({tr("Paire"), tr("Points"), tr("Écart (px)")});
    m_table->horizontalHeaderItem(COLUMN_ERROR)->setToolTip(tr("Écart restant après le positionnement global"));
    m_table->horizontalHeader()->setSectionResizeMode(COLUMN_PAIR, QHeaderView::Stretch);
    for (const int column : {COLUMN_POINTS, COLUMN_ERROR})
        m_table->horizontalHeader()->setSectionResizeMode(column, QHeaderView::ResizeToContents);
    m_table->verticalHeader()->setVisible(false);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setMinimumHeight(TABLE_MINIMUM_HEIGHT);
    m_table->setSortingEnabled(true);
    m_table->sortByColumn(COLUMN_POINTS, Qt::AscendingOrder);   // paires avec le moins de points en premier
    layout->addWidget(m_table, 1);

    connect(m_table, &QTableWidget::itemSelectionChanged, this, [this]() {
        const QList<QTableWidgetItem *> selected = m_table->selectedItems();
        if (selected.isEmpty())
            return;
        const int pairIndex = m_table->item(selected.first()->row(), COLUMN_PAIR)->data(PAIR_INDEX_ROLE).toInt();
        // En vue d'ensemble, m_currentPairIndex vaut encore l'ancien index : on émet quand même pour isoler la paire.
        if (pairIndex != m_currentPairIndex || !hasActiveSelection())
            emit pairSelectionRequested(pairIndex);
    });
}

// Fiche de la paire choisie : état, explication, puis « Corriger… » et « Valider » (ou saisie de points).
void AlignmentTab::createDetails(QVBoxLayout *layout)
{
    m_noSelectionLabel = FrontendUtils::mutedLabel(
        tr("Cliquez sur une paire dans le tableau ou sur le canevas pour l'inspecter."), this);
    m_noSelectionLabel->setWordWrap(true);
    m_noSelectionLabel->setVisible(false);
    layout->addWidget(m_noSelectionLabel);

    m_details = new QWidget(this);
    auto *detailsLayout = new QVBoxLayout(m_details);
    detailsLayout->setContentsMargins(0, 2, 0, 0);
    detailsLayout->setSpacing(5);

    auto *headerRow = new QHBoxLayout;
    m_pairTitleLabel = new QLabel(m_details);
    m_pairTitleLabel->setWordWrap(true);
    m_pairTitleLabel->setStyleSheet(QStringLiteral("font-weight:600; color:#ececec;"));
    m_stateLabel = new QLabel(m_details);
    headerRow->addWidget(m_pairTitleLabel, 1);
    headerRow->addWidget(m_stateLabel);
    detailsLayout->addLayout(headerRow);

    m_explanationLabel = new QLabel(m_details);
    m_explanationLabel->setWordWrap(true);
    detailsLayout->addWidget(m_explanationLabel);

    m_actionsBar = new QWidget(m_details);
    auto *actions = new QHBoxLayout(m_actionsBar);
    actions->setContentsMargins(0, 0, 0, 0);
    m_correctButton = FrontendUtils::makeButton(tr("Corriger…"), m_actionsBar, true);
    m_correctButton->setToolTip(tr("Placer des paires de points à la main en cliquant sur les deux tuiles"));
    m_validateButton = FrontendUtils::makeButton(tr("Valider"), m_actionsBar);
    m_validateButton->setToolTip(tr("Accepter cette paire telle qu'elle a été mesurée"));
    actions->addWidget(m_correctButton);
    actions->addWidget(m_validateButton);
    detailsLayout->addWidget(m_actionsBar);

    m_pickingBar = new QWidget(m_details);
    auto *pickingLayout = new QVBoxLayout(m_pickingBar);
    pickingLayout->setContentsMargins(0, 4, 0, 0);
    pickingLayout->setSpacing(6);
    m_pickingHintLabel = FrontendUtils::mutedLabel(QString(), m_pickingBar);
    m_pickingHintLabel->setWordWrap(true);
    pickingLayout->addWidget(m_pickingHintLabel);

    m_autoRefineCheckBox = new QCheckBox(tr("Recalage automatique du clic"), m_pickingBar);
    m_autoRefineCheckBox->setChecked(true);
    m_autoRefineCheckBox->setToolTip(
        tr("Ajuste automatiquement le point posé dans B par corrélation locale sur l'image "
           "(désactiver sur une zone très floue ou uniforme)."));
    pickingLayout->addWidget(m_autoRefineCheckBox);

    m_refineStatusLabel = FrontendUtils::mutedLabel(QString(), m_pickingBar);
    m_refineStatusLabel->setObjectName(QStringLiteral("refineStatusLabel"));
    m_refineStatusLabel->setWordWrap(true);
    m_refineStatusLabel->setVisible(false);
    pickingLayout->addWidget(m_refineStatusLabel);

    m_pickedPointsList = new QListWidget(m_pickingBar);
    m_pickedPointsList->setObjectName(QStringLiteral("pickedPointsList"));
    m_pickedPointsList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_pickedPointsList->setMaximumHeight(PICKED_LIST_MAXIMUM_HEIGHT);
    m_pickedPointsList->setVisible(false);
    pickingLayout->addWidget(m_pickedPointsList);

    auto *pickingButtons = new QHBoxLayout;
    pickingButtons->setContentsMargins(0, 0, 0, 0);
    m_finishPickingButton = FrontendUtils::makeButton(tr("Terminer"), m_pickingBar, true);
    m_finishPickingButton->setToolTip(tr("Terminer la saisie sur cette paire (les points placés sont déjà enregistrés)"));
    m_undoPointButton = FrontendUtils::makeButton(tr("Retirer"), m_pickingBar);
    m_undoPointButton->setToolTip(tr("Retirer la paire de points sélectionnée (clic droit / Suppr)"));
    m_clearPointsButton = FrontendUtils::makeButton(tr("Tout effacer"), m_pickingBar);
    m_clearPointsButton->setToolTip(tr("Supprimer tous les points de cette paire pour repartir de zéro"));
    m_cancelPickingButton = FrontendUtils::makeButton(tr("Annuler"), m_pickingBar);
    m_cancelPickingButton->setToolTip(tr("Annuler les modifications faites sur cette paire et quitter la saisie"));
    pickingButtons->addWidget(m_finishPickingButton);
    pickingButtons->addWidget(m_undoPointButton);
    pickingButtons->addWidget(m_clearPointsButton);
    pickingButtons->addWidget(m_cancelPickingButton);
    pickingLayout->addLayout(pickingButtons);
    m_pickingBar->setVisible(false);
    detailsLayout->addWidget(m_pickingBar);

    layout->addWidget(m_details);

    connect(m_correctButton, &QPushButton::clicked, this, &AlignmentTab::startInteractiveCorrection);
    connect(m_validateButton, &QPushButton::clicked, this, [this]() { emit pairValidated(m_currentPairIndex); });
    connect(m_pickedPointsList, &QListWidget::currentRowChanged, this, [this](int row) {
        if (m_canvas)
            m_canvas->selectPickedPoint(row);
    });
    connect(m_undoPointButton, &QPushButton::clicked, this, [this]() {
        if (!m_canvas)
            return;
        const int selectedIndex = m_canvas->selectedPickedPointIndex();
        if (selectedIndex >= 0)
            m_canvas->removePickedPoint(selectedIndex);
    });
    connect(m_clearPointsButton, &QPushButton::clicked, this, [this]() {
        clearRefineStatus();
        if (m_canvas)
            m_canvas->clearPickedPoints();
    });
    connect(m_finishPickingButton, &QPushButton::clicked, this, [this]() {
        commitPointPickingIfNeeded(true);
        cancelPointPickingUi();
    });
    connect(m_cancelPickingButton, &QPushButton::clicked, this, &AlignmentTab::cancelPointPickingByUser);
    connect(m_autoRefineCheckBox, &QCheckBox::toggled, this, [this](bool checked) {
        if (!checked)
            clearRefineStatus();
        if (m_canvas)
            m_canvas->setAutoRefineManualPoints(checked);
    });
    if (m_canvas) {
        connect(m_canvas, &ArtworkCanvas::manualPointsChanged, this, &AlignmentTab::refreshPickingUi);
        connect(m_canvas, &ArtworkCanvas::manualPointRefined, this, &AlignmentTab::updateRefineStatus);
        connect(m_canvas, &ArtworkCanvas::selectedManualPointChanged, this, [this](int selectedIndex) {
            if (m_pickedPointsList) {
                const QSignalBlocker blocker(m_pickedPointsList);
                m_pickedPointsList->setCurrentRow(selectedIndex);
            }
            if (m_undoPointButton && m_canvas && m_canvas->isPickingPoints()) {
                m_undoPointButton->setText(selectedIndex >= 0
                    ? tr("Retirer #%1").arg(selectedIndex + 1)
                    : tr("Retirer"));
                m_undoPointButton->setEnabled(selectedIndex >= 0);
            }
        });
        connect(m_canvas, &ArtworkCanvas::pointPickingCancelled, this, &AlignmentTab::cancelPointPickingByUser);
    }
}

void AlignmentTab::refreshSummaryLabels()
{
    int toCheckCount = 0;
    for (const auto &pair : m_pairs) {
        if (needsCheck(pair))
            ++toCheckCount;
    }
    const int reliableCount = static_cast<int>(m_pairs.size()) - toCheckCount;
    m_summaryLabel->setText(m_pairs.isEmpty()
        ? tr("Lancez l'assemblage pour voir les paires de tuiles et leur état.")
        : tr("%1 paire(s) : %2 fiable(s), %3 à vérifier")
              .arg(m_pairs.size()).arg(reliableCount).arg(toCheckCount));
    m_toCheckOnly->setEnabled(!m_pairs.isEmpty());
    m_nextToCheckButton->setEnabled(toCheckCount > 0);
}

void AlignmentTab::setPairs(const QVector<FrontendUtils::PairAlignmentInfo> &pairs, int currentPairIndex)
{
    const bool hadValidPrevious = !m_pairs.isEmpty() && m_currentPairIndex >= 0 && m_currentPairIndex < m_pairs.size();
    const int nextIndex = pairs.isEmpty() ? 0 : qBound(0, currentPairIndex, static_cast<int>(pairs.size()) - 1);
    const bool sameSelectedPair = hadValidPrevious && !pairs.isEmpty()
        && m_pairs.at(m_currentPairIndex).tileIndexA == pairs.at(nextIndex).tileIndexA
        && m_pairs.at(m_currentPairIndex).tileIndexB == pairs.at(nextIndex).tileIndexB;

    if (!sameSelectedPair) {
        commitPointPickingIfNeeded(false);
        cancelPointPickingUi();
    }
    m_pairs = pairs;
    m_shortTileNames = shortTileNames(m_pairs);
    m_currentPairIndex = nextIndex;

    refreshSummaryLabels();
    rebuildTable();
    updateSelectionVisibility();
    if (m_pairs.isEmpty() && m_relaunchBar)
        m_relaunchBar->setVisible(false);
    if (m_pairs.isEmpty())
        return;
    setCurrentPair(m_pairs.at(m_currentPairIndex));
}

// Une ligne par paire (seulement les paires à vérifier si le filtre est coché), puis la paire courante sélectionnée.
void AlignmentTab::rebuildTable()
{
    const QSignalBlocker blocker(m_table);
    m_table->setSortingEnabled(false);
    m_table->setRowCount(0);
    for (const auto &pair : m_pairs) {
        if (m_toCheckOnly->isChecked() && !needsCheck(pair))
            continue;
        const int row = m_table->rowCount();
        m_table->insertRow(row);
        fillRow(row, pair);
    }
    m_table->setSortingEnabled(true);
    selectCurrentRow();
}

void AlignmentTab::fillRow(int row, const FrontendUtils::PairAlignmentInfo &pair)
{
    const PairOperatorText text = FrontendNs::describePairForOperator(pair);
    auto *pairItem = new QTableWidgetItem(shortPairLabel(pair));
    pairItem->setData(PAIR_INDEX_ROLE, pair.pairIndex);
    pairItem->setToolTip(pair.pairLabel() + QStringLiteral("\n") + text.explanation);
    auto *pointsItem = new SortableItem(QString::number(pair.totalMatches), pair.totalMatches);
    const double error = pair.optimizationErrorPx.value_or(-1.0);   // non mesuré : en tête du tri croissant
    auto *errorItem = new SortableItem(pair.optimizationErrorPx ? formatPixels(error) : QStringLiteral("-"), error);
    errorItem->setToolTip(FrontendUtils::formatMeasure(pair.optimizationErrorPx, 2, QStringLiteral(" px")));
    pointsItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    errorItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    if (needsCheck(pair)) {
        const QColor alertColor = stateColor(pair.status == FrontendUtils::PairStatus::Dubious
                                                 ? FrontendUtils::PairStatus::Dubious
                                                 : FrontendUtils::PairStatus::Failed);
        QFont bold = pairItem->font();
        bold.setBold(true);
        pairItem->setFont(bold);
        for (QTableWidgetItem *cell : {pairItem, static_cast<QTableWidgetItem *>(pointsItem),
                                       static_cast<QTableWidgetItem *>(errorItem)}) {
            cell->setForeground(alertColor);
        }
    }
    m_table->setItem(row, COLUMN_PAIR, pairItem);
    m_table->setItem(row, COLUMN_POINTS, pointsItem);
    m_table->setItem(row, COLUMN_ERROR, errorItem);
}

void AlignmentTab::updateRowInPlace(const FrontendUtils::PairAlignmentInfo &pair)
{
    const QSignalBlocker blocker(m_table);
    for (int row = 0; row < m_table->rowCount(); ++row) {
        QTableWidgetItem *item = m_table->item(row, COLUMN_PAIR);
        if (item && item->data(PAIR_INDEX_ROLE).toInt() == pair.pairIndex) {
            const bool sortingEnabled = m_table->isSortingEnabled();
            m_table->setSortingEnabled(false);
            fillRow(row, pair);
            m_table->setSortingEnabled(sortingEnabled);
            selectCurrentRow();
            return;
        }
    }
}

bool AlignmentTab::hasActiveSelection() const
{
    // Sans canevas (tests unitaires isolés), une paire reste considérée sélectionnée dès que la liste n'est pas vide.
    return !m_pairs.isEmpty() && (!m_canvas || m_canvas->isSinglePairShown());
}

void AlignmentTab::updateSelectionVisibility()
{
    const bool hasSelection = hasActiveSelection();
    m_details->setVisible(hasSelection);
    m_noSelectionLabel->setVisible(!m_pairs.isEmpty() && !hasSelection);
}

void AlignmentTab::selectCurrentRow()
{
    const QSignalBlocker blocker(m_table);
    m_table->clearSelection();
    if (!hasActiveSelection()) {
        m_table->setCurrentItem(nullptr);
        return;
    }
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (m_table->item(row, COLUMN_PAIR)->data(PAIR_INDEX_ROLE).toInt() == m_currentPairIndex) {
            m_table->selectRow(row);
            m_table->scrollToItem(m_table->item(row, COLUMN_PAIR));
            return;
        }
    }
}

void AlignmentTab::setCurrentPair(const FrontendUtils::PairAlignmentInfo &pair)
{
    const bool pairChanged = (pair.pairIndex != m_currentPairIndex);
    const bool wasPicking = m_canvas && m_canvas->isPickingPoints();
    if (pairChanged && wasPicking) {
        commitPointPickingIfNeeded(false);
    }
    m_currentPairIndex = pair.pairIndex;
    if (m_currentPairIndex >= 0 && m_currentPairIndex < m_pairs.size())
        m_pairs[m_currentPairIndex] = pair;
    selectCurrentRow();
    updateSelectionVisibility();
    updateDetails(pair);

    if (pairChanged && wasPicking) {
        const bool canPick = !pair.imagePathA.isEmpty() && !pair.imagePathB.isEmpty()
                             && !pair.tileSizeA.isEmpty() && !pair.tileSizeB.isEmpty();
        if (canPick)
            startInteractiveCorrection();
        else
            cancelPointPickingUi();
    }
}

void AlignmentTab::updatePair(const FrontendUtils::PairAlignmentInfo &pair)
{
    if (pair.pairIndex < 0 || pair.pairIndex >= m_pairs.size())
        return;
    const bool membershipChanged = m_toCheckOnly->isChecked()
        && needsCheck(m_pairs.at(pair.pairIndex)) != needsCheck(pair);
    m_pairs[pair.pairIndex] = pair;
    refreshSummaryLabels();
    if (membershipChanged)
        rebuildTable();
    else
        updateRowInPlace(pair);
    if (pair.pairIndex == m_currentPairIndex)
        updateDetails(pair);
}

void AlignmentTab::setManualCorrectionState(int correctionCount, bool hasUnappliedChanges, bool canRelaunch)
{
    if (!m_relaunchBar || !m_relaunchLabel || !m_relaunchButton)
        return;
    m_relaunchButton->setEnabled(canRelaunch);
    m_relaunchButton->setToolTip(canRelaunch
        ? tr("Relancer l'assemblage à partir des corrections manuelles pour mettre à jour les positions et l'image finale")
        : tr("Un calcul est en cours ou en pause : attendez sa fin ou arrêtez-le avant de recalculer. Les corrections "
             "ajoutées entre-temps sont gardées."));
    const bool canRecalculate = correctionCount > 0 || hasUnappliedChanges;
    m_relaunchBar->setVisible(canRecalculate && !m_pairs.isEmpty());
    if (!canRecalculate)
        return;
    m_relaunchLabel->setText(correctionCount == 0
        ? tr("Les résultats sont périmés. Relancez le calcul.")
        : hasUnappliedChanges
        ? tr("%1 paire(s) corrigée(s) : relancez pour recalculer.").arg(correctionCount)
        : tr("%1 correction(s) manuelle(s) active(s).").arg(correctionCount));
    m_relaunchButton->setText(hasUnappliedChanges && correctionCount > 0
                                ? tr("Appliquer et recalculer") : tr("Recalculer"));
    m_relaunchButton->setProperty("primary", hasUnappliedChanges);
    m_relaunchButton->style()->unpolish(m_relaunchButton);
    m_relaunchButton->style()->polish(m_relaunchButton);
}

void AlignmentTab::updateDetails(const FrontendUtils::PairAlignmentInfo &pair)
{
    const PairOperatorText text = FrontendNs::describePairForOperator(pair);
    const QColor color = stateColor(pair.status);
    m_pairTitleLabel->setText(shortPairLabel(pair));
    m_pairTitleLabel->setToolTip(pair.pairLabel());
    m_stateLabel->setVisible(pair.status != FrontendUtils::PairStatus::Reliable);
    m_stateLabel->setText(text.state);
    m_stateLabel->setStyleSheet(QStringLiteral("color:%1; font-weight:600; border:1px solid %1; border-radius:8px; "
                                               "padding:1px 8px;").arg(color.name()));
    m_explanationLabel->setText(text.explanation);
    m_explanationLabel->setToolTip(text.details);
    m_stateLabel->setToolTip(text.details);
    m_validateButton->setEnabled(pair.status == FrontendUtils::PairStatus::Dubious);
}

QString AlignmentTab::shortPairLabel(const FrontendUtils::PairAlignmentInfo &pair) const
{
    return m_shortTileNames.value(pair.tileA, pair.tileA) + QStringLiteral(" → ") + m_shortTileNames.value(pair.tileB, pair.tileB);
}

void AlignmentTab::startInteractiveCorrection()
{
    if (m_currentPairIndex < 0 || m_currentPairIndex >= m_pairs.size())
        return;
    const auto &pair = m_pairs.at(m_currentPairIndex);
    if (pair.imagePathA.isEmpty() || pair.imagePathB.isEmpty()
        || pair.tileSizeA.isEmpty() || pair.tileSizeB.isEmpty()) {
        showManualAdjustmentDialog();
        return;
    }
    if (!m_canvas)
        return;
    m_editingBackupPair = pair;
    m_correctionsBeforeEditing = m_mainWindow->projectGrid->state().pipelineChoices.manualCorrections;
    const auto correction = std::find_if(m_correctionsBeforeEditing.cbegin(), m_correctionsBeforeEditing.cend(),
        [&pair](const FrontendNs::ManualCorrection &entry) {
            return (entry.tileIdA == pair.tileIndexA && entry.tileIdB == pair.tileIndexB)
                || (entry.tileIdA == pair.tileIndexB && entry.tileIdB == pair.tileIndexA);
        });
    m_hadManualCorrectionBefore = correction != m_correctionsBeforeEditing.cend();
    QVector<QPointF> pointsInA;
    QVector<QPointF> pointsInB;
    if (m_hadManualCorrectionBefore) {
        const bool reversed = correction->tileIdA != pair.tileIndexA;
        const auto &storedA = reversed ? correction->pointsInB : correction->pointsInA;
        const auto &storedB = reversed ? correction->pointsInA : correction->pointsInB;
        const auto count = std::min(storedA.size(), storedB.size());
        for (std::size_t i = 0; i < count; ++i) {
            pointsInA.append(QPointF(storedA[i][0], storedA[i][1]));
            pointsInB.append(QPointF(storedB[i][0], storedB[i][1]));
        }
    } else if (!pair.pointsInA.isEmpty() && pair.pointsInA.size() == pair.pointsInB.size()
               && pair.pointsInA.size() <= MAXIMUM_PRELOADED_AUTO_POINTS) {
        // Pré-charge les points automatiques existants pour permettre d'ajuster un point A/B ou d'en retirer un.
        const bool hasInlierFlags = (pair.isInlier.size() == pair.pointsInA.size());
        for (int i = 0; i < pair.pointsInA.size(); ++i) {
            if (!hasInlierFlags || pair.isInlier.at(i)) {
                pointsInA.append(pair.pointsInA.at(i));
                pointsInB.append(pair.pointsInB.at(i));
            }
        }
    }
    m_modifiedDuringSession = false;
    m_initialPointsInA = pointsInA;
    m_initialPointsInB = pointsInB;
    m_syncedPointsInA = pointsInA;
    m_syncedPointsInB = pointsInB;
    m_actionsBar->setVisible(false);
    m_pickingBar->setVisible(true);
    clearRefineStatus();
    m_canvas->setAutoRefineManualPoints(m_autoRefineCheckBox && m_autoRefineCheckBox->isChecked());
    m_canvas->startPointPicking(pointsInA, pointsInB);
    refreshPickingUi();
    m_mainWindow->updateStatus(tr("Correction manuelle : cliquez un point dans A puis dans B (%1).").arg(pair.pairLabel()));
}

void AlignmentTab::revertCurrentPickingSession()
{
    const int pairIndex = m_currentPairIndex;
    const bool modified = m_modifiedDuringSession;
    const FrontendUtils::PairAlignmentInfo backup = m_editingBackupPair;
    const auto correctionsBefore = m_correctionsBeforeEditing;
    cancelPointPickingUi();
    if (modified)
        emit manualPairEditReverted(pairIndex, backup, correctionsBefore);
}

void AlignmentTab::refreshPickingUi()
{
    if (!m_canvas || !m_canvas->isPickingPoints())
        return;
    const QVector<QPointF> pointsInA = m_canvas->pickedPointsInA();
    const QVector<QPointF> pointsInB = m_canvas->pickedPointsInB();
    const int count = static_cast<int>(qMin(pointsInA.size(), pointsInB.size()));
    const bool pending = m_canvas->hasPendingPointInA();

    if (pointsInA != m_syncedPointsInA || pointsInB != m_syncedPointsInB) {
        m_syncedPointsInA = pointsInA;
        m_syncedPointsInB = pointsInB;
        // Un retour (ex. Ctrl+Z) exactement sur les points automatiques pré-chargés restaure l'état automatique d'origine.
        const bool restoredPreloadedAutoBaseline = !m_hadManualCorrectionBefore
            && pointsInA == m_initialPointsInA && pointsInB == m_initialPointsInB;
        if (restoredPreloadedAutoBaseline) {
            m_modifiedDuringSession = false;
            emit manualPointsCleared(m_currentPairIndex, m_editingBackupPair, false);
        } else {
            m_modifiedDuringSession = true;
            if (count > 0)
                emit manualPointsUpdated(m_currentPairIndex, pointsInA, pointsInB);
            else
                emit manualPointsCleared(m_currentPairIndex, m_editingBackupPair, m_hadManualCorrectionBefore);
        }
    }

    if (pending) {
        m_pickingHintLabel->setText(
            tr("%1 point(s) : cliquez le même détail dans B (clic droit : annuler le point en attente).").arg(count));
    } else if (count > 0) {
        m_pickingHintLabel->setText(
            tr("%1 point(s) : glissez un point A ou B pour l'ajuster, clic droit ou Suppr pour le retirer. "
               "Remplace la mesure automatique après « Appliquer et recalculer ».").arg(count));
    } else {
        m_pickingHintLabel->setText(
            tr("Cliquez un détail dans A puis le même dans B. "
               "Ces points remplacent la mesure automatique après « Appliquer et recalculer »."));
    }
    rebuildPickedPointsList(pointsInA, pointsInB);
    const int selectedIndex = m_canvas->selectedPickedPointIndex();
    m_undoPointButton->setText(selectedIndex >= 0
        ? tr("Retirer #%1").arg(selectedIndex + 1)
        : tr("Retirer"));
    m_undoPointButton->setEnabled(selectedIndex >= 0);
    if (m_clearPointsButton)
        m_clearPointsButton->setEnabled(pending || count > 0);
}

void AlignmentTab::rebuildPickedPointsList(const QVector<QPointF> &pointsInA, const QVector<QPointF> &pointsInB)
{
    if (!m_pickedPointsList)
        return;
    const QSignalBlocker blocker(m_pickedPointsList);
    m_pickedPointsList->clear();
    const int count = static_cast<int>(qMin(pointsInA.size(), pointsInB.size()));
    for (int i = 0; i < count; ++i) {
        const double dx = pointsInA.at(i).x() - pointsInB.at(i).x();
        const double dy = pointsInA.at(i).y() - pointsInB.at(i).y();
        m_pickedPointsList->addItem(
            tr("#%1  —  décalage (%2 ; %3 px)").arg(i + 1).arg(formatPixels(dx), formatPixels(dy)));
    }
    m_pickedPointsList->setVisible(count > 0);
    if (m_canvas)
        m_pickedPointsList->setCurrentRow(m_canvas->selectedPickedPointIndex());
}

void AlignmentTab::commitPointPickingIfNeeded(bool forceCommit)
{
    if (!m_modifiedDuringSession || !m_mainWindow)
        return;
    // Après Ctrl+Z sur « Annuler le placement », quitter la saisie sans édition supplémentaire ne doit ni écraser
    // la commande de rétablissement sur la pile projet ni laisser une correction vivante non enregistrée dans la
    // grille : on rétablit l'état d'avant saisie tout en préservant le Rétablir de l'annulation. Un clic explicite
    // sur « Terminer » valide toujours.
    if (!forceCommit && m_mainWindow->isPendingPickingCancelRedo()) {
        m_modifiedDuringSession = false;
        emit manualPairEditReverted(m_currentPairIndex, m_editingBackupPair, m_correctionsBeforeEditing);
        return;
    }
    m_modifiedDuringSession = false;
    m_mainWindow->recordCompletedPointPicking(m_currentPairIndex, m_editingBackupPair,
                                               m_correctionsBeforeEditing);
}

void AlignmentTab::updateRefineStatus(bool refined, double shiftX, double shiftY, double nccScore)
{
    QString statusText;
    if (refined) {
        const auto signedPx = [](double value) {
            return (value >= 0.0 ? QStringLiteral("+") : QString()) + formatPixels(value);
        };
        const QString correlation = QString::number(nccScore, 'f', 2).replace('.', ',');
        statusText = tr("Point recalé automatiquement (%1 ; %2 px, corrélation %3).")
                         .arg(signedPx(shiftX), signedPx(shiftY), correlation);
    } else if (nccScore < 0.0) {
        statusText = tr("Recalage automatique ignoré (cache pyramidal indisponible ou lecture trop coûteuse) : clic initial conservé.");
    } else {
        statusText = tr("Recalage automatique incertain : clic brut conservé "
                        "(zoomez ou glissez le point si besoin).");
    }
    if (m_refineStatusLabel) {
        m_refineStatusLabel->setText(statusText);
        m_refineStatusLabel->setVisible(true);
    }
    if (m_mainWindow)
        m_mainWindow->updateStatus(statusText);
}

void AlignmentTab::clearRefineStatus()
{
    if (!m_refineStatusLabel)
        return;
    m_refineStatusLabel->clear();
    m_refineStatusLabel->setVisible(false);
}

void AlignmentTab::cancelPointPickingUi()
{
    m_modifiedDuringSession = false;
    m_initialPointsInA.clear();
    m_initialPointsInB.clear();
    m_syncedPointsInA.clear();
    m_syncedPointsInB.clear();
    clearRefineStatus();
    if (m_canvas)
        m_canvas->stopPointPicking();
    if (m_pickingBar)
        m_pickingBar->setVisible(false);
    if (m_actionsBar)
        m_actionsBar->setVisible(true);
}

void AlignmentTab::cancelPointPickingByUser()
{
    if (!m_canvas || !m_canvas->isPickingPoints()) {
        cancelPointPickingUi();
        return;
    }
    const bool hadEdits = m_modifiedDuringSession
        || (m_mainWindow && m_mainWindow->m_pickingUndoStack
            && m_mainWindow->m_pickingUndoStack->count() > 0);
    const ArtworkCanvas::PointPickingState savedState = m_canvas->pointPickingState();
    const int pairIndex = m_currentPairIndex;
    revertCurrentPickingSession();
    if (hadEdits && m_mainWindow) {
        m_mainWindow->recordCancelledPointPicking(
            pairIndex, savedState.pointsInA, savedState.pointsInB, savedState.pendingPointInA);
    }
}

void AlignmentTab::resumeInteractiveCorrection(const QVector<QPointF> &pointsInA,
                                               const QVector<QPointF> &pointsInB,
                                               const std::optional<QPointF> &pendingPointInA)
{
    if (m_currentPairIndex < 0 || m_currentPairIndex >= m_pairs.size() || !m_canvas)
        return;
    startInteractiveCorrection();
    if (m_canvas->isPickingPoints())
        m_canvas->setPointPickingState({pointsInA, pointsInB, pendingPointInA});
}

// Ouvre une fenêtre permettant à l'opérateur de corriger manuellement le décalage (dx, dy) de la paire sélectionnée.
void AlignmentTab::showManualAdjustmentDialog()
{
    if (m_currentPairIndex < 0 || m_currentPairIndex >= m_pairs.size())
        return;
    const auto &pair = m_pairs.at(m_currentPairIndex);
    QDialog dialog(m_mainWindow);
    dialog.setWindowTitle(tr("Corriger la paire %1").arg(pair.pairLabel()));
    QFormLayout form(&dialog);
    form.addRow(FrontendUtils::mutedLabel(tr("Position du coin haut gauche de B dans A, en pixels."), &dialog));

    auto *dx = new QDoubleSpinBox(&dialog);
    auto *dy = new QDoubleSpinBox(&dialog);
    for (QDoubleSpinBox *spin : {dx, dy}) {
        spin->setRange(-MAXIMUM_OFFSET_PX, MAXIMUM_OFFSET_PX);
        spin->setDecimals(1);
        FrontendUtils::applySpinBoxTextMargins(spin);
    }
    dx->setValue(pair.dx);
    dy->setValue(pair.dy);
    form.addRow(tr("Décalage horizontal (px)"), dx);
    form.addRow(tr("Décalage vertical (px)"), dy);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    form.addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    if (dialog.exec() == QDialog::Accepted)
        emit manualOffsetApplied(m_currentPairIndex, dx->value(), dy->value());
}

