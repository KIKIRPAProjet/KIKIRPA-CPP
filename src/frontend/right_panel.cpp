#include "right_panel.h"
#include "frontendutils.h"
#include "mainwindow.h"
#include "workspace_center.h"
#include "artworkcanvas.h"
#include "grid_tab.h"
#include "masks_tab.h"
#include "assembly_tab.h"
#include "alignment_tab.h"
#include "verification_tab.h"
#include "frontendutils.h"

#include <QFrame>
#include <QFontMetrics>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStyle>
#include <QVBoxLayout>

namespace {

// Place un onglet dans une zone de défilement, comme GridTab. Sans elle, la hauteur minimale d'un onglet chargé
// (l'onglet Paire demande environ 420 px) devient celle de toute la partie haute de l'espace de travail : sur un
// petit écran, le splitter vertical n'a plus de place pour le panneau du bas, qui ne peut plus être agrandi et
// paraît disparaître quand on le redimensionne.
constexpr int kMinimumPanelWidth = 300;
constexpr int kMinimumPanelCharacterCount = 36;
constexpr int TAB_FRAME_MARGIN_PX = 6;

QScrollArea *makeScrollable(QWidget *page, QWidget *parent)
{
    auto *scrollArea = new QScrollArea(parent);
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);
    scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scrollArea->setWidget(page);
    FrontendUtils::installAutoHideScrollBars(scrollArea);
    return scrollArea;
}
}

RightPanel::RightPanel(MainWindow *mainWindow, ProjectGrid *projectGrid,
                       WorkspaceCenter *centerArea, QWidget *parent)
    : QTabWidget(parent),
      m_mainWindow(mainWindow),
      m_projectGrid(projectGrid),
      m_centerArea(centerArea)
{
    // Garder les paramètres utilisables lorsqu'ils sont affichés.
    // Le bouton Paramètres permet de masquer entièrement ce panneau.
    const int readableWidth =
        fontMetrics().horizontalAdvance(
            QString(kMinimumPanelCharacterCount, QLatin1Char('0')));

    setMinimumWidth(qMax(kMinimumPanelWidth, readableWidth));

    ArtworkCanvas *canvas = m_centerArea->canvas();

    m_gridTab = new GridTab(m_mainWindow, m_projectGrid, canvas, this);
    m_alignmentTab = new AlignmentTab(m_mainWindow, canvas, this);
    m_assemblyTab = new AssemblyTab(m_mainWindow, m_projectGrid, this);
    m_masksTab = new MasksTab(m_mainWindow, canvas, this);

    addTab(m_gridTab, tr("Grille"));   // GridTab est déjà une zone de défilement
    addTab(makeScrollable(m_assemblyTab, this), tr("Chaîne"));
    m_alignmentTabIndex = addTab(makeScrollable(m_alignmentTab, this), tr("Paire"));
    addTab(makeScrollable(m_masksTab, this), tr("Calques"));

    m_verificationTab = new VerificationTab(canvas, this);
    addTab(makeScrollable(m_verificationTab, this), tr("Vérification"));

    m_canvasControlsPage = new QWidget(this);
    auto *controlsLayout = new QVBoxLayout(m_canvasControlsPage);
    controlsLayout->setContentsMargins(10, 10, 10, 10);
    controlsLayout->setSpacing(8);

    m_overviewButton = FrontendUtils::makeButton(tr("Vue d'ensemble"), m_canvasControlsPage);
    m_overviewButton->setToolTip(tr("Revenir à la vue de toutes les tuiles (Échap)"));
    m_overviewButton->setObjectName(QStringLiteral("pairOverviewButton"));
    m_overviewButton->setVisible(false);
    m_overviewButton->setEnabled(false);

    m_provenanceButton = FrontendUtils::makeButton(tr("Provenance des tuiles"), m_canvasControlsPage);
    m_provenanceButton->setCheckable(true);
    m_provenanceButton->setToolTip(tr("Colorer chaque zone selon la tuile d'origine des pixels"));
    m_provenanceButton->setObjectName(QStringLiteral("tileProvenanceButton"));
    m_provenanceButton->setVisible(false);

    m_seamLineButton = FrontendUtils::makeButton(tr("Ligne de couture"), m_canvasControlsPage);
    m_seamLineButton->setCheckable(true);
    m_seamLineButton->setChecked(true);
    m_seamLineButton->setToolTip(tr("Afficher ou masquer les lignes de couture entre les tuiles"));
    m_seamLineButton->setObjectName(QStringLiteral("seamLineToggleButton"));
    m_seamLineButton->setVisible(false);

    controlsLayout->addWidget(m_overviewButton);
    controlsLayout->addWidget(m_provenanceButton);
    controlsLayout->addWidget(m_seamLineButton);
    controlsLayout->addStretch();
    m_canvasControlsTabIndex = addTab(makeScrollable(m_canvasControlsPage, this), tr("Affichage"));

    connect(m_overviewButton, &QPushButton::clicked, this, [this]() {
        if (m_centerArea->canvas()->isPickingPoints())
            emit m_centerArea->canvas()->pointPickingCancelled();
        m_centerArea->canvas()->setPairOverlayMode(false);
        m_centerArea->canvas()->setPairIsolated(false);
        m_mainWindow->updateStatus(tr("Vue Alignement : toutes les tuiles et leurs paires."));
    });
    connect(m_centerArea->canvas(), &ArtworkCanvas::pairViewModeChanged, this,
            [this]() {
        m_overviewButton->setEnabled(m_centerArea->canvas()->isPairIsolated()
                                     || m_centerArea->canvas()->isPairOverlayMode());
    });
    connect(m_provenanceButton, &QPushButton::toggled, this, [this](bool checked) {
        m_centerArea->canvas()->setSeamModeProvenanceVisible(checked);
        m_mainWindow->updateStatus(checked
            ? tr("Provenance des tuiles affichée (une couleur par tuile).")
            : tr("Provenance des tuiles masquée."));
    });
    connect(m_seamLineButton, &QPushButton::toggled, this, [this](bool checked) {
        m_centerArea->canvas()->setSeamModeLineVisible(checked);
        m_mainWindow->updateStatus(checked
            ? tr("Lignes de couture affichées.")
            : tr("Lignes de couture masquées."));
    });
    connect(m_centerArea->canvas(), &ArtworkCanvas::layerVisibilityChanged, this,
            [this]() {
        const QSignalBlocker provenanceBlocker(m_provenanceButton);
        const QSignalBlocker seamLineBlocker(m_seamLineButton);
        m_provenanceButton->setChecked(m_centerArea->canvas()->isSeamModeProvenanceVisible());
        m_seamLineButton->setChecked(m_centerArea->canvas()->isSeamModeLineVisible());
    });
}

