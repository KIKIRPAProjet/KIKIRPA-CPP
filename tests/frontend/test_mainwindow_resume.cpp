#include "artworkcanvas.h"
#include "frontendutils.h"
#include "mainwindow.h"
#include "pipeline_runner.h"
#include "project_setup_model.h"
#include "projectgrid.h"
#include "workspace_ui.h"

#include "core/io/pyramid_cache.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>   // NOLINT(misc-include-cleaner)
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>

#include <QAction>
#include <QApplication>
#include <QByteArray>
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QFuture>
#include <QImage>
#include <QMetaObject>
#include <QProgressBar>
#include <QPromise>
#include <QPushButton>
#include <QSemaphore>
#include <QStackedWidget>
#include <QStringList>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QUndoStack>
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

class MainWindowPyramidWaitTest : public ::testing::Test {
protected:
    static void watchDecoding(ProjectGrid& grid, const QFuture<PyramidGenerationResult>& future, bool retired) {
        grid.pyramidWatcher.setFuture(future);
        grid.pyramidTaskStarted = true;
        if (retired) {
            grid.pyramidWatcher.cancel();
            grid.retireCurrentPyramidTask();
            grid.pyramidWatcher.setFuture(QFuture<PyramidGenerationResult>{});
            grid.pyramidTaskStarted = false;
        }
    }

    static void setPreviousResults(MainWindow& window, const QString& script) {
        window.resultsConfiguration.script = script.toStdString();
        window.validResultStepCount = 2;
    }

    static void expectPreviousResults(const MainWindow& window, const QString& script) {
        EXPECT_EQ(window.resultsConfiguration.script, script.toStdString());
        EXPECT_EQ(window.validResultStepCount, 2);
    }

    static void expectInvalidatedResults(const MainWindow& window) {
        EXPECT_TRUE(window.pipelineResultsStale);
        EXPECT_TRUE(window.resultsConfiguration.script.is_null());
    }

    static QAction* prepareUndo(MainWindow& window) {
        window.workspaceUI->pages()->setCurrentWidget(window.workspaceUI->workspace());
        window.m_projectUndoStack->push(new QUndoCommand);
        return window.m_undoAction;
    }

    static void setExportInProgress(MainWindow& window, bool inProgress) {
        window.setExportInProgress(inProgress);
    }

    static QString restoreAndReadReport(MainWindow& window, PipelineRunnerClass& runner,
                                        const QString& report, bool success) {
        window.m_assemblyReportJson = report;
        window.mosaicFilePath = QStringLiteral("mosaic.tif");
        auto* canvas = qobject_cast<ArtworkCanvas*>(window.workspaceUI->canvas());
        canvas->setMosaicPreview(QImage(1, 1, QImage::Format_RGB32));
        Q_EMIT runner.savedResultsLoaded(success, success, {}, 0);
        EXPECT_EQ(window.hasFinalMosaic, success);
        return window.m_assemblyReportJson;
    }

    static bool resumeSavedPipeline(MainWindow& window) {
        // La première étape à exécuter est après l'import. Un step inconnu évite tout IO pendant le test.
        const QString script = QStringLiteral(
            R"({"pipeline":{"steps":[{"name":"unknown-test-step"}]},"run":{"completedSteps":["import"],"startFromStep":"unknown-test-step"}})");
        return QMetaObject::invokeMethod(&window, "resumeLoadedProject", Qt::DirectConnection,
                                        Q_ARG(QString, script), Q_ARG(bool, true));
    }
};

namespace {

constexpr int ASYNC_TEST_TIMEOUT_MS = 5000;

struct ScopedPyramidDecode {
    QSemaphore entered;
    QSemaphore release;
    QFuture<PyramidGenerationResult> future = QtConcurrent::run([this](QPromise<PyramidGenerationResult>&) {
        entered.release();
        // Une régression synchrone ne doit pas bloquer indéfiniment la suite de tests.
        (void)release.tryAcquire(1, ASYNC_TEST_TIMEOUT_MS);
    });

    ~ScopedPyramidDecode() {
        release.release();
        future.waitForFinished();
    }
};

}

