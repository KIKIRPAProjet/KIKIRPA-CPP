#include "project_onboarding_panel.h"

#include "assembly_tab.h"
#include "frontendutils.h"

#include <QAbstractAnimation>
#include <QEnterEvent>
#include <QFrame>
#include <QFutureWatcher>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHash>
#include <QImage>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QProgressBar>
#include <QPushButton>
#include <QSet>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QVariantAnimation>
#include <QtConcurrentRun>

#include <algorithm>
#include <utility>

namespace {

constexpr int kThumbnailFetchSize = 72;
constexpr int kMaxPreviewRows = 12;
constexpr int kMaxPreviewColumns = 12;

QString cardBaseStyle(bool hovered)
{
    if (hovered) {
        return QStringLiteral(
            "StageGuideCard { background:#2d3c4b; border:1px solid #4b9bea; border-radius:6px; }");
    }
    return QStringLiteral(
        "StageGuideCard { background:#27282b; border:1px solid #3f4146; border-radius:6px; }"
        "StageGuideCard:hover { background:#2d3c4b; border-color:#4b9bea; }");
}

QString sectionBoxStyle()
{
    return QStringLiteral(
        "QFrame[sectionCard=\"true\"] { background:#262626; border:1px solid #3c3c3c; border-radius:8px; }");
}

struct ThumbnailFetchResult {
    QString path;
    QImage image;
};

QVector<ThumbnailFetchResult> fetchReadyThumbnails(const QStringList &paths)
{
    QVector<ThumbnailFetchResult> results;
    results.reserve(paths.size());
    for (const QString &path : paths) {
        const QString pyramidPath = FrontendUtils::findPyramidPathForSource(path);
        if (pyramidPath.isEmpty())
            continue;
        const QImage preview = FrontendUtils::readPyramidalPreview(
            path, pyramidPath, QSize(kThumbnailFetchSize, kThumbnailFetchSize));
        if (!preview.isNull())
            results.append({path, preview});
    }
    return results;
}

} // namespace

/**
 * Mini-mosaïque vivante affichée au centre de la page Projet :
 * chaque tuile s'allume avec sa vignette pyramidale dès qu'elle est générée en arrière-plan.
 */
class TileMosaicPreviewWidget : public QWidget
{
public:
    explicit TileMosaicPreviewWidget(QWidget *parent = nullptr)
        : QWidget(parent)
    {
        setMinimumSize(185, 130);
        setMaximumWidth(250);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);

        m_shimmerTimer = new QTimer(this);
        m_shimmerTimer->setInterval(45);
        connect(m_shimmerTimer, &QTimer::timeout, this, [this]() {
            m_shimmerPhase = (m_shimmerPhase + 0.035);
            if (m_shimmerPhase > 1.35)
                m_shimmerPhase = -0.35;
            bool hasPopping = false;
            for (auto it = m_popProgress.begin(); it != m_popProgress.end();) {
                it.value() = qMin(1.0, it.value() + 0.08);
                if (it.value() < 1.0) {
                    hasPopping = true;
                    ++it;
                } else {
                    it = m_popProgress.erase(it);
                }
            }
            if (!m_hasPendingPyramids && !hasPopping)
                m_shimmerTimer->stop();
            update();
        });

        connect(&m_fetchWatcher, &QFutureWatcher<QVector<ThumbnailFetchResult>>::finished,
                this, &TileMosaicPreviewWidget::handleThumbnailsFetched);
    }

    ~TileMosaicPreviewWidget() override
    {
        if (m_fetchWatcher.isRunning()) {
            m_fetchWatcher.cancel();
            m_fetchWatcher.waitForFinished();
        }
    }

    void setGridState(const ProjectGrid::State &state, bool generatingPyramids)
    {
        m_rows = qBound(1, state.gridRows, kMaxPreviewRows);
        m_columns = qBound(1, state.gridColumns, kMaxPreviewColumns);
        m_tiles = state.gridTiles;
        m_generatingPyramids = generatingPyramids;

        QSet<QString> currentPaths;
        for (const GridTile &tile : std::as_const(m_tiles)) {
            if (!tile.path.isEmpty())
                currentPaths.insert(tile.path);
        }
        // Purge les vignettes d'un ancien projet.
        for (auto it = m_thumbnails.begin(); it != m_thumbnails.end();) {
            if (!currentPaths.contains(it.key()))
                it = m_thumbnails.erase(it);
            else
                ++it;
        }

        requestMissingThumbnails();
        refreshAnimationState();
        update();
    }

    void refreshReadyThumbnails(bool generatingPyramids)
    {
        m_generatingPyramids = generatingPyramids;
        requestMissingThumbnails();
        refreshAnimationState();
        update();
    }

    int readyTileCount() const
    {
        int ready = 0;
        const int cellCount = m_rows * m_columns;
        for (int i = 0; i < qMin(cellCount, static_cast<int>(m_tiles.size())); ++i) {
            const GridTile &tile = m_tiles.at(i);
            if (!tile.path.isEmpty() && !tile.empty && m_thumbnails.contains(tile.path))
                ++ready;
        }
        return ready;
    }

    int activeTileCount() const
    {
        int total = 0;
        const int cellCount = m_rows * m_columns;
        for (int i = 0; i < qMin(cellCount, static_cast<int>(m_tiles.size())); ++i) {
            const GridTile &tile = m_tiles.at(i);
            if (!tile.path.isEmpty() && !tile.empty)
                ++total;
        }
        return total;
    }