void RightPanel::setCanvasControlsMode(int mode)
{
    const bool isPairMode = mode == FrontendUtils::kModePair;
    const bool isSeamMode = mode == FrontendUtils::kModeSeam;
    if (!m_canvasControlsPage)
        return;

    m_overviewButton->setVisible(isPairMode);
    m_provenanceButton->setVisible(isSeamMode);
    m_seamLineButton->setVisible(isSeamMode);
}

void RightPanel::showGridTab()
{
    if (m_gridTab) {
        setCurrentWidget(m_gridTab);
    }
}

//affichage de l'onglet pair
void RightPanel::showPairTab()
{
    if (m_alignmentTabIndex >= 0) {
        setCurrentIndex(m_alignmentTabIndex);   // la page de l'onglet est la zone de défilement qui contient m_alignmentTab
    }
}

void RightPanel::updateGridState(const ProjectGrid::State &gridState)
{
    if (m_gridTab) {
        m_gridTab->updateState(gridState);
    }
    if (m_assemblyTab) {
        m_assemblyTab->updateChoices(gridState.pipelineChoices);   // méthodes de l'onglet Chaîne (ex. projet rouvert)
    }
}

void RightPanel::setImageLayers(const QVector<ImageLayer> &layers, const QRectF &bounds)
{
    if (m_masksTab)
        m_masksTab->setImageLayers(layers, bounds);
}

void RightPanel::setActiveStep(int stepNumber)
{
    if (m_assemblyTab) {
        m_assemblyTab->setActiveStep(stepNumber);
    }
}

void RightPanel::updateVerificationReport(const PipelineResults &results)
{
    if (m_verificationTab)
        m_verificationTab->setResults(results);
}

void RightPanel::updateMinimumWidthFromContent()
{
    const int readableWidth =
        fontMetrics().horizontalAdvance(
            QString(kMinimumPanelCharacterCount, QLatin1Char('0')));
    const int floorWidth = qMax(kMinimumPanelWidth, readableWidth);
    int contentWidth = floorWidth;

    // Réserve la largeur d'une éventuelle barre de défilement verticale et des bordures du QTabWidget.
    // La largeur vient du QSS (sizeHint) et non de PM_ScrollBarExtent, plus large que la barre réellement peinte.
    const int scrollMargin = verticalScrollBarWidth() + TAB_FRAME_MARGIN_PX;
    for (QWidget *page : {m_gridTab ? m_gridTab->widget() : nullptr,
                          static_cast<QWidget *>(m_assemblyTab),
                          static_cast<QWidget *>(m_alignmentTab),
                          static_cast<QWidget *>(m_masksTab),
                          static_cast<QWidget *>(m_verificationTab),
                          m_canvasControlsPage}) {
        if (page) {
            contentWidth = qMax(contentWidth, page->minimumSizeHint().width() + scrollMargin);
        }
    }

    // Borné : sans cela, un libellé insécable (un nom de fichier n'a pas d'espaces, donc un QLabel en retour à
    // la ligne lui réserve toute sa largeur) imposait une largeur minimale quelconque, et le plafond de
    // WorkspaceUI, qui ne descend jamais sous ce minimum, sautait avec lui.
    const int requiredWidth = FrontendUtils::boundedPanelWidth(contentWidth, floorWidth, kMaximumPanelWidthPx);
    if (minimumWidth() != requiredWidth) {
        setMinimumWidth(requiredWidth);
    }
}

int RightPanel::verticalScrollBarWidth() const
{
    if (m_gridTab && m_gridTab->verticalScrollBar()) {
        const int hintWidth = m_gridTab->verticalScrollBar()->sizeHint().width();
        if (hintWidth > 0)
            return hintWidth;
    }
    return style()->pixelMetric(QStyle::PM_ScrollBarExtent);
}
