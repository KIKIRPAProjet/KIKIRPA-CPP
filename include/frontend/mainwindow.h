// include/frontend/mainwindow.h
#pragma once

#include <QMainWindow>
#include <QPointF>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>
#include <optional>

#include "artworkcanvas.h"
#include "frontendutils.h"
#include "pipeline_results.h"
#include "project_serializer.h"
#include "project_setup_model.h"

class QAction;
class QCloseEvent;
class QKeyEvent;
class QUndoGroup;
class QUndoStack;
class QWidget;
class ProjectGrid;
class PipelineRunnerClass;
class WorkspaceUI;
class MenuBarManager;
class QImage;
struct PipelineResults;

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override = default;

    QAction *undoAction() const { return m_undoAction; }
    QAction *redoAction() const { return m_redoAction; }

public slots:
    void updateProgress(const QString &stepName, int percentage);

private:
    friend class UndoRedoTestFixture;
    friend class MainWindowPyramidWaitTest;
    friend class MainWindowCloseTest;
    friend class WorkspaceUI;
    friend class GridTab;
    friend class AssemblyTab;
    friend class AlignmentTab;
    friend class MasksTab;
    friend class LogPanel;
    friend class RightPanel;
    friend class TopToolbars;
    friend class WorkspaceCenter;
    friend class WorkspaceStatusBar;
    QString mosaicFilePath;
    QString exportedMosaicFilePath;
    QString m_exportedMosaicAssemblyId;
    // Données du rapport associées au dernier calcul terminé.
    QString m_assemblyReportJson;
    bool m_exportInProgress = false;

    void keyPressEvent(QKeyEvent *event) override;
    // Tab sans modificateur passe par la navigation du focus avant keyPressEvent : il bascule les paramètres ici.
    bool focusNextPrevChild(bool next) override;
    // Bascule les paramètres (et le journal) au clavier ; false si le mode courant n'a aucun onglet de paramètres.
    bool toggleParametersWithTab();

    // Intercepte la fermeture de la fenêtre pour interrompre proprement un éventuel calcul en cours.
    void closeEvent(QCloseEvent *event) override;

    // Initialisation (appelées par le constructeur)
    void applyStyleSheet();
    void setupProjectGridConnections();
    void setupPipelineConnections();
    void setupSavedResultsConnections();
    void setupHomePageConnections();
    void setupMenuConnections();
    void setupPageConnections();
    void setupPairAlignmentConnections();

    void selectPair(int pairIndex);
    void selectNextDubiousPair();
    void validatePair(int pairIndex);
    void applyManualPairOffset(int pairIndex, double dx, double dy);
    void updateManualPairPoints(int pairIndex, const QVector<QPointF> &pointsInA, const QVector<QPointF> &pointsInB);
    void clearManualPairPoints(int pairIndex, const FrontendUtils::PairAlignmentInfo &backupPair, bool hadManualBefore);
    void revertManualPairEdit(int pairIndex, const FrontendUtils::PairAlignmentInfo &backupPair, const std::vector<FrontendNs::ManualCorrection> &correctionsBefore);
    void submitManualCorrection(const QString &pairLabel, const FrontendNs::ManualCorrection &correction);
    void removeManualCorrection(const QString &pairLabel, int tileIdA, int tileIdB);
    void relaunchFromManualCorrections();
    void refreshPairViews();
    void refreshCurrentPairSelection();
    void refreshEditedPairViews(int pairIndex);
    void refreshPairStatusAndBanner();
    void refreshManualCorrectionState();
    // Remplace les paires et les lignes de couture affichées par celles du dernier calcul (vides : tout est effacé).
    void applyPipelineResults(const PipelineResults &results);

    void refreshGrid();
    void refreshGridControls();
    void chooseTilesDirectory();
    bool chooseReferenceImage();
    void showReferenceComparison(const QString &referencePath, const QString &tilePath,
                                 const QImage &referenceImage, const QImage &tileImage);
    void setMode(int mode);
    void refreshProjectInfo(bool reloadReference = false);
    void refreshResultNavigation();
    void invalidatePipelineResults();
    void markPipelineResultsStale();
    void saveProject();
    void setParametersVisible(bool visible);// Affiche ou masque les paramètres et synchronise leur bouton.
    bool saveProjectToFile();
    bool confirmDiscardUnsavedChanges();
    void markProjectModified();
    void refreshWindowTitle();
    struct PipelineViewSnapshot
    {
        QVector<FrontendUtils::PairAlignmentInfo> pairs;
        int currentPairIndex = 0;
        SeamLines seams;
        QVector<ResultTile> resultTiles;
        ArtworkCanvas::MosaicCropState cropState;
        QImage originalMosaicPreview;
        QImage excludedMaskOverlay;
        bool excludedMaskVisible = false;
        QVector<ImageLayer> imageLayers;
        QRectF imageLayerBounds;
        QString mosaicFilePath;
        QString exportedMosaicFilePath;
        QString exportedMosaicAssemblyId;
        QString assemblyReportJson;
        bool pipelineResultsStale = false;
        bool exportVisible = false;
        bool hasFinalMosaic = false;
        bool resultsNeedRecalculation = false;
        int validResultStepCount = 0;
        QString pendingResumeScriptJson;
        bool savedLoadResume = false;
        bool continuingFromValidatedCheckpoint = false;
        std::vector<FrontendNs::ManualCorrection> appliedManualCorrections;
        ProjectResultsConfiguration resultsConfiguration;
    };

    PipelineViewSnapshot capturePipelineViewSnapshot() const;
    void restoreProjectSnapshot(const ProjectGrid::State &gridState,
                                const PipelineViewSnapshot &results,
                                const QString &statusMessage);
    void restoreGridOnlySnapshot(const ProjectGrid::State &gridState,
                                 const QString &statusMessage,
                                 bool reloadReference = false);
    // Vrai si une modification de la grille effacerait des résultats ou une reprise en attente.
    bool hasResultsToInvalidate() const;
    // Vrai si l'image finale affichée a été calculée avec les choix actuels du pipeline.
    bool finalMosaicMatchesChoices() const;
    // Applique une modification du projet et l'ajoute à l'historique undo/redo. invalidatesResults : la modification
    // efface les résultats (grille, tuiles), une confirmation est donc demandée s'il y en a. Faux pour un choix du
    // pipeline ou l'image de référence, qui les gardent.
    void applyGridChange(const QString &description, const std::function<void()> &operation,
                         bool invalidatesResults = true, int mergeId = -1);
    void renameProject(const QString &newName);
    bool isPendingPickingCancelRedo() const { return m_redoPickingCancellation; }
    void handleProjectCacheCleared();
    void recordCompletedPointPicking(int pairIndex, const FrontendUtils::PairAlignmentInfo &beforePair,
                                     const std::vector<FrontendNs::ManualCorrection> &beforeCorrections);
    void recordCancelledPointPicking(int pairIndex, const QVector<QPointF> &pointsInA,
                                     const QVector<QPointF> &pointsInB,
                                     const std::optional<QPointF> &pendingPointInA);
    void resumePointPicking(int pairIndex, const QVector<QPointF> &pointsInA,
                            const QVector<QPointF> &pointsInB,
                            const std::optional<QPointF> &pendingPointInA);
    void updateActiveUndoStack();
    void updateRedoAction();
    QUndoStack *redoStack() const;
    void clearUndoHistory();
    void setupUndoConnections();
    void refreshProjectModifiedState();

    bool m_restoringUndoState = false;
    bool m_insideUndoableCommand = false;
    bool m_insidePickingSessionEdit = false;
    bool m_activePickingModified = false;
    bool m_nonUndoableModified = false;
    // Permet aux tests unitaires de simuler la réponse sans ouvrir de boîte modale.
    std::function<bool(const QString &)> m_invalidationConfirmer;
    bool projectModified = false;
    // « Ne pas enregistrer » répondu en revenant à l'accueil : la question suivante n'est pas reposée (#301).
    bool unsavedChangesDiscarded = false;
    bool switchingProject = false;
    bool pipelineResultsStale = false;
    // Reste vrai tant qu'un nouveau calcul n'a pas remplacé les résultats invalidés.
    bool resultsNeedRecalculation = false;
    // Choix dont est tiré le script transmis au runner, donc ceux qu'applique le calcul, même si l'opérateur les
    // modifie pendant qu'il tourne ou qu'une reprise réutilise ce script. Comparés aux choix actuels à la fin du calcul.
    FrontendNs::PipelineChoices runPipelineChoices;
    nlohmann::json runScript;
    // Script et choix des résultats du cache (dernier calcul lancé, ou résultats relus à l'ouverture), enregistrés avec
    // le projet. Vidé seulement quand la grille change : un choix modifié laisse ces résultats lisibles, à recalculer.
    ProjectResultsConfiguration resultsConfiguration;
    // Steps de tête dont le cache a des checkpoints valides (calcul terminé, ou steps relus à l'ouverture). Une relance
    // depuis manual-matches exige que tous ceux qui le précèdent le soient, sinon le backend la refuse.
    int validResultStepCount = 0;
    std::vector<FrontendNs::ManualCorrection> appliedManualCorrections;
    bool hasResultTiles = false;
    bool hasSeamResults = false;
    bool hasFinalMosaic = false;
    QString pendingResumeScriptJson;
    // Chargement des résultats enregistrés en cours : ce que sa fin doit faire (voir savedResultsLoaded).
    struct SavedResultsLoad {
        QString scriptJson;
        ProjectResultsConfiguration resultsConfiguration;
        int mode = -1;                 // mode enregistré, rétabli si l'utilisateur n'a pas navigué entre-temps
        int expectedSteps = 0;         // steps à jour d'après les manifestes
        bool resume = false;           // « Ouvrir et reprendre »
        bool resumeValidated = false;  // reprise permise sans valider la grille (#287)
    };
    SavedResultsLoad savedLoad;
    bool continuingFromValidatedCheckpoint = false;
    // Construit et valide le script JSON décrivant la suite des étapes backend.
    QString generatePipelineScript(int firstStep) const;
    // Transmet au runner un script tiré des choix actuels et mémorise ces choix (runPipelineChoices).
    void setRunScript(const QString &scriptJson);
    // Ouvre le mode Tuiles, le panneau latéral et l'onglet Grille centré sur la validation.
    void focusGridValidation();
    // Finalise la validation (script backend + écriture JSON) ; en mode non interactif, redirige vers la grille en cas d'erreur.
    bool finalizeGridValidation(bool valid, int activeTileCount, const QStringList &errors,
                                bool interactive, nlohmann::json *validatedScript = nullptr);
    // Tente de reprendre un calcul sauvegardé en attente si la configuration validée correspond toujours.
    bool tryResumePendingProject(const nlohmann::json &currentScript);
    void requestRun(int firstStep);
    void startPipeline(int firstStep, bool reuseCheckpoints);
    void requestPausedRunContinuation();
    void showExportDialog();
    void setExportInProgress(bool inProgress);
    void tryStartDeferredRun();
    void updateStatus(const QString &message);
    void refreshProgressVisibility();
    // Affiche le panneau de droite seulement s'il est demandé et que le mode courant y montre un onglet.
    void refreshRightPanelVisibility();
    // Masque ou affiche le journal et garde son action de menu cohérente.
    void setLogVisible(bool visible);
    // Attend derrière une boîte modale que le moteur de calcul se libère, puis exécute l'action.
    // Fermer la boîte renonce à l'action ; le calcul, lui, finit sa mise en pause ou sa lecture.
    void runWhenPipelineIdle(const QString &waitMessage, const std::function<void()> &action);

