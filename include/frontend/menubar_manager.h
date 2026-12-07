// include/frontend/menubar_manager.h
#pragma once

#include <QObject>

class QAction;
class QMenuBar;

class MenuBarManager : public QObject
{
    Q_OBJECT

public:
    explicit MenuBarManager(QObject *parent = nullptr);

    void setupMenus(QMenuBar *menuBar, QAction *undoAction = nullptr, QAction *redoAction = nullptr);
    void setResumeAvailable(bool available);
    void setPauseAvailable(bool available);
    // Reflète les ouvertures automatiques et la réduction du journal dans le menu.
    void setLogVisible(bool visible);
    // Synchronise la case du menu avec la visibilité des paramètres.
    void setParametersState(bool available, bool visible);

signals:
    void newProjectRequested();
    void openProjectRequested();
    void importTilesRequested();
    void saveProjectRequested();
    void exportRequested();
    void homeRequested();
    void quitRequested();
    void toggleSideBar();
    void toggleLog(bool visible);
    void zoomInRequested();
    void zoomOutRequested();
    void fitToWindowRequested();
    void runRequested(int startStep);
    void resumeRequested();
    void pauseRunRequested();
    void comparisonRequested();
    void aboutRequested();
    void creditsRequested();

private:
    QAction *m_resumeAction = nullptr;
    QAction *m_pauseAction = nullptr;
    QAction *logAction = nullptr;
    QAction *parametersAction = nullptr;
};
