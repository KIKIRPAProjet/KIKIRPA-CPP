#pragma once

#include "project_setup_model.h"

#include <QFutureWatcher>
#include <QList>
#include <QObject>
#include <QPointF>
#include <QString>
#include <QStringList>
#include <QVector>

class QImage;

struct GridTile
{
    QString path;
    bool empty = false;

    bool operator==(const GridTile &other) const
    {
        return path == other.path
               && empty == other.empty;
    }

    bool operator!=(const GridTile &other) const
    {
        return !(*this == other);
    }
};

// Résultat de la préparation d'une pyramide en arrière-plan (une par image), remis au thread de l'interface.
struct PyramidGenerationResult
{
    QString fileName;       // nom de l'image source, pour le Journal
    QString errorMessage;   // vide si la pyramide est prête
};

class ProjectGrid : public QObject
{
    Q_OBJECT

public:
    static constexpr double kMinReferenceScale = 0.01;
    static constexpr double kMaxReferenceScale = 10.0;

    struct State
    {
        QString tileDirectory;
        QStringList tilePaths;
        QVector<GridTile> gridTiles;
        QString referenceImagePath;
        QPointF referenceOffset;
        double referenceScale = 1.0;   // 1 = référence ajustée au cadre de la mosaïque
        int gridRows = 3;
        int gridColumns = 2;
        int captureOrder = 0;
        int selectedGridCell = 0;
        int horizontalOverlap = 20;
        int verticalOverlap = 20;
        bool overlapsLinked = true;
        double uncertaintyMargin = 0.0;
        bool automaticUncertainty = true;
        bool gridValidated = false;
        bool customTileOrder = false;
        FrontendNs::PipelineChoices pipelineChoices;   // méthodes choisies dans l'onglet Chaîne, enregistrées avec le projet

        bool operator==(const State &other) const
        {
            return tileDirectory == other.tileDirectory
                   && tilePaths == other.tilePaths
                   && gridTiles == other.gridTiles
                   && referenceImagePath == other.referenceImagePath
                   && referenceOffset == other.referenceOffset
                   && referenceScale == other.referenceScale
                   && gridRows == other.gridRows
                   && gridColumns == other.gridColumns
                   && captureOrder == other.captureOrder
                   && selectedGridCell == other.selectedGridCell
                   && horizontalOverlap == other.horizontalOverlap
                   && verticalOverlap == other.verticalOverlap
                   && overlapsLinked == other.overlapsLinked
                   && qFuzzyCompare(1.0 + uncertaintyMargin, 1.0 + other.uncertaintyMargin)
                   && automaticUncertainty == other.automaticUncertainty
                   && gridValidated == other.gridValidated
                   && customTileOrder == other.customTileOrder
                   && pipelineChoices == other.pipelineChoices;
        }

        bool operator!=(const State &other) const
        {
            return !(*this == other);
        }
    };

    explicit ProjectGrid(QObject *parent = nullptr);
    ~ProjectGrid() override;

    const State &state() const;
    void setState(const State &state, bool scheduleMissingPyramids = false);
    void setReferenceOffset(const QPointF &offset) { gridState.referenceOffset = offset; }
    void setReferenceScale(double scale) { gridState.referenceScale = scale; }
    void createNewProject(const QString &tileDirectory, const QStringList &tilePaths);

    struct ValidationResult {
        bool valid = false;
        int activeTileCount = 0;
        QStringList errors;
    };