protected:
    void paintEvent(QPaintEvent * /*event*/) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);

        const QRect outer = rect().adjusted(2, 2, -2, -2);
        p.setPen(QColor("#383a3f"));
        p.setBrush(QColor("#1e2023"));
        p.drawRoundedRect(outer, 6, 6);

        const QRect area = outer.adjusted(8, 8, -8, -8);
        const int gap = 4;
        const int cellW = qMax(8, (area.width() - (m_columns - 1) * gap) / m_columns);
        const int cellH = qMax(8, (area.height() - (m_rows - 1) * gap) / m_rows);
        const int totalW = m_columns * cellW + (m_columns - 1) * gap;
        const int totalH = m_rows * cellH + (m_rows - 1) * gap;
        const int originX = area.left() + (area.width() - totalW) / 2;
        const int originY = area.top() + (area.height() - totalH) / 2;

        const int cellCount = m_rows * m_columns;
        if (m_tiles.isEmpty()) {
            p.setPen(QColor("#7b7f86"));
            p.drawText(area, Qt::AlignCenter, tr("Aperçu grille"));
            return;
        }

        for (int index = 0; index < cellCount; ++index) {
            const int row = index / m_columns;
            const int col = index % m_columns;
            const QRect cell(originX + col * (cellW + gap),
                             originY + row * (cellH + gap),
                             cellW, cellH);

            const GridTile tile = index < m_tiles.size() ? m_tiles.at(index) : GridTile{};
            if (tile.path.isEmpty() || tile.empty) {
                p.setPen(QPen(QColor("#383a3f"), 1, Qt::DashLine));
                p.setBrush(QColor("#232528"));
                p.drawRoundedRect(cell, 3, 3);
                continue;
            }

            if (m_thumbnails.contains(tile.path)) {
                const QPixmap &pix = m_thumbnails[tile.path];
                QPainterPath clip;
                clip.addRoundedRect(cell, 3, 3);
                p.save();
                p.setClipPath(clip);
                const QSize scaled = pix.size().scaled(cell.size(), Qt::KeepAspectRatioByExpanding);
                const QRect drawRect(cell.center().x() - scaled.width() / 2,
                                     cell.center().y() - scaled.height() / 2,
                                     scaled.width(), scaled.height());
                p.drawPixmap(drawRect, pix);
                p.restore();

                const double pop = m_popProgress.value(tile.path, 1.0);
                if (pop < 1.0) {
                    const int alpha = qRound((1.0 - pop) * 210);
                    p.setPen(QPen(QColor(75, 203, 132, alpha), 2));
                    p.setBrush(Qt::NoBrush);
                    p.drawRoundedRect(cell, 3, 3);
                } else {
                    p.setPen(QPen(QColor("#43a56c"), 1));
                    p.setBrush(Qt::NoBrush);
                    p.drawRoundedRect(cell, 3, 3);
                }
            } else {
                // Tuile en attente : léger reflet animé qui balaie la cellule.
                const double norm = (m_columns + m_rows > 2)
                                        ? static_cast<double>(row + col) / (m_columns + m_rows - 2)
                                        : 0.5;
                const double dist = qAbs(norm - m_shimmerPhase);
                const double boost = m_generatingPyramids ? qMax(0.0, 1.0 - dist * 2.8) : 0.0;
                const int lum = 38 + qRound(boost * 28);
                p.setPen(QColor(68, 74, 84));
                p.setBrush(QColor(lum, lum + 3, lum + 8));
                p.drawRoundedRect(cell, 3, 3);
            }
        }
    }

private:
    void requestMissingThumbnails()
    {
        if (m_fetchWatcher.isRunning()) {
            m_pendingRefresh = true;
            return;
        }
        QStringList toFetch;
        const int cellCount = m_rows * m_columns;
        for (int i = 0; i < qMin(cellCount, static_cast<int>(m_tiles.size())); ++i) {
            const GridTile &tile = m_tiles.at(i);
            if (tile.path.isEmpty() || tile.empty)
                continue;
            if (!m_thumbnails.contains(tile.path) && !toFetch.contains(tile.path))
                toFetch.append(tile.path);
        }
        if (toFetch.isEmpty())
            return;

        m_pendingRefresh = false;
        m_fetchWatcher.setFuture(QtConcurrent::run(fetchReadyThumbnails, toFetch));
    }

    void handleThumbnailsFetched()
    {
        if (m_fetchWatcher.isCanceled())
            return;
        const QVector<ThumbnailFetchResult> fetched = m_fetchWatcher.result();
        bool addedAny = false;
        for (const ThumbnailFetchResult &item : fetched) {
            if (!item.image.isNull() && !m_thumbnails.contains(item.path)) {
                m_thumbnails.insert(item.path, QPixmap::fromImage(item.image));
                m_popProgress.insert(item.path, 0.0);
                addedAny = true;
            }
        }
        refreshAnimationState();
        if (addedAny)
            update();
        if (m_pendingRefresh)
            requestMissingThumbnails();
    }

    void refreshAnimationState()
    {
        m_hasPendingPyramids = m_generatingPyramids && (readyTileCount() < activeTileCount());
        if ((m_hasPendingPyramids || !m_popProgress.isEmpty()) && !m_shimmerTimer->isActive())
            m_shimmerTimer->start();
    }

    int m_rows = 3;
    int m_columns = 2;
    QVector<GridTile> m_tiles;
    QHash<QString, QPixmap> m_thumbnails;
    QHash<QString, double> m_popProgress;
    QFutureWatcher<QVector<ThumbnailFetchResult>> m_fetchWatcher;
    QTimer *m_shimmerTimer = nullptr;
    double m_shimmerPhase = -0.35;
    bool m_generatingPyramids = false;
    bool m_hasPendingPyramids = false;
    bool m_pendingRefresh = false;
};

