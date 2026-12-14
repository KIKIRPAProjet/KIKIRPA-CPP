// src/frontend/homepage.cpp
/*
 * .cpp : le POURQUOI
 * - choix de conception : conserver les projets récents simplifie le retour vers un projet existant ;
 * - cas limite : un fichier récent peut avoir été déplacé ou supprimé depuis sa dernière utilisation ;
 * - unité ou repère : les chemins sont interprétés selon le système de fichiers de la machine ;
 * - raison non évidente : les signaux séparent la présentation de l'accueil de la logique de la fenêtre principale.
 */
/*
 * Header : le QUOI
 * Implémente la page d'accueil et la gestion des projets récents.
 * - ce que ça fait : construit l'écran d'accueil et permet de créer, ouvrir ou sélectionner un projet ;
 * - ce que ça renvoie : aucune valeur directement, les actions sont transmises par des signaux ;
 * - quand ça lève une exception : si la lecture, l'écriture ou la création d'un projet échoue.
 */
//  implemente la page daccueil et les projets recents
/**
 * @brief Implémentation de la page d'accueil de l'application
 */
#include "homepage.h"

#include "frontendutils.h"

#include <QDateTime>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGraphicsOpacityEffect>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLayoutItem>
#include <QLineEdit>
#include <QMessageBox>
#include <QObject>
#include <QPainter>
#include <QPen>
#include <QPixmap>
#include <QPolygonF>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QStackedLayout>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <memory>
#include <vector>
namespace {

    constexpr int RECENT_CARD_MIN_WIDTH = 210;
    constexpr int RECENT_CARD_MAX_WIDTH = 260;
    constexpr int RECENT_CARD_HEIGHT = 150;
    constexpr int RECENT_CARD_SPACING = 16;
    constexpr int RECENT_AREA_HORIZONTAL_MARGIN = 30;
    constexpr int RECENT_AREA_TOP_MARGIN = 26;
    constexpr int RECENT_AREA_BOTTOM_MARGIN = 24;
    constexpr int HOME_LOGO_SIZE = 400;
    constexpr qreal HOME_LOGO_OPACITY = 0.12;
    constexpr int MAX_RECENT_PROJECTS = 10;

    QString canonicalProjectPath(const QString& path)
    {
        const QFileInfo fileInfo(path);
        return fileInfo.isFile() ? fileInfo.canonicalFilePath() : QString();
    }

    QStringList readRecentProjectPaths(QSettings& settings)
    {
        const QStringList storedPaths = settings.value(QStringLiteral("recentProjects")).toStringList();
        QStringList recentPaths;
        for (const QString& path : storedPaths) {
            // Une cible et son lien symbolique représentent le même projet.
            const QString canonicalPath = canonicalProjectPath(path);
            if (!canonicalPath.isEmpty() && !recentPaths.contains(canonicalPath))
                recentPaths.append(canonicalPath);
            if (recentPaths.size() == MAX_RECENT_PROJECTS)
                break;
        }
        if (recentPaths != storedPaths)
            settings.setValue(QStringLiteral("recentProjects"), recentPaths);
        return recentPaths;
    }

