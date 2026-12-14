// tests/frontend/test_project_cache.cpp
// Le cache d'un projet vu depuis l'interface : sa taille et son vidage (« Libérer l'espace »), et quand il est encore
// en train d'être écrit — y compris par une tâche annulée, qui finit toujours l'image commencée.
#include "frontendutils.h"
#include "projectgrid.h"

#include "core/io/pyramid_cache.h"
#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <QtCore/QCoreApplication>
#include <QtCore/QDeadlineTimer>
#include <QtCore/QEventLoop>
#include <QtCore/QFuture>
#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QSemaphore>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QThread>
#include <QtCore/QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace {

    namespace fs = std::filesystem;

    constexpr int TILE_SIZE = 64;
    constexpr double GREY_LEVEL = 128.0;

    struct TestDirectory {
        fs::path path;
        explicit TestDirectory(const std::string& suffix) {
            const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
            path = fs::temp_directory_path() / ("project-cache-test-" + suffix + "-" + std::to_string(stamp));
            fs::create_directories(path);
        }
        TestDirectory(const TestDirectory&) = delete;
        TestDirectory& operator=(const TestDirectory&) = delete;
        ~TestDirectory() {
            std::error_code error;
            fs::remove_all(path, error);
        }
    };

    QString toQString(const fs::path& path) { return QString::fromStdString(IONs::pathToUtf8(path)); }

    // Fichier quelconque de `size` octets, dossiers créés au besoin.
    fs::path writeFile(const fs::path& directory, const std::string& fileName, std::size_t size) {
        fs::create_directories(directory);
        const fs::path path = directory / fileName;
        std::ofstream(path, std::ios::binary) << std::string(size, 'x');
        return path;
    }

    fs::path writeTile(const fs::path& directory, const std::string& fileName) {
        const fs::path path = directory / fileName;
        const cv::Mat image(TILE_SIZE, TILE_SIZE, CV_8UC3, cv::Scalar::all(GREY_LEVEL));
        EXPECT_TRUE(IONs::writeImage(path, image));
        return path;
    }

    // Libère et joint toujours le bloqueur du pool avant de détruire le sémaphore, même sur échec d'un ASSERT_*.
    struct ScopedPoolBlocker {
        QThreadPool* pool = QThreadPool::globalInstance();
        int previousMaximum = 0;
        QSemaphore semaphore;
        QFuture<void> blocker;
        bool released = false;

        ScopedPoolBlocker() : previousMaximum(pool->maxThreadCount()) {
            pool->setMaxThreadCount(1);
            blocker = QtConcurrent::run([this] { semaphore.acquire(); });
        }
        ScopedPoolBlocker(const ScopedPoolBlocker&) = delete;
        ScopedPoolBlocker& operator=(const ScopedPoolBlocker&) = delete;

        void release() {
            if (released) return;
            released = true;
            semaphore.release();
            blocker.waitForFinished();
        }

        ~ScopedPoolBlocker() {
            release();
            pool->setMaxThreadCount(previousMaximum);
        }
    };

    struct ScopedProjectCache {
        fs::path previousCache;
        explicit ScopedProjectCache(const fs::path& cacheDirectory)
            : previousCache(FrontendUtils::projectCacheDirectory()) {
            FrontendUtils::setProjectCacheDirectory(cacheDirectory);
        }
        ScopedProjectCache(const ScopedProjectCache&) = delete;
        ScopedProjectCache& operator=(const ScopedProjectCache&) = delete;
        ~ScopedProjectCache() { FrontendUtils::setProjectCacheDirectory(previousCache); }
    };

}

// « Libérer l'espace » annonce la place du cache du projet, sous-dossiers compris : pyramides, mosaïque intermédiaire
// et checkpoints sont tous dans <travail>/.cache/<clé>.
TEST(ProjectCacheTest, SizeCountsEverySubfolderOfTheProjectCache) {
    const TestDirectory cache("taille");
    writeFile(cache.path / "pyramids", "a_pyramid.tif", 100);
    writeFile(cache.path / "mosaic", "mosaic_image.tif", 20);
    constexpr std::uintmax_t expected = 120;

    std::error_code errorCode;
    EXPECT_EQ(FrontendUtils::cacheDirectorySize(cache.path, errorCode), expected);
    EXPECT_FALSE(errorCode);
    EXPECT_EQ(FrontendUtils::cacheDirectorySize(cache.path / "absent", errorCode), 0U);
    EXPECT_FALSE(errorCode);   // un cache absent est vide, pas en erreur
}