/**
 * Carte interactive correspondant à un menu de l'onglet « Chaîne » (à droite).
 * Le survol ou le clic illumine directement la ligne correspondante dans AssemblyTab.
 */
class StageGuideCard : public QFrame
{
    Q_OBJECT
public:
    StageGuideCard(int stageIndex, const QString &title, const QString &description, QWidget *parent = nullptr)
        : QFrame(parent), m_stageIndex(stageIndex)
    {
        setCursor(Qt::PointingHandCursor);
        setStyleSheet(cardBaseStyle(false));

        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(10, 8, 10, 8);
        layout->setSpacing(4);

        auto *header = new QHBoxLayout;
        header->setSpacing(6);
        auto *titleLabel = new QLabel(title, this);
        titleLabel->setStyleSheet(QStringLiteral("font-weight:600; color:#e6e6e6; border:none; background:transparent;"));
        header->addWidget(titleLabel);
        header->addStretch();

        m_choiceBadge = new QLabel(this);
        m_choiceBadge->setStyleSheet(QStringLiteral(
            "font-size:11px; color:#8ec8ff; background:#1f3346; border:1px solid #35587a;"
            " border-radius:4px; padding:1px 6px;"));
        header->addWidget(m_choiceBadge);
        layout->addLayout(header);

        auto *descLabel = FrontendUtils::mutedLabel(description, this);
        descLabel->setWordWrap(true);
        descLabel->setStyleSheet(QStringLiteral("color:#a6abb3; font-size:11px; border:none; background:transparent;"));
        layout->addWidget(descLabel);
    }

    void setCurrentChoiceText(const QString &choiceText)
    {
        m_choiceBadge->setText(choiceText);
    }

signals:
    void hoveredChanged(int stageIndex, bool entered);
    void clicked(int stageIndex);

protected:
    void enterEvent(QEnterEvent *event) override
    {
        setStyleSheet(cardBaseStyle(true));
        emit hoveredChanged(m_stageIndex, true);
        QFrame::enterEvent(event);
    }

    void leaveEvent(QEvent *event) override
    {
        setStyleSheet(cardBaseStyle(false));
        emit hoveredChanged(m_stageIndex, false);
        QFrame::leaveEvent(event);
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton)
            emit clicked(m_stageIndex);
        QFrame::mousePressEvent(event);
    }

private:
    int m_stageIndex = 0;
    QLabel *m_choiceBadge = nullptr;
};

/**
 * Schéma vectoriel dessiné au trait pour chaque diapositive du carrousel.
 */
class CarouselDiagramWidget : public QWidget
{
public:
    enum SlideKind {
        SlideGridOverlap = 0,
        SlideAlignmentSeamExport = 1,
        SlideWorkspaceNavigation = 2
    };

    explicit CarouselDiagramWidget(SlideKind kind, QWidget *parent = nullptr)
        : QWidget(parent), m_kind(kind)
    {
        setFixedSize(215, 126);
    }

protected:
    void paintEvent(QPaintEvent * /*event*/) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRect box = rect().adjusted(1, 1, -1, -1);
        p.setPen(QColor("#3c3f45"));
        p.setBrush(QColor("#1d1f23"));
        p.drawRoundedRect(box, 6, 6);

        if (m_kind == SlideGridOverlap)
            drawGridDiagram(p, box);
        else if (m_kind == SlideAlignmentSeamExport)
            drawPipelineDiagram(p, box);
        else
            drawWorkspaceDiagram(p, box);
    }

