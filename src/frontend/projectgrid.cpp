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
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"
#include "core/memory/import_memory.h"
#include "frontendutils.h"

#include <QDir>
#include <QFileInfo>
#include <QFuture>
#include <QImage>
#include <QPromise>
#include <QRegularExpression>
#include <QSet>
#include <QtConcurrentRun>
#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

// Image dont la pyramide est à préparer : la source et le dossier du cache du projet.
struct PyramidTask
{
    std::filesystem::path source;
    std::filesystem::path cacheDirectory;
};

struct TileCoordinates
{
    int column;
    int row;
};

std::optional<TileCoordinates> tileCoordinates(const QString &path)
{
    static const QRegularExpression pattern(
        QStringLiteral("_C([0-9]+)_R([0-9]+)$"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = pattern.match(QFileInfo(path).completeBaseName());
    if (!match.hasMatch())
        return std::nullopt;

    bool columnIsValid = false;
    bool rowIsValid = false;
    const int column = match.captured(1).toInt(&columnIsValid);
    const int row = match.captured(2).toInt(&rowIsValid);
    return columnIsValid && rowIsValid ? std::optional<TileCoordinates>{{column, row}} : std::nullopt;
}

// Partage un budget unique de travailleurs entre les générations actives (y compris les tâches annulées qui
// terminent encore leur image courante) afin qu'un nouvel import ne double pas le parallélisme planifié.
class PyramidWorkerBudget
{
public:
    class Lease
    {
    public:
        Lease() = default;
        Lease(PyramidWorkerBudget *owner, std::size_t workerLimit)
            : budget(owner), limit(workerLimit) {}
        Lease(const Lease &) = delete;
        Lease &operator=(const Lease &) = delete;
        Lease(Lease &&other) noexcept
            : budget(std::exchange(other.budget, nullptr)), limit(other.limit) {}
        Lease &operator=(Lease &&other) noexcept
        {
            if (this != &other) {
                release();
                budget = std::exchange(other.budget, nullptr);
                limit = other.limit;
            }
            return *this;
        }
        ~Lease() { release(); }

        explicit operator bool() const noexcept { return budget != nullptr; }

    private:
        void release()
        {
            if (budget != nullptr) {
                budget->release(limit);
                budget = nullptr;
            }
        }

        PyramidWorkerBudget *budget = nullptr;
        std::size_t limit = 1;
    };

    template <typename StopPredicate>
    Lease acquire(std::size_t maxConcurrent, const StopPredicate &isStopped)
    {
        constexpr int CANCEL_POLL_INTERVAL_MS = 20;
        const std::size_t requestedLimit = std::max<std::size_t>(1, maxConcurrent);
        std::unique_lock<std::mutex> lock(mutex);
        while (true) {
            if (isStopped())
                return {};
            std::size_t effectiveLimit = requestedLimit;
            for (const std::size_t activeLimit : activeLimits)
                effectiveLimit = std::min(effectiveLimit, activeLimit);
            if (activeLimits.size() < effectiveLimit) {
                activeLimits.push_back(requestedLimit);
                return Lease(this, requestedLimit);
            }
            // Attente bornée : l'annulation Qt (QPromise::isCanceled) ne notifie pas cette condition_variable.
            cv.wait_for(lock, std::chrono::milliseconds(CANCEL_POLL_INTERVAL_MS));
        }
    }

private:
    void release(std::size_t workerLimit)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto it = std::find(activeLimits.begin(), activeLimits.end(), workerLimit);
            if (it != activeLimits.end())
                activeLimits.erase(it);
        }
        cv.notify_all();
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::size_t> activeLimits;
};

PyramidWorkerBudget &sharedPyramidWorkerBudget()
{
    static PyramidWorkerBudget budget;
    return budget;
}

template <typename StopPredicate>
std::optional<std::size_t> chooseBackgroundPyramidWorkers(
    const QVector<PyramidTask> &tasks,
    const StopPredicate &isStopped)
{
    if (isStopped())
        return std::nullopt;
    if (tasks.size() <= 1)
        return 1;
    std::uint64_t largestTaskBytes = 0;
    for (const PyramidTask &task : tasks) {
        if (isStopped())
            return std::nullopt;
        IONs::TileHeader header;
        std::string ignoredError;
        if (!IONs::PyramidalTiffReaderClass(task.source).readHeader(header, ignoredError))
            continue;
        try {
            const std::uint64_t estimated = MemoryNs::estimatePyramidMemory(header.width, header.height, header.type);
            largestTaskBytes = std::max(largestTaskBytes, estimated);
        } catch (...) {
            // Un en-tête atypique sera signalé par preparePyramidCache.
            continue;
        }
    }
    if (isStopped())
        return std::nullopt;
    if (largestTaskBytes == 0)
        return 1;
    MemoryNs::ImportMemoryLimits limits;
    const unsigned int cores = std::thread::hardware_concurrency();
    // Garde un cœur libre pour maintenir la fluidité de l'interface Qt pendant l'import.
    limits.maximumWorkers = cores > 2U ? static_cast<int>(cores - 1U) : 1;
    return std::max<std::size_t>(
        1,
        MemoryNs::chooseImportWorkerCount(
            largestTaskBytes, static_cast<std::size_t>(tasks.size()), limits, MemoryNs::availableMemoryBytes())
            .workerCount);
}

// Exécutée dans le pool de threads, sans accès à ProjectGrid : file de tâches multi-thread bornée par la RAM
// disponible, avec arrêt coopératif si la tâche est annulée. Chaque résultat est remis au thread UI via QPromise.
void generatePyramids(QPromise<PyramidGenerationResult> &promise, const QVector<PyramidTask> &tasks)
{
    std::atomic<bool> stopRequested{false};
    const auto isStopped = [&promise, &stopRequested]() {
        return promise.isCanceled() || stopRequested.load(std::memory_order_relaxed);
    };
    const auto runTask = [&isStopped](const PyramidTask &task) -> std::optional<PyramidGenerationResult> {
        if (isStopped())
            return std::nullopt;
        IONs::PyramidCacheEntry entry;
        std::string errorMessage;
        PyramidGenerationResult result;
        result.fileName = QString::fromStdString(IONs::pathToUtf8(task.source.filename()));
        const IONs::PyramidPreparationRequest request{task.source, task.cacheDirectory, isStopped};
        if (!IONs::preparePyramidCache(request, entry, errorMessage)) {
            if (isStopped())
                return std::nullopt;
            result.errorMessage = QString::fromStdString(errorMessage);
        }
        return result;
    };
    const auto executeTaskSafely = [&isStopped, &runTask](const PyramidTask &task) -> std::optional<PyramidGenerationResult> {
        const auto makeFailure = [&task](const QString &message) {
            PyramidGenerationResult failure;
            try {
                failure.fileName = QString::fromStdString(IONs::pathToUtf8(task.source.filename()));
            } catch (...) {
                failure.fileName = QStringLiteral("tuile");
            }
            failure.errorMessage = message;
            return failure;
        };
        try {
            return runTask(task);
        } catch (const std::exception &exception) {
            if (isStopped())
                return std::nullopt;
            const QString msg = QString::fromUtf8(exception.what());
            return makeFailure(msg.isEmpty() ? ProjectGrid::tr("Erreur interne lors de la préparation.") : msg);
        } catch (...) {
            if (isStopped())
                return std::nullopt;
            return makeFailure(ProjectGrid::tr("Erreur inconnue lors de la préparation."));
        }
    };

    const std::optional<std::size_t> plannedWorkers = chooseBackgroundPyramidWorkers(tasks, isStopped);
    if (!plannedWorkers || isStopped())
        return;
    const std::size_t workerCount = *plannedWorkers;
    if (workerCount <= 1) {
        for (const PyramidTask &task : tasks) {
            const PyramidWorkerBudget::Lease lease = sharedPyramidWorkerBudget().acquire(1, isStopped);
            if (!lease)
                return;
            auto result = executeTaskSafely(task);
            if (!result)
                return;
            promise.addResult(std::move(*result));
        }
        return;
    }

    struct WorkerJoinGuard {
        std::vector<std::thread> &threads;
        std::atomic<bool> &stop;

        ~WorkerJoinGuard()
        {
            stop.store(true, std::memory_order_relaxed);
            for (std::thread &worker : threads) {
                if (worker.joinable())
                    worker.join();
            }
        }
    };

    std::atomic<qsizetype> nextIndex{0};
    std::mutex promiseMutex;
    std::exception_ptr publishException;
    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    WorkerJoinGuard joinGuard{workers, stopRequested};

    QString launchError;
    for (std::size_t worker = 0; worker < workerCount; ++worker) {
        try {
            workers.emplace_back([&]() {
                while (!isStopped()) {
                    const PyramidWorkerBudget::Lease lease =
                        sharedPyramidWorkerBudget().acquire(workerCount, isStopped);
                    if (!lease)
                        break;
                    const qsizetype index = nextIndex.fetch_add(1, std::memory_order_relaxed);
                    if (index >= tasks.size())
                        break;
                    auto result = executeTaskSafely(tasks.at(index));
                    if (!result)
                        break;
                    std::lock_guard<std::mutex> lock(promiseMutex);
                    try {
                        if (!isStopped())
                            promise.addResult(std::move(*result));
                    } catch (...) {
                        stopRequested.store(true, std::memory_order_relaxed);
                        if (!publishException)
                            publishException = std::current_exception();
                        break;
                    }
                }
            });
        } catch (const std::exception &exception) {
            launchError = QString::fromUtf8(exception.what());
            if (launchError.isEmpty())
                launchError = ProjectGrid::tr("Impossible de démarrer un fil de préparation.");
            break;
        } catch (...) {
            launchError = ProjectGrid::tr("Impossible de démarrer un fil de préparation.");
            break;
        }
    }

    // Si aucun fil n'a pu être démarré, repli séquentiel sur le fil courant ; sinon les fils démarrés vident la file.
    if (workers.empty() && !launchError.isEmpty()) {
        if (!isStopped()) {
            for (const PyramidTask &task : tasks) {
                const PyramidWorkerBudget::Lease lease = sharedPyramidWorkerBudget().acquire(1, isStopped);
                if (!lease)
                    return;
                auto result = executeTaskSafely(task);
                if (!result)
                    return;
                promise.addResult(std::move(*result));
            }
            return;
        }
        if (!promise.isCanceled()) {
            PyramidGenerationResult failure;
            failure.fileName = QStringLiteral("worker");
            failure.errorMessage = launchError;
            promise.addResult(std::move(failure));
        }
        return;
    }

    for (std::thread &worker : workers) {
        if (worker.joinable())
            worker.join();
    }
    if (publishException)
        std::rethrow_exception(publishException);
}

// Contrôle strict d'en-tête TIFF par le lecteur backend (8/16 bits, formats pris en charge par ImportStep).
bool hasReadableTileHeader(const QString &path)
{
    if (path.isEmpty() || !QFileInfo::exists(path))
        return false;
    const std::filesystem::path filePath = IONs::pathFromUtf8(path.toStdString());
    IONs::TileHeader header;
    std::string headerError;
    return IONs::PyramidalTiffReaderClass(filePath).readHeader(header, headerError)
        && header.width > 0 && header.height > 0;
}

bool isReadableImageFile(const QString &path)
{
    if (path.isEmpty() || !QFileInfo::exists(path))
        return false;
    return !readPreviewImage(path, QSize(32, 32)).isNull();
}

QSet<QString> activeTileSources(const ProjectGrid::State &state)
{
    QSet<QString> sources;
    const int rows = qBound(1, state.gridRows, 20);
    const int columns = qBound(1, state.gridColumns, 20);
    const int activeCellLimit = qMin(rows * columns,
                                     static_cast<int>(state.gridTiles.size()));
    for (int index = 0; index < activeCellLimit; ++index) {
        const GridTile &tile = state.gridTiles.at(index);
        if (!tile.path.isEmpty() && !tile.empty)
            sources.insert(QFileInfo(tile.path).absoluteFilePath());
    }
    return sources;
}

bool hasMissingPyramidCache(const ProjectGrid::State &state)
{
    const std::filesystem::path cacheDirectory = IONs::pyramidCacheDirectory(FrontendUtils::projectCacheDirectory());
    const QSet<QString> sources = activeTileSources(state);
    for (const QString &path : sources) {
        const std::filesystem::path source = IONs::pathFromUtf8(path.toStdString());
        if (!IONs::isPyramidCacheValid(source, IONs::pyramidCachePath(cacheDirectory, source)))
            return true;
    }
    return false;
}

void waitForFutureIgnoringExceptions(QFutureWatcher<PyramidGenerationResult> &watcher)
{
    try {
        watcher.waitForFinished();
    } catch (...) {   // NOLINT(bugprone-empty-catch) : l'erreur éventuelle est journalisée une seule fois ailleurs.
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
    for (QFutureWatcher<PyramidGenerationResult> *retired : std::as_const(retiredPyramidWatchers)) {
        retired->cancel();
    }
}

const ProjectGrid::State &ProjectGrid::state() const
{
    return gridState;
}

void ProjectGrid::setState(const State &state, bool scheduleMissingPyramids)
{
    State normalized = state;
    normalized.gridRows = qBound(1, normalized.gridRows, 20);
    normalized.gridColumns = qBound(1, normalized.gridColumns, 20);
    normalized.captureOrder = qBound(0, normalized.captureOrder, 5);
    normalized.selectedGridCell = qBound(0, normalized.selectedGridCell,
                                         normalized.gridRows * normalized.gridColumns - 1);
    while (normalized.gridTiles.size() < normalized.gridRows * normalized.gridColumns)
        normalized.gridTiles.append(GridTile{});

    const bool sourcesChanged = (normalized.tilePaths != gridState.tilePaths)
        || (activeTileSources(normalized) != activeTileSources(gridState));
    if (sourcesChanged)
        cancelBackgroundPyramidGeneration();
    gridState = std::move(normalized);
    emit gridUpdated();
    emit gridChanged();
    if (sourcesChanged && scheduleMissingPyramids && hasMissingPyramidCache(gridState))
        startBackgroundPyramidGeneration();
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

    const bool isNewGrid = gridState.tilePaths.isEmpty()
        && std::all_of(gridState.gridTiles.cbegin(), gridState.gridTiles.cend(),
                       [](const GridTile &tile) { return tile.path.isEmpty(); });
    gridState.tilePaths.append(paths);
    gridState.tileDirectory = directoryPath;

    QVector<TileCoordinates> coordinates;
    coordinates.reserve(paths.size());
    QSet<int> occupiedCells;
    bool coordinatesAreValid = true;
    int maximumColumn = -1;
    int maximumRow = -1;
    for (const QString &path : paths) {
        const std::optional<TileCoordinates> parsedCoordinates = tileCoordinates(path);
        if (!parsedCoordinates || parsedCoordinates->column >= 20 || parsedCoordinates->row >= 20) {
            coordinatesAreValid = false;
            break;
        }
        const int cell = parsedCoordinates->row * 20 + parsedCoordinates->column;
        if (occupiedCells.contains(cell)) {
            coordinatesAreValid = false;
            break;
        }
        occupiedCells.insert(cell);
        coordinates.append(*parsedCoordinates);
        maximumColumn = qMax(maximumColumn, parsedCoordinates->column);
        maximumRow = qMax(maximumRow, parsedCoordinates->row);
    }

    if (coordinatesAreValid && isNewGrid) {
        gridState.gridRows = maximumRow + 1;
        gridState.gridColumns = maximumColumn + 1;
        gridState.gridTiles = QVector<GridTile>(gridState.gridRows * gridState.gridColumns);
        for (int index = 0; index < paths.size(); ++index) {
            const TileCoordinates &coordinate = coordinates.at(index);
            gridState.gridTiles[coordinate.row * gridState.gridColumns + coordinate.column].path = paths.at(index);
        }
        gridState.selectedGridCell = 0;
        gridState.gridValidated = false;
        gridState.pipelineChoices.manualCorrections.clear();
        emit gridUpdated();
        emit gridChanged();
        emit tilesImported(directoryPath, paths.size());
        startBackgroundPyramidGeneration();
        return;
    }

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
    if (!isReadableImageFile(path)) {
        emit messageRequested(tr("Image illisible"),
            tr("L'image de référence ne peut pas être ouverte."), true);
        return;
    }

    // La référence sert à la comparaison : son import ne modifie
    // ni la validation de la grille ni les résultats du pipeline.
    gridState.referenceImagePath = QFileInfo(path).absoluteFilePath();
    gridState.referenceOffset = {};
    gridState.referenceScale = 1.0;
    emit referenceImageLoaded(gridState.referenceImagePath);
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

    emit comparisonReady(gridState.referenceImagePath, tilePath, reference, tile);
}

ProjectGrid::ValidationResult ProjectGrid::checkAndMarkGridValidated()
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
        else if (!hasReadableTileHeader(tile.path))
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
    else if (activeTiles < cellCount)
        errors.append(emptyCellsMessage(cellCount - activeTiles));

    gridState.gridValidated = errors.isEmpty();
    emit gridValidated(gridState.gridValidated);
    return {gridState.gridValidated, activeTiles, errors};
}

void ProjectGrid::validateGrid()
{
    const ValidationResult result = checkAndMarkGridValidated();
    emit gridValidationCompleted(result.valid, result.activeTileCount, result.errors);
}

void ProjectGrid::invalidateGrid()
{
    gridState.gridValidated = false;
    emit gridValidated(false);
}

QString ProjectGrid::emptyCellsMessage(int emptyCells)
{
    return tr("%1 case(s) vide(s) : le calcul exige une tuile par case. "
              "Ajoutez les photos manquantes ou réduisez le nombre de lignes ou de colonnes.")
        .arg(emptyCells);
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
    gridState.customTileOrder = true;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setSelectedGridCell(int cell)
{
    const int bounded = qBound(0, cell, gridState.gridRows * gridState.gridColumns - 1);
    if (gridState.selectedGridCell == bounded)
        return;
    gridState.selectedGridCell = bounded;
    emit selectionUpdated();
}

void ProjectGrid::setGridRows(int rows)
{
    const int bounded = qBound(1, rows, 20);
    if (bounded == gridState.gridRows)
        return;
    resizeGrid(bounded, gridState.gridColumns);
}

void ProjectGrid::setGridColumns(int columns)
{
    const int bounded = qBound(1, columns, 20);
    if (bounded == gridState.gridColumns)
        return;
    resizeGrid(gridState.gridRows, bounded);
}

void ProjectGrid::resizeGrid(int rows, int columns)
{
    const int oldCellCount = gridState.gridRows * gridState.gridColumns;
    const QVector<int> oldOrder = captureOrderCells(
        gridState.gridRows, gridState.gridColumns, gridState.captureOrder);
    const QVector<int> newOrder = captureOrderCells(
        rows, columns, gridState.captureOrder);
    const int newCellCount = rows * columns;

    QVector<GridTile> resizedTiles(newCellCount);
    QSet<int> coordinateCells;
    bool canRestoreNamedCoordinates = !gridState.customTileOrder;
    // Si chaque nom désigne une case valide, restaure ces coordonnées plutôt que l'ancien rangement linéaire.
    for (const GridTile &tile : gridState.gridTiles) {
        if (tile.path.isEmpty())
            continue;
        const std::optional<TileCoordinates> coordinates = tileCoordinates(tile.path);
        if (!coordinates || coordinates->row >= rows || coordinates->column >= columns) {
            canRestoreNamedCoordinates = false;
            break;
        }
        const int cell = coordinates->row * columns + coordinates->column;
        if (coordinateCells.contains(cell)) {
            canRestoreNamedCoordinates = false;
            break;
        }
        coordinateCells.insert(cell);
        resizedTiles[cell] = tile;
    }

    if (!canRestoreNamedCoordinates) {
        resizedTiles = QVector<GridTile>(newCellCount);
        QVector<GridTile> overflowTiles;

        // Chaque tuile garde sa ligne et sa colonne.
        // Les tuiles qui ne rentrent plus sont mises de côté, dans l'ordre de capture.
        for (const int oldCell : oldOrder) {
            if (oldCell >= gridState.gridTiles.size())
                continue;

            const GridTile& tile = gridState.gridTiles.at(oldCell);
            const int row = oldCell / gridState.gridColumns;
            const int column = oldCell % gridState.gridColumns;
            if (row < rows && column < columns) {
                resizedTiles[row * columns + column] = tile;
            }
            else if (!tile.path.isEmpty()) {
                overflowTiles.append(tile);
            }
        }

        // Récupère aussi les tuiles déjà hors grille.
        // Une case sans image ne doit pas devenir une entrée supplémentaire.
        for (qsizetype index = oldCellCount;
            index < gridState.gridTiles.size(); ++index) {
            const GridTile& tile = gridState.gridTiles.at(index);
            if (!tile.path.isEmpty())
                overflowTiles.append(tile);
        }

        // Replace les tuiles en attente dans les cases disponibles,
        // en suivant l'ordre de capture de la nouvelle grille.
        qsizetype overflowIndex = 0;
        for (const int cell : newOrder) {
            if (overflowIndex >= overflowTiles.size())
                break;
            if (!resizedTiles.at(cell).path.isEmpty())
                continue;

            resizedTiles[cell] = overflowTiles.at(overflowIndex);
            ++overflowIndex;
        }

        // Conserve uniquement les vraies tuiles qui ne rentrent toujours pas.
        for (; overflowIndex < overflowTiles.size(); ++overflowIndex)
            resizedTiles.append(overflowTiles.at(overflowIndex));
    }

    const int selectedRow = gridState.selectedGridCell / gridState.gridColumns;
    const int selectedColumn = gridState.selectedGridCell % gridState.gridColumns;

    gridState.gridRows = rows;
    gridState.gridColumns = columns;
    gridState.gridTiles = std::move(resizedTiles);
    gridState.selectedGridCell =
        gridState.selectedGridCell >= 0 && selectedRow < rows && selectedColumn < columns
        ? selectedRow * columns + selectedColumn
        : qBound(0, gridState.selectedGridCell, newCellCount - 1);

    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setCaptureOrder(int order)
{
    const int bounded = qBound(0, order, 5);
    if (bounded == gridState.captureOrder)
        return;
    gridState.captureOrder = bounded;
    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setHorizontalOverlap(int overlap)
{
    const int bounded = qBound(1, overlap, 90);
    if (bounded == gridState.horizontalOverlap
        && (!gridState.overlapsLinked || gridState.verticalOverlap == bounded))
        return;
    gridState.horizontalOverlap = bounded;
    if (gridState.overlapsLinked)
        gridState.verticalOverlap = gridState.horizontalOverlap;
    gridState.gridValidated = false;
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setVerticalOverlap(int overlap)
{
    const int bounded = qBound(1, overlap, 90);
    if (bounded == gridState.verticalOverlap
        && (!gridState.overlapsLinked || gridState.horizontalOverlap == bounded))
        return;
    gridState.verticalOverlap = bounded;
    if (gridState.overlapsLinked)
        gridState.horizontalOverlap = gridState.verticalOverlap;
    gridState.gridValidated = false;
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setOverlapsLinked(bool linked)
{
    if (gridState.overlapsLinked == linked
        && (!linked || gridState.verticalOverlap == gridState.horizontalOverlap))
        return;
    gridState.overlapsLinked = linked;
    if (linked)
        gridState.verticalOverlap = gridState.horizontalOverlap;
    gridState.gridValidated = false;
    emit gridUpdated();
    emit gridChanged();
}

// Les méthodes ne touchent pas à la grille : elle reste validée et les résultats d'alignement restent affichés.
void ProjectGrid::setPipelineChoices(const FrontendNs::PipelineChoices &choices)
{
    if (gridState.pipelineChoices == choices)
        return;
    gridState.pipelineChoices = choices;
    emit pipelineChoicesChanged();
    emit gridUpdated();
}

void ProjectGrid::setAutomaticUncertainty(bool automatic)
{
    if (gridState.automaticUncertainty == automatic)
        return;
    gridState.automaticUncertainty = automatic;
    gridState.gridValidated = false;
    emit gridUpdated();
    emit gridChanged();
}

void ProjectGrid::setUncertaintyMargin(double margin)
{
    if (qFuzzyCompare(1.0 + margin, 1.0 + gridState.uncertaintyMargin))
        return;
    gridState.uncertaintyMargin = margin;
    gridState.gridValidated = false;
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
    if (cell >= gridState.gridTiles.size() || !gridState.gridTiles.at(cell).empty ||
        gridState.gridTiles.at(cell).path.isEmpty()) {
        emit statusRequested(tr("Le calcul exige une tuile dans chaque case."));
        return;
    }
    gridState.gridTiles[cell].empty = false;
    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();   // désignent des tuiles qui ont changé de case ou d'image
    emit gridUpdated();
    emit gridChanged();
}

namespace {
// Même fichier sur le disque (liens et casse résolus), et non seulement même texte.
bool isSameFile(const QString &first, const QString &second)
{
    const QString canonicalFirst = QFileInfo(first).canonicalFilePath();
    return canonicalFirst.isEmpty() ? QFileInfo(first).absoluteFilePath() == QFileInfo(second).absoluteFilePath()
                                    : canonicalFirst == QFileInfo(second).canonicalFilePath();
}

// Retire de tilePaths un fichier qu'aucune case n'utilise plus.
void forgetUnusedTilePath(ProjectGrid::State &state, const QString &path)
{
    for (const GridTile &tile : std::as_const(state.gridTiles))
        if (!tile.path.isEmpty() && isSameFile(tile.path, path))
            return;
    state.tilePaths.removeIf([&path](const QString &listed) { return isSameFile(listed, path); });
}
}

void ProjectGrid::addTileToSelectedCell(const QString &path)
{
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
    const int cell = gridState.selectedGridCell;
    if (cell < 0 || cell >= gridState.gridRows * gridState.gridColumns) {
        emit statusRequested(tr("Sélectionnez une case de la grille."));
        return;
    }
    while (gridState.gridTiles.size() <= cell)
        gridState.gridTiles.append(GridTile{});

    const QString tilePath = tileInfo.absoluteFilePath();
    const QString oldPath = gridState.gridTiles.at(cell).path;
    if (!oldPath.isEmpty() && isSameFile(oldPath, tilePath))
        return;
    for (int index = 0; index < gridState.gridTiles.size(); ++index) {
        const QString &otherPath = gridState.gridTiles.at(index).path;
        if (index != cell && !otherPath.isEmpty() && isSameFile(otherPath, tilePath)) {
            emit statusRequested(tr("Cette tuile est déjà affectée à une autre case."));
            return;
        }
    }

    gridState.gridTiles[cell] = GridTile{tilePath, false};
    if (!oldPath.isEmpty())
        forgetUnusedTilePath(gridState, oldPath);
    if (!gridState.tilePaths.contains(tilePath))
        gridState.tilePaths.append(tilePath);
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

void ProjectGrid::removeSelectedTile(bool compact)
{
    const int cell = gridState.selectedGridCell;
    if (cell < 0 || cell >= gridState.gridTiles.size()) {
        emit statusRequested(tr("Sélectionnez une case de la grille."));
        return;
    }
    const GridTile removed = gridState.gridTiles.at(cell);
    if (removed.path.isEmpty() && !removed.empty) {
        emit statusRequested(tr("La case sélectionnée ne contient pas de tuile."));
        return;
    }

    gridState.gridTiles[cell] = GridTile{};
    if (!removed.path.isEmpty())
        forgetUnusedTilePath(gridState, removed.path);

    if (compact) {
        const int cols = qMax(1, gridState.gridColumns);
        const int cellCount = gridState.gridRows * cols;
        if (gridState.gridTiles.size() < cellCount)
            gridState.gridTiles.resize(cellCount);

        const QVector<int> order = captureOrderCells(gridState.gridRows, cols, gridState.captureOrder);
        const int orderPos = order.indexOf(cell);
        if (orderPos >= 0) {
            for (int i = orderPos; i + 1 < order.size(); ++i)
                gridState.gridTiles[order.at(i)] = gridState.gridTiles.at(order.at(i + 1));

            const int lastCell = order.last();
            if (gridState.gridTiles.size() > cellCount) {
                gridState.gridTiles[lastCell] = gridState.gridTiles.at(cellCount);
                gridState.gridTiles.removeAt(cellCount);
            } else {
                gridState.gridTiles[lastCell] = GridTile{};
            }
        }

        if (gridState.gridTiles.size() == cellCount) {
            int newRows = gridState.gridRows;
            while (newRows > 1) {
                bool rowEmpty = true;
                const int rowStart = (newRows - 1) * cols;
                for (int c = 0; c < cols; ++c) {
                    const GridTile &t = gridState.gridTiles.at(rowStart + c);
                    if (!t.path.isEmpty() || t.empty) {
                        rowEmpty = false;
                        break;
                    }
                }
                if (!rowEmpty)
                    break;
                --newRows;
            }
            if (newRows < gridState.gridRows) {
                gridState.gridRows = newRows;
                gridState.gridTiles.resize(newRows * cols);
            }
        }
        gridState.selectedGridCell = qBound(0, gridState.selectedGridCell, qMax(0, gridState.gridRows * cols - 1));
        gridState.customTileOrder = true;
    }

    gridState.gridValidated = false;
    gridState.pipelineChoices.manualCorrections.clear();
    emit gridUpdated();
    emit gridChanged();
    emit statusRequested(tr("Tuile retirée de la grille."));
}

void ProjectGrid::reportPyramidProgress(const QString& message)
{
    constexpr int COMPLETE_PERCENTAGE = 100;

    const int totalCount = pyramidReusedCount + pyramidTotal;
    const int processedCount =
        pyramidReusedCount + pyramidSuccesses + pyramidFailures;
    const int roundedPercentage = totalCount > 0
        ? qRound(static_cast<double>(COMPLETE_PERCENTAGE) *
            processedCount / totalCount)
        : 0;

    const int percentage = processedCount < totalCount
        ? qMin(roundedPercentage, COMPLETE_PERCENTAGE - 1)
        : roundedPercentage;

    emit pyramidProgressChanged(message, percentage);
}

void ProjectGrid::startBackgroundPyramidGeneration()
{
    // Une seule tâche à la fois : celle de l'ancienne grille s'arrête après son image en cours.
    pyramidWatcher.cancel();
    pyramidCancelRequested = false;

    // Le dossier est lu une fois, au lancement : la tâche de fond écrit là, même si un autre projet est ouvert
    // entre-temps (ouvrir un projet annule de toute façon la tâche après l'image en cours).
    const std::filesystem::path cacheDirectory = IONs::pyramidCacheDirectory(FrontendUtils::projectCacheDirectory());
    const int activeCellLimit = qMin(gridState.gridRows * gridState.gridColumns,
                                     static_cast<int>(gridState.gridTiles.size()));
    QSet<QString> seenPaths;
    QVector<PyramidTask> tasks;
    int reusedCount = 0;
    for (int index = 0; index < activeCellLimit; ++index) {
        const GridTile &tile = gridState.gridTiles.at(index);
        if (tile.path.isEmpty() || tile.empty)
            continue;
        const QString absolutePath = QFileInfo(tile.path).absoluteFilePath();
        if (seenPaths.contains(absolutePath))
            continue;
        seenPaths.insert(absolutePath);
        const std::filesystem::path source = IONs::pathFromUtf8(tile.path.toStdString());
        if (IONs::isPyramidCacheValid(source, IONs::pyramidCachePath(cacheDirectory, source)))
            ++reusedCount;
        else
            tasks.append({source, cacheDirectory});
    }

    pyramidTotal = static_cast<int>(tasks.size());
    pyramidSuccesses = 0;
    pyramidFailures = 0;
    pyramidReusedCount = reusedCount;
    if (tasks.isEmpty()) {
        const QString cachedMessage = reusedCount > 0
            ? tr("TIFF pyramidaux prêts : %1 tuile(s) réutilisée(s).")
                  .arg(reusedCount)
            : tr("Aucune tuile à préparer.");

        reportPyramidProgress(cachedMessage);
        emit statusRequested(cachedMessage);
        emit logRequested(cachedMessage, QStringLiteral("info"));
        return;
    }

    const QString startMessage = tr("Préparation des TIFF pyramidaux : %1/%2").arg(pyramidReusedCount).arg(pyramidReusedCount + pyramidTotal);
    reportPyramidProgress(startMessage);
    emit statusRequested(startMessage);
    emit logRequested(startMessage, QStringLiteral("info"));
    retireCurrentPyramidTask();
    pyramidWatcher.setFuture(QtConcurrent::run(generatePyramids, tasks));
    pyramidTaskStarted = true;
    emit pyramidGenerationChanged();
}

// cancel() demande l'arrêt, il ne l'obtient pas : la tâche annulée finit l'image qu'elle avait commencée, et
// preparePyramidCache en publie le fichier de cache. setFuture, lui, cesse immédiatement de la surveiller : plus
// personne ne saurait qu'elle écrit encore, isGeneratingPyramids() retomberait à faux dès que la NOUVELLE tâche se
// termine, et « Libérer l'espace » supprimerait pendant une écriture — ou verrait réapparaître des fichiers juste
// après son ménage. Chaque tâche écartée garde donc son propre surveillant jusqu'à sa vraie fin, qui le détruit et
// rafraîchit l'interface (le bouton peut se rallumer).
void ProjectGrid::retireCurrentPyramidTask()
{
    if (!pyramidTaskStarted)
        return;
    const QFuture<PyramidGenerationResult> task = pyramidWatcher.future();
    if (task.isFinished())
        return;   // finie : elle ne peut plus rien écrire
    auto *retired = new QFutureWatcher<PyramidGenerationResult>(this);
    connect(retired, &QFutureWatcher<PyramidGenerationResult>::finished, this, [this, retired] {
        retiredPyramidWatchers.removeAll(retired);
        retired->deleteLater();
        emit pyramidGenerationChanged();
    });
    retired->setFuture(task);
    retiredPyramidWatchers.append(retired);
}

bool ProjectGrid::isGeneratingPyramids() const
{
    if (pyramidTaskStarted && !pyramidWatcher.future().isFinished())
        return true;
    // isFinished, et non isRunning : une tâche écartée avant même d'avoir démarré (le pool était occupé) n'est pas
    // « en cours », mais elle s'exécutera et écrira. Tant qu'elle n'est pas finie, le cache n'est pas au repos.
    for (const QFutureWatcher<PyramidGenerationResult> *retired : std::as_const(retiredPyramidWatchers)) {
        if (!retired->future().isFinished())
            return true;
    }
    return false;
}

void ProjectGrid::cancelBackgroundPyramidGeneration()
{
    // isFinished plutôt que isRunning : annule aussi une tâche encore en file dans le pool avant qu'elle ne décode.
    if (!pyramidTaskStarted || pyramidWatcher.future().isFinished() || pyramidWatcher.isCanceled())
        return;
    pyramidCancelRequested = true;
    pyramidWatcher.cancel();
}

void ProjectGrid::stopBackgroundPyramidGeneration()
{
    // pyramidCancelRequested reste faux : ce n'est pas le calcul qui prend le relais, rien à annoncer au journal.
    if (pyramidTaskStarted && !pyramidWatcher.isFinished()) {
        pyramidWatcher.cancel();
        waitForFutureIgnoringExceptions(pyramidWatcher);
    }
    waitForCancelledPyramidTasks();
}

void ProjectGrid::waitForCancelledPyramidTasks()
{
    // Leur signal finished arrive plus tard par la boucle d'événements et les retire de la liste ; isGeneratingPyramids
    // les voit déjà finies.
    for (QFutureWatcher<PyramidGenerationResult> *retired : std::as_const(retiredPyramidWatchers))
        waitForFutureIgnoringExceptions(*retired);
    // Annulée mais pas écartée : un projet sans pyramide à préparer laisse l'ancienne tâche dans pyramidWatcher.
    // Une préparation active (non annulée) continue.
    if (pyramidTaskStarted && pyramidWatcher.isCanceled())
        waitForFutureIgnoringExceptions(pyramidWatcher);
}

// Une pyramide prête (ou en échec) : la grille se redessine avec elle, ou l'erreur part dans le Journal.
void ProjectGrid::handlePyramidResult(int resultIndex)
{
    if (pyramidWatcher.isCanceled())
        return;

    const PyramidGenerationResult result =
        pyramidWatcher.resultAt(resultIndex);

    if (result.errorMessage.isEmpty()) {
        ++pyramidSuccesses;
        emit pyramidCacheUpdated();
    } else {
        ++pyramidFailures;
        emit logRequested(
            tr("Erreur vignette (%1) : %2")
                .arg(result.fileName, result.errorMessage),
            QStringLiteral("error"));
    }

    const int processedCount =
        pyramidReusedCount + pyramidSuccesses + pyramidFailures;
    const int totalCount = pyramidReusedCount + pyramidTotal;
    const QString progressMessage =
        tr("Préparation des TIFF pyramidaux : %1/%2")
        .arg(processedCount).arg(totalCount);

    reportPyramidProgress(progressMessage);
    if (processedCount < totalCount)
        emit statusRequested(progressMessage);
}

// Fin de la tâche. Annulée par une nouvelle grille : rien à dire, la tâche suivante prend le relais. Annulée au
// lancement du calcul : on le note, l'import du backend préparera les pyramides restantes.
void ProjectGrid::handlePyramidGenerationFinished()
{
    // Avant tout retour anticipé : la tâche est finie dans les deux cas, annulée comprise.
    emit pyramidGenerationChanged();
    const int processed = pyramidSuccesses + pyramidFailures;
    if (pyramidWatcher.isCanceled()) {
        if (pyramidCancelRequested) {
            emit logRequested(tr("Préparation des vignettes interrompue (%1/%2) : le calcul prépare les pyramides restantes.")
                                .arg(processed).arg(pyramidTotal),
                                QStringLiteral("warning"));
            return;
        }
        try {
            pyramidWatcher.future().waitForFinished();
        } catch (const std::exception &exception) {
            const QString msg = QString::fromUtf8(exception.what());
            const QString errorMessage = msg.isEmpty()
                ? tr("Erreur interne lors de la préparation des vignettes.")
                : msg;
            reportPyramidProgress(errorMessage);
            emit logRequested(tr("Préparation des vignettes interrompue : %1").arg(errorMessage),
                              QStringLiteral("error"));
        } catch (...) {
            const QString errorMessage = tr("Erreur inconnue lors de la préparation des vignettes.");
            reportPyramidProgress(errorMessage);
            emit logRequested(errorMessage, QStringLiteral("error"));
        }
        return;
    }
    const bool hasFailures = pyramidFailures > 0;
    const int readyCount = pyramidReusedCount + pyramidSuccesses;
    const QString finalMessage = !hasFailures
        ? tr("TIFF pyramidaux prêts : %1 tuile(s), dont %2 réutilisée(s).")
              .arg(readyCount).arg(pyramidReusedCount)
        : tr("Préparation terminée : %1 tuile(s) prête(s), %2 échec(s).")
              .arg(readyCount).arg(pyramidFailures);

    reportPyramidProgress(finalMessage);
    emit statusRequested(finalMessage);
    emit logRequested(finalMessage, hasFailures ? QStringLiteral("warning") : QStringLiteral("success"));
}