    QIcon makeTrashIcon()
    {
        // Icône vectorielle 2x HiDPI sur grille 20x20 : QStyle::SP_TrashIcon rend un cylindre peu lisible sous Windows.
        QPixmap pm(40, 40);
        pm.setDevicePixelRatio(2.0);
        pm.fill(Qt::transparent);

        QPainter p(&pm);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(QPen(QColor(QStringLiteral("#e2e2e2")), 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawRect(QRectF(7.5, 3.0, 5.0, 2.3));
        p.drawLine(QPointF(3.5, 5.3), QPointF(16.5, 5.3));
        QPolygonF body;
        body << QPointF(5.0, 5.3) << QPointF(6.0, 17.0) << QPointF(14.0, 17.0) << QPointF(15.0, 5.3);
        p.drawPolyline(body);
        p.drawLine(QPointF(8.4, 8.3), QPointF(8.6, 14.2));
        p.drawLine(QPointF(11.6, 8.3), QPointF(11.4, 14.2));
        return QIcon(pm);
    }

}

HomePage::HomePage(QWidget *parent)
    : QWidget(parent)
{
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);

    auto *side = new QWidget(this);
    side->setFixedWidth(245);
    side->setStyleSheet(QStringLiteral("background:#202020;"));
    auto *sideLayout = new QVBoxLayout(side);
    sideLayout->setContentsMargins(20, 24, 20, 20);
    // En haut à gauche : le logo du projet suivi du nom de l'application.
    auto *brandRow = new QHBoxLayout;
    brandRow->setSpacing(10);
    brandRow->addWidget(FrontendUtils::logoLabel(40, side));
    auto *brand = new QLabel(tr("KIK-IRPA Assemblage"), side);
    brand->setStyleSheet(QStringLiteral("font-size:18px;font-weight:600;color:#d5d5d5;"));
    brand->setWordWrap(true); // la colonne fait 245 px : à côté du logo, le nom passe sur deux lignes
    brandRow->addWidget(brand, 1);
    sideLayout->addLayout(brandRow);
    sideLayout->addSpacing(14);
    sideLayout->addWidget(FrontendUtils::mutedLabel(
        tr("Assemblage de tuiles haute résolution\n"
           "de peintures planes."), side));
    sideLayout->addSpacing(16);
    auto *newProject = FrontendUtils::makeButton(tr("+ Nouveau projet…"), side, true);
    sideLayout->addWidget(newProject);
    auto *open = FrontendUtils::makeButton(tr("Importer un projet…"), side);
    sideLayout->addWidget(open);
    sideLayout->addStretch();
    layout->addWidget(side);

    layout->addWidget(createRecentProjectsArea(), 1);

    connect(newProject, &QPushButton::clicked, this, &HomePage::createProject);
    connect(open, &QPushButton::clicked, this, &HomePage::openProject);
    refreshRecentProjects();
}

void HomePage::refreshRecentProjects()
{
    if (!recentCardsLayout || !recentEmptyLabel)
        return;

    while (QLayoutItem* layoutItem = recentCardsLayout->takeAt(0)) {
        const std::unique_ptr<QLayoutItem> ownedItem(layoutItem);
        if (QWidget* widget = ownedItem->widget()) {
            widget->hide();
            widget->deleteLater();
        }
    }

    // Le format natif reste celui de l'application ; les tests choisissent un INI isolé.
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope,
                       QStringLiteral("KIK-IRPA"), QStringLiteral("Assemblage"));
    const QStringList recentPaths = readRecentProjectPaths(settings);

    const auto formatModifiedDate = [](const QDateTime &dateTime) {
        return dateTime.isValid()
            ? dateTime.toString(QStringLiteral("dd/MM/yyyy HH:mm"))
            : QObject::tr("Date inconnue");
    };

    int cardCount = 0;
    if (currentProjectCreated && currentProjectPath.isEmpty()) {
        auto *card = FrontendUtils::makeButton(QString(), recentCardsLayout->parentWidget());
        card->setToolTip(currentProjectName);
        card->setStyleSheet(QStringLiteral(
            "QPushButton { text-align:left; background:#252525; border:1px solid #383838; border-radius:5px; }"
            "QPushButton:hover { background:#2c2c2c; border-color:#4a4a4a; }"
            "QLabel { border:none; background:transparent; padding:0px; }"));
        auto *cardLayout = new QVBoxLayout(card);
        cardLayout->setContentsMargins(14, 12, 14, 12);
        cardLayout->setSpacing(6);
        auto *name = new QLabel(currentProjectName, card);
        name->setStyleSheet(QStringLiteral("font-size:14px;font-weight:600;"));
        name->setWordWrap(true);
        name->setAttribute(Qt::WA_TransparentForMouseEvents);
        auto *details = new QLabel(tr("%1 tuile(s)\nModifié le : %2")
                                       .arg(currentTileCount)
                                       .arg(tr("Non enregistré")), card);
        details->setProperty("muted", true);
        details->setWordWrap(true);
        details->setAttribute(Qt::WA_TransparentForMouseEvents);
        cardLayout->addWidget(name);
        cardLayout->addWidget(details);
        recentCardsLayout->addWidget(card, cardCount, 0);
        connect(card, &QPushButton::clicked, this, &HomePage::currentProjectRequested);
        ++cardCount;
    }