private:
    static void drawGridDiagram(QPainter &p, const QRect &box)
    {
        const QRect t00(box.left() + 26, box.top() + 18, 76, 44);
        const QRect t01(box.left() + 86, box.top() + 18, 76, 44);
        const QRect t10(box.left() + 26, box.top() + 54, 76, 44);
        const QRect t11(box.left() + 86, box.top() + 54, 76, 44);

        const QList<QRect> tiles = {t00, t01, t10, t11};
        const QStringList labels = {QStringLiteral("r00_c00"), QStringLiteral("r00_c01"),
                                    QStringLiteral("r01_c00"), QStringLiteral("r01_c01")};
        for (int i = 0; i < tiles.size(); ++i) {
            p.setPen(QPen(QColor("#5b7fa6"), 1.2));
            p.setBrush(QColor(67, 139, 202, 42));
            p.drawRoundedRect(tiles.at(i), 3, 3);
        }

        // Zones de recouvrement mises en valeur.
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(224, 164, 95, 110));
        p.drawRect(QRect(86, box.top() + 18, 16, 80));
        p.drawRect(QRect(box.left() + 26, box.top() + 54, 136, 8));

        QFont f = p.font();
        f.setPointSize(7);
        p.setFont(f);
        p.setPen(QColor("#d8e6f5"));
        for (int i = 0; i < tiles.size(); ++i)
            p.drawText(tiles.at(i).adjusted(4, 2, -4, -2), Qt::AlignLeft | Qt::AlignTop, labels.at(i));

        p.setPen(QColor("#f1c27d"));
        p.drawText(QRect(box.left() + 8, box.bottom() - 20, box.width() - 16, 16),
                   Qt::AlignCenter, QStringLiteral("Recouvrement ~20 % entre tuiles"));
    }

    static void drawPipelineDiagram(QPainter &p, const QRect &box)
    {
        const QRect leftTile(box.left() + 16, box.top() + 20, 62, 66);
        const QRect rightTile(box.left() + 64, box.top() + 20, 62, 66);
        p.setPen(QPen(QColor("#5b7fa6"), 1.2));
        p.setBrush(QColor(67, 139, 202, 35));
        p.drawRoundedRect(leftTile, 3, 3);
        p.drawRoundedRect(rightTile, 3, 3);

        // Ligne de couture ondulée.
        QPainterPath seam;
        seam.moveTo(94, box.top() + 22);
        seam.cubicTo(86, box.top() + 40, 104, box.top() + 64, 93, box.top() + 84);
        p.setPen(QPen(QColor("#e8c638"), 2.0));
        p.drawPath(seam);

        // Points de contrôle d'alignement.
        p.setBrush(QColor("#52c97a"));
        p.setPen(Qt::NoPen);
        p.drawEllipse(QPoint(76, box.top() + 36), 3, 3);
        p.drawEllipse(QPoint(82, box.top() + 58), 3, 3);
        p.drawEllipse(QPoint(108, box.top() + 48), 3, 3);

        // Résultat final recadré à droite.
        const QRect finalBox(box.left() + 144, box.top() + 22, 54, 62);
        p.setPen(QPen(QColor("#43a56c"), 1.5));
        p.setBrush(QColor(67, 165, 108, 45));
        p.drawRect(finalBox);

        QFont f = p.font();
        f.setPointSize(7);
        p.setFont(f);
        p.setPen(QColor("#cde8d8"));
        p.drawText(finalBox, Qt::AlignCenter, QStringLiteral("TIFF\n16 bits\nICC"));

        p.setPen(QColor("#b8c2cc"));
        p.drawText(QRect(box.left() + 8, box.bottom() - 20, box.width() - 16, 16),
                   Qt::AlignCenter, QStringLiteral("Points  •  Couture  •  Calques"));
    }

    static void drawWorkspaceDiagram(QPainter &p, const QRect &box)
    {
        // Barre du haut (modes 1..5 + Tout lancer).
        p.setPen(QColor("#4a4e56"));
        p.setBrush(QColor("#2c2f35"));
        p.drawRoundedRect(QRect(box.left() + 10, box.top() + 12, box.width() - 20, 20), 3, 3);
        for (int i = 0; i < 5; ++i) {
            const QRect btn(box.left() + 14 + i * 24, box.top() + 15, 20, 14);
            p.setBrush(i == 0 ? QColor("#397fb8") : QColor("#3a3d44"));
            p.setPen(Qt::NoPen);
            p.drawRoundedRect(btn, 2, 2);
        }
        p.setBrush(QColor("#43a56c"));
        p.drawRoundedRect(QRect(box.right() - 56, box.top() + 15, 42, 14), 2, 2);

        // Centre + panneau droit mis en avant.
        const QRect centerBox(box.left() + 10, box.top() + 38, 128, 60);
        const QRect rightBox(box.left() + 144, box.top() + 38, 60, 60);
        p.setPen(QColor("#40444c"));
        p.setBrush(QColor("#25272b"));
        p.drawRoundedRect(centerBox, 3, 3);

        p.setPen(QPen(QColor("#4b9bea"), 1.5));
        p.setBrush(QColor(57, 127, 184, 55));
        p.drawRoundedRect(rightBox, 3, 3);

        // Flèche du centre vers la droite.
        p.setPen(QPen(QColor("#7cc0ff"), 2.0));
        p.drawLine(centerBox.right() - 18, centerBox.center().y(), rightBox.left() + 6, rightBox.center().y());
        p.drawLine(rightBox.left() + 1, rightBox.center().y() - 4, rightBox.left() + 6, rightBox.center().y());
        p.drawLine(rightBox.left() + 1, centerBox.center().y() + 4, rightBox.left() + 6, rightBox.center().y());

        QFont f = p.font();
        f.setPointSize(7);
        p.setFont(f);
        p.setPen(QColor("#d5e8fa"));
        p.drawText(rightBox, Qt::AlignCenter, QStringLiteral("Chaîne\nGrille\nPaire"));

        p.setPen(QColor("#b8c2cc"));
        p.drawText(QRect(box.left() + 8, box.bottom() - 20, box.width() - 16, 16),
                   Qt::AlignCenter, QStringLiteral("Étapes en haut  •  Réglages à droite"));
    }

    SlideKind m_kind;
};

