#include "mainwindow.h"
#include "pipeline_runner.h"
#include "projectgrid.h"
#include "workspace_ui.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QByteArray>
#include <QDateTime>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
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
                               const QImage &image, const QVector<ImageLayer> &layers = {},
                               const QRectF &layerBounds = {})
    {
        auto *canvas = static_cast<ArtworkCanvas *>(window.workspaceUI->canvas());
        canvas->setMosaicPreview(image);

        MainWindow::PipelineViewSnapshot snapshot;
        snapshot.originalMosaicPreview = image;
        snapshot.cropState = canvas->mosaicCropState();
        snapshot.mosaicFilePath = mosaicPath;
        const QFileInfo mosaicInfo(mosaicPath);
        snapshot.mosaicFileSize = mosaicInfo.size();
        snapshot.mosaicFileModifiedMs = mosaicInfo.lastModified().toMSecsSinceEpoch();
        snapshot.imageLayers = layers;
        snapshot.imageLayerBounds = layerBounds;
        snapshot.exportVisible = true;
        window.m_pipelineViewCache.insert(key, new MainWindow::PipelineViewSnapshot(snapshot),
                                          static_cast<int>(image.sizeInBytes()));
    }

    static void restoreCachedView(MainWindow &window, const QString &key)
    {
        window.restoreCachedPipelineView(key);
    }

    static bool hasCachedView(const MainWindow &window, const QString &key)
    {
        return window.m_pipelineViewCache.contains(key);
    }

    static bool configureSingleTileGrid(MainWindow &window, const QString &directory, const QString &tilePath)
    {
        auto *grid = window.findChild<ProjectGrid *>();
        if (!grid)
            return false;
        ProjectGrid::State state;
        state.tileDirectory = directory;
        state.tilePaths = {tilePath};
        state.gridRows = 1;
        state.gridColumns = 1;
        state.gridTiles = {{tilePath, false}};
        const bool wasSwitchingProject = window.switchingProject;
        window.switchingProject = true;
        grid->setState(state);
        window.switchingProject = wasSwitchingProject;
        return true;
    }

    static bool hasCurrentMosaic(const MainWindow &window)
    {
        return window.hasFinalMosaic;
    }

    static bool resultsAreStale(const MainWindow &window)
    {
        return window.pipelineResultsStale;
    }

    static QImage mosaicPreview(const MainWindow &window)
    {
        return static_cast<ArtworkCanvas *>(window.workspaceUI->canvas())->mosaicPreview();
    }

    static QVector<ImageLayer> imageLayers(const MainWindow &window)
    {
        return static_cast<ArtworkCanvas *>(window.workspaceUI->canvas())->imageLayerList();
    }

    static QRectF imageLayerBounds(const MainWindow &window)
    {
        return static_cast<ArtworkCanvas *>(window.workspaceUI->canvas())->imageLayerWorldBounds();
    }

    static void setSavedLoadScript(MainWindow &window, const QString &script)
    {
        window.savedLoad.scriptJson = script;
    }

    static bool undoSnapshotRestoresConfigurationKey(MainWindow &window)
    {
        window.m_activePipelineConfigurationKey = QStringLiteral("original-config");
        const MainWindow::PipelineViewSnapshot snapshot = window.capturePipelineViewSnapshot();
        const QString expectedKey = snapshot.activePipelineConfigurationKey;
        window.m_activePipelineConfigurationKey = QStringLiteral("later-config");
        auto *grid = window.findChild<ProjectGrid *>();
        window.restoreProjectSnapshot(grid->state(), snapshot, QString());
        return window.m_activePipelineConfigurationKey == expectedKey;
    }

    static QString activeConfigurationKey(const MainWindow &window)
    {
        return window.m_activePipelineConfigurationKey;
    }

    static QString currentScript(const MainWindow &window)
    {
        return window.generatePipelineScript(1);
    }

    static void setMosaic(MainWindow &window, const QString &path, const QImage &image)
    {
        window.mosaicFilePath = path;
        static_cast<ArtworkCanvas *>(window.workspaceUI->canvas())->setMosaicPreview(image);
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
    ImageLayer expectedLayer;
    expectedLayer.id = QStringLiteral("tile-layer");
    expectedLayer.name = QStringLiteral("Tuile");
    expectedLayer.image = expectedImage;
    expectedLayer.worldRect = QRectF(2, 3, 8, 8);
    const QRectF expectedLayerBounds(0, 0, 20, 20);
    MainWindowPipelineViewCacheTestFixture::seedCachedView(
        window, originalConfiguration, mosaicPath, expectedImage, {expectedLayer}, expectedLayerBounds);

    FrontendNs::PipelineChoices changedChoices = state.pipelineChoices;
    changedChoices.estimateOverlap = !changedChoices.estimateOverlap;
    grid->setPipelineChoices(changedChoices);
    EXPECT_TRUE(MainWindowPipelineViewCacheTestFixture::resultsAreStale(window));

    grid->setPipelineChoices(state.pipelineChoices);

    EXPECT_FALSE(MainWindowPipelineViewCacheTestFixture::resultsAreStale(window));
    EXPECT_TRUE(MainWindowPipelineViewCacheTestFixture::hasCurrentMosaic(window));
    EXPECT_EQ(MainWindowPipelineViewCacheTestFixture::mosaicPreview(window), expectedImage);
    ASSERT_EQ(MainWindowPipelineViewCacheTestFixture::imageLayers(window).size(), 1);
    EXPECT_EQ(MainWindowPipelineViewCacheTestFixture::imageLayers(window).front().id, expectedLayer.id);
    EXPECT_EQ(MainWindowPipelineViewCacheTestFixture::imageLayerBounds(window), expectedLayerBounds);
}

