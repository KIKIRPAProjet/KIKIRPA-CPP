#pragma once

#include <QObject>

class QAction;
class QMenuBar;

class MenuBarManager : public QObject
{
    Q_OBJECT

public:
    explicit MenuBarManager(QObject *parent = nullptr);

    void setupMenus(QMenuBar *menuBar);
    void setLogVisible(bool visible);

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

private:
    QAction *m_logAction = nullptr;
};