ProjectOnboardingPanel::ProjectOnboardingPanel(QWidget *parent)
    : QWidget(parent)
{
    setStyleSheet(sectionBoxStyle());

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 6, 0, 0);
    root->setSpacing(12);

    createProgressSection(this);
    createChainGuideSection(this);
    createCarouselSection(this);

    root->addStretch(1);
}

ProjectOnboardingPanel::~ProjectOnboardingPanel() = default;

void ProjectOnboardingPanel::createProgressSection(QWidget *parent)
{
    auto *card = new QFrame(parent);
    card->setProperty("sectionCard", true);
    auto *cardLayout = new QVBoxLayout(card);
    cardLayout->setContentsMargins(14, 12, 14, 12);
    cardLayout->setSpacing(10);

    auto *header = new QHBoxLayout;
    header->setSpacing(8);
    m_statusBadge = new QLabel(tr("En attendant vos vignettes…"), card);
    m_statusBadge->setStyleSheet(QStringLiteral(
        "font-size:13px; font-weight:600; color:#f2c97d; background:#3a3122;"
        " border:1px solid #6b5430; border-radius:5px; padding:3px 9px;"));
    header->addWidget(m_statusBadge);
    header->addStretch();

    m_progressDetailLabel = FrontendUtils::mutedLabel(tr("0 %"), card);
    header->addWidget(m_progressDetailLabel);
    cardLayout->addLayout(header);

    m_progressBar = new QProgressBar(card);
    m_progressBar->setRange(0, 100);
    m_progressBar->setValue(0);
    m_progressBar->setTextVisible(false);
    m_progressBar->setFixedHeight(8);
    cardLayout->addWidget(m_progressBar);

    auto *body = new QHBoxLayout;
    body->setSpacing(14);

    m_mosaicPreview = new TileMosaicPreviewWidget(card);
    body->addWidget(m_mosaicPreview);

    auto *rightCol = new QVBoxLayout;
    rightCol->setSpacing(8);

    m_progressHintLabel = FrontendUtils::mutedLabel(
        tr("Chaque tuile TIFF est optimisée en pyramide multi-résolution en arrière-plan. "
           "Les vignettes apparaissent ici en direct au fur et à mesure."),
        card);
    m_progressHintLabel->setWordWrap(true);
    rightCol->addWidget(m_progressHintLabel);
    rightCol->addStretch();

    m_openGridButton = FrontendUtils::makeButton(tr("Ouvrir 2 Tuiles →"), card);
    m_openGridButton->setObjectName(QStringLiteral("onboardingOpenGridButton"));
    m_openGridButton->setCursor(Qt::PointingHandCursor);
    m_openGridButton->setMinimumHeight(34);
    connect(m_openGridButton, &QPushButton::clicked, this, &ProjectOnboardingPanel::openGridRequested);
    rightCol->addWidget(m_openGridButton);

    body->addLayout(rightCol, 1);
    cardLayout->addLayout(body);

    m_ctaPulseAnim = new QVariantAnimation(this);
    m_ctaPulseAnim->setDuration(900);
    m_ctaPulseAnim->setLoopCount(-1);
    m_ctaPulseAnim->setStartValue(0.0);
    m_ctaPulseAnim->setKeyValueAt(0.5, 1.0);
    m_ctaPulseAnim->setEndValue(0.0);
    connect(m_ctaPulseAnim, &QVariantAnimation::valueChanged, this, [this](const QVariant &value) {
        if (!m_isReady || !m_openGridButton)
            return;
        const double t = value.toDouble();
        const QColor bg = QColor::fromRgbF(0.21 + 0.08 * t, 0.56 + 0.14 * t, 0.37 + 0.10 * t);
        const QColor border = QColor::fromRgbF(0.32 + 0.25 * t, 0.78 + 0.18 * t, 0.52 + 0.16 * t);
        m_openGridButton->setStyleSheet(QStringLiteral(
            "QPushButton { background:%1; border:1px solid %2; color:#ffffff;"
            " font-weight:600; border-radius:4px; padding:6px 12px; }"
            "QPushButton:hover { background:#4eb87b; }")
                                            .arg(bg.name(), border.name()));
    });

    static_cast<QVBoxLayout *>(layout())->addWidget(card);
}

