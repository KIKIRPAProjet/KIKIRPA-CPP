#include "frontendutils.h"
#include "mainwindow.h"
#include "pipeline_runner.h"
#include "projectgrid.h"

#include "core/io/pyramid_cache.h"
#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/mat.hpp>

#include <QApplication>
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QFuture>
#include <QMetaObject>
#include <QProgressBar>
#include <QSemaphore>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QWidget>
#include <QtConcurrent/QtConcurrentRun>

#include <chrono>
#include <filesystem>
#include <system_error>

TEST(MainWindowResumeTest, SavedResumeWaitsForGridValidation)
{
    MainWindow window;
    auto *runner = window.findChild<PipelineRunnerClass *>();
    ASSERT_NE(runner, nullptr);

    bool runStarted = false;
    QObject::connect(runner, &PipelineRunnerClass::runStarted, &window,
                     [&runStarted]() { runStarted = true; });

    ASSERT_TRUE(QMetaObject::invokeMethod(
        &window, "resumeLoadedProject", Qt::DirectConnection,
        Q_ARG(QString, QStringLiteral("{\"pipeline\":{\"steps\":[]}}")), Q_ARG(bool, false)));

    EXPECT_FALSE(runStarted);
    EXPECT_FALSE(runner->isRunning());
}

TEST(MainWindowResumeTest, ValidatedCheckpointStartsWithSavedScript)
{
    MainWindow window;
    auto *runner = window.findChild<PipelineRunnerClass *>();
    ASSERT_NE(runner, nullptr);
    // Ce test vérifie la transmission du script. Le step inconnu arrête le worker avant tout accès au cache.
    const QString script = QStringLiteral("{\"pipeline\":{\"steps\":[{\"name\":\"unknown-test-step\"}]}}");
    QEventLoop completion;
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &completion, &QEventLoop::quit);

    ASSERT_TRUE(QMetaObject::invokeMethod(
        &window, "resumeLoadedProject", Qt::DirectConnection,
        Q_ARG(QString, script), Q_ARG(bool, true)));

    EXPECT_TRUE(runner->isRunning());
    EXPECT_EQ(runner->getScriptJson(), script);
    QTimer::singleShot(5000, &completion, &QEventLoop::quit);
    // Le step inconnu fait échouer le calcul, ce qui ouvre l'alerte modale (#306) : on la ferme pour ne pas bloquer.
    QTimer closeAlert;
    QObject::connect(&closeAlert, &QTimer::timeout, [] {
        if (QWidget *modal = QApplication::activeModalWidget())
            modal->close();
    });
    closeAlert.start(50);
    completion.exec();
    EXPECT_FALSE(runner->isRunning());
}

// Le chargement des résultats enregistrés émet sa progression sans calcul en cours : la barre commune garde celle
// de la préparation des pyramides, dont le libellé est affiché à côté.
TEST(MainWindowResumeTest, SavedResultsProgressDoesNotOverwritePyramidProgress)
{
    MainWindow window;
    auto *runner = window.findChild<PipelineRunnerClass *>();
    auto *progressBar = window.findChild<QProgressBar *>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(progressBar, nullptr);
    ASSERT_FALSE(runner->isRunning());

    constexpr int PYRAMIDS_READY = 100;
    progressBar->setValue(PYRAMIDS_READY);
    emit runner->progressAdvanced(0);

    EXPECT_EQ(progressBar->value(), PYRAMIDS_READY);
}

namespace {

struct ScopedTestDirectory {
    std::filesystem::path path;
    explicit ScopedTestDirectory(const std::string &prefix) {
        const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() / (prefix + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ScopedTestDirectory(const ScopedTestDirectory &) = delete;
    ScopedTestDirectory &operator=(const ScopedTestDirectory &) = delete;
    ~ScopedTestDirectory() {
        std::error_code removeError;
        std::filesystem::remove_all(path, removeError);
    }
};

struct ScopedProjectCache {
    std::filesystem::path previousCache;
    explicit ScopedProjectCache(const std::filesystem::path &cacheDirectory)
        : previousCache(FrontendUtils::projectCacheDirectory()) {
        FrontendUtils::setProjectCacheDirectory(cacheDirectory);
    }
    ScopedProjectCache(const ScopedProjectCache &) = delete;
    ScopedProjectCache &operator=(const ScopedProjectCache &) = delete;
    ~ScopedProjectCache() { FrontendUtils::setProjectCacheDirectory(previousCache); }
};

struct ScopedPoolBlocker {
    QThreadPool *pool = QThreadPool::globalInstance();
    int previousMaximum = 0;
    QSemaphore semaphore;
    QFuture<void> blocker;
    bool released = false;

    ScopedPoolBlocker() : previousMaximum(pool->maxThreadCount()) {
        pool->setMaxThreadCount(1);
        blocker = QtConcurrent::run([this] { semaphore.acquire(); });
    }
    ScopedPoolBlocker(const ScopedPoolBlocker &) = delete;
    ScopedPoolBlocker &operator=(const ScopedPoolBlocker &) = delete;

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

}

// L'ordonnancement d'un calcul (runScheduled, synchrone avant le démarrage du thread worker) annule aussitôt la
// préparation de pyramides en tâche de fond, sans attendre le signal en file runStarted.
TEST(MainWindowResumeTest, RunScheduledCancelsQueuedBackgroundPyramidGeneration)
{
    namespace fs = std::filesystem;
    const ScopedTestDirectory work("mainwindow-pyramid-cancel-");
    const fs::path photos = work.path / "photos";
    const fs::path cache = work.path / "cache";
    fs::create_directories(photos);
    fs::create_directories(cache);
    const fs::path tile = photos / "tuile.tif";
    ASSERT_TRUE(IONs::writeImage(tile, cv::Mat(32, 32, CV_8UC3, cv::Scalar::all(128.0))));

    const ScopedProjectCache cacheScope(cache);
    ScopedPoolBlocker poolBlocker;

    MainWindow window;
    auto *runner = window.findChild<PipelineRunnerClass *>();
    auto *grid = window.findChild<ProjectGrid *>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(grid, nullptr);

    int generationChanges = 0;
    QObject::connect(grid, &ProjectGrid::pyramidGenerationChanged, &window,
                     [&generationChanges] { ++generationChanges; });

    grid->createNewProject(QString::fromStdString(IONs::pathToUtf8(photos)),
                           {QString::fromStdString(IONs::pathToUtf8(tile))});
    ASSERT_EQ(generationChanges, 1);
    ASSERT_TRUE(grid->isGeneratingPyramids());

    emit runner->runScheduled();

    poolBlocker.release();
    QDeadlineTimer deadline(10000);
    while (generationChanges < 2 && !deadline.hasExpired()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        QThread::msleep(1);
    }

    EXPECT_FALSE(grid->isGeneratingPyramids());
    EXPECT_FALSE(fs::exists(IONs::pyramidCachePath(IONs::pyramidCacheDirectory(cache), tile)));
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