TEST_F(MainWindowPyramidWaitTest, ResumesOnlyAfterRetiredPyramidDecodeAndExportFinish) {
    MainWindow window;
    auto* runner = window.findChild<PipelineRunnerClass*>();
    auto* grid = window.findChild<ProjectGrid*>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(grid, nullptr);

    ScopedPyramidDecode decode;
    ASSERT_TRUE(decode.entered.tryAcquire(1, ASYNC_TEST_TIMEOUT_MS));
    watchDecoding(*grid, decode.future, true);
    ASSERT_TRUE(grid->isGeneratingPyramids());

    QEventLoop completion;
    bool finished = false;
    bool responsive = false;
    bool dispatched = false;
    QObject::connect(runner, &PipelineRunnerClass::runDispatched, &completion, [&] {
        dispatched = true;
        expectInvalidatedResults(window);
    });
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &completion, [&] {
        finished = true;
        EXPECT_TRUE(decode.future.isFinished());
        completion.quit();
    });
    QTimer::singleShot(0, &completion, [&] {
        responsive = true;
        EXPECT_TRUE(runner->isBusy());
        EXPECT_FALSE(finished);
        auto* thread = runner->findChild<QThread*>();
        EXPECT_NE(thread, nullptr);
        if (thread) EXPECT_FALSE(thread->isRunning());
        EXPECT_FALSE(decode.future.isFinished());
        Q_EMIT grid->gridChanged();
        decode.release.release();
    });

    ASSERT_TRUE(resumeSavedPipeline(window));
    EXPECT_FALSE(finished);
    setExportInProgress(window, true);
    QObject::connect(grid, &ProjectGrid::pyramidGenerationChanged, &completion, [&] {
        if (grid->isGeneratingPyramids()) return;
        EXPECT_FALSE(dispatched);
        EXPECT_TRUE(runner->isWaitingForPyramids());
        setExportInProgress(window, false);
        EXPECT_TRUE(dispatched);
    });
    QTimer::singleShot(ASYNC_TEST_TIMEOUT_MS, &completion, &QEventLoop::quit);
    QTimer closeAlert;
    QObject::connect(&closeAlert, &QTimer::timeout, [] {
        if (QWidget* modal = QApplication::activeModalWidget()) modal->close();
    });
    closeAlert.start(50);
    completion.exec();
    EXPECT_TRUE(responsive);
    EXPECT_TRUE(finished);
    EXPECT_FALSE(runner->isBusy());
}

TEST_F(MainWindowPyramidWaitTest, SavedResultLoadPreservesUnverifiedHistory)
{
    MainWindow window;
    auto* runner = window.findChild<PipelineRunnerClass*>();
    ASSERT_NE(runner, nullptr);

    const QString knownReport = QStringLiteral(R"({"schemaVersion":1,"tiles":[]})");
    EXPECT_EQ(restoreAndReadReport(window, *runner, knownReport, false), knownReport);

    const QString futureReport = QStringLiteral(R"({"schemaVersion":999,"futureData":{}})");
    EXPECT_EQ(restoreAndReadReport(window, *runner, futureReport, true), futureReport);
}

TEST_F(MainWindowPyramidWaitTest, CancellingWhileWaitingPreventsTheResume) {
    MainWindow window;
    auto* runner = window.findChild<PipelineRunnerClass*>();
    auto* grid = window.findChild<ProjectGrid*>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(grid, nullptr);

    ScopedPyramidDecode decode;
    ASSERT_TRUE(decode.entered.tryAcquire(1, ASYNC_TEST_TIMEOUT_MS));
    watchDecoding(*grid, decode.future, false);
    bool finished = false;
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &window, [&finished] { finished = true; });
    const QString previousScript = QStringLiteral("previous results");
    setPreviousResults(window, previousScript);
    auto* undo = prepareUndo(window);
    ASSERT_TRUE(undo->isEnabled());
    auto* stop = window.findChild<QPushButton*>(QStringLiteral("stopPipelineButton"));
    auto* run = window.findChild<QPushButton*>(QStringLiteral("runPipelineButton"));
    ASSERT_NE(stop, nullptr);
    ASSERT_NE(run, nullptr);
    ASSERT_TRUE(resumeSavedPipeline(window));
    ASSERT_TRUE(runner->isBusy());
    EXPECT_FALSE(stop->isHidden());
    EXPECT_FALSE(undo->isEnabled());
    EXPECT_EQ(run->text(), QStringLiteral("En attente…"));
    expectPreviousResults(window, previousScript);
    stop->click();
    EXPECT_TRUE(stop->isHidden());
    EXPECT_TRUE(undo->isEnabled());
    expectPreviousResults(window, previousScript);
    EXPECT_FALSE(runner->isBusy());
    decode.release.release();
    decode.future.waitForFinished();
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    EXPECT_FALSE(finished);
    EXPECT_FALSE(runner->isBusy());
}

namespace {

struct ResumeAllowMissingFixture {
    static constexpr int TILE_SIDE = 32;
    static constexpr int COLOR_R = 40;
    static constexpr int COLOR_G = 80;
    static constexpr int COLOR_B = 120;
    static constexpr double DEFAULT_TEST_OVERLAP = 0.2;
    static constexpr int MODAL_POLL_MS = 20;

    ScopedTestDirectory directory{"kikirpa-resume-allow-missing-"};
    std::filesystem::path workDir = directory.path / "work";
    std::filesystem::path tilesDir = directory.path / "tiles";
    QByteArray previousWorkDir = qgetenv("KIKIRPA_WORK_DIRECTORY");
    QString savedScript;