    for (const QString &path : recentPaths) {
        QFile file(path);
        QString recentName = QFileInfo(path).completeBaseName();
        int recentTileCount = 0;
        if (file.open(QIODevice::ReadOnly)) {
            const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
            if (document.isObject()) {
                const QJsonObject project = document.object();
                recentName = project.contains(QStringLiteral("projectName"))
                                 ? project.value(QStringLiteral("projectName")).toString(recentName)
                                 : project.value(QStringLiteral("project_name"))
                                       .toString(recentName);
                const QJsonArray paths = project.value(QStringLiteral("tiles")).toArray();
                recentTileCount = paths.size();
            }
        }

        auto* card = FrontendUtils::makeButton(QString(), recentCardsLayout->parentWidget());
        card->setToolTip(recentName + QStringLiteral("\n") + path);
        card->setStyleSheet(QStringLiteral(
            "QPushButton { text-align:left; background:#252525; border:1px solid #383838; border-radius:5px; }"
            "QPushButton:hover { background:#2c2c2c; border-color:#4a4a4a; }"
            "QLabel { border:none; background:transparent; padding:0px; }"));
        auto *cardLayout = new QGridLayout(card);
        cardLayout->setContentsMargins(14, 12, 14, 12);
        cardLayout->setSpacing(6);
        auto *name = new QLabel(recentName, card);
        name->setStyleSheet(QStringLiteral("font-size:14px;font-weight:600;"));
        name->setWordWrap(true);
        name->setAttribute(Qt::WA_TransparentForMouseEvents);
        cardLayout->addWidget(name, 0, 0);
        auto *deleteButton = new QToolButton(card);
        deleteButton->setObjectName(QStringLiteral("deleteRecentProjectButton"));
        deleteButton->setIcon(makeTrashIcon());
        deleteButton->setIconSize(QSize(18, 18));
        deleteButton->setToolTip(tr("Supprimer ce projet"));
        deleteButton->setAccessibleName(tr("Supprimer le projet %1").arg(recentName));
        deleteButton->setAutoRaise(true);
        deleteButton->setFixedSize(32, 32);
        cardLayout->addWidget(deleteButton, 0, 1, Qt::AlignTop | Qt::AlignRight);
        auto *details = new QLabel(tr("%1 tuile(s)\nModifié le %2")
                                       .arg(recentTileCount)
                                       .arg(formatModifiedDate(QFileInfo(path).lastModified())), card);
        details->setProperty("muted", true);
        details->setWordWrap(true);
        details->setAttribute(Qt::WA_TransparentForMouseEvents);
        cardLayout->addWidget(details, 1, 0, 1, 2);
        recentCardsLayout->addWidget(card, cardCount, 0);
        connect(deleteButton, &QToolButton::clicked, this, [this, path, recentName]() {
            confirmRecentProjectDeletion(path, recentName);
        });
        connect(card, &QPushButton::clicked, this, [this, path]() {
            loadProjectFromPath(path);
        });
        ++cardCount;
    }

    recentEmptyLabel->setVisible(cardCount == 0);
    arrangeRecentProjectCards();
}

void HomePage::rememberRecentProject(const QString &path)
{
    const QString canonicalPath = canonicalProjectPath(path);
    if (canonicalPath.isEmpty())
        return;

    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope,
                       QStringLiteral("KIK-IRPA"), QStringLiteral("Assemblage"));
    QStringList recentPaths = readRecentProjectPaths(settings);
    recentPaths.removeAll(canonicalPath);
    recentPaths.prepend(canonicalPath);
    while (recentPaths.size() > MAX_RECENT_PROJECTS)
        recentPaths.removeLast();
    settings.setValue(QStringLiteral("recentProjects"), recentPaths);
    refreshRecentProjects();
}

