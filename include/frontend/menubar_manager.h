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

signals:
    void newProjectRequested();
    void openProjectRequested();
    void importTilesRequested();
    void saveProjectRequested();
    void exportRequested();
    void homeRequested();
    void quitRequested();
    void toggleSideBar();
    void toggleLog();
    void zoomInRequested();
    void zoomOutRequested();
    void fitToWindowRequested();
    void runRequested(int startStep);
    void comparisonRequested();
    void aboutRequested();
    void creditsRequested();
};
