#include "mainwindow.h"
#include "pipeline_runner.h"
#include "projectgrid.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QEventLoop>
#include <QFile>
#include <QMetaObject>
#include <QProgressBar>
#include <QTemporaryDir>
#include <QTimer>
#include <QWidget>

class MainWindowPipelineViewCacheTestFixture
{
public:
    static QString configurationKey(const MainWindow &window)
    {
        return window.currentPipelineConfigurationKey();
    }

    static void seedCachedView(MainWindow &window, const QString &key, const QString &mosaicPath,
                               const QImage &image)
    {
        auto *canvas = static_cast<ArtworkCanvas *>(window.workspaceUI->canvas());
        canvas->setMosaicPreview(image);

        MainWindow::PipelineViewSnapshot snapshot;
        snapshot.originalMosaicPreview = image;
        snapshot.cropState = canvas->mosaicCropState();
        snapshot.mosaicFilePath = mosaicPath;
        snapshot.exportVisible = true;
        window.m_pipelineViewCache.insert(key, new MainWindow::PipelineViewSnapshot(snapshot),
                                          static_cast<int>(image.sizeInBytes()));
    }

    static bool hasCurrentMosaic(const MainWindow &window)
    {
        return window.hasFinalMosaic;
    }

    static bool resultsAreStale(const MainWindow &window)
    {
        return window.pipelineResultsStale;
    }
};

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

TEST(MainWindowPipelineViewCacheTest, RestoresResultsWhenReturningToACompletedConfiguration)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString tilePath = directory.filePath(QStringLiteral("tile.tif"));
    QFile tile(tilePath);
    ASSERT_TRUE(tile.open(QIODevice::WriteOnly));
    tile.close();

    const QString mosaicPath = directory.filePath(QStringLiteral("mosaic.tif"));
    QFile mosaic(mosaicPath);
    ASSERT_TRUE(mosaic.open(QIODevice::WriteOnly));
    mosaic.close();

    MainWindow window;
    auto *grid = window.findChild<ProjectGrid *>();
    ASSERT_NE(grid, nullptr);
    ProjectGrid::State state;
    state.tileDirectory = directory.path();
    state.tilePaths = {tilePath};
    state.gridRows = 1;
    state.gridColumns = 1;
    state.gridTiles = {{tilePath, false}};
    grid->setState(state);

    const QString originalConfiguration = MainWindowPipelineViewCacheTestFixture::configurationKey(window);
    QImage expectedImage(8, 8, QImage::Format_RGB32);
    expectedImage.fill(Qt::red);
    MainWindowPipelineViewCacheTestFixture::seedCachedView(
        window, originalConfiguration, mosaicPath, expectedImage);

    FrontendNs::PipelineChoices changedChoices = state.pipelineChoices;
    changedChoices.estimateOverlap = !changedChoices.estimateOverlap;
    grid->setPipelineChoices(changedChoices);
    EXPECT_TRUE(MainWindowPipelineViewCacheTestFixture::resultsAreStale(window));

    grid->setPipelineChoices(state.pipelineChoices);

    EXPECT_FALSE(MainWindowPipelineViewCacheTestFixture::resultsAreStale(window));
    EXPECT_TRUE(MainWindowPipelineViewCacheTestFixture::hasCurrentMosaic(window));
    EXPECT_EQ(static_cast<ArtworkCanvas *>(window.workspaceUI->canvas())->mosaicPreview(), expectedImage);
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
