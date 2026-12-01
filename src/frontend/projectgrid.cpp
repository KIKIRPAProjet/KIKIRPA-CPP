/*
 * .cpp : le POURQUOI
 * - choix de conception : centraliser l'état de la grille garantit une organisation cohérente des tuiles ;
 * - cas limite : les dimensions et la cellule sélectionnée sont bornées avant utilisation ;
 * - unité ou repère : les lignes et colonnes commencent à l'index zéro ;
 * - raison non évidente : compléter la grille avec des cellules vides permet de conserver une taille stable.
 */
/*
 * Header : le QUOI
 * Gère les tuiles et leur organisation dans la grille.
 * - ce que ça fait : maintient l'état de la grille, ses dimensions et les tuiles sélectionnées ;
 * - ce que ça renvoie : l'état courant de la grille ou un signal après sa modification ;
 * - quand ça lève une exception : si la création ou la manipulation d'une tuile échoue.
 */
//  gere les tuiles et leur organisation dans la grille
#include "projectgrid.h"

#include "core/io/pyramid_cache.h"
#include "core/io/unicode_path.h"
#include "frontendutils.h"

#include <QDir>
#include <QFileInfo>
#include <QFuture>
#include <QImage>
#include <QPromise>
#include <QSet>
#include <QTransform>
#include <QtConcurrentRun>

#include <filesystem>
#include <string>
#include <utility>

namespace {

// Image dont la pyramide est à préparer : la source et le dossier du cache, à côté d'elle (là où l'aperçu la cherche).
struct PyramidTask
{
    std::filesystem::path source;
    std::filesystem::path cacheDirectory;
};

// Exécutée dans le pool de threads, sans accès à ProjectGrid : une image à la fois, et arrêt entre deux images si la
// tâche est annulée. Chaque résultat est remis au thread de l'interface par le QFutureWatcher.
void generatePyramids(QPromise<PyramidGenerationResult> &promise, const QVector<PyramidTask> &tasks)
{
    for (const PyramidTask &task : tasks) {
        if (promise.isCanceled())
            return;
        IONs::PyramidCacheEntry entry;
        std::string errorMessage;
        PyramidGenerationResult result;
        result.fileName = QString::fromStdString(IONs::pathToUtf8(task.source.filename()));
        if (!IONs::preparePyramidCache(task.source, task.cacheDirectory, entry, errorMessage))
            result.errorMessage = QString::fromStdString(errorMessage);
        promise.addResult(result);
    }
}

}

ProjectGrid::ProjectGrid(QObject *parent)
    : QObject(parent)
{
    connect(&pyramidWatcher, &QFutureWatcher<PyramidGenerationResult>::resultReadyAt,
            this, &ProjectGrid::handlePyramidResult);
    connect(&pyramidWatcher, &QFutureWatcher<PyramidGenerationResult>::finished,
            this, &ProjectGrid::handlePyramidGenerationFinished);
}

// La tâche en cours ne touche pas à cet objet : elle peut finir son image après sa destruction.
ProjectGrid::~ProjectGrid()
{
    pyramidWatcher.cancel();
}

const ProjectGrid::State &ProjectGrid::state() const
{
    return gridState;
}

