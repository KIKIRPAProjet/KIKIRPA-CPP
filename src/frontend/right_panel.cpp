#include "right_panel.h"
#include "frontendutils.h"
#include "mainwindow.h"
#include "workspace_center.h"
#include "artworkcanvas.h"
#include "grid_tab.h"
#include "masks_tab.h"
#include "assembly_tab.h"
#include "alignment_tab.h"
#include "pipeline_results.h"

#include <QFrame>
#include <QFontMetrics>
#include <QImage>
#include <QLabel>
#include <QListWidget>
#include <QPixmap>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QScrollBar>
#include <QStyle>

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

    auto *verificationPage = new QWidget(this);
    auto *verifLayout = new QVBoxLayout(verificationPage);
    verifLayout->setContentsMargins(10, 10, 10, 10);
    verifLayout->setSpacing(8);

    m_verificationSummaryLabel = new QLabel(tr("Lancez le calcul pour afficher la vérification."), verificationPage);
    m_verificationSummaryLabel->setWordWrap(true);
    m_verificationSummaryLabel->setStyleSheet(QStringLiteral("font-weight:600; padding:6px 8px; border-radius:4px; background:#262626;"));
    verifLayout->addWidget(m_verificationSummaryLabel);

    auto makeMetricLabel = [verificationPage, verifLayout]() {
        auto *lbl = new QLabel(verificationPage);
        lbl->setWordWrap(true);
        lbl->setTextFormat(Qt::RichText);
        lbl->setVisible(false);
        verifLayout->addWidget(lbl);
        return lbl;
    };
    m_verificationCoverageLabel = makeMetricLabel();
    m_verificationPositioningLabel = makeMetricLabel();
    m_verificationSeamsLabel = makeMetricLabel();
    m_verificationSaturationLabel = makeMetricLabel();

    m_verificationThumbLabel = new QLabel(verificationPage);
    m_verificationThumbLabel->setAlignment(Qt::AlignCenter);
    m_verificationThumbLabel->setVisible(false);
    verifLayout->addWidget(m_verificationThumbLabel);

    m_verificationIssuesTitle = new QLabel(tr("Zones à vérifier (clic pour centrer) :"), verificationPage);
    m_verificationIssuesTitle->setVisible(false);
    verifLayout->addWidget(m_verificationIssuesTitle);
    m_verificationIssuesList = new QListWidget(verificationPage);
    m_verificationIssuesList->setVisible(false);
    verifLayout->addWidget(m_verificationIssuesList, 1);

    connect(m_verificationIssuesList, &QListWidget::itemClicked, this, [this](QListWidgetItem *item) {
        if (!item || !m_centerArea || !m_centerArea->canvas()) return;
        const QVariant posVar = item->data(Qt::UserRole);
        if (posVar.canConvert<QPointF>()) {
            m_centerArea->canvas()->centerOnMosaicPoint(posVar.toPointF(), m_mosaicFullSize, 200.0);
        }
    });

    addTab(makeScrollable(verificationPage, this), tr("Vérification"));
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
    if (!m_verificationSummaryLabel || !m_verificationIssuesList)
        return;

    m_mosaicFullSize = results.mosaicCanvasSize;
    m_verificationIssuesList->clear();

    const auto &q = results.verificationQuality;
    if (!results.hasVerification || q.status != VerificationNs::QualityStatus::Completed) {
        const bool isFailed = results.hasVerification && q.status == VerificationNs::QualityStatus::Failed;
        m_verificationSummaryLabel->setText(
            isFailed ? tr("Vérification qualité : Échec") : tr("Lancez le calcul pour afficher la vérification."));
        m_verificationSummaryLabel->setStyleSheet(
            QStringLiteral("font-weight:600; padding:6px 8px; border-radius:4px; background:#262626; color:%1;")
                .arg(isFailed ? QStringLiteral("#e06c75") : QStringLiteral("#d5d5d5")));
        for (QLabel *lbl : {m_verificationCoverageLabel, m_verificationPositioningLabel,
                            m_verificationSeamsLabel, m_verificationSaturationLabel}) {
            if (lbl) lbl->setVisible(false);
        }
        if (m_verificationThumbLabel) m_verificationThumbLabel->setVisible(false);
        if (m_verificationIssuesTitle) m_verificationIssuesTitle->setVisible(false);
        m_verificationIssuesList->setVisible(false);
        return;
    }

    auto verdictLabel = [this](VerificationNs::QualityVerdict v) -> QString {
        switch (v) {
            case VerificationNs::QualityVerdict::Ok: return tr("OK");
            case VerificationNs::QualityVerdict::ToCheck: return tr("À vérifier");
            case VerificationNs::QualityVerdict::Failed: return tr("Échec");
        }
        return tr("OK");
    };
    auto verdictColor = [](VerificationNs::QualityVerdict v) -> QString {
        switch (v) {
            case VerificationNs::QualityVerdict::Ok: return QStringLiteral("#66c98a");
            case VerificationNs::QualityVerdict::ToCheck: return QStringLiteral("#e0a45f");
            case VerificationNs::QualityVerdict::Failed: return QStringLiteral("#e06c75");
        }
        return QStringLiteral("#66c98a");
    };

    m_verificationSummaryLabel->setText(tr("Verdict global : %1").arg(verdictLabel(q.overallVerdict)));
    m_verificationSummaryLabel->setStyleSheet(
        QStringLiteral("font-weight:600; padding:6px 8px; border-radius:4px; background:#262626; color:%1;")
            .arg(verdictColor(q.overallVerdict)));

    auto setMetric = [&](QLabel *lbl, const QString &title, VerificationNs::QualityVerdict v, const QString &detail) {
        if (!lbl) return;
        lbl->setText(QStringLiteral("<b>%1</b> : <span style=\"color:%2;\">%3</span><br><span style=\"color:#aaaaaa;\">%4</span>")
                         .arg(title.toHtmlEscaped(), verdictColor(v), verdictLabel(v).toHtmlEscaped(), detail.toHtmlEscaped()));
        lbl->setVisible(true);
    };

    const QString covDetail = q.holes.empty()
        ? tr("%1 % de l'image couverts · aucun trou interne").arg(q.validCoveragePercent, 0, 'f', 1)
        : tr("%1 % couverts · %2 trou(s) détecté(s)").arg(q.validCoveragePercent, 0, 'f', 1).arg(q.holes.size());
    setMetric(m_verificationCoverageLabel, tr("Couverture"), q.coverageVerdict, covDetail);

    QString posDetail = tr("Décalage max : %1 px (médian : %2 px)")
                            .arg(q.maxResidualPx, 0, 'f', 1)
                            .arg(q.medianResidualPx, 0, 'f', 1);
    if (!q.rejectedPairs.empty())
        posDetail += tr(" · %1 paire(s) rejetée(s)").arg(q.rejectedPairs.size());
    if (!q.isolatedTileIds.empty())
        posDetail += tr(" · %1 tuile(s) isolée(s)").arg(q.isolatedTileIds.size());
    setMetric(m_verificationPositioningLabel, tr("Positionnement"), q.positioningVerdict, posDetail);

    const QString seamDetail = q.problematicSeams.empty()
        ? tr("Aucune couture visible")
        : tr("%1 zone(s) de couture avec écart visible").arg(q.problematicSeams.size());
    setMetric(m_verificationSeamsLabel, tr("Coutures"), q.seamVerdict, seamDetail);

    const QString satDetail = tr("%1 % de pixels saturés (noir ou blanc pur)")
                                  .arg(q.clippedPixelRate * 100.0, 0, 'f', 2);
    setMetric(m_verificationSaturationLabel, tr("Saturation"), q.saturationVerdict, satDetail);

    if (m_verificationThumbLabel && !q.annotatedThumbnail.empty()) {
        const QImage thumbImg(q.annotatedThumbnail.data,
                              q.annotatedThumbnail.cols,
                              q.annotatedThumbnail.rows,
                              static_cast<int>(q.annotatedThumbnail.step),
                              QImage::Format_BGR888);
        m_verificationThumbLabel->setPixmap(
            QPixmap::fromImage(thumbImg.copy()).scaled(260, 200, Qt::KeepAspectRatio, Qt::SmoothTransformation));
        m_verificationThumbLabel->setVisible(true);
    } else if (m_verificationThumbLabel) {
        m_verificationThumbLabel->setVisible(false);
    }

    for (const auto &hole : q.holes) {
        auto *item = new QListWidgetItem(
            tr("Trou (%1 px) à (%2, %3)")
                .arg(hole.pixelCount)
                .arg(qRound(hole.center.x))
                .arg(qRound(hole.center.y)));
        item->setData(Qt::UserRole, QPointF(hole.center.x, hole.center.y));
        m_verificationIssuesList->addItem(item);
    }
    for (const auto &seam : q.problematicSeams) {
        auto *item = new QListWidgetItem(
            tr("Couture %1-%2 : écart %3 % à (%4, %5)")
                .arg(seam.tileIdA)
                .arg(seam.tileIdB)
                .arg(seam.meanIntensityDiff * 100.0, 0, 'f', 1)
                .arg(qRound(seam.center.x))
                .arg(qRound(seam.center.y)));
        item->setData(Qt::UserRole, QPointF(seam.center.x, seam.center.y));
        m_verificationIssuesList->addItem(item);
    }

    const bool hasIssues = m_verificationIssuesList->count() > 0;
    if (m_verificationIssuesTitle) m_verificationIssuesTitle->setVisible(hasIssues);
    m_verificationIssuesList->setVisible(hasIssues);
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
                          static_cast<QWidget *>(m_masksTab)}) {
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