void ProjectOnboardingPanel::createChainGuideSection(QWidget *parent)
{
    auto *card = new QFrame(parent);
    card->setProperty("sectionCard", true);
    auto *cardLayout = new QVBoxLayout(card);
    cardLayout->setContentsMargins(14, 12, 14, 12);
    cardLayout->setSpacing(8);

    auto *header = new QHBoxLayout;
    header->setSpacing(8);
    auto *title = new QLabel(tr("Pendant le chargement : préparez la chaîne de calcul"), card);
    title->setStyleSheet(QStringLiteral("font-size:13px; font-weight:600; color:#e6e6e6;"));
    header->addWidget(title);
    header->addStretch();

    m_rightPointerLabel = new QLabel(tr("Panneau « Chaîne » à droite  →"), card);
    m_rightPointerLabel->setStyleSheet(QStringLiteral(
        "font-size:11px; font-weight:600; color:#9ad0ff; background:#1f354a;"
        " border:1px solid #3c6d9c; border-radius:5px; padding:3px 9px;"));
    header->addWidget(m_rightPointerLabel);
    cardLayout->addLayout(header);

    m_chainHintLabel = FrontendUtils::mutedLabel(
        tr("Survolez une carte ci-dessous pour repérer le réglage correspondant dans le panneau de droite."),
        card);
    m_chainHintLabel->setWordWrap(true);
    cardLayout->addWidget(m_chainHintLabel);

    auto *grid = new QGridLayout;
    grid->setSpacing(8);

    struct StageInfo {
        int stageIndex;
        QString title;
        QString desc;
    };
    const QList<StageInfo> stages = {
        {AssemblyTab::StageOverlap, tr("1. Recouvrement"),
         tr("« Réglage de la grille » utilise vos pourcentages ; « Mesuré » détecte automatiquement le chevauchement réel.")},
        {AssemblyTab::StageMatching, tr("2. Appariement"),
         tr("Corrélation de phase : rapide sur grille régulière. SIFT / LightGlue (+ Vote 2D) : plus robustes aux textures complexes.")},
        {AssemblyTab::StageIntensity, tr("3. Égalisation"),
         tr("« Gains et éclairage » corrige aussi le vignettage et l'éclairage ; « Gains seuls » ajuste l'exposition globale.")},
        {AssemblyTab::StageSeam, tr("4. Couture"),
         tr("« Coupe de graphe » contourne les détails fins ; « Programmation dynamique » trace plus rapidement les frontières.")}
    };

    for (int i = 0; i < stages.size(); ++i) {
        auto *stageCard = new StageGuideCard(stages[i].stageIndex, stages[i].title, stages[i].desc, card);
        connect(stageCard, &StageGuideCard::hoveredChanged, this, [this](int stageIndex, bool entered) {
            emit stageGuideHovered(entered ? stageIndex : -1);
            if (entered) {
                m_chainHintLabel->setText(
                    tr("Le menu correspondant clignote maintenant dans « Chaîne » à droite →"));
            } else {
                m_chainHintLabel->setText(
                    tr("Survolez une carte ci-dessous pour repérer le réglage correspondant dans le panneau de droite."));
            }
        });
        connect(stageCard, &StageGuideCard::clicked, this, [this](int stageIndex) {
            emit stageGuideClicked(stageIndex);
            m_chainHintLabel->setText(
                tr("Modifiez directement la liste surlignée dans « Chaîne » à droite →"));
        });
        m_stageCards.append(stageCard);
        grid->addWidget(stageCard, i / 2, i % 2);
    }
    cardLayout->addLayout(grid);

    m_pointerPulseAnim = new QVariantAnimation(this);
    m_pointerPulseAnim->setDuration(1100);
    m_pointerPulseAnim->setLoopCount(-1);
    m_pointerPulseAnim->setStartValue(0.0);
    m_pointerPulseAnim->setKeyValueAt(0.5, 1.0);
    m_pointerPulseAnim->setEndValue(0.0);
    connect(m_pointerPulseAnim, &QVariantAnimation::valueChanged, this, [this](const QVariant &value) {
        if (!m_rightPointerLabel)
            return;
        const double t = value.toDouble();
        const QColor border = QColor::fromRgbF(0.24 + 0.25 * t, 0.43 + 0.27 * t, 0.61 + 0.31 * t);
        const QColor bg = QColor::fromRgbF(0.12 + 0.06 * t, 0.21 + 0.08 * t, 0.29 + 0.11 * t);
        m_rightPointerLabel->setStyleSheet(QStringLiteral(
            "font-size:11px; font-weight:600; color:#b7e0ff; background:%1;"
            " border:1px solid %2; border-radius:5px; padding:3px 9px;")
                                               .arg(bg.name(), border.name()));
    });
    m_pointerPulseAnim->start();

    static_cast<QVBoxLayout *>(layout())->addWidget(card);
}