// Vider le cache du projet emporte tout ce que le calcul a écrit (la reprise est perdue), mais laisse le dossier du
// cache lui-même, et ne touche pas au cache d'un autre projet.
TEST(ProjectCacheTest, ClearingRemovesEverythingTheRunWroteAndOnlyForThisProject) {
    const TestDirectory work("vidage");
    const fs::path project = work.path / "Projet_00000001";
    const fs::path other = work.path / "Autre_00000002";
    const fs::path photos = work.path / "photos";
    fs::create_directories(photos);
    const fs::path photo = writeTile(photos, "tuile.tif");
    IONs::PyramidCacheEntry entry;
    std::string errorMessage;
    ASSERT_TRUE(IONs::preparePyramidCache(photo, IONs::pyramidCacheDirectory(project), entry, errorMessage))
        << errorMessage;
    ASSERT_TRUE(IONs::preparePyramidCache(photo, IONs::pyramidCacheDirectory(other), entry, errorMessage))
        << errorMessage;
    writeFile(project / "mosaic", "mosaic_image.tif", 10);
    writeFile(project / "checkpoints", "import.json", 10);
    writeFile(project, "mosaic.tif", 10);
    // Un temporaire abandonné dans pyramids/ : removeAllPyramids ne le reconnaît pas, le vidage doit l'emporter.
    writeFile(IONs::pyramidCacheDirectory(project), "tuile_pyramid.tif.123.0.tmp", 10);

    bool failed = true;
    EXPECT_GT(FrontendUtils::clearProjectCache(project, &failed), 0U);

    EXPECT_FALSE(failed);
    EXPECT_TRUE(fs::is_directory(project));
    EXPECT_TRUE(fs::is_empty(project));
    EXPECT_TRUE(fs::exists(photo));                                          // la photo n'est jamais touchée
    EXPECT_FALSE(fs::is_empty(IONs::pyramidCacheDirectory(other)));          // ni le cache d'un autre projet
}

// Changer de grille annule la préparation en cours, mais `cancel()` ne fait que la demander : la tâche annulée finit
// l'image qu'elle avait commencée et en publie le fichier de cache. Comme `setFuture` cesse aussitôt de la
// surveiller, plus rien ne disait qu'elle écrivait encore : « Libérer l'espace » s'autorisait alors à supprimer
// pendant une écriture, ou voyait des fichiers réapparaître juste après son ménage. Chaque tâche écartée doit donc
// rester surveillée jusqu'à sa vraie fin — c'est cette fin, annoncée par personne auparavant, que le test compte.
TEST(ProjectCacheTest, ACanceledPyramidTaskIsWatchedUntilItReallyEnds) {
    // Le pool est réduit à un fil et occupé par une attente : les deux tâches de pyramides restent en file, donc la
    // première est à coup sûr inachevée au moment où la seconde la remplace. C'est le cas que le correctif visait,
    // et il est ici obtenu sans dépendre d'une durée.
    QThreadPool* pool = QThreadPool::globalInstance();
    const int previousMaximum = pool->maxThreadCount();
    pool->setMaxThreadCount(1);
    QSemaphore release;
    QFuture<void> blocker = QtConcurrent::run([&release] { release.acquire(); });

    const TestDirectory first("premier");
    const TestDirectory second("second");
    const fs::path firstTile = writeTile(first.path, "tuile_1_1.tif");
    writeTile(second.path, "tuile_1_2.tif");

    ProjectGrid grid;
    int generationChanges = 0;
    QObject::connect(&grid, &ProjectGrid::pyramidGenerationChanged, &grid,
                     [&generationChanges] { ++generationChanges; });

    grid.createNewProject(toQString(first.path), {toQString(firstTile)});
    ASSERT_EQ(generationChanges, 1);
    ASSERT_TRUE(grid.isGeneratingPyramids());

    grid.importTiles(toQString(second.path));   // annule la première tâche et en lance une autre
    ASSERT_EQ(generationChanges, 2);
    EXPECT_TRUE(grid.isGeneratingPyramids());

    release.release();   // le pool se vide : la tâche écartée d'abord, puis la nouvelle
    blocker.waitForFinished();
    // Attente bornée : processEvents rend la main tout de suite quand la file est vide, donc il faut laisser le
    // temps aux deux tâches de s'exécuter dans le pool. La boucle s'arrête dès que les quatre changements sont
    // arrivés — ce n'est donc pas une durée qui décide du résultat, seulement de la patience du test.
    constexpr int WAIT_MILLISECONDS = 10000;
    QDeadlineTimer deadline(WAIT_MILLISECONDS);
    while (generationChanges < 4 && !deadline.hasExpired()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        QThread::msleep(1);
    }

    EXPECT_FALSE(grid.isGeneratingPyramids());
    // Quatre : deux départs, puis la fin de la tâche écartée ET celle de la nouvelle. Sans surveillant pour la
    // tâche écartée, sa fin n'est annoncée par personne, et le compte s'arrête à trois.
    EXPECT_EQ(generationChanges, 4);

    pool->setMaxThreadCount(previousMaximum);
}