void HomePage::setCurrentProjectInfo(bool created, const QString &path,
                                     const QString &name, int tileCount, bool refresh)
{
    currentProjectCreated = created;
    currentProjectPath = path;
    currentProjectName = name;
    currentTileCount = tileCount;
    if (refresh)
        refreshRecentProjects();
}

void HomePage::createProject()
{
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("Nouveau projet"),
        tr("Nom du projet :"), QLineEdit::Normal, QString(), &ok).trimmed();
    if (!ok || name.isEmpty())
        return;

    // Le projet est créé vide : les tuiles s'importent ensuite dans le mode Tuiles (#182).
    emit projectCreationRequested(name, QString(), QStringList());
}

void HomePage::openProject()
{
    const QString path = QFileDialog::getOpenFileName(this, tr("Ouvrir un projet"),
        QString(), tr("Projet KIK-IRPA (*.kikproj *.json);;Tous les fichiers (*)"));
    if (!path.isEmpty())
        loadProjectFromPath(path);
}

void HomePage::loadProjectFromPath(const QString &path)
{
    emit projectLoaded(path);
}

void HomePage::confirmRecentProjectDeletion(const QString &path, const QString &projectName)
{
    // Le projet ouvert derrière l'accueil sera fermé : l'utilisateur doit le savoir avant de répondre.
    const bool isOpenProject = currentProjectCreated && !currentProjectPath.isEmpty()
                               && canonicalProjectPath(currentProjectPath) == path;
    QString question = tr("Supprimer le projet « %1 » ?\n\n"
                          "Le fichier du projet et son cache de calcul (pyramides, mosaïque intermédiaire, "
                          "points de reprise) seront supprimés définitivement.\n"
                          "Les photos des tuiles et les images exportées ne sont jamais supprimées.")
                           .arg(projectName);
    if (isOpenProject)
        question += tr("\n\nCe projet est ouvert : il sera fermé, et ses modifications non enregistrées seront perdues.");
    const auto answer = QMessageBox::question(this, tr("Supprimer le projet"), question,
                                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer == QMessageBox::Yes)
        emit recentProjectDeletionRequested(path);
}

void HomePage::forgetRecentProject(const QString &path)
{
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope,
                       QStringLiteral("KIK-IRPA"), QStringLiteral("Assemblage"));
    // readRecentProjectPaths écarte déjà les fichiers disparus ; le chemin est retiré même s'il existe encore.
    QStringList recentPaths = readRecentProjectPaths(settings);
    recentPaths.removeAll(path);
    settings.setValue(QStringLiteral("recentProjects"), recentPaths);
    refreshRecentProjects();
}

QWidget* HomePage::createRecentProjectsArea()
{
    auto* recentArea = new QWidget(this);
    auto* recentLayout =
        new QVBoxLayout(recentArea);
    recentLayout->setContentsMargins(
        RECENT_AREA_HORIZONTAL_MARGIN, RECENT_AREA_TOP_MARGIN,
        RECENT_AREA_HORIZONTAL_MARGIN, RECENT_AREA_BOTTOM_MARGIN);

    auto* title =
        new QLabel(tr("Projets récents"), recentArea);
    recentLayout->addWidget(title);

    recentEmptyLabel =
        FrontendUtils::mutedLabel(tr("Aucun projet récent."), recentArea);
    recentLayout->addWidget(recentEmptyLabel);
    recentLayout->addWidget(createRecentProjectsSurface(recentArea), 1);
    return recentArea;
}

