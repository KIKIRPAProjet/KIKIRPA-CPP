#include "verification_tab.h"

#include "artworkcanvas.h"
#include "pipeline_results.h"

#include "core/data/quality_report.h"

#include <QImage>
#include <QLabel>
#include <QListWidget>
#include <QPixmap>
#include <QPointF>
#include <QVBoxLayout>

namespace {

constexpr int kThumbnailWidth = 260;
constexpr int kThumbnailHeight = 200;
constexpr qreal kIssueZoomPercent = 200.0;
constexpr const char *kSummaryStyle =
    "font-weight:600; padding:6px 8px; border-radius:4px; background:#262626; color:%1;";
constexpr const char *kNeutralColor = "#d5d5d5";
constexpr const char *kFailedColor = "#e06c75";

QString noVerificationText()
{
    return VerificationTab::tr("Aucune vérification : choisissez « Contrôle qualité » dans l'onglet Chaîne, puis "
                               "relancez le calcul.");
}

QString verdictText(DataNs::QualityVerdict verdict)
{
    switch (verdict) {
    case DataNs::QualityVerdict::Ok: return VerificationTab::tr("OK");
    case DataNs::QualityVerdict::Failed: return VerificationTab::tr("Échec");
    case DataNs::QualityVerdict::ToCheck: break;
    }
    return VerificationTab::tr("À vérifier");
}

QString verdictColor(DataNs::QualityVerdict verdict)
{
    switch (verdict) {
    case DataNs::QualityVerdict::Ok: return QStringLiteral("#66c98a");
    case DataNs::QualityVerdict::Failed: return QLatin1String(kFailedColor);
    case DataNs::QualityVerdict::ToCheck: break;
    }
    return QStringLiteral("#e0a45f");
}

void setMetric(QLabel *label, const QString &title, DataNs::QualityVerdict verdict, const QString &detail)
{
    label->setText(QStringLiteral("<b>%1</b> : <span style=\"color:%2;\">%3</span><br>"
                                  "<span style=\"color:#aaaaaa;\">%4</span>")
                       .arg(title.toHtmlEscaped(), verdictColor(verdict), verdictText(verdict).toHtmlEscaped(),
                            detail.toHtmlEscaped()));
    label->setVisible(true);
}

QString mosaicFilesMissingText()
{
    return VerificationTab::tr("Non mesuré : fichiers de la mosaïque absents (cache supprimé par l'export ?)");
}

QString coverageDetail(const DataNs::QualityReport &report)
{
    if (!report.coverageMeasured)
        return mosaicFilesMissingText();
    if (report.holes.empty())
        return VerificationTab::tr("%1 % de l'œuvre couverts · aucun trou listé").arg(report.validCoveragePercent, 0, 'f', 2);
    return VerificationTab::tr("%1 % de l'œuvre couverts · %2 trou(s)")
        .arg(report.validCoveragePercent, 0, 'f', 2)
        .arg(report.holes.size());
}

QString positioningDetail(const DataNs::QualityReport &report)
{
    if (!report.positioningMeasured)
        return VerificationTab::tr("Non mesuré : résidus de l'ajustement global absents");
    QString detail = VerificationTab::tr("Écart max : %1 px (médian : %2 px)")
                         .arg(report.maxResidualPx, 0, 'f', 1)
                         .arg(report.medianResidualPx, 0, 'f', 1);
    if (!report.rejectedPairs.empty())
        detail += VerificationTab::tr(" · %1 paire(s) non reliée(s)").arg(report.rejectedPairs.size());
    if (!report.isolatedTiles.empty())
        detail += VerificationTab::tr(" · %1 tuile(s) isolée(s)").arg(report.isolatedTiles.size());
    return detail;
}

QString seamsDetail(const DataNs::QualityReport &report)
{
    if (!report.seamsMeasured)
        return mosaicFilesMissingText();
    if (report.problematicSeams.empty())
        return VerificationTab::tr("Aucune couture au-delà des seuils");
    return VerificationTab::tr("%1 tronçon(s) de couture avec un écart visible").arg(report.problematicSeams.size());
}

QString saturationDetail(const DataNs::QualityReport &report)
{
    if (!report.saturationMeasured)
        return mosaicFilesMissingText();
    return VerificationTab::tr("%1 % de pixels écrêtés (un canal à 0 ou au maximum)")
        .arg(report.clippedPixelRate * 100.0, 0, 'f', 2);
}

// Ajoute une zone à la liste ; sans position connue, elle est listée mais ne centre pas la vue.
void addIssue(QListWidget *list, const QString &text, const cv::Point2d &center)
{
    auto *item = new QListWidgetItem(text);
    if (center.x >= 0.0 && center.y >= 0.0)
        item->setData(Qt::UserRole, QPointF(center.x, center.y));
    list->addItem(item);
}

QString locationText(const cv::Point2d &center)
{
    if (center.x < 0.0 || center.y < 0.0)
        return VerificationTab::tr("position inconnue");
    return VerificationTab::tr("à (%1, %2)").arg(qRound(center.x)).arg(qRound(center.y));
}

} // namespace