TEST(MainWindowPipelineViewCacheTest, UndoSnapshotRestoresItsConfigurationKey)
{
    MainWindow window;
    EXPECT_TRUE(MainWindowPipelineViewCacheTestFixture::undoSnapshotRestoresConfigurationKey(window));
}

TEST(MainWindowPipelineViewCacheTest, RejectsCachedResultsAfterMosaicFileIsReplaced)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString mosaicPath = directory.filePath(QStringLiteral("mosaic.tif"));
    QFile mosaic(mosaicPath);
    ASSERT_TRUE(mosaic.open(QIODevice::WriteOnly));
    ASSERT_EQ(mosaic.write(QByteArrayLiteral("original")), 8);
    mosaic.close();
    const QString tilePath = directory.filePath(QStringLiteral("tile.tif"));
    QFile tile(tilePath);
    ASSERT_TRUE(tile.open(QIODevice::WriteOnly));
    tile.close();

    MainWindow window;
    ASSERT_TRUE(MainWindowPipelineViewCacheTestFixture::configureSingleTileGrid(
        window, directory.path(), tilePath));
    const QString configuration = MainWindowPipelineViewCacheTestFixture::configurationKey(window);
    QImage preview(8, 8, QImage::Format_RGB32);
    preview.fill(Qt::blue);
    MainWindowPipelineViewCacheTestFixture::seedCachedView(window, configuration, mosaicPath, preview);

    ASSERT_TRUE(mosaic.open(QIODevice::WriteOnly | QIODevice::Truncate));
    ASSERT_EQ(mosaic.write(QByteArrayLiteral("replacement content")), 19);
    mosaic.close();

    MainWindowPipelineViewCacheTestFixture::restoreCachedView(window, configuration);

    EXPECT_FALSE(MainWindowPipelineViewCacheTestFixture::hasCachedView(window, configuration));
    EXPECT_FALSE(MainWindowPipelineViewCacheTestFixture::hasCurrentMosaic(window));
}

TEST(MainWindowResumeTest, SuccessfulSavedResultsSetActiveConfigurationKey)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString mosaicPath = directory.filePath(QStringLiteral("mosaic.tif"));
    QFile mosaic(mosaicPath);
    ASSERT_TRUE(mosaic.open(QIODevice::WriteOnly));
    mosaic.close();
    const QString tilePath = directory.filePath(QStringLiteral("tile.tif"));
    QFile tile(tilePath);
    ASSERT_TRUE(tile.open(QIODevice::WriteOnly));
    tile.close();

    MainWindow window;
    ASSERT_TRUE(MainWindowPipelineViewCacheTestFixture::configureSingleTileGrid(
        window, directory.path(), tilePath));
    EXPECT_FALSE(MainWindowPipelineViewCacheTestFixture::resultsAreStale(window));
    auto *runner = window.findChild<PipelineRunnerClass *>();
    ASSERT_NE(runner, nullptr);
    const QString script = MainWindowPipelineViewCacheTestFixture::currentScript(window);
    MainWindowPipelineViewCacheTestFixture::setSavedLoadScript(window, script);
    QImage preview(8, 8, QImage::Format_RGB32);
    preview.fill(Qt::green);
    MainWindowPipelineViewCacheTestFixture::setMosaic(window, mosaicPath, preview);

    emit runner->savedResultsLoaded(true, true, QString(), 1);

    EXPECT_EQ(MainWindowPipelineViewCacheTestFixture::activeConfigurationKey(window),
              MainWindowPipelineViewCacheTestFixture::configurationKey(window));
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
