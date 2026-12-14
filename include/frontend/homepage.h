// include/frontend/homepage.h
/**
 * @brief page d'accueil de l'application, permettant de créer un nouveau projet ou d'ouvrir un projet existant
 */
#pragma once

#include <QStringList>
#include <QWidget>

class QEvent;
class QGridLayout;
class QLabel;
class QObject;
class QScrollArea;

class HomePage : public QWidget
{
    Q_OBJECT

public:
    explicit HomePage(QWidget *parent = nullptr);

public slots:
    void createProject();
    void openProject();
    void rememberRecentProject(const QString &path);
    // Retire un chemin de la liste des projets récents, sans toucher au fichier.
    void forgetRecentProject(const QString &path);
    void setCurrentProjectInfo(bool created, const QString &path,
                               const QString &name, int tileCount, bool refresh = true);

signals:
    void projectCreationRequested(const QString &name, const QString &tileDirectory,
                                  const QStringList &tilePaths);
    void projectLoaded(const QString &path);
    void currentProjectRequested();
    // Suppression confirmée par l'utilisateur. La fenêtre principale la fait : elle seule sait si le projet est
    // ouvert, si un calcul l'utilise, et peut le fermer avant de supprimer son fichier et son cache.
    void recentProjectDeletionRequested(const QString &path);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void refreshRecentProjects();
    void loadProjectFromPath(const QString &path);
    void confirmRecentProjectDeletion(const QString &path, const QString &projectName);

    QGridLayout* recentCardsLayout = nullptr;
    QScrollArea* recentCardsScroll = nullptr;
    QLabel *recentEmptyLabel = nullptr;
    bool currentProjectCreated = false;
    QString currentProjectPath;
    QString currentProjectName;
    int currentTileCount = 0;
    // Construit la zone des projets et son fond indépendant du défilement.
    QWidget* createRecentProjectsArea();
    QWidget* createRecentProjectsSurface(QWidget* parent);

    // Repositionne les cartes selon la largeur disponible, sans les recréer.
    void arrangeRecentProjectCards();
};