    ResumeAllowMissingFixture() {
        qputenv("KIKIRPA_WORK_DIRECTORY", QByteArray::fromStdString(IONs::pathToUtf8(workDir)));
        std::filesystem::create_directories(tilesDir);
    }

    ~ResumeAllowMissingFixture() {
        if (previousWorkDir.isNull())
            qunsetenv("KIKIRPA_WORK_DIRECTORY");
        else
            qputenv("KIKIRPA_WORK_DIRECTORY", previousWorkDir);
    }

    void configureWindow(MainWindow& window) {
        const cv::Mat sample(TILE_SIDE, TILE_SIDE, CV_8UC3, cv::Scalar(COLOR_R, COLOR_G, COLOR_B));
        const std::filesystem::path path0 = tilesDir / "img_C00_R00.tif";
        const std::filesystem::path path1 = tilesDir / "img_C01_R00.tif";
        EXPECT_TRUE(IONs::writeImage(path0, sample));
        EXPECT_TRUE(IONs::writeImage(path1, sample));

        auto* grid = window.findChild<ProjectGrid*>();
        ASSERT_NE(grid, nullptr);
        ProjectGrid::State state = grid->state();
        state.tileDirectory = QString::fromStdString(IONs::pathToUtf8(tilesDir));
        const QString qPath0 = QString::fromStdString(IONs::pathToUtf8(path0));
        const QString qPath1 = QString::fromStdString(IONs::pathToUtf8(path1));
        state.tilePaths = {qPath0, qPath1};
        state.gridRows = 1;
        state.gridColumns = 2;
        state.gridTiles = {{qPath0, false}, {qPath1, false}};
        state.gridValidated = false;
        state.pipelineChoices.estimateOverlap = true;
        state.pipelineChoices.matchingStep = "sift";
        grid->setState(state);

        FrontendNs::ProjectSetup savedSetup;
        savedSetup.projectName = "Polyptik";
        savedSetup.inputDirectory = tilesDir;
        savedSetup.cacheDirectory = IONs::defaultCacheDirectory();
        savedSetup.gridRows = 1;
        savedSetup.gridColumns = 2;
        savedSetup.overlap = DEFAULT_TEST_OVERLAP;
        savedSetup.verticalOverlap = DEFAULT_TEST_OVERLAP;
        savedSetup.pipelineChoices = state.pipelineChoices;
        savedSetup.allowMissingOverlaps = true;
        savedSetup.tiles = {{path0, 0, 0}, {path1, 0, 1}};
        FrontendNs::ProjectSetupModelClass setupModel;
        setupModel.setSetup(savedSetup);
        savedScript = QString::fromStdString(setupModel.createBackendScript().dump());
    }
};

}   // namespace

TEST(MainWindowResumeTest, PendingResumeAfterContinueWithNominalOverlapSurvivesGridValidation)
{
    constexpr int MODIFIED_OVERLAP_PERCENT = 30;
    ResumeAllowMissingFixture fixture;
    MainWindow window;
    fixture.configureWindow(window);
    auto* runner = window.findChild<PipelineRunnerClass*>();
    auto* grid = window.findChild<ProjectGrid*>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(grid, nullptr);

    QTimer closeModals;
    QObject::connect(&closeModals, &QTimer::timeout, [] {
        if (QWidget* modal = QApplication::activeModalWidget()) modal->close();
    });
    closeModals.start(ResumeAllowMissingFixture::MODAL_POLL_MS);

    bool dispatched = false;
    QObject::connect(runner, &PipelineRunnerClass::runDispatched, &window, [&dispatched]() { dispatched = true; });
    QEventLoop completion;
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &completion, &QEventLoop::quit);

    ASSERT_TRUE(QMetaObject::invokeMethod(
        &window, "resumeLoadedProject", Qt::DirectConnection,
        Q_ARG(QString, fixture.savedScript), Q_ARG(bool, false)));
    ASSERT_FALSE(dispatched);
    grid->validateGrid();
    if (runner->isBusy()) {
        QTimer::singleShot(ASYNC_TEST_TIMEOUT_MS, &completion, &QEventLoop::quit);
        completion.exec();
    }
    EXPECT_TRUE(dispatched);
    EXPECT_EQ(runner->getScriptJson(), fixture.savedScript);

    dispatched = false;
    ProjectGrid::State modified = grid->state();
    modified.horizontalOverlap = MODIFIED_OVERLAP_PERCENT;
    modified.gridValidated = false;
    grid->setState(modified);

    ASSERT_TRUE(QMetaObject::invokeMethod(
        &window, "resumeLoadedProject", Qt::DirectConnection,
        Q_ARG(QString, fixture.savedScript), Q_ARG(bool, false)));
    grid->validateGrid();
    EXPECT_FALSE(dispatched);
    EXPECT_FALSE(runner->isBusy());
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