VerificationTab::VerificationTab(ArtworkCanvas *canvas, QWidget *parent)
    : QWidget(parent), m_canvas(canvas)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->setSpacing(8);

    m_summaryLabel = new QLabel(this);
    m_summaryLabel->setWordWrap(true);
    layout->addWidget(m_summaryLabel);

    for (QLabel **label : {&m_coverageLabel, &m_positioningLabel, &m_seamsLabel, &m_saturationLabel}) {
        *label = new QLabel(this);
        (*label)->setWordWrap(true);
        (*label)->setTextFormat(Qt::RichText);
        layout->addWidget(*label);
    }

    m_thumbnailLabel = new QLabel(this);
    m_thumbnailLabel->setAlignment(Qt::AlignCenter);
    layout->addWidget(m_thumbnailLabel);

    m_issuesTitle = new QLabel(tr("Zones à vérifier (clic pour centrer) :"), this);
    layout->addWidget(m_issuesTitle);
    m_issuesList = new QListWidget(this);
    layout->addWidget(m_issuesList, 1);

    connect(m_issuesList, &QListWidget::itemClicked, this, [this](QListWidgetItem *item) {
        const QVariant position = item ? item->data(Qt::UserRole) : QVariant();
        if (m_canvas && position.isValid())
            m_canvas->centerOnMosaicPoint(position.toPointF(), m_mosaicFullSize, kIssueZoomPercent);
    });

    showPlaceholder(noVerificationText(), false);
}

void VerificationTab::showPlaceholder(const QString &text, bool isFailure)
{
    m_summaryLabel->setText(text);
    m_summaryLabel->setStyleSheet(
        QLatin1String(kSummaryStyle).arg(QLatin1String(isFailure ? kFailedColor : kNeutralColor)));
    for (QWidget *widget : std::initializer_list<QWidget *>{m_coverageLabel, m_positioningLabel, m_seamsLabel,
                                                            m_saturationLabel, m_thumbnailLabel, m_issuesTitle,
                                                            m_issuesList})
        widget->setVisible(false);
}

void VerificationTab::setResults(const PipelineResults &results)
{
    m_mosaicFullSize = results.mosaicCanvasSize;
    m_issuesList->clear();
    const DataNs::QualityReport &report = results.verificationQuality;
    if (!results.hasVerification) {
        showPlaceholder(noVerificationText(), false);
        return;
    }
    if (report.status == DataNs::QualityStatus::Failed) {
        showPlaceholder(tr("Contrôle qualité : échec du calcul (voir le journal)."), true);
        return;
    }
    if (report.status == DataNs::QualityStatus::NotComputed) {
        showPlaceholder(tr("Contrôle qualité non calculé : pas de mosaïque assemblée."), false);
        return;
    }
    m_summaryLabel->setText(tr("Verdict global : %1").arg(verdictText(report.overallVerdict)));
    m_summaryLabel->setStyleSheet(QLatin1String(kSummaryStyle).arg(verdictColor(report.overallVerdict)));
    setMetric(m_coverageLabel, tr("Couverture"), report.coverageVerdict, coverageDetail(report));
    setMetric(m_positioningLabel, tr("Positionnement"), report.positioningVerdict, positioningDetail(report));
    setMetric(m_seamsLabel, tr("Coutures"), report.seamVerdict, seamsDetail(report));
    setMetric(m_saturationLabel, tr("Saturation"), report.saturationVerdict, saturationDetail(report));
    showThumbnail(results);
    fillIssues(results);
}

void VerificationTab::showThumbnail(const PipelineResults &results)
{
    const cv::Mat &thumbnail = results.verificationQuality.annotatedThumbnail;
    m_thumbnailLabel->setVisible(!thumbnail.empty());
    if (thumbnail.empty())
        return;
    const QImage image(thumbnail.data, thumbnail.cols, thumbnail.rows, static_cast<int>(thumbnail.step),
                       QImage::Format_BGR888);
    m_thumbnailLabel->setPixmap(QPixmap::fromImage(image.copy())
                                    .scaled(kThumbnailWidth, kThumbnailHeight, Qt::KeepAspectRatio,
                                            Qt::SmoothTransformation));
}

void VerificationTab::fillIssues(const PipelineResults &results)
{
    const DataNs::QualityReport &report = results.verificationQuality;
    for (const DataNs::HoleIssue &hole : report.holes)
        addIssue(m_issuesList, tr("Trou de %1 px %2").arg(hole.pixelCount).arg(locationText(hole.center)),
                 hole.center);
    for (const DataNs::SeamIssue &seam : report.problematicSeams)
        addIssue(m_issuesList,
                 tr("Couture %1-%2 : luminance %3 %, gradient %4 % %5")
                     .arg(seam.tileIdA)
                     .arg(seam.tileIdB)
                     .arg(seam.meanIntensityDiff * 100.0, 0, 'f', 1)
                     .arg(seam.gradientDiff * 100.0, 0, 'f', 1)
                     .arg(locationText(seam.center)),
                 seam.center);
    for (const DataNs::RejectedPairIssue &pair : report.rejectedPairs)
        addIssue(m_issuesList,
                 tr("Paire %1-%2 non reliée %3").arg(pair.tileIdA).arg(pair.tileIdB).arg(locationText(pair.center)),
                 pair.center);
    for (const DataNs::IsolatedTileIssue &tile : report.isolatedTiles)
        addIssue(m_issuesList, tr("Tuile %1 isolée %2").arg(tile.tileId).arg(locationText(tile.center)), tile.center);
    const bool hasIssues = m_issuesList->count() > 0;
    m_issuesTitle->setVisible(hasIssues);
    m_issuesList->setVisible(hasIssues);
}

QString VerificationTab::summaryText() const
{
    return m_summaryLabel->text();
}

int VerificationTab::issueCount() const
{
    return m_issuesList->count();
}