    void initializeGridFromPaths();
    void importTiles(const QString &directoryPath);
    void importReferenceImage(const QString &path);
    void compareReferenceImage();
    // Vérifie la grille, met à jour son état validé et renvoie le résultat sans émettre gridValidationCompleted.
    ValidationResult checkAndMarkGridValidated();
    void validateGrid();
    // Annule la validation, par exemple quand le script backend n'a pas pu être écrit.
    void invalidateGrid();
    // Explique pourquoi une grille avec des cases vides ne peut pas être validée.
    static QString emptyCellsMessage(int emptyCells);
    void swapGridTiles(int first, int second);
    void setSelectedGridCell(int cell);
    void setGridRows(int rows);
    void setGridColumns(int columns);
    void setCaptureOrder(int order);
    void setHorizontalOverlap(int overlap);
    void setVerticalOverlap(int overlap);
    void setOverlapsLinked(bool linked);
    void setAutomaticUncertainty(bool automatic);
    void setUncertaintyMargin(double margin);
    void setPipelineChoices(const FrontendNs::PipelineChoices &choices);
    void toggleSelectedCellEmpty();
    void addTileToSelectedCell(const QString &path);
    void removeSelectedTile(bool compact = false);
    // Prépare en arrière-plan les TIFF pyramidaux manquants des tuiles actives de la grille, ou annonce la réutilisation des caches déjà valides.
    void startBackgroundPyramidGeneration();
    // Arrête la préparation des pyramides en arrière-plan après l'image en cours, par exemple quand le calcul démarre :
    // l'import du backend crée lui-même les pyramides manquantes, sans deux lectures d'image en même temps.
    void cancelBackgroundPyramidGeneration();
    // Avant de vider un cache : annule la préparation en cours et attend qu'aucune tâche, écartée comprise, ne puisse
    // plus y écrire. Chacune finit l'image commencée : l'interface est bloquée au plus le temps d'une image.
    void stopBackgroundPyramidGeneration();
    // Même attente, pour les seules tâches déjà annulées : la préparation du projet ouvert continue. Avant de vider
    // le cache d'un autre projet, qu'une tâche écartée à son changement peut encore être en train d'écrire.
    void waitForCancelledPyramidTasks();
    // Une tâche de fond écrit-elle dans .cache/pyramids en ce moment ? Tout ce qui touche à ce dossier doit le
    // demander : la tâche écrit des fichiers que le pipeline n'a pas lancés, donc le seul état du runner ne dit
    // pas si le cache est au repos. Vrai tant qu'une tâche **annulée** peut encore publier un fichier.
    bool isGeneratingPyramids() const;

signals:
    void pipelineChoicesChanged();
    void gridUpdated();
    // Émis lors d'un simple changement de case sélectionnée (ne marque pas le projet comme modifié).
    void selectionUpdated();
    // Émis lorsqu'une pyramide de cache vient d'être préparée : rafraîchit l'affichage des vignettes
    // sans marquer le document comme modifié.
    void pyramidCacheUpdated();
    // Émis quand la tâche de fond des pyramides démarre et quand elle se termine, pour que l'interface sache
    // rafraîchir ce qui dépend de l'état du cache.
    void pyramidGenerationChanged();
    // Progression des tuiles traitées, caches réutilisés et échecs compris.
    // Le message distingue une préparation en cours de son bilan final.
    void pyramidProgressChanged(const QString& message, int percentage);
    void gridChanged();
    void gridValidated(bool valid);
    void gridValidationCompleted(bool valid, int activeTileCount, const QStringList &errors);
    void referenceImageLoaded(const QString &path);
    void referenceImageImportRequested();
    void tilesImported(const QString &directory, int importedCount);
    void messageRequested(const QString &title, const QString &message, bool warning);
    void statusRequested(const QString &message);
    // Demande l'ajout d'une entrée dans le journal avec sa gravité ("info", "success", "warning", "error").
    void logRequested(const QString &message, const QString &level);
    void comparisonReady(const QString &referencePath, const QString &tilePath,
                         const QImage &referenceImage, const QImage &tileImage);

private:
    friend class MainWindowPyramidWaitTest;

    void resizeGrid(int rows, int columns);
    void retireCurrentPyramidTask();
    void handlePyramidResult(int resultIndex);
    void handlePyramidGenerationFinished();
    // Publie la progression globale du lot, y compris les caches réutilisés.
    void reportPyramidProgress(const QString& message);

    State gridState;
    QFutureWatcher<PyramidGenerationResult> pyramidWatcher;   // tâche en cours ; ses signaux arrivent dans ce thread
    // Tâches annulées que pyramidWatcher ne surveille plus, et qui peuvent encore écrire dans le cache : chacune
    // garde son propre QFutureWatcher jusqu'à sa vraie fin (voir retireCurrentPyramidTask).
    QList<QFutureWatcher<PyramidGenerationResult> *> retiredPyramidWatchers;
    int pyramidTotal = 0;      // pyramides à préparer dans la tâche en cours
    int pyramidSuccesses = 0;
    int pyramidFailures = 0;
    int pyramidReusedCount = 0;
    bool pyramidCancelRequested = false;   // annulée par cancelBackgroundPyramidGeneration (lancement du calcul)
    bool pyramidTaskStarted = false;       // une tâche a déjà été confiée à pyramidWatcher (sinon sa QFuture est nulle)
};