// Annuler une tâche encore en file dans le pool l'empêche de décoder la moindre image et reste idempotent.
TEST(ProjectCacheTest, CancelBackgroundPyramidGenerationStopsQueuedTaskBeforeDecoding) {
    const TestDirectory work("cancel_queued");
    const fs::path photos = work.path / "photos";
    const fs::path cache = work.path / "cache";
    fs::create_directories(photos);
    fs::create_directories(cache);
    const fs::path tile = writeTile(photos, "tuile_1_1.tif");

    const ScopedProjectCache cacheScope(cache);
    ScopedPoolBlocker poolBlocker;

    ProjectGrid grid;
    int generationChanges = 0;
    QStringList warningLogs;
    QObject::connect(&grid, &ProjectGrid::pyramidGenerationChanged, &grid,
                     [&generationChanges] { ++generationChanges; });
    QObject::connect(&grid, &ProjectGrid::logRequested, &grid,
                     [&warningLogs](const QString& message, const QString& level) {
                         if (level == QStringLiteral("warning")) warningLogs.append(message);
                     });

    grid.createNewProject(toQString(photos), {toQString(tile)});
    ASSERT_EQ(generationChanges, 1);
    ASSERT_TRUE(grid.isGeneratingPyramids());

    grid.cancelBackgroundPyramidGeneration();
    grid.cancelBackgroundPyramidGeneration();   // idempotent (ex. runScheduled puis runStarted)

    poolBlocker.release();
    constexpr int WAIT_MILLISECONDS = 10000;
    QDeadlineTimer deadline(WAIT_MILLISECONDS);
    while (generationChanges < 2 && !deadline.hasExpired()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        QThread::msleep(1);
    }

    EXPECT_FALSE(grid.isGeneratingPyramids());
    EXPECT_FALSE(fs::exists(IONs::pyramidCachePath(IONs::pyramidCacheDirectory(cache), tile)));
    ASSERT_EQ(warningLogs.size(), 1);
    EXPECT_TRUE(warningLogs.first().startsWith(QStringLiteral("Préparation des vignettes interrompue (0/1)")));
}

// À l'ouverture d'un projet avec une grille sauvegardée, lancer startBackgroundPyramidGeneration() après setState()
// prépare les pyramides manquantes et émet les progrès de 0 % à 100 %.
TEST(ProjectCacheTest, SavedGridStateTriggersVisiblePyramidProgress) {
    const TestDirectory work("saved_grid_progress");
    const fs::path photos = work.path / "photos";
    const fs::path cache = work.path / "cache";
    fs::create_directories(photos);
    fs::create_directories(cache);
    const fs::path tileA = writeTile(photos, "a.tif");
    const fs::path tileB = writeTile(photos, "b.tif");

    const fs::path previousCache = FrontendUtils::projectCacheDirectory();
    FrontendUtils::setProjectCacheDirectory(cache);

    ProjectGrid grid;
    ProjectGrid::State state;
    state.tileDirectory = toQString(photos);
    state.tilePaths = {toQString(tileA), toQString(tileB)};
    state.gridRows = 1;
    state.gridColumns = 2;
    state.gridTiles = {{toQString(tileA), false}, {toQString(tileB), false}};

    QStringList messages;
    QList<int> percentages;
    int generationChanges = 0;
    int gridUpdatedCount = 0;
    int cacheUpdatedCount = 0;
    QObject::connect(&grid, &ProjectGrid::pyramidGenerationChanged, &grid,
                     [&generationChanges] { ++generationChanges; });
    QObject::connect(&grid, &ProjectGrid::gridUpdated, &grid,
                     [&gridUpdatedCount] { ++gridUpdatedCount; });
    QObject::connect(&grid, &ProjectGrid::pyramidCacheUpdated, &grid,
                     [&cacheUpdatedCount] { ++cacheUpdatedCount; });
    QObject::connect(&grid, &ProjectGrid::pyramidProgressChanged, &grid,
                     [&messages, &percentages](const QString& message, int percentage) {
                         messages.append(message);
                         percentages.append(percentage);
                     });

    grid.setState(state);
    // setState() émet gridUpdated() pendant switchingProject = true ; on vérifie ensuite
    // que la préparation asynchrone du cache n'émet que pyramidCacheUpdated().
    gridUpdatedCount = 0;
    grid.startBackgroundPyramidGeneration();

    constexpr int WAIT_MILLISECONDS = 10000;
    QDeadlineTimer deadline(WAIT_MILLISECONDS);
    while (generationChanges < 2 && !deadline.hasExpired()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        QThread::msleep(1);
    }

    FrontendUtils::setProjectCacheDirectory(previousCache);

    EXPECT_FALSE(grid.isGeneratingPyramids());
    EXPECT_EQ(gridUpdatedCount, 0);
    EXPECT_EQ(cacheUpdatedCount, 2);
    ASSERT_GE(messages.size(), 3);
    EXPECT_EQ(messages.first(), QStringLiteral("Préparation des TIFF pyramidaux : 0/2"));
    EXPECT_EQ(percentages.first(), 0);
    EXPECT_TRUE(messages.last().startsWith(QStringLiteral("TIFF pyramidaux prêts : 2 tuile(s)")));
    EXPECT_EQ(percentages.last(), 100);
}