void ProjectGrid::setState(const State &state)
{
    gridState = state;
    gridState.gridRows = qBound(1, gridState.gridRows, 20);
    gridState.gridColumns = qBound(1, gridState.gridColumns, 20);
    gridState.captureOrder = qBound(0, gridState.captureOrder, 5);
    gridState.selectedGridCell = qBound(0, gridState.selectedGridCell,
                                      gridState.gridRows * gridState.gridColumns - 1);
    while (gridState.gridTiles.size() < gridState.gridRows * gridState.gridColumns)
        gridState.gridTiles.append(GridTile{});
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::createNewProject(const QString &tileDirectory, const QStringList &tilePaths)
{
    gridState = State{};
    gridState.tileDirectory = tileDirectory;
    gridState.tilePaths = tilePaths;
    const int tileCount = static_cast<int>(tilePaths.size());
    gridState.gridRows = qMax(1, qMin(20, (tileCount + gridState.gridColumns - 1)
                                          / gridState.gridColumns));
    initializeGridFromPaths();
}

void ProjectGrid::initializeGridFromPaths()
{
    if (gridState.tilePaths.size() > gridState.gridRows * gridState.gridColumns) {
        const int tileCount = static_cast<int>(gridState.tilePaths.size());
        gridState.gridRows = qMin(20, (tileCount + gridState.gridColumns - 1)
                                      / gridState.gridColumns);
    }

    const int cellCount = qMax(gridState.gridRows * gridState.gridColumns,
                               static_cast<int>(gridState.tilePaths.size()));
    gridState.gridTiles = QVector<GridTile>(cellCount);
    const QVector<int> positions = captureOrderCells(
        gridState.gridRows, gridState.gridColumns, gridState.captureOrder);
    for (int index = 0; index < gridState.tilePaths.size(); ++index) {
        const int cell = index < positions.size() ? positions.at(index) : index;
        gridState.gridTiles[cell].path = gridState.tilePaths.at(index);
    }
    gridState.selectedGridCell = 0;
    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
    startBackgroundPyramidGeneration();
}

void ProjectGrid::importTiles(const QString &directoryPath)
{
    const QDir directory(directoryPath);
    const QStringList imageFilters = {QStringLiteral("*.tif"), QStringLiteral("*.tiff")};
    const QFileInfoList imageFiles = directory.entryInfoList(
        imageFilters, QDir::Files | QDir::Readable, QDir::Name | QDir::IgnoreCase);
    if (imageFiles.isEmpty()) {
        emit messageRequested(tr("Aucune tuile trouvée"),
            tr("Le dossier sélectionné ne contient aucune image TIFF compatible "
               "(.tif ou .tiff)."), true);
        return;
    }

    QStringList paths;
    paths.reserve(imageFiles.size());
    for (const QFileInfo &imageFile : imageFiles) {
        const QString path = imageFile.absoluteFilePath();
        if (!gridState.tilePaths.contains(path))
            paths.append(path);
    }

    if (paths.isEmpty()) {
        emit messageRequested(tr("Tuiles déjà importées"),
            tr("Toutes les tuiles de ce dossier sont déjà dans le projet."), false);
        return;
    }

    gridState.tilePaths.append(paths);
    gridState.tileDirectory = directoryPath;
    const int requiredRows = (static_cast<int>(gridState.tilePaths.size())
                              + gridState.gridColumns - 1)
                             / gridState.gridColumns;
    gridState.gridRows = qMax(gridState.gridRows, qMin(20, requiredRows));
    while (gridState.gridTiles.size() < gridState.gridRows * gridState.gridColumns)
        gridState.gridTiles.append(GridTile{});

    const QVector<int> positions = captureOrderCells(
        gridState.gridRows, gridState.gridColumns, gridState.captureOrder);
    int positionIndex = 0;
    for (const QString &path : paths) {
        while (positionIndex < positions.size() &&
               !gridState.gridTiles.at(positions.at(positionIndex)).path.isEmpty()) {
            ++positionIndex;
        }
        if (positionIndex >= positions.size()) {
            GridTile overflowTile;
            overflowTile.path = path;
            gridState.gridTiles.append(overflowTile);
            continue;
        }
        gridState.gridTiles[positions.at(positionIndex)].path = path;
        ++positionIndex;
    }

    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
    emit tilesImported(directoryPath, paths.size());
    startBackgroundPyramidGeneration();
}

void ProjectGrid::importReferenceImage(const QString &path)
{
    if (path.isEmpty())
        return;
    if (readPreviewImage(path, QSize(600, 500)).isNull()) {
        emit messageRequested(tr("Image illisible"),
            tr("L'image de référence ne peut pas être ouverte."), true);
        return;
    }

    gridState.referenceImagePath = QFileInfo(path).absoluteFilePath();
    gridState.gridValidated = false;
    emit referenceImageLoaded(gridState.referenceImagePath);
    emit gridChanged();
    emit statusRequested(tr("Image de référence importée : %1").arg(QFileInfo(path).fileName()));
}

void ProjectGrid::compareReferenceImage()
{
    if (gridState.referenceImagePath.isEmpty()) {
        emit referenceImageImportRequested();
        return;
    }
    if (gridState.selectedGridCell < 0 ||
        gridState.selectedGridCell >= gridState.gridTiles.size() ||
        gridState.gridTiles.at(gridState.selectedGridCell).path.isEmpty() ||
        gridState.gridTiles.at(gridState.selectedGridCell).empty) {
        emit messageRequested(tr("Aucune tuile sélectionnée"),
            tr("Sélectionnez une tuile non vide dans la grille avant de la comparer."), false);
        return;
    }

    const QString tilePath = gridState.gridTiles.at(gridState.selectedGridCell).path;
    const QImage reference = readPreviewImage(gridState.referenceImagePath, QSize(420, 400));
    QImage tile = readPreviewImage(tilePath, QSize(420, 400));
    if (reference.isNull() || tile.isNull()) {
        emit messageRequested(tr("Comparaison impossible"),
            tr("L'image de référence ou la tuile sélectionnée ne peut pas être lue."), true);
        return;
    }

    const GridTile selectedTile = gridState.gridTiles.at(gridState.selectedGridCell);
    if (selectedTile.flipped)
        tile = tile.mirrored(true, false);
    if (selectedTile.rotation != 0)
        tile = tile.transformed(QTransform().rotate(selectedTile.rotation),
                                Qt::SmoothTransformation);
    emit comparisonReady(gridState.referenceImagePath, tilePath, reference, tile);
}

void ProjectGrid::validateGrid()
{
    QStringList errors;
    const int cellCount = gridState.gridRows * gridState.gridColumns;
    QSet<QString> assignedPaths;
    int activeTiles = 0;
    for (int index = cellCount; index < gridState.gridTiles.size(); ++index) {
        if (!gridState.gridTiles.at(index).path.isEmpty()) {
            errors.append(tr("La tuile %1 est hors de la grille.")
                              .arg(QFileInfo(gridState.gridTiles.at(index).path).fileName()));
        }
    }

    for (int index = 0;
         index < qMin(cellCount, static_cast<int>(gridState.gridTiles.size())); ++index) {
        const GridTile &tile = gridState.gridTiles.at(index);
        if (tile.path.isEmpty())
            continue;
        const QString absolutePath = QFileInfo(tile.path).absoluteFilePath();
        if (assignedPaths.contains(absolutePath)) {
            errors.append(tr("La même image est affectée à plusieurs cases : %1")
                              .arg(QFileInfo(tile.path).fileName()));
        }
        assignedPaths.insert(absolutePath);
        if (!QFileInfo::exists(tile.path))
            errors.append(tr("Fichier introuvable : %1").arg(tile.path));
        else if (readPreviewImage(tile.path, QSize(32, 32)).isNull())
            errors.append(tr("Image illisible : %1").arg(tile.path));
        if (!tile.empty)
            ++activeTiles;
    }

    for (const QString &path : gridState.tilePaths) {
        if (!assignedPaths.contains(QFileInfo(path).absoluteFilePath())) {
            errors.append(tr("Image non placée dans la grille : %1")
                              .arg(QFileInfo(path).fileName()));
        }
    }
    if (activeTiles == 0)
        errors.append(tr("La grille doit contenir au moins une tuile active."));

    gridState.gridValidated = errors.isEmpty();
    emit gridValidated(gridState.gridValidated);
    emit gridValidationCompleted(gridState.gridValidated, activeTiles, errors);
}

void ProjectGrid::swapGridTiles(int first, int second)
{
    const int cellCount = gridState.gridRows * gridState.gridColumns;
    if (first < 0 || second < 0 || first >= cellCount || second >= cellCount)
        return;
    while (gridState.gridTiles.size() <= qMax(first, second))
        gridState.gridTiles.append(GridTile{});
    std::swap(gridState.gridTiles[first], gridState.gridTiles[second]);
    gridState.selectedGridCell = second;
    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setSelectedGridCell(int cell)
{
    gridState.selectedGridCell = qBound(0, cell, gridState.gridRows * gridState.gridColumns - 1);
    emit gridUpdated();
}

void ProjectGrid::setGridRows(int rows)
{
    gridState.gridRows = qBound(1, rows, 20);
    while (gridState.gridTiles.size() < gridState.gridRows * gridState.gridColumns)
        gridState.gridTiles.append(GridTile{});
    gridState.selectedGridCell = qMin(gridState.selectedGridCell,
                                    gridState.gridRows * gridState.gridColumns - 1);
    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setGridColumns(int columns)
{
    gridState.gridColumns = qBound(1, columns, 20);
    while (gridState.gridTiles.size() < gridState.gridRows * gridState.gridColumns)
        gridState.gridTiles.append(GridTile{});
    gridState.selectedGridCell = qMin(gridState.selectedGridCell,
                                    gridState.gridRows * gridState.gridColumns - 1);
    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setCaptureOrder(int order)
{
    gridState.captureOrder = qBound(0, order, 5);
    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setHorizontalOverlap(int overlap)
{
    gridState.horizontalOverlap = qBound(0, overlap, 90);
    if (gridState.overlapsLinked)
        gridState.verticalOverlap = gridState.horizontalOverlap;
    gridState.gridValidated = false;
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setVerticalOverlap(int overlap)
{
    gridState.verticalOverlap = qBound(0, overlap, 90);
    if (gridState.overlapsLinked)
        gridState.horizontalOverlap = gridState.verticalOverlap;
    gridState.gridValidated = false;
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setOverlapsLinked(bool linked)
{
    gridState.overlapsLinked = linked;
    if (linked)
        gridState.verticalOverlap = gridState.horizontalOverlap;
    gridState.gridValidated = false;
    emit gridUpdated();
    emit gridChanged();
}

// Les méthodes ne touchent pas à la grille : elle reste validée.
void ProjectGrid::setPipelineChoices(const FrontendNs::PipelineChoices &choices)
{
    if (gridState.pipelineChoices == choices)
        return;
    gridState.pipelineChoices = choices;
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setAutomaticUncertainty(bool automatic)
{
    gridState.automaticUncertainty = automatic;
    gridState.gridValidated = false;
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setUncertaintyMargin(double margin)
{
    gridState.uncertaintyMargin = margin;
    gridState.gridValidated = false;
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::rotateSelectedTile()
{
    const int cell = gridState.selectedGridCell;
    if (cell < 0 || cell >= gridState.gridTiles.size() ||
        gridState.gridTiles.at(cell).path.isEmpty() || gridState.gridTiles.at(cell).empty) {
        emit statusRequested(tr("Sélectionnez d'abord une tuile non vide."));
        return;
    }
    gridState.gridTiles[cell].rotation = (gridState.gridTiles.at(cell).rotation + 90) % 360;
    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::flipSelectedTile()
{
    const int cell = gridState.selectedGridCell;
    if (cell < 0 || cell >= gridState.gridTiles.size() ||
        gridState.gridTiles.at(cell).path.isEmpty() || gridState.gridTiles.at(cell).empty) {
        emit statusRequested(tr("Sélectionnez d'abord une tuile non vide."));
        return;
    }
    gridState.gridTiles[cell].flipped = !gridState.gridTiles.at(cell).flipped;
    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::toggleSelectedCellEmpty()
{
    const int cell = gridState.selectedGridCell;
    if (cell < 0 || cell >= gridState.gridRows * gridState.gridColumns) {
        emit statusRequested(tr("Sélectionnez une case de la grille."));
        return;
    }
    while (gridState.gridTiles.size() <= cell)
        gridState.gridTiles.append(GridTile{});
    gridState.gridTiles[cell].empty = !gridState.gridTiles.at(cell).empty;
    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::addTileToSelectedCell(const QString &path)
{
    if (path.isEmpty())
        return;
    const QFileInfo tileInfo(path);
    const QString suffix = tileInfo.suffix();
    if (suffix.compare(QStringLiteral("tif"), Qt::CaseInsensitive) != 0 &&
        suffix.compare(QStringLiteral("tiff"), Qt::CaseInsensitive) != 0) {
        emit statusRequested(tr("Seuls les fichiers TIFF peuvent être ajoutés à la grille."));
        return;
    }
    if (!tileInfo.isFile()) {
        emit statusRequested(tr("Le fichier sélectionné n'existe pas."));
        return;
    }

    const QString tilePath = tileInfo.absoluteFilePath();
    const QString canonicalTilePath = tileInfo.canonicalFilePath();
    const int cell = gridState.selectedGridCell;
    if (cell < 0 || cell >= gridState.gridRows * gridState.gridColumns) {
        emit statusRequested(tr("Sélectionnez une case de la grille."));
        return;
    }
    while (gridState.gridTiles.size() <= cell)
        gridState.gridTiles.append(GridTile{});

    const QString oldPath = gridState.gridTiles.at(cell).path;
    for (int index = 0; index < gridState.gridTiles.size(); ++index) {
        if (index == cell || gridState.gridTiles.at(index).path.isEmpty())
            continue;
        const QString otherPath = QFileInfo(gridState.gridTiles.at(index).path).canonicalFilePath();
        if (!canonicalTilePath.isEmpty() && otherPath == canonicalTilePath) {
            emit statusRequested(tr("Cette tuile est déjà affectée à une autre case."));
            return;
        }
    }
    if (oldPath == tilePath)
        return;

    gridState.gridTiles[cell].path = tilePath;
    gridState.gridTiles[cell].empty = false;
    gridState.gridTiles[cell].rotation = 0;
    gridState.gridTiles[cell].flipped = false;

    if (!gridState.tilePaths.contains(tilePath))
        gridState.tilePaths.append(tilePath);

    if (!oldPath.isEmpty() && oldPath != tilePath) {
        bool oldStillUsed = false;
        for (const GridTile &t : std::as_const(gridState.gridTiles)) {
            if (t.path == oldPath) {
                oldStillUsed = true;
                break;
            }
        }
        if (!oldStillUsed)
            gridState.tilePaths.removeAll(oldPath);
    }

    if (gridState.tileDirectory.isEmpty())
        gridState.tileDirectory = tileInfo.absolutePath();

    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();
    startBackgroundPyramidGeneration();
    emit gridUpdated();
    emit gridChanged();
    emit statusRequested(oldPath.isEmpty()
        ? tr("Tuile ajoutée à la case sélectionnée : %1").arg(tileInfo.fileName())
        : tr("Tuile remplacée dans la case sélectionnée : %1").arg(tileInfo.fileName()));
}

void ProjectGrid::removeSelectedTile()
{
    const int cell = gridState.selectedGridCell;
    if (cell < 0 || cell >= gridState.gridTiles.size()) {
        emit statusRequested(tr("Sélectionnez une case de la grille."));
        return;
    }
    const QString oldPath = gridState.gridTiles.at(cell).path;
    if (oldPath.isEmpty() && !gridState.gridTiles.at(cell).empty) {
        emit statusRequested(tr("La case sélectionnée ne contient pas de tuile."));
        return;
    }

    gridState.gridTiles[cell] = GridTile{};

    if (!oldPath.isEmpty()) {
        bool oldStillUsed = false;
        for (const GridTile &t : std::as_const(gridState.gridTiles)) {
            if (t.path == oldPath) {
                oldStillUsed = true;
                break;
            }
        }
        if (!oldStillUsed)
            gridState.tilePaths.removeAll(oldPath);
    }

    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();
    emit gridUpdated();
    emit gridChanged();
    emit statusRequested(tr("Tuile retirée de la case sélectionnée."));
}

void ProjectGrid::startBackgroundPyramidGeneration()
{
    // Une seule tâche à la fois : celle de l'ancienne grille s'arrête après son image en cours.
    pyramidWatcher.cancel();
    pyramidCancelRequested = false;

    QVector<PyramidTask> tasks;
    int reusedCount = 0;
    for (const GridTile &tile : std::as_const(gridState.gridTiles)) {
        if (tile.path.isEmpty() || tile.empty)
            continue;
        const std::filesystem::path source = IONs::pathFromUtf8(tile.path.toStdString());
        const std::filesystem::path cacheDirectory = IONs::pyramidCacheDirectory(source.parent_path());
        if (IONs::isPyramidCacheValid(source, IONs::pyramidCachePath(cacheDirectory, source)))
            ++reusedCount;
        else
            tasks.append({source, cacheDirectory});
    }

    pyramidTotal = static_cast<int>(tasks.size());
    pyramidSuccesses = 0;
    pyramidFailures = 0;
    if (tasks.isEmpty()) {
        if (reusedCount > 0) {
            const QString cachedMessage = tr("Vignettes optimisées déjà présentes (%1 tuiles réutilisées).")
                .arg(reusedCount);
            emit statusRequested(cachedMessage);
            emit logRequested(cachedMessage);
        }
        return;
    }

    const QString startMessage = tr("Préparation des vignettes optimisées (0/%1)...").arg(pyramidTotal);
    emit statusRequested(startMessage);
    emit logRequested(startMessage);
    pyramidWatcher.setFuture(QtConcurrent::run(generatePyramids, tasks));
}

void ProjectGrid::cancelBackgroundPyramidGeneration()
{
    if (!pyramidWatcher.isRunning())
        return;
    pyramidCancelRequested = true;
    pyramidWatcher.cancel();
}

// Une pyramide prête (ou en échec) : la grille se redessine avec elle, ou l'erreur part dans le Journal.
void ProjectGrid::handlePyramidResult(int resultIndex)
{
    if (pyramidWatcher.isCanceled())
        return;
    const PyramidGenerationResult result = pyramidWatcher.resultAt(resultIndex);
    if (result.errorMessage.isEmpty()) {
        ++pyramidSuccesses;
        emit gridUpdated();
    } else {
        ++pyramidFailures;
        emit logRequested(tr("Erreur vignette (%1) : %2").arg(result.fileName, result.errorMessage));
    }
    const int processed = pyramidSuccesses + pyramidFailures;
    if (processed < pyramidTotal)
        emit statusRequested(tr("Préparation des vignettes optimisées (%1/%2)...").arg(processed).arg(pyramidTotal));
}

// Fin de la tâche. Annulée par une nouvelle grille : rien à dire, la tâche suivante prend le relais. Annulée au
// lancement du calcul : on le note, l'import du backend préparera les pyramides restantes.
void ProjectGrid::handlePyramidGenerationFinished()
{
    const int processed = pyramidSuccesses + pyramidFailures;
    if (pyramidWatcher.isCanceled()) {
        if (pyramidCancelRequested)
            emit logRequested(tr("Préparation des vignettes interrompue (%1/%2) : le calcul prépare les pyramides restantes.")
                                  .arg(processed).arg(pyramidTotal));
        return;
    }
    const QString finalMessage = pyramidFailures == 0
        ? tr("%1 vignettes optimisées (TIFF pyramidaux prêts).").arg(pyramidSuccesses)
        : tr("%1 vignettes optimisées, %2 échec(s).").arg(pyramidSuccesses).arg(pyramidFailures);
    emit statusRequested(finalMessage);
    emit logRequested(finalMessage);
}