void ProjectOnboardingPanel::createCarouselSection(QWidget *parent)
{
    auto *card = new QFrame(parent);
    card->setProperty("sectionCard", true);
    auto *cardLayout = new QVBoxLayout(card);
    cardLayout->setContentsMargins(14, 12, 14, 12);
    cardLayout->setSpacing(10);

    auto *header = new QHBoxLayout;
    header->setSpacing(8);
    auto *title = new QLabel(tr("Visite guidée de l'atelier"), card);
    title->setStyleSheet(QStringLiteral("font-size:13px; font-weight:600; color:#e6e6e6;"));
    header->addWidget(title);
    header->addStretch();

    m_carouselCounterLabel = FrontendUtils::mutedLabel(QStringLiteral("1 / 3"), card);
    header->addWidget(m_carouselCounterLabel);

    m_prevSlideButton = FrontendUtils::makeButton(tr("‹ Précédent"), card);
    m_nextSlideButton = FrontendUtils::makeButton(tr("Suivant ›"), card);
    m_prevSlideButton->setCursor(Qt::PointingHandCursor);
    m_nextSlideButton->setCursor(Qt::PointingHandCursor);
    header->addWidget(m_prevSlideButton);
    header->addWidget(m_nextSlideButton);
    cardLayout->addLayout(header);

    m_carouselStack = new QStackedWidget(card);
    struct SlideData {
        CarouselDiagramWidget::SlideKind kind;
        QString title;
        QString body;
    };
    const QList<SlideData> slides = {
        {CarouselDiagramWidget::SlideGridOverlap,
         tr("1. Organiser la grille & le recouvrement (2 Tuiles)"),
         tr("• Ajustez le nombre de lignes/colonnes et réordonnez les tuiles par glisser-déposer.\n"
            "• Marquez les emplacements sans photo comme « case vide ».\n"
            "• Indiquez le recouvrement prévu (~20 % par défaut) puis cliquez sur « Valider la grille ».")},
        {CarouselDiagramWidget::SlideAlignmentSeamExport,
         tr("2. Contrôler l'alignement, les coutures & l'image finale (3 à 5)"),
         tr("• Dans « 3 Alignement » (touche N), inspectez les paires douteuses et ajustez des points manuels.\n"
            "• Dans « 4 Ligne de couture », vérifiez que les frontières évitent les détails fragiles.\n"
            "• Dans « 5 Image finale », activez les calques, recadrez et exportez en TIFF 16 bits (profil ICC conservé).")},
        {CarouselDiagramWidget::SlideWorkspaceNavigation,
         tr("3. Lire la barre d'étapes en haut et le panneau de droite"),
         tr("• La barre du haut (1 → 5) débloque progressivement chaque vue au fil des calculs.\n"
            "• Le bouton bleu « Tout lancer » démarre ou met en pause l'assemblage complet.\n"
            "• Le panneau de droite s'adapte à chaque mode : « Chaîne » règle les méthodes, « Grille » organise les tuiles, « Paire » et « Calques » affinent le résultat.")}
    };

    for (const SlideData &slide : slides) {
        auto *page = new QWidget(m_carouselStack);
        auto *pageLayout = new QHBoxLayout(page);
        pageLayout->setContentsMargins(0, 0, 0, 0);
        pageLayout->setSpacing(14);

        auto *diagram = new CarouselDiagramWidget(slide.kind, page);
        pageLayout->addWidget(diagram);

        auto *textCol = new QVBoxLayout;
        textCol->setSpacing(6);
        auto *slideTitle = new QLabel(slide.title, page);
        slideTitle->setStyleSheet(QStringLiteral("font-weight:600; color:#8ec8ff;"));
        slideTitle->setWordWrap(true);
        textCol->addWidget(slideTitle);

        auto *slideBody = new QLabel(slide.body, page);
        slideBody->setWordWrap(true);
        slideBody->setStyleSheet(QStringLiteral("color:#c9cdd4; line-height:1.35;"));
        textCol->addWidget(slideBody);
        textCol->addStretch();
        pageLayout->addLayout(textCol, 1);

        m_carouselStack->addWidget(page);
    }
    cardLayout->addWidget(m_carouselStack);

    auto *dotsRow = new QHBoxLayout;
    dotsRow->setSpacing(6);
    dotsRow->addStretch();
    for (int i = 0; i < slides.size(); ++i) {
        auto *dot = new QPushButton(QString::number(i + 1), card);
        dot->setFixedSize(24, 22);
        dot->setCursor(Qt::PointingHandCursor);
        connect(dot, &QPushButton::clicked, this, [this, i]() { setCarouselIndex(i); });
        m_dotButtons.append(dot);
        dotsRow->addWidget(dot);
    }
    dotsRow->addStretch();
    cardLayout->addLayout(dotsRow);

    connect(m_prevSlideButton, &QPushButton::clicked, this, [this]() {
        const int count = m_carouselStack->count();
        setCarouselIndex((m_carouselStack->currentIndex() - 1 + count) % count);
    });
    connect(m_nextSlideButton, &QPushButton::clicked, this, [this]() {
        const int count = m_carouselStack->count();
        setCarouselIndex((m_carouselStack->currentIndex() + 1) % count);
    });

    setCarouselIndex(0);
    static_cast<QVBoxLayout *>(layout())->addWidget(card);
}

void ProjectOnboardingPanel::setCarouselIndex(int index)
{
    if (!m_carouselStack || m_carouselStack->count() == 0)
        return;
    const int bounded = qBound(0, index, m_carouselStack->count() - 1);
    m_carouselStack->setCurrentIndex(bounded);
    m_carouselCounterLabel->setText(QStringLiteral("%1 / %2").arg(bounded + 1).arg(m_carouselStack->count()));
    for (int i = 0; i < m_dotButtons.size(); ++i) {
        const bool active = (i == bounded);
        m_dotButtons[i]->setStyleSheet(active
                                           ? QStringLiteral("background:#397fb8; border:1px solid #59a6e8; color:white; font-weight:600; padding:0;")
                                           : QStringLiteral("background:#323438; border:1px solid #484a50; color:#999; padding:0;"));
    }
}

