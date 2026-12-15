#pragma once

#include <QMap>
#include <QPointF>
#include <QString>
#include <QWidget>
#include <QVector>

#include <optional>

#include "frontendutils.h"

class MainWindow;
class ArtworkCanvas;
class QCheckBox;
class QLabel;
class QListWidget;
class QPushButton;
class QTableWidget;
class QVBoxLayout;
class QWidget;

// Onglet « Paire » : le tableau de toutes les paires calculées (état, points, écart), triable, puis la fiche de la paire
// choisie (explication en clair, mesures) avec ses deux actions, « Corriger… » et « Valider ».
class AlignmentTab : public QWidget
{
    Q_OBJECT
public:
    explicit AlignmentTab(MainWindow *mainWindow, ArtworkCanvas *canvas, QWidget *parent = nullptr);

    void setPairs(const QVector<FrontendUtils::PairAlignmentInfo> &pairs, int currentPairIndex);
    void setCurrentPair(const FrontendUtils::PairAlignmentInfo &pair);
    // Met à jour une paire dans le tableau et la fiche sans reconstruire la liste ni interrompre la saisie en cours.
    void updatePair(const FrontendUtils::PairAlignmentInfo &pair);
    // canRelaunch faux (calcul en cours ou en pause) : le bouton reste visible mais grisé, une relance serait refusée.
    void setManualCorrectionState(int correctionCount, bool hasUnappliedChanges, bool canRelaunch = true);
    void cancelPointPickingUi();
    // Enregistre la session de saisie dans l'historique projet avant de la quitter (changement de paire/mode, relance…).
    void commitPointPickingIfNeeded(bool forceCommit = false);
    void resumeInteractiveCorrection(const QVector<QPointF> &pointsInA,
                                     const QVector<QPointF> &pointsInB,
                                     const std::optional<QPointF> &pendingPointInA);

signals:
    void pairSelectionRequested(int pairIndex);
    void nextDubiousRequested();
    void pairValidated(int pairIndex);
    void manualOffsetApplied(int pairIndex, double dx, double dy);
    void manualPointsUpdated(int pairIndex, const QVector<QPointF> &pointsInA, const QVector<QPointF> &pointsInB);
    void manualPointsCleared(int pairIndex, const FrontendUtils::PairAlignmentInfo &backupPair, bool hadManualBefore);
    void manualPairEditReverted(int pairIndex, const FrontendUtils::PairAlignmentInfo &backupPair,
                                const std::vector<FrontendNs::ManualCorrection> &correctionsBefore);
    void relaunchWithCorrectionsRequested();

private:
    void createSummary(QVBoxLayout *layout);
    void createTable(QVBoxLayout *layout);
    void createDetails(QVBoxLayout *layout);
    void rebuildTable();
    void fillRow(int row, const FrontendUtils::PairAlignmentInfo &pair);
    void updateRowInPlace(const FrontendUtils::PairAlignmentInfo &pair);
    void refreshSummaryLabels();
    void updateDetails(const FrontendUtils::PairAlignmentInfo &pair);
    void selectCurrentRow();
    bool hasActiveSelection() const;
    void updateSelectionVisibility();
    void startInteractiveCorrection();
    void cancelPointPickingByUser();
    void revertCurrentPickingSession();
    void refreshPickingUi();
    void updateRefineStatus(bool refined, double shiftX, double shiftY, double nccScore);
    void clearRefineStatus();
    void rebuildPickedPointsList(const QVector<QPointF> &pointsInA, const QVector<QPointF> &pointsInB);
    void showManualAdjustmentDialog();
    QString shortPairLabel(const FrontendUtils::PairAlignmentInfo &pair) const;

    MainWindow *m_mainWindow;
    ArtworkCanvas *m_canvas;

    QVector<FrontendUtils::PairAlignmentInfo> m_pairs;
    int m_currentPairIndex = 0;
    QMap<QString, QString> m_shortTileNames;   // nom complet -> nom sans la partie commune à toutes les tuiles

    QLabel *m_summaryLabel = nullptr;
    QCheckBox *m_toCheckOnly = nullptr;
    QPushButton *m_nextToCheckButton = nullptr;
    QTableWidget *m_table = nullptr;

    QLabel *m_noSelectionLabel = nullptr;
    QWidget *m_details = nullptr;
    QLabel *m_pairTitleLabel = nullptr;
    QLabel *m_stateLabel = nullptr;
    QLabel *m_explanationLabel = nullptr;
    QPushButton *m_correctButton = nullptr;
    QPushButton *m_validateButton = nullptr;
    QWidget *m_actionsBar = nullptr;
    QWidget *m_pickingBar = nullptr;
    QLabel *m_pickingHintLabel = nullptr;
    QCheckBox *m_autoRefineCheckBox = nullptr;
    QLabel *m_refineStatusLabel = nullptr;
    QListWidget *m_pickedPointsList = nullptr;
    QPushButton *m_finishPickingButton = nullptr;
    QPushButton *m_undoPointButton = nullptr;
    QPushButton *m_clearPointsButton = nullptr;
    QPushButton *m_cancelPickingButton = nullptr;
    QWidget *m_relaunchBar = nullptr;
    QLabel *m_relaunchLabel = nullptr;
    QPushButton *m_relaunchButton = nullptr;

    FrontendUtils::PairAlignmentInfo m_editingBackupPair;
    std::vector<FrontendNs::ManualCorrection> m_correctionsBeforeEditing;
    bool m_hadManualCorrectionBefore = false;
    bool m_modifiedDuringSession = false;
    QVector<QPointF> m_initialPointsInA;
    QVector<QPointF> m_initialPointsInB;
    QVector<QPointF> m_syncedPointsInA;
    QVector<QPointF> m_syncedPointsInB;
};
