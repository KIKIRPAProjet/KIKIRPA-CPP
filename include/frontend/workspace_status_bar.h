#pragma once

#include <QWidget>

class MainWindow;
class QLabel;
class QProgressBar;
class QPushButton;

class WorkspaceStatusBar : public QWidget
{
    Q_OBJECT
public:
    explicit WorkspaceStatusBar(MainWindow *mainWindow, QWidget *parent = nullptr);

    QLabel *statusLabel() const { return m_statusLabel; }
    QLabel *currentStepLabel() const { return m_currentStepLabel; }
    QProgressBar *progressBar() const { return m_progressBar; }

    void updatePairSummary(int currentPairOneBased, int totalPairs, int dubiousCount, int failedCount);
    void setLogOpenButtonVisible(bool visible);

signals:
    void openLogRequested();

private:
    MainWindow *m_mainWindow;

    QLabel *m_pairViewLabel = nullptr;
    QLabel *m_statusLabel = nullptr;
    QLabel *m_dubiousSummaryLabel = nullptr;
    QLabel *m_currentStepLabel = nullptr;
    QProgressBar *m_progressBar = nullptr;
    QPushButton *m_openLogButton = nullptr;
};