void ProjectOnboardingPanel::updateProjectState(const ProjectGrid::State &gridState, bool generatingPyramids)
{
    m_tileCount = static_cast<int>(gridState.tilePaths.size());
    m_generatingPyramids = generatingPyramids;

    if (m_mosaicPreview)
        m_mosaicPreview->setGridState(gridState, generatingPyramids);

    refreshMethodSummaries(gridState.pipelineChoices);

    if (m_tileCount == 0) {
        m_isReady = false;
        m_percentage = 0;
        m_progressBar->setValue(0);
        m_statusBadge->setText(tr("Aucune tuile importée"));
        m_statusBadge->setStyleSheet(QStringLiteral(
            "font-size:13px; font-weight:600; color:#d5d5d5; background:#34363a;"
            " border:1px solid #4c4f56; border-radius:5px; padding:3px 9px;"));
        m_progressDetailLabel->setText(tr("0 tuile"));
        m_openGridButton->setEnabled(false);
        updateCtaVisualState();
        return;
    }

    m_openGridButton->setEnabled(true);
    const int ready = m_mosaicPreview ? m_mosaicPreview->readyTileCount() : 0;
    const int active = m_mosaicPreview ? m_mosaicPreview->activeTileCount() : m_tileCount;
    if (!generatingPyramids && active > 0 && ready >= active) {
        m_isReady = true;
        m_percentage = 100;
        m_progressBar->setValue(100);
        m_statusBadge->setText(tr("Vignettes prêtes !"));
        m_progressDetailLabel->setText(tr("%1 / %2 tuiles · 100 %").arg(ready).arg(active));
    } else if (!generatingPyramids && m_percentage >= 100) {
        m_isReady = true;
    }
    updateCtaVisualState();
}

void ProjectOnboardingPanel::setPyramidProgress(const QString &message, int percentage)
{
    m_lastProgressMessage = message;
    m_percentage = qBound(0, percentage, 100);
    m_progressBar->setValue(m_percentage);

    if (m_mosaicPreview)
        m_mosaicPreview->refreshReadyThumbnails(m_percentage < 100);

    if (m_tileCount == 0) {
        m_isReady = false;
        m_progressDetailLabel->setText(message);
        updateCtaVisualState();
        return;
    }

    m_isReady = (m_percentage >= 100);
    m_progressDetailLabel->setText(QStringLiteral("%1 · %2 %").arg(message).arg(m_percentage));
    updateCtaVisualState();
}

void ProjectOnboardingPanel::updateCtaVisualState()
{
    if (!m_openGridButton || !m_statusBadge)
        return;

    if (m_tileCount == 0) {
        if (m_ctaPulseAnim)
            m_ctaPulseAnim->stop();
        m_openGridButton->setText(tr("Importez des tuiles pour commencer"));
        m_openGridButton->setStyleSheet(QString());
        return;
    }

    if (m_isReady) {
        m_statusBadge->setText(tr("Vignettes prêtes !"));
        m_statusBadge->setStyleSheet(QStringLiteral(
            "font-size:13px; font-weight:600; color:#d8f5e3; background:#21422f;"
            " border:1px solid #43a56c; border-radius:5px; padding:3px 9px;"));
        m_progressHintLabel->setText(
            tr("Toutes les pyramides TIFF sont prêtes. Passez à l'étape « 2 Tuiles » pour vérifier et valider votre grille."));
        m_openGridButton->setText(tr("Passer à la grille des tuiles (2 Tuiles) →"));
        if (m_ctaPulseAnim && m_ctaPulseAnim->state() != QAbstractAnimation::Running)
            m_ctaPulseAnim->start();
    } else {
        if (m_ctaPulseAnim)
            m_ctaPulseAnim->stop();
        m_statusBadge->setText(tr("En attendant vos vignettes…"));
        m_statusBadge->setStyleSheet(QStringLiteral(
            "font-size:13px; font-weight:600; color:#f2c97d; background:#3a3122;"
            " border:1px solid #6b5430; border-radius:5px; padding:3px 9px;"));
        m_progressHintLabel->setText(
            tr("Chaque tuile TIFF est optimisée en pyramide multi-résolution en arrière-plan. "
               "Les vignettes apparaissent ici en direct au fur et à mesure."));
        m_openGridButton->setText(tr("Ouvrir 2 Tuiles (%1 %) →").arg(m_percentage));
        m_openGridButton->setStyleSheet(QString());
    }
}

void ProjectOnboardingPanel::refreshMethodSummaries(const FrontendNs::PipelineChoices &choices)
{
    if (m_stageCards.size() < 4)
        return;

    m_stageCards[0]->setCurrentChoiceText(
        choices.estimateOverlap ? tr("Mesuré (auto)") : tr("Réglage de la grille"));

    QString matchingLabel = tr("Corrélation de phase");
    if (choices.matchingStep == "sift")
        matchingLabel = tr("SIFT + Vote 2D");
    else if (choices.matchingStep == "lightglue")
        matchingLabel = tr("LightGlue + Vote 2D");
    m_stageCards[1]->setCurrentChoiceText(matchingLabel);

    m_stageCards[2]->setCurrentChoiceText(
        choices.intensityMethod == "gain" ? tr("Gains seuls") : tr("Gains et éclairage"));

    m_stageCards[3]->setCurrentChoiceText(
        choices.seamStep == "dynamic-programming-dijkstra"
            ? tr("Prog. dynamique")
            : tr("Coupe de graphe"));
}

#include "project_onboarding_panel.moc"