private slots:
    void initializeNewProject(const QString &name, const QString &tileDirectory,
                              const QStringList &tilePaths);
    void applyLoadedProject(const QString &path);
    void resumeLoadedProject(const QString &scriptJson, bool hasValidatedCheckpoint);
    void openCurrentProjectFromHome();
    // Suppression confirmée depuis l'accueil : le .projPolyptik, son entrée récente et son cache de calcul. Les photos et
    // les exports ne sont jamais touchés. Le projet ouvert est fermé d'abord, et refusé si un calcul l'utilise.
    void deleteRecentProject(const QString &path);
    void handleTilesImported(const QString &directory, int importedCount);
    void showGridMessage(const QString &title, const QString &message, bool warning);
    void handleGridValidation(bool valid, int activeTileCount, const QStringList &errors);
    // Affiche une alerte lisible lorsqu'une étape du pipeline échoue et exécute l'action choisie.
    void showPipelineError(int stepNumber, const QString &stepTechnicalName, const QString &explanation);
    // Relance depuis overlap-estimation en tolérant les paires sans recouvrement (fallback nominal).
    void continueAfterMissingOverlaps();

private:
    ProjectGrid *projectGrid = nullptr;
    PipelineRunnerClass *pipelineRunner = nullptr;
    WorkspaceUI *workspaceUI = nullptr;
    MenuBarManager *menuBarManager = nullptr;
    QUndoGroup *m_undoGroup = nullptr;
    QUndoStack *m_projectUndoStack = nullptr;
    QUndoStack *m_pickingUndoStack = nullptr;
    QAction *m_undoAction = nullptr;
    QAction *m_redoAction = nullptr;
    bool m_redoPickingCancellation = false;
    QString projectName = QStringLiteral("Polyptik");
    QString projectPath;
    // Nom du cache du projet sous <travail>/.cache (IONs::newProjectCacheKey), tiré à la création puis enregistré.
    QString cacheKey;
    // Dernier dossier d'export choisi, reproposé à l'export suivant. N'a aucun effet sur le calcul ni sur le cache.
    QString lastExportDirectory;
    bool projectCreated = false;
    int currentMode = 0;
    bool sideBarVisible = true;
    // Largeur conservée lors du masquage, pour cette session.
    int m_parametersPanelWidth = 0;

    // Vrai si Tab a masqué un journal ouvert.
    bool logHiddenByTab = false;
    bool allowMissingOverlapsForNextRun = false;
    QVector<FrontendUtils::PairAlignmentInfo> m_pairs;
    int m_currentPairIndex = 0;
    bool isClosing = false;
    FrontendNs::ProjectSetup buildCurrentProjectSetup() const;
    // <travail>/.cache/<cacheKey> : tout ce que le calcul du projet écrit (core/io/work_directory.h).
    std::filesystem::path projectCacheDirectory() const;
    // Donne au projet ouvert sa clé de cache, et à l'aperçu et à la grille le dossier qui va avec.
    void useProjectCache(const QString &key);
    // Revient à l'état sans projet du démarrage : grille vide, résultats et journal effacés, aucun cache, aucun
    // fichier. Aucun enregistrement n'est proposé : seule la suppression du projet ouvert y mène.
    void closeProject();
    // Dossier proposé par la fenêtre d'export : le dernier choisi, sinon <travail>/<projet>.
    QString defaultExportDirectory() const;
    // Nom du projet rendu sûr pour nommer un fichier (IONs::safeFileStem) : une cote comme « KIK/12345 » ne crée
    // pas de sous-dossier et aucun caractère interdit par Windows ne passe. Le nom affiché, lui, reste inchangé.
    QString projectFileStem() const;
};