// Les entrées dupliquées ou situées hors des bornes (gridRows * gridColumns) d'une grille sauvegardée ne sont
// pas préparées ni décodées inutilement à l'ouverture.
TEST(ProjectCacheTest, SavedGridIgnoresDuplicatesAndOutOfGridTiles) {
    const TestDirectory work("saved_grid_bounds");
    const fs::path photos = work.path / "photos";
    const fs::path cache = work.path / "cache";
    fs::create_directories(photos);
    fs::create_directories(cache);
    const fs::path tileA = writeTile(photos, "a.tif");
    const fs::path tileOutOfGrid = writeTile(photos, "extra.tif");

    const fs::path previousCache = FrontendUtils::projectCacheDirectory();
    FrontendUtils::setProjectCacheDirectory(cache);

    ProjectGrid grid;
    ProjectGrid::State state;
    state.tileDirectory = toQString(photos);
    state.tilePaths = {toQString(tileA), toQString(tileOutOfGrid)};
    state.gridRows = 1;
    state.gridColumns = 2;
    // Deux fois tileA dans la grille 1x2, plus une 3e entrée hors grille.
    state.gridTiles = {{toQString(tileA), false}, {toQString(tileA), false}, {toQString(tileOutOfGrid), false}};

    QStringList messages;
    int generationChanges = 0;
    QObject::connect(&grid, &ProjectGrid::pyramidGenerationChanged, &grid,
                     [&generationChanges] { ++generationChanges; });
    QObject::connect(&grid, &ProjectGrid::pyramidProgressChanged, &grid,
                     [&messages](const QString& message, int /*percentage*/) { messages.append(message); });

    grid.setState(state);
    grid.startBackgroundPyramidGeneration();

    constexpr int WAIT_MILLISECONDS = 10000;
    QDeadlineTimer deadline(WAIT_MILLISECONDS);
    while (generationChanges < 2 && !deadline.hasExpired()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        QThread::msleep(1);
    }

    FrontendUtils::setProjectCacheDirectory(previousCache);

    EXPECT_FALSE(grid.isGeneratingPyramids());
    ASSERT_FALSE(messages.isEmpty());
    EXPECT_EQ(messages.first(), QStringLiteral("Préparation des TIFF pyramidaux : 0/1"));
    EXPECT_TRUE(messages.last().startsWith(QStringLiteral("TIFF pyramidaux prêts : 1 tuile(s)")));
    const fs::path pyramidDir = IONs::pyramidCacheDirectory(cache);
    EXPECT_TRUE(fs::exists(IONs::pyramidCachePath(pyramidDir, tileA)));
    EXPECT_FALSE(fs::exists(IONs::pyramidCachePath(pyramidDir, tileOutOfGrid)));
}

// Changer les méthodes ou les corrections manuelles ne modifie pas la grille : les paires affichées doivent rester en place.
TEST(ProjectGridTest, SetPipelineChoicesDoesNotEmitGridChanged) {
    ProjectGrid grid;
    int updatedCount = 0;
    int changedCount = 0;
    QObject::connect(&grid, &ProjectGrid::gridUpdated, &grid, [&updatedCount] { ++updatedCount; });
    QObject::connect(&grid, &ProjectGrid::gridChanged, &grid, [&changedCount] { ++changedCount; });

    FrontendNs::PipelineChoices choices = grid.state().pipelineChoices;
    choices.manualCorrections.push_back({0, 1, {{10.0, 20.0}}, {{1.0, 2.0}}});
    grid.setPipelineChoices(choices);

    EXPECT_EQ(updatedCount, 1);
    EXPECT_EQ(changedCount, 0);
    ASSERT_EQ(grid.state().pipelineChoices.manualCorrections.size(), 1U);
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);   // NOLINT(misc-include-cleaner) : QtConcurrent et les signaux en ont besoin
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