QWidget* HomePage::createRecentProjectsSurface(QWidget* parent)
{
    auto* surface = new QWidget(parent);
    auto* layers = new QStackedLayout(surface);
    layers->setContentsMargins(0, 0, 0, 0);
    layers->setStackingMode(QStackedLayout::StackAll);

    auto* watermark = FrontendUtils::logoLabel(
        HOME_LOGO_SIZE, surface, QStringLiteral(":/logo/logo_home.png"));
    watermark->setMinimumSize(0, 0);
    watermark->setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
    watermark->setAlignment(Qt::AlignCenter);
    watermark->setAttribute(Qt::WA_TransparentForMouseEvents);
    watermark->setStyleSheet(QStringLiteral("background:transparent; border:none;"));
    auto* opacity =
        new QGraphicsOpacityEffect(watermark);
    opacity->setOpacity(HOME_LOGO_OPACITY);
    watermark->setGraphicsEffect(opacity);
    layers->addWidget(watermark);

    recentCardsScroll = new QScrollArea(surface);
    recentCardsScroll->setObjectName(QStringLiteral("recentProjectsScroll"));
    recentCardsScroll->setWidgetResizable(true);
    recentCardsScroll->setFrameShape(QFrame::NoFrame);
    recentCardsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    recentCardsScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    recentCardsScroll->viewport()->setObjectName(
        QStringLiteral("recentProjectsViewport"));
    recentCardsScroll->viewport()->installEventFilter(this);

    auto* cardsContainer =
        new QWidget(recentCardsScroll);
    cardsContainer->setObjectName(QStringLiteral("recentProjectsContainer"));
    recentCardsLayout =
        new QGridLayout(cardsContainer);
    recentCardsLayout->setContentsMargins(0, 0, 0, 0);
    recentCardsLayout->setSpacing(RECENT_CARD_SPACING);
    recentCardsLayout->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    recentCardsLayout->setSizeConstraint(QLayout::SetNoConstraint);
    recentCardsScroll->setWidget(cardsContainer);

    // Seuls les fonds de la zone défilante sont transparents, pas les cartes.
    recentCardsScroll->setStyleSheet(QStringLiteral(
        "QScrollArea#recentProjectsScroll,"
        "QWidget#recentProjectsViewport,"
        "QWidget#recentProjectsContainer { background:transparent; border:none; }"));
    recentCardsScroll->viewport()->setAutoFillBackground(false);
    cardsContainer->setAutoFillBackground(false);
    FrontendUtils::installAutoHideScrollBars(recentCardsScroll);

    layers->addWidget(recentCardsScroll);
    layers->setCurrentWidget(recentCardsScroll);
    return surface;
}

bool HomePage::eventFilter(QObject* watched, QEvent* event)
{
    if (recentCardsScroll &&
        watched == recentCardsScroll->viewport() &&
        event->type() == QEvent::Resize) {
        // Attendre que Qt ait terminé le redimensionnement, notamment
        // l'apparition ou la disparition de la barre verticale.
        QTimer::singleShot(0, this, &HomePage::arrangeRecentProjectCards);
    }

    return QWidget::eventFilter(watched, event);
}

void HomePage::arrangeRecentProjectCards()
{
    if (!recentCardsLayout || !recentCardsScroll)
        return;

    const int availableWidth =
        qMax(1, recentCardsScroll->viewport()->width());
    const int columnCount = qMax(
        1, (availableWidth + RECENT_CARD_SPACING) /
        (RECENT_CARD_MIN_WIDTH + RECENT_CARD_SPACING));
    const int cardWidth = qMin(
        RECENT_CARD_MAX_WIDTH,
        qMax(1, (availableWidth -
            (columnCount - 1) * RECENT_CARD_SPACING) / columnCount));

    std::vector<QWidget*> cards;
    while (QLayoutItem* layoutItem = recentCardsLayout->takeAt(0)) {
        const std::unique_ptr<QLayoutItem> ownedItem(layoutItem);
        if (QWidget* card = ownedItem->widget())
            cards.push_back(card);
    }

    const int cardCount = static_cast<int>(cards.size());
    for (int cardIndex = 0; cardIndex < cardCount; ++cardIndex) {
        QWidget* card = cards.at(static_cast<std::size_t>(cardIndex));
        card->setFixedSize(cardWidth, RECENT_CARD_HEIGHT);
        recentCardsLayout->addWidget(
            card, cardIndex / columnCount, cardIndex % columnCount);
    }

    const int rowCount = (cardCount + columnCount - 1) / columnCount;
    const int contentHeight = rowCount > 0
        ? rowCount * RECENT_CARD_HEIGHT +
        (rowCount - 1) * RECENT_CARD_SPACING
        : 0;
    recentCardsLayout->parentWidget()->setMinimumHeight(contentHeight);
}
