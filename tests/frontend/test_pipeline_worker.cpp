// tests/frontend/test_pipeline_worker.cpp
// Tests unitaires de PipelineWorkerClass et PipelineRunnerClass :
// Couvre l'exécution complète, la pause puis la reprise, l'arrêt (annulation),
// et l'intégration asynchrone multi-thread sur deux tuiles générées.
#include "artworkcanvas.h"
#include "image_layer.h"
#include "image_layer_loader.h"
#include "left_toolbar.h"
#include "mainwindow.h"
#include "pipeline_results.h"
#include "pipeline_worker.h"
#include "pipeline_runner.h"
#include "project_serializer.h"
#include "logpanel.h"
#include "top_toolbars.h"
#include "projectgrid.h"

#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/pyramid_cache.h"
#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp> // NOLINT(misc-include-cleaner)
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <QtCore/QEventLoop>
#include <QtCore/QObject>
#include <QtCore/QRectF>
#include <QtCore/QString>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtCore/qglobal.h>
#include <QtGui/QAction>
#include <QtGui/QColor>
#include <QtGui/QImage>
#include <QtGui/QMouseEvent>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSlider>
#include <QtWidgets/QTextBrowser>
#include <QtWidgets/QToolButton>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using Json = nlohmann::json; // NOLINT(misc-include-cleaner)

namespace {

    // Deux tuiles 16 bits côte à côte, découpées dans une même texture : B est 320 px à droite de A (20 % de recouvrement).
    constexpr int TILE_WIDTH = 400;
    constexpr int TILE_HEIGHT = 300;
    constexpr int TILE_SHIFT = 320;
    constexpr int TEXTURE_SEED = 12345;
    constexpr double TEXTURE_SIGMA = 3.0;
    constexpr double PIXEL_MINIMUM = 2000.0;
    constexpr double PIXEL_MAXIMUM = 60000.0;

    constexpr std::size_t TOTAL_PIPELINE_STEPS = 6;
    constexpr std::size_t RESUMED_COMPLETED_STEPS_COUNT = 5;
    constexpr int FULL_PROGRESS_PERCENT = 100;
    constexpr int ASYNC_WAIT_TIMEOUT_MS = 15000;
    constexpr int LAST_STEP_INDEX = 6;

    // Deux tuiles <prefix>C00_R00.tif et <prefix>C01_R00.tif avec gradient/texture identique à tests/cli/test_command_line.cpp.
    void writeTiles(const fs::path& directory, const std::string& prefix = "img_") {
        fs::create_directories(directory);
        cv::Mat texture(TILE_HEIGHT, TILE_SHIFT + TILE_WIDTH, CV_32F);
        cv::RNG randomGenerator(TEXTURE_SEED);
        randomGenerator.fill(texture, cv::RNG::UNIFORM, 0.0, 1.0);
        cv::GaussianBlur(texture, texture, cv::Size(), TEXTURE_SIGMA);
        cv::normalize(texture, texture, PIXEL_MINIMUM, PIXEL_MAXIMUM, cv::NORM_MINMAX);
        cv::Mat texture16;
        texture.convertTo(texture16, CV_16U);
        IONs::writeImage(directory / IONs::pathFromUtf8(prefix + "C00_R00.tif"),
                         texture16(cv::Rect(0, 0, TILE_WIDTH, TILE_HEIGHT)));
        IONs::writeImage(directory / IONs::pathFromUtf8(prefix + "C01_R00.tif"),
                         texture16(cv::Rect(TILE_SHIFT, 0, TILE_WIDTH, TILE_HEIGHT)));
    }

    // 4 tuiles 16 bits en grille 2x2 (20 % de recouvrement horizontal et vertical).
    constexpr int TILE_SHIFT_Y = 240;

    void writeTiles2x2(const fs::path& directory, const std::string& prefix = "img_") {
        fs::create_directories(directory);
        const int fullWidth = TILE_SHIFT + TILE_WIDTH;
        const int fullHeight = TILE_SHIFT_Y + TILE_HEIGHT;
        cv::Mat texture(fullHeight, fullWidth, CV_32F);
        cv::RNG randomGenerator(TEXTURE_SEED);
        randomGenerator.fill(texture, cv::RNG::UNIFORM, 0.0, 1.0);
        cv::GaussianBlur(texture, texture, cv::Size(), TEXTURE_SIGMA);
        cv::normalize(texture, texture, PIXEL_MINIMUM, PIXEL_MAXIMUM, cv::NORM_MINMAX);
        cv::Mat texture16;
        texture.convertTo(texture16, CV_16U);

        // C00_R00 (en haut à gauche)
        IONs::writeImage(directory / IONs::pathFromUtf8(prefix + "C00_R00.tif"),
                         texture16(cv::Rect(0, 0, TILE_WIDTH, TILE_HEIGHT)));
        // C01_R00 (en haut à droite)
        IONs::writeImage(directory / IONs::pathFromUtf8(prefix + "C01_R00.tif"),
                         texture16(cv::Rect(TILE_SHIFT, 0, TILE_WIDTH, TILE_HEIGHT)));
        // C00_R01 (en bas à gauche)
        IONs::writeImage(directory / IONs::pathFromUtf8(prefix + "C00_R01.tif"),
                         texture16(cv::Rect(0, TILE_SHIFT_Y, TILE_WIDTH, TILE_HEIGHT)));
        // C01_R01 (en bas à droite)
        IONs::writeImage(directory / IONs::pathFromUtf8(prefix + "C01_R01.tif"),
                         texture16(cv::Rect(TILE_SHIFT, TILE_SHIFT_Y, TILE_WIDTH, TILE_HEIGHT)));
    }

    Json parameter(const std::string& name, const std::string& value) {
        return {{"valueType", "string"}, {"name", name}, {"value", value}};
    }

    // Cache d'un jeu de tuiles, propre au test : <dossier des tuiles>_cache, à côté (et non dans) le dossier des
    // tuiles. Le cache par défaut du dossier de travail est partagé par les tests qui tournent en parallèle.
    fs::path cacheFor(const fs::path& tilesDirectory) {
        return tilesDirectory.parent_path() / (tilesDirectory.filename().string() + "_cache");
    }

    // Chaîne complète : import, phase-correlation, absolute-pos, graphcut, fusion, export.
    Json makeScript(const fs::path& tilesDirectory, const fs::path& outputDirectory, const fs::path& checkpointDirectory) {
        const std::string cacheDirectory = IONs::pathToUtf8(cacheFor(tilesDirectory));
        const Json steps = Json::array({
            {{"name", "import"},
             {"parameters", Json::array({parameter("path", IONs::pathToUtf8(tilesDirectory)),
                                         parameter("format", "img_C(\\d+)_R(\\d+)\\.tif"),
                                         parameter("cacheDirectory", cacheDirectory)})}},
            {{"name", "phase-correlation"}},
            {{"name", "absolute-pos"}},
            {{"name", "graphcut"}},
            {{"name", "fusion"}, {"parameters", Json::array({parameter("cacheDirectory", cacheDirectory)})}},
            {{"name", "export"},
             {"parameters", Json::array({parameter("outputDirectory", IONs::pathToUtf8(outputDirectory))})}}
        });
        return {
            {"pipeline", {{"steps", steps}}},
            {"run", {{"checkpointDirectory", IONs::pathToUtf8(checkpointDirectory)}}}
        };
    }

    constexpr int FIRST_TIFF_GRAY = 220;
    constexpr int SECOND_TIFF_GRAY = 144;
    constexpr int CANVAS_GRAY = 0x48;
    constexpr int HALF_OPACITY = 50;
    constexpr int DOUBLE_ZOOM = 200;
    constexpr int CROP_TOOL = LeftToolbar::kCropToolIndex;

    void writeGrayPatch(const fs::path& path, int x, int gray) {
        constexpr int patchWidth = 112;
        constexpr int patchHeight = 112;
        constexpr int patchTop = (TILE_HEIGHT - patchHeight) / 2;
        cv::Mat tile = IONs::readImage(path, cv::IMREAD_UNCHANGED);
        tile(cv::Rect(x, patchTop, patchWidth, patchHeight)).setTo(cv::Scalar(gray * 256));
        IONs::writeImage(path, tile);
    }

    int grayAt(const QImage& image, const QPoint& point) {
        const QColor color = image.pixelColor(point);
        EXPECT_EQ(color.red(), color.green());
        EXPECT_EQ(color.green(), color.blue());
        return color.red();
    }

    void sendMouse(ArtworkCanvas& canvas, QEvent::Type type, QPoint point,
                   Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, QPointF(point), QPointF(canvas.mapToGlobal(point)),
                          button, buttons, Qt::NoModifier);
        QApplication::sendEvent(&canvas, &event);
    }

    class PipelineWorkerTestClass : public ::testing::Test {

        protected:
            void SetUp() override {
                const auto uniqueValue = std::chrono::steady_clock::now().time_since_epoch().count();
                rootDirectory = fs::temp_directory_path() / ("kikirpa-worker-test-" + std::to_string(uniqueValue));
                tilesDirectory = rootDirectory / "tiles";
                outputDirectory = rootDirectory / "output";
                checkpointDirectory = rootDirectory / "checkpoints";

                fs::create_directories(tilesDirectory);
                fs::create_directories(outputDirectory);
                fs::create_directories(checkpointDirectory);

                writeTiles(tilesDirectory);
            }

            void TearDown() override {
                std::error_code errorCode;
                fs::remove_all(rootDirectory, errorCode);
            }

            fs::path rootDirectory;
            fs::path tilesDirectory;
            fs::path outputDirectory;
            fs::path checkpointDirectory;

    };

}

// 1. Exécution complète : started, stepStarted, stepCompleted, progressChanged (100%), pipelineFinished (succès + mosaïque)
TEST_F(PipelineWorkerTestClass, FullRunCompletesSuccessfullyAndGeneratesPreview) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    const QString scriptText = QString::fromStdString(script.dump());

    PipelineWorkerClass worker;

    bool startedEmitted = false;
    std::vector<int> startedSteps;
    std::vector<int> completedSteps;
    int lastProgress = 0;
    bool finishedEmitted = false;
    bool finishedSuccess = false;
    QString finishedError;
    QImage generatedPreview;

    QObject::connect(&worker, &PipelineWorkerClass::started, [&]() {
        startedEmitted = true;
    });

    QObject::connect(&worker, &PipelineWorkerClass::stepStarted, [&](int stepIndex, int /*total*/, const QString& /*name*/) {
        startedSteps.push_back(stepIndex);
    });

    QObject::connect(&worker, &PipelineWorkerClass::stepCompleted, [&](int stepIndex, int /*total*/, const QString& /*name*/) {
        completedSteps.push_back(stepIndex);
    });

    QObject::connect(&worker, &PipelineWorkerClass::progressChanged, [&](int percentage) {
        lastProgress = percentage;
    });

    QObject::connect(&worker, &PipelineWorkerClass::pipelineFinished, [&](bool success, const QString& error, const QImage& preview) {
        finishedEmitted = true;
        finishedSuccess = success;
        finishedError = error;
        generatedPreview = preview;
    });

    worker.runPipeline(scriptText, QString(), true, false);

    EXPECT_TRUE(startedEmitted);
    EXPECT_TRUE(finishedEmitted);
    EXPECT_TRUE(finishedSuccess) << finishedError.toStdString();
    EXPECT_TRUE(finishedError.isEmpty());
    EXPECT_EQ(lastProgress, FULL_PROGRESS_PERCENT);

    // 6 étapes exécutées
    EXPECT_EQ(startedSteps.size(), TOTAL_PIPELINE_STEPS);
    EXPECT_EQ(completedSteps.size(), TOTAL_PIPELINE_STEPS);
    if (completedSteps.size() >= TOTAL_PIPELINE_STEPS) {
        EXPECT_EQ(completedSteps.front(), 1);
        EXPECT_EQ(completedSteps.back(), LAST_STEP_INDEX);
    }

    // Prévisualisation finale générée (non nulle, dimensions positives)
    EXPECT_FALSE(generatedPreview.isNull());
    EXPECT_GT(generatedPreview.width(), 0);
    EXPECT_GT(generatedPreview.height(), 0);

    // Les fichiers de sortie et de points de reprise sont bien présents
    EXPECT_TRUE(fs::exists(outputDirectory / "mosaic.tif"));
    EXPECT_TRUE(fs::exists(checkpointDirectory / "run.json"));
}

// 2. Pause après la 1ère étape, puis reprise jusqu'à l'achèvement complet
TEST_F(PipelineWorkerTestClass, PauseAfterStepAndResumeToCompletion) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    const QString scriptText = QString::fromStdString(script.dump());

    // --- Phase 1 : Lancement et demande de pause à l'issue de l'étape 1 ("import") ---
    PipelineWorkerClass worker;

    bool pauseEmitted = false;
    int pausedAtStep = 0;
    QString pausedStepName;
    bool finishedInPhase1 = false;

    QObject::connect(&worker, &PipelineWorkerClass::stepCompleted, [&](int stepIndex, int /*total*/, const QString& /*name*/) {
        if (stepIndex == 1) {
            worker.requestPause();
        }
    });

    QObject::connect(&worker, &PipelineWorkerClass::pipelinePaused, [&](int atStep, const QString& name) {
        pauseEmitted = true;
        pausedAtStep = atStep;
        pausedStepName = name;
    });

    QObject::connect(&worker, &PipelineWorkerClass::pipelineFinished, [&](bool /*success*/, const QString& /*error*/, const QImage& /*preview*/) {
        finishedInPhase1 = true;
    });

    worker.runPipeline(scriptText, QString(), true, false);

    EXPECT_TRUE(pauseEmitted);
    EXPECT_EQ(pausedAtStep, 1);
    EXPECT_EQ(pausedStepName.toStdString(), "import");
    EXPECT_FALSE(finishedInPhase1);
    EXPECT_TRUE(worker.isPaused());

    // run.json doit attester que l'étape 1 est enregistrée
    const fs::path runJsonPath = checkpointDirectory / "run.json";
    ASSERT_TRUE(fs::exists(runJsonPath));
    std::ifstream stateFile(runJsonPath, std::ios::binary);
    const Json stateJson = Json::parse(stateFile);
    EXPECT_EQ(stateJson.at("run").at("status"), "paused");
    EXPECT_EQ(stateJson.at("run").at("completedSteps").size(), 1u);
    EXPECT_EQ(stateJson.at("run").at("completedSteps")[0], "import");

    // mosaic.tif ne doit pas encore exister
    EXPECT_FALSE(fs::exists(outputDirectory / "mosaic.tif"));

    // Sauvegarde puis relecture avec de nouveaux objets : même chemin que fermeture et réouverture.
    const QString projectPath = QString::fromStdString(IONs::pathToUtf8(rootDirectory / "resume.kikproj"));
    ProjectGrid::State grid;
    grid.tileDirectory = QString::fromStdString(IONs::pathToUtf8(tilesDirectory));
    ASSERT_TRUE(ProjectSerializer::saveToFile(projectPath, QStringLiteral("Reprise"), QStringLiteral("Reprise_0000"),
                                            QString(), 3, grid, nullptr, script));
    ProjectData reopened;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath, &reopened));
    const auto summary = ProjectSerializer::summarize(reopened);
    ASSERT_TRUE(summary.canResume) << summary.text().toStdString();
    EXPECT_EQ(reopened.mode, 3);
    EXPECT_EQ(summary.runStatus, QStringLiteral("paused"));
    EXPECT_EQ(summary.upToDateSteps, QStringList{QStringLiteral("import")});

    // --- Phase 2 : Reprise (isResume = true, skipCompletedSteps = true) ---
    PipelineWorkerClass resumeWorker;

    bool resumeFinished = false;
    bool resumeSuccess = false;
    QString resumeError;
    std::vector<int> resumedCompletedSteps;

    QObject::connect(&resumeWorker, &PipelineWorkerClass::stepCompleted, [&](int stepIndex, int /*total*/, const QString& /*name*/) {
        resumedCompletedSteps.push_back(stepIndex);
    });

    QObject::connect(&resumeWorker, &PipelineWorkerClass::pipelineFinished, [&](bool success, const QString& error, const QImage& /*preview*/) {
        resumeFinished = true;
        resumeSuccess = success;
        resumeError = error;
    });

    resumeWorker.runPipeline(QString::fromStdString(reopened.backendScript.dump()),
                             QString(), true, /*isResume=*/true);

    EXPECT_TRUE(resumeFinished);
    EXPECT_TRUE(resumeSuccess) << resumeError.toStdString();
    EXPECT_TRUE(resumeError.isEmpty());

    // L'étape 1 ayant été sautée, les étapes terminées lors de la reprise vont de 2 à 6 (5 étapes restantes)
    EXPECT_EQ(resumedCompletedSteps.size(), RESUMED_COMPLETED_STEPS_COUNT);
    if (!resumedCompletedSteps.empty()) {
        EXPECT_EQ(resumedCompletedSteps.front(), 2);
        EXPECT_EQ(resumedCompletedSteps.back(), LAST_STEP_INDEX);
    }

    // Le résultat final est maintenant bien produit
    EXPECT_TRUE(fs::exists(outputDirectory / "mosaic.tif"));
}

// 3. Arrêt (annulation) : émission de pipelineCancelled et absence de pipelineFinished
TEST_F(PipelineWorkerTestClass, CancelStopsPipelineCleanly) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    const QString scriptText = QString::fromStdString(script.dump());

    PipelineWorkerClass worker;

    bool cancelEmitted = false;
    bool finishedEmitted = false;
    bool pausedEmitted = false;

    QObject::connect(&worker, &PipelineWorkerClass::stepCompleted, [&](int stepIndex, int /*total*/, const QString& /*name*/) {
        if (stepIndex == 1) {
            worker.requestCancel();
        }
    });

    QObject::connect(&worker, &PipelineWorkerClass::pipelineCancelled, [&]() {
        cancelEmitted = true;
    });

    QObject::connect(&worker, &PipelineWorkerClass::pipelineFinished, [&](bool /*success*/, const QString& /*error*/, const QImage& /*preview*/) {
        finishedEmitted = true;
    });

    QObject::connect(&worker, &PipelineWorkerClass::pipelinePaused, [&](int /*atStep*/, const QString& /*name*/) {
        pausedEmitted = true;
    });

    worker.runPipeline(scriptText, QString(), true, false);

    EXPECT_TRUE(cancelEmitted);
    EXPECT_TRUE(worker.isCancelled());
    EXPECT_FALSE(finishedEmitted);
    EXPECT_FALSE(pausedEmitted);

    // Les étapes avales n'ont pas été exécutées
    EXPECT_FALSE(fs::exists(outputDirectory / "mosaic.tif"));
}

// 4. Erreur de script ou de données : pipelineFinished avec success=false
TEST_F(PipelineWorkerTestClass, ReportsErrorWhenScriptIsInvalid) {
    PipelineWorkerClass worker;

    bool finishedEmitted = false;
    bool finishedSuccess = true;
    QString errorMessage;

    QObject::connect(&worker, &PipelineWorkerClass::pipelineFinished, [&](bool success, const QString& error, const QImage& /*preview*/) {
        finishedEmitted = true;
        finishedSuccess = success;
        errorMessage = error;
    });

    // Script JSON non conforme (pas d'étapes)
    const QString invalidJson = QString::fromLatin1(R"({ "invalid": true })");
    worker.runPipeline(invalidJson, QString(), true, false);

    EXPECT_TRUE(finishedEmitted);
    EXPECT_FALSE(finishedSuccess);
    EXPECT_FALSE(errorMessage.isEmpty());
}

TEST(LogPanelNavigationTest, MinimizeKeepsMessagesAndMenuCanReopenTheJournal) {
    MainWindow window;
    auto *mode = window.findChild<QPushButton *>(QStringLiteral("mode0"));
    ASSERT_NE(mode, nullptr);
    mode->click();
    auto *journal = window.findChild<LogPanel *>();
    auto *action = window.findChild<QAction *>(QStringLiteral("toggleLogAction"));
    auto *button = window.findChild<QToolButton *>(QStringLiteral("minimizeLogButton"));
    ASSERT_NE(journal, nullptr);
    ASSERT_NE(action, nullptr);
    ASSERT_NE(button, nullptr);
    action->trigger();
    EXPECT_FALSE(journal->isHidden());
    journal->appendLog(QStringLiteral("avant réduction"), QStringLiteral("info"));
    button->click();
    EXPECT_TRUE(journal->isHidden());
    EXPECT_FALSE(action->isChecked());
    journal->appendLog(QStringLiteral("pendant réduction"), QStringLiteral("info"));
    action->trigger();
    EXPECT_FALSE(journal->isHidden());
    EXPECT_TRUE(action->isChecked());
    auto *text = journal->findChild<QTextBrowser *>();
    ASSERT_NE(text, nullptr);
    EXPECT_TRUE(text->toPlainText().contains(QStringLiteral("avant réduction")));
    EXPECT_TRUE(text->toPlainText().contains(QStringLiteral("pendant réduction")));
}

TEST(TopToolbarsAvailabilityTest, ResetDisablesModesAndClearsTheirTooltips) {
    MainWindow window;
    auto *toolbars = window.findChild<TopToolbars *>();
    auto *projectMode = window.findChild<QPushButton *>(QStringLiteral("mode0"));
    auto *alignmentMode = window.findChild<QPushButton *>(QStringLiteral("mode2"));
    ASSERT_NE(toolbars, nullptr);
    ASSERT_NE(projectMode, nullptr);
    ASSERT_NE(alignmentMode, nullptr);

    EXPECT_TRUE(projectMode->isEnabled());
    EXPECT_FALSE(alignmentMode->isEnabled());

    toolbars->setModeEnabled(2, true);
    ASSERT_TRUE(alignmentMode->isEnabled());
    ASSERT_FALSE(alignmentMode->toolTip().isEmpty());

    toolbars->resetModesAvailability();

    EXPECT_TRUE(projectMode->isEnabled());
    EXPECT_FALSE(alignmentMode->isEnabled());
    EXPECT_TRUE(alignmentMode->toolTip().isEmpty());
}

TEST_F(PipelineWorkerTestClass, MinimizingJournalDoesNotInterruptPipeline) {
    MainWindow window;
    auto *runner = window.findChild<PipelineRunnerClass *>();
    auto *journal = window.findChild<LogPanel *>();
    auto *button = window.findChild<QToolButton *>(QStringLiteral("minimizeLogButton"));
    auto *action = window.findChild<QAction *>(QStringLiteral("toggleLogAction"));
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(journal, nullptr);
    ASSERT_NE(button, nullptr);
    ASSERT_NE(action, nullptr);
    runner->setScriptJson(QString::fromStdString(makeScript(tilesDirectory, outputDirectory, checkpointDirectory).dump()));
    bool finished = false;
    QEventLoop loop;
    QObject::connect(runner, &PipelineRunnerClass::runStarted, &window, [&]() {
        EXPECT_FALSE(journal->isHidden());
        EXPECT_TRUE(action->isChecked());
        button->click();
        EXPECT_TRUE(journal->isHidden());
        EXPECT_FALSE(action->isChecked());
    });
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &loop, [&]() {
        finished = true;
        loop.quit();
    });
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(ASYNC_WAIT_TIMEOUT_MS);
    runner->startRun();
    loop.exec();
    EXPECT_TRUE(finished);
    EXPECT_FALSE(runner->isPaused());
    EXPECT_TRUE(fs::is_regular_file(outputDirectory / "mosaic.tif"));
    EXPECT_TRUE(journal->isHidden());
    action->trigger();
    EXPECT_FALSE(journal->isHidden());
    auto *text = journal->findChild<QTextBrowser *>();
    ASSERT_NE(text, nullptr);
    EXPECT_FALSE(text->toPlainText().isEmpty());
}

// 5. Test asynchrone multi-thread via PipelineRunnerClass
TEST_F(PipelineWorkerTestClass, AsyncRunnerExecutesInDedicatedThread) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    const QString scriptText = QString::fromStdString(script.dump());

    PipelineRunnerClass runner;
    runner.setScriptJson(scriptText);

    bool runStartedEmitted = false;
    bool runFinishedEmitted = false;
    bool mosaicReadyEmitted = false;
    int finalProgress = 0;

    QEventLoop loop;

    QObject::connect(&runner, &PipelineRunnerClass::runStarted, [&]() {
        runStartedEmitted = true;
    });

    QObject::connect(&runner, &PipelineRunnerClass::progressAdvanced, [&](int percentage) {
        finalProgress = percentage;
    });

    QObject::connect(&runner, &PipelineRunnerClass::mosaicReady, [&](const QImage& img) {
        if (!img.isNull()) {
            mosaicReadyEmitted = true;
        }
    });

    QObject::connect(&runner, &PipelineRunnerClass::runFinished, [&]() {
        runFinishedEmitted = true;
        loop.quit();
    });

    // Timeout de sécurité au cas où l'événement ne surviendrait pas
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(ASYNC_WAIT_TIMEOUT_MS);

    runner.startRun();
    EXPECT_TRUE(runner.isRunning());

    loop.exec();

    EXPECT_TRUE(runStartedEmitted);
    EXPECT_TRUE(runFinishedEmitted);
    EXPECT_TRUE(mosaicReadyEmitted);
    EXPECT_EQ(finalProgress, FULL_PROGRESS_PERCENT);
    EXPECT_FALSE(runner.isRunning());
    EXPECT_TRUE(fs::exists(outputDirectory / "mosaic.tif"));
}

// 6. Concurrence : l'interface prépare les pyramides en arrière-plan pendant que le pipeline importe les mêmes images.
// Le thread passe par le cache partagé (core/io/pyramid_cache.h), donc écrit exactement les fichiers que lit et écrit
// l'import ; il retire la provenance à chaque passage pour forcer la réécriture pendant tout le calcul.
TEST_F(PipelineWorkerTestClass, ImportAndImmediatePipelineRunConcurrentExecution) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    const QString scriptText = QString::fromStdString(script.dump());

    std::vector<fs::path> sources;
    for (const auto& entry : fs::directory_iterator(tilesDirectory))
        if (entry.is_regular_file() && entry.path().extension() == ".tif") sources.push_back(entry.path());
    ASSERT_FALSE(sources.empty());
    const fs::path cacheDirectory = IONs::pyramidCacheDirectory(cacheFor(tilesDirectory));

    std::atomic<bool> stopBackgroundThread{false};
    std::thread backgroundPyramidGenerator([&]() {
        constexpr int MAXIMUM_PASSES = 20;
        for (int pass = 0; pass < MAXIMUM_PASSES && !stopBackgroundThread.load(); ++pass) {
            for (const fs::path& source : sources) {
                fs::path provenance = IONs::pyramidCachePath(cacheDirectory, source);
                provenance += ".source.json";
                std::error_code removeError;
                fs::remove(provenance, removeError);
                IONs::PyramidCacheEntry entry;
                std::string errorMessage;
                // Un échec ponctuel est permis (remplacement refusé sous Windows pendant une lecture) : seul compte
                // le résultat du pipeline et l'état final du cache.
                IONs::preparePyramidCache(source, cacheDirectory, entry, errorMessage);
            }
        }
    });

    // En même temps, l'utilisateur lance immédiatement le pipeline
    PipelineWorkerClass worker;
    bool finishedEmitted = false;
    bool finishedSuccess = false;
    QString finishedError;
    QObject::connect(&worker, &PipelineWorkerClass::pipelineFinished, [&](bool success, const QString& error, const QImage&) {
        finishedEmitted = true;
        finishedSuccess = success;
        finishedError = error;
    });

    worker.runPipeline(scriptText, QString(), true, false);

    stopBackgroundThread.store(true);
    if (backgroundPyramidGenerator.joinable()) {
        backgroundPyramidGenerator.join();
    }

    EXPECT_TRUE(finishedEmitted);
    EXPECT_TRUE(finishedSuccess) << finishedError.toStdString();
    EXPECT_TRUE(fs::exists(outputDirectory / "mosaic.tif"));

    // Le cache final est cohérent : chaque pyramide est complète et vient de sa source.
    for (const fs::path& source : sources) {
        IONs::PyramidCacheEntry entry;
        std::string errorMessage;
        ASSERT_TRUE(IONs::preparePyramidCache(source, cacheDirectory, entry, errorMessage)) << errorMessage;
        const cv::Mat original = IONs::readImage(source, cv::IMREAD_UNCHANGED);
        EXPECT_EQ(entry.width, original.cols);
        EXPECT_EQ(entry.height, original.rows);
        EXPECT_EQ(entry.type, original.type());
    }
}

// 7. Calcul complet 2x2 jusqu'à l'export
TEST_F(PipelineWorkerTestClass, FullTwoByTwoGridPipelineRunUpToExport) {
    const fs::path dir2x2 = rootDirectory / "tiles_2x2";
    const fs::path output2x2 = rootDirectory / "output_2x2";
    const fs::path checkpoints2x2 = rootDirectory / "checkpoints_2x2";
    fs::create_directories(dir2x2);
    fs::create_directories(output2x2);
    fs::create_directories(checkpoints2x2);

    writeTiles2x2(dir2x2);

    const Json script = makeScript(dir2x2, output2x2, checkpoints2x2);
    const QString scriptText = QString::fromStdString(script.dump());

    PipelineWorkerClass worker;
    bool finishedEmitted = false;
    bool finishedSuccess = false;
    QString finishedError;
    QImage generatedPreview;

    QObject::connect(&worker, &PipelineWorkerClass::pipelineFinished, [&](bool success, const QString& error, const QImage& preview) {
        finishedEmitted = true;
        finishedSuccess = success;
        finishedError = error;
        generatedPreview = preview;
    });

    worker.runPipeline(scriptText, QString(), true, false);

    EXPECT_TRUE(finishedEmitted);
    EXPECT_TRUE(finishedSuccess) << finishedError.toStdString();
    EXPECT_FALSE(generatedPreview.isNull());

    // Vérifie que les 4 tuiles ont bien leurs pyramides dans le cache, et rien dans le dossier des tuiles
    const fs::path pyramidDir = IONs::pyramidCacheDirectory(cacheFor(dir2x2));
    EXPECT_FALSE(fs::exists(dir2x2 / ".cache"));
    EXPECT_TRUE(fs::is_directory(pyramidDir));
    int pyramidCount = 0;
    for (const auto& entry : fs::directory_iterator(pyramidDir)) {
        if (entry.path().extension() == ".tif" && entry.path().filename().string().find("_pyramid") != std::string::npos) {
            EXPECT_GT(fs::file_size(entry.path()), 0U);
            ++pyramidCount;
        }
    }
    EXPECT_EQ(pyramidCount, 4);

    // Vérifie que la mosaïque finale est exportée et valide
    const fs::path mosaicFile = output2x2 / "mosaic.tif";
    ASSERT_TRUE(fs::is_regular_file(mosaicFile));
    EXPECT_GT(fs::file_size(mosaicFile), 0U);

    const cv::Mat mosaic = IONs::readImage(mosaicFile, cv::IMREAD_UNCHANGED);
    EXPECT_FALSE(mosaic.empty());
    EXPECT_GT(mosaic.cols, TILE_WIDTH);
    EXPECT_GT(mosaic.rows, TILE_HEIGHT);
}

// 8. La gravité d'un log de step dépend d'abord du statut ("Step X/Y OK/warning/failed") et non du JSON en suffixe.
TEST(PipelineWorkerSeverityTest, ClassifiesStepStatusBeforeJsonPayload) {
    EXPECT_EQ(PipelineWorkerClass::classifyLogSeverity(
                  QStringLiteral(R"(Step 2/6 OK {"failures":[{"idA":0,"idB":1,"reason":"overlap estimation failed: not enough texture"}],"pairs":3})")),
              QStringLiteral("success"));
    EXPECT_EQ(PipelineWorkerClass::classifyLogSeverity(
                  QStringLiteral(R"(Step 1/6 OK {"file":"tile_warning_failed.tif"})")),
              QStringLiteral("success"));
    EXPECT_EQ(PipelineWorkerClass::classifyLogSeverity(
                  QStringLiteral("Step 2/6 warning: checkpoint incomplete (overlap estimation failed), this step will be redone on resume")),
              QStringLiteral("warning"));
    EXPECT_EQ(PipelineWorkerClass::classifyLogSeverity(
                  QStringLiteral(R"(Step 2/6 failed: {"error":"no pair could be measured"})")),
              QStringLiteral("error"));
    EXPECT_EQ(PipelineWorkerClass::classifyLogSeverity(
                  QStringLiteral("Step 2/6 paused")),
              QStringLiteral("info"));
    EXPECT_EQ(PipelineWorkerClass::classifyLogSeverity(
                  QStringLiteral("warning: cannot write run.json: permission denied")),
              QStringLiteral("warning"));
    EXPECT_EQ(PipelineWorkerClass::classifyLogSeverity(
                  QStringLiteral("cannot restore checkpoint: missing file")),
              QStringLiteral("error"));
}

TEST_F(PipelineWorkerTestClass, LayerControlsChangeRenderedPixelsInFinalImage) {
    constexpr int firstPatchLeft = 124;
    constexpr int secondPatchLeft = 164;
    const auto firstPath = tilesDirectory / "img_C00_R00.tif";
    const auto secondPath = tilesDirectory / "img_C01_R00.tif";
    writeGrayPatch(firstPath, firstPatchLeft, FIRST_TIFF_GRAY);
    writeGrayPatch(secondPath, secondPatchLeft, SECOND_TIFF_GRAY);

    MainWindow window;
    auto *runner = window.findChild<PipelineRunnerClass *>();
    auto *canvas = window.findChild<ArtworkCanvas *>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(canvas, nullptr);
    auto *grid = window.findChild<ProjectGrid *>();
    ASSERT_NE(grid, nullptr);
    grid->createNewProject(QString::fromStdString(IONs::pathToUtf8(tilesDirectory)),
                           {QString::fromStdString(IONs::pathToUtf8(firstPath)),
                            QString::fromStdString(IONs::pathToUtf8(secondPath))});
    runner->setScriptJson(QString::fromStdString(makeScript(tilesDirectory, outputDirectory, checkpointDirectory).dump()));

    PipelineResults results;
    QVector<ImageLayer> layers;
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &loop, &QEventLoop::quit);
    QObject::connect(runner, &PipelineRunnerClass::imageLayersReady, &loop,
                     [&](const QVector<ImageLayer>& emitted) { layers = emitted; });
    QObject::connect(runner, &PipelineRunnerClass::resultsReady, &loop,
                     [&](const PipelineResults& emitted) { results = emitted; });

    timer.start(ASYNC_WAIT_TIMEOUT_MS);
    runner->startRun();
    loop.exec();
    ASSERT_FALSE(runner->isRunning());
    ASSERT_TRUE(fs::exists(outputDirectory / "mosaic.tif"));
    ASSERT_EQ(results.tiles.size(), 2);
    ASSERT_EQ(layers.size(), 2);
    ASSERT_FALSE(results.seams.isEmpty());
    constexpr double pyramidScale = 8.0;
    EXPECT_NEAR((layers[1].worldRect.left() - layers[0].worldRect.left()) * pyramidScale, TILE_SHIFT, 2.0);
    EXPECT_NEAR((layers[1].worldRect.top() - layers[0].worldRect.top()) * pyramidScale, 0.0, 2.0);

    auto *assembly = window.findChild<QPushButton *>(QStringLiteral("mode4"));   // Image finale
    auto *global = window.findChild<QSlider *>(QStringLiteral("globalOpacitySlider"));
    auto *individual = window.findChild<QSlider *>(QStringLiteral("layerOpacitySlider"));
    auto *selector = window.findChild<QComboBox *>(QStringLiteral("layerSelector"));
    auto *visible = window.findChild<QCheckBox *>(QStringLiteral("layerVisibilityCheck"));
    ASSERT_NE(assembly, nullptr);
    ASSERT_NE(global, nullptr);
    ASSERT_NE(individual, nullptr);
    ASSERT_NE(selector, nullptr);
    ASSERT_NE(visible, nullptr);

    ASSERT_TRUE(assembly->isEnabled());
    assembly->click();
    canvas->setFixedSize(768, 400);
    canvas->resetView();
    window.show();
    QApplication::processEvents();

    const QPoint firstPixel(canvas->width() / 4, canvas->height() / 2);
    const QPoint secondPixel(canvas->width() * 3 / 4, firstPixel.y());
    const QImage opaque = canvas->grab().toImage();
    EXPECT_EQ(grayAt(opaque, firstPixel), FIRST_TIFF_GRAY);
    EXPECT_EQ(grayAt(opaque, secondPixel), SECOND_TIFF_GRAY);

    selector->setCurrentIndex(selector->findData(layers[1].id));
    individual->setValue(HALF_OPACITY);
    const QImage individualHalf = canvas->grab().toImage();
    EXPECT_EQ(grayAt(individualHalf, firstPixel), FIRST_TIFF_GRAY);
    EXPECT_NEAR(grayAt(individualHalf, secondPixel), (SECOND_TIFF_GRAY + CANVAS_GRAY) / 2.0, 1);

    global->setValue(HALF_OPACITY);
    const QImage globalHalf = canvas->grab().toImage();
    EXPECT_NEAR(grayAt(globalHalf, firstPixel), (FIRST_TIFF_GRAY + CANVAS_GRAY) / 2.0, 1);
    EXPECT_NEAR(grayAt(globalHalf, secondPixel), (SECOND_TIFF_GRAY + 3 * CANVAS_GRAY) / 4.0, 1);

    visible->click();
    const QImage hidden = canvas->grab().toImage();
    EXPECT_EQ(grayAt(hidden, secondPixel), CANVAS_GRAY);
    EXPECT_EQ(grayAt(hidden, firstPixel), grayAt(globalHalf, firstPixel));

    global->setValue(global->maximum());
    canvas->setZoom(DOUBLE_ZOOM);
    const QPoint zoomedProbe(canvas->width() / 8, firstPixel.y());
    EXPECT_NE(grayAt(opaque, zoomedProbe), FIRST_TIFF_GRAY);
    EXPECT_EQ(grayAt(canvas->grab().toImage(), zoomedProbe), FIRST_TIFF_GRAY);

    canvas->resetView();
    const QImage beforeGridChange = canvas->grab().toImage();
    EXPECT_EQ(grayAt(beforeGridChange, firstPixel), FIRST_TIFF_GRAY);
    auto *alignment = window.findChild<QPushButton *>(QStringLiteral("mode2"));
    ASSERT_NE(alignment, nullptr);
    alignment->click();
    grid->swapGridTiles(0, 1);
    assembly->click();
    QApplication::processEvents();
    EXPECT_TRUE(canvas->mosaicPreview().isNull());
    EXPECT_NE(beforeGridChange.pixelColor(firstPixel),
              canvas->grab().toImage().pixelColor(firstPixel));
}

TEST_F(PipelineWorkerTestClass, FinalImageKeepsSeamPairAndZoomedExportCrop) {
    MainWindow window;
    auto *runner = window.findChild<PipelineRunnerClass *>();
    auto *canvas = window.findChild<ArtworkCanvas *>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(canvas, nullptr);
    auto *grid = window.findChild<ProjectGrid *>();
    ASSERT_NE(grid, nullptr);
    grid->createNewProject(QString::fromStdString(IONs::pathToUtf8(tilesDirectory)),
                           {QString::fromStdString(IONs::pathToUtf8(tilesDirectory / "img_C00_R00.tif")),
                            QString::fromStdString(IONs::pathToUtf8(tilesDirectory / "img_C01_R00.tif"))});
    runner->setScriptJson(QString::fromStdString(makeScript(tilesDirectory, outputDirectory, checkpointDirectory).dump()));
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &loop, &QEventLoop::quit);
    timer.start(ASYNC_WAIT_TIMEOUT_MS);
    runner->startRun();
    loop.exec();
    ASSERT_FALSE(canvas->mosaicPreview().isNull());

    canvas->setFixedSize(768, 400);
    canvas->resetView();
    window.show();
    QApplication::processEvents();
    const QImage originalMosaic = canvas->mosaicPreview();

    auto selectMode = [&](const char *name) {
        auto *button = window.findChild<QPushButton *>(QString::fromLatin1(name));
        ASSERT_NE(button, nullptr);
        ASSERT_TRUE(button->isEnabled());
        button->click();
    };
    selectMode("mode4");   // Image finale, calques superposés
    const QImage withSeams = canvas->grab().toImage();
    canvas->setSeamVisible(false);
    const QImage withoutSeams = canvas->grab().toImage();
    EXPECT_NE(withSeams, withoutSeams);

    auto *fused = window.findChild<QCheckBox *>(QStringLiteral("fusedMosaicCheck"));
    ASSERT_NE(fused, nullptr);
    fused->click();
    const QImage fusedWithoutSeams = canvas->grab().toImage();
    canvas->setSeamVisible(true);   // la case « Lignes de couture » agit aussi sur la mosaïque fusionnée
    EXPECT_NE(canvas->grab().toImage(), fusedWithoutSeams);
    canvas->setSeamVisible(false);
    selectMode("mode3");   // Ligne de couture
    const QImage seamViewBeforeCrop = canvas->grab().toImage();
    EXPECT_NE(seamViewBeforeCrop, fusedWithoutSeams);
    selectMode("mode2");   // Alignement
    EXPECT_NE(canvas->grab().toImage(), fusedWithoutSeams);
    selectMode("mode4");   // Image finale
    EXPECT_EQ(canvas->mosaicPreview(), originalMosaic);

    canvas->setActiveTool(CROP_TOOL);
    canvas->setZoom(DOUBLE_ZOOM);
    const QPoint center(canvas->width() / 2, canvas->height() / 2);
    const QPoint delta(100, 60);
    sendMouse(*canvas, QEvent::MouseButtonPress, center - delta, Qt::LeftButton, Qt::LeftButton);
    sendMouse(*canvas, QEvent::MouseMove, center + delta, Qt::NoButton, Qt::LeftButton);
    sendMouse(*canvas, QEvent::MouseButtonRelease, center + delta, Qt::LeftButton, Qt::NoButton);
    ASSERT_TRUE(canvas->hasActiveCropSelection());
    canvas->applyCrop();
    ASSERT_TRUE(canvas->isCropped());
    EXPECT_LT(canvas->mosaicPreview().width(), originalMosaic.width());
    EXPECT_LT(canvas->mosaicPreview().height(), originalMosaic.height());
    const QRectF normalizedCrop = canvas->cropNormalizedRect();
    EXPECT_NEAR(normalizedCrop.center().x(), 0.5, 0.01);
    EXPECT_NEAR(normalizedCrop.center().y(), 0.5, 0.01);
    EXPECT_NEAR(normalizedCrop.width(), (delta.x() + 1.0) / (canvas->width() - 48), 0.01);

    // Ligne de couture montre toujours la mosaïque entière : ses coutures sont dans ce repère, le recadrage ne
    // concerne que l'export.
    selectMode("mode3");
    canvas->setZoom(100);   // zoom de seamViewBeforeCrop (resetView)
    EXPECT_EQ(canvas->grab().toImage(), seamViewBeforeCrop);
    selectMode("mode4");
    ASSERT_TRUE(canvas->isCropped());
    canvas->resetCrop();
    EXPECT_EQ(canvas->mosaicPreview(), originalMosaic);
}

// Chargeur des calques d'Image finale : il s'arrête entre deux tuiles dès que l'annulation est demandée, et réduit les
// pixels lus avant de les convertir, sans changer la place de la tuile dans la mosaïque.
TEST_F(PipelineWorkerTestClass, ImageLayersStopBetweenTilesAndShrinkBeforeConversion) {
    const fs::path cacheDirectory = rootDirectory / "layer_cache";
    DataNs::TileList tiles;
    std::vector<DataNs::TilePositionData> positions;
    for (const char *name : {"img_C00_R00.tif", "img_C01_R00.tif"}) {
        const fs::path source = tilesDirectory / name;
        IONs::PyramidCacheEntry entry;
        std::string errorMessage;
        ASSERT_TRUE(IONs::preparePyramidCache(source, cacheDirectory, entry, errorMessage)) << errorMessage;
        const int tileId = static_cast<int>(tiles.size());
        tiles.push_back(std::make_shared<DataNs::TileClass>(tileId, source, entry.pyramidPath, entry.width,
                                                            entry.height, entry.type));
        positions.push_back({tileId, cv::Point2d(tileId * TILE_SHIFT, 0.0), 0.0});
    }

    QRectF bounds;
    ASSERT_EQ(buildImageLayers(tiles, positions, 3, &bounds).size(), 2);
    EXPECT_FALSE(bounds.isEmpty());

    // Arrêt demandé après la première tuile : la seconde n'est pas lue, et rien n'est rendu.
    int checks = 0;
    const auto stopAfterFirstTile = [&checks]() { return ++checks > 1; };
    EXPECT_TRUE(buildImageLayers(tiles, positions, 3, &bounds, stopAfterFirstTile).isEmpty());
    EXPECT_EQ(checks, 2);
    EXPECT_TRUE(bounds.isEmpty());

    const ImageLayer full = loadLowResolutionLayer(*tiles[0], positions[0], 3);
    const ImageLayer half = loadLowResolutionLayer(*tiles[0], positions[0], 3, 0.5);
    ASSERT_FALSE(full.image.isNull());
    EXPECT_EQ(half.image.width(), qRound(full.image.width() * 0.5));
    EXPECT_EQ(half.image.height(), qRound(full.image.height() * 0.5));
    EXPECT_EQ(half.worldRect, full.worldRect);
    EXPECT_THROW(static_cast<void>(loadLowResolutionLayer(*tiles[0], positions[0], 3, 0.0)), std::invalid_argument);
}

TEST(LogPanelJsonTest, RecognizesObjectAndArraySuffixesAndFallsBackOnInvalidJson) {
    LogPanel panel(nullptr);
    auto *browser = panel.findChild<QTextBrowser *>();
    ASSERT_NE(browser, nullptr);

    panel.appendLog(QStringLiteral(R"(Résultats [{"ok":true}])"), QStringLiteral("info"));
    panel.appendLog(QStringLiteral("each point must be [x, y], got [1, 2]"), QStringLiteral("error"));
    panel.appendLog(QStringLiteral(R"(Step 1/6 [tag] {"ok":true})"), QStringLiteral("success"));
    panel.appendLog(QStringLiteral("Résultats [invalide]"), QStringLiteral("info"));
    panel.appendLog(QStringLiteral("Résultats [1, 2] suite"), QStringLiteral("info"));

    const QString collapsedHtml = browser->toHtml();
    const QString collapsedText = browser->toPlainText();
    EXPECT_TRUE(collapsedHtml.contains(QStringLiteral("toggle:0")));
    EXPECT_TRUE(collapsedHtml.contains(QStringLiteral("toggle:1")));
    EXPECT_TRUE(collapsedHtml.contains(QStringLiteral("toggle:2")));
    EXPECT_FALSE(collapsedHtml.contains(QStringLiteral("toggle:3")));
    EXPECT_FALSE(collapsedHtml.contains(QStringLiteral("toggle:4")));
    EXPECT_TRUE(collapsedText.contains(QStringLiteral("[\u2026]")));
    EXPECT_TRUE(collapsedText.contains(QStringLiteral("{\u2026}")));
    EXPECT_TRUE(collapsedText.contains(QStringLiteral("Résultats [invalide]")));
    EXPECT_TRUE(collapsedText.contains(QStringLiteral("Résultats [1, 2] suite")));

    emit browser->anchorClicked(QUrl(QStringLiteral("toggle:0")));
    const QString expandedHtml = browser->toHtml();
    const QString expandedText = browser->toPlainText();
    EXPECT_TRUE(expandedHtml.contains(QStringLiteral("copy:0")));
    EXPECT_TRUE(expandedText.contains(QStringLiteral("Masquer JSON")));
    EXPECT_TRUE(expandedText.contains(QStringLiteral("\"ok\": true")));
}

TEST(LogPanelCountsTest, UpdatesSeverityCountsIncrementallyIncludingFilteredAndClearLog) {
    LogPanel panel(nullptr);
    const auto checkBoxes = panel.findChildren<QCheckBox *>();
    ASSERT_EQ(checkBoxes.size(), 4);
    auto *clearButton = panel.findChild<QPushButton *>();
    ASSERT_NE(clearButton, nullptr);

    QCheckBox *infoBox = checkBoxes.at(0);
    QCheckBox *successBox = checkBoxes.at(1);
    QCheckBox *warningBox = checkBoxes.at(2);
    QCheckBox *errorBox = checkBoxes.at(3);
    EXPECT_EQ(infoBox->text(), QStringLiteral("Info (0)"));
    EXPECT_EQ(successBox->text(), QStringLiteral("Succès (0)"));
    EXPECT_EQ(warningBox->text(), QStringLiteral("Avertissement (0)"));
    EXPECT_EQ(errorBox->text(), QStringLiteral("Erreur (0)"));
    EXPECT_FALSE(clearButton->isEnabled());

    // Masque certains filtres pour vérifier que les compteurs incluent quand même les entrées reçues.
    infoBox->setChecked(false);
    warningBox->setChecked(false);

    panel.appendLog(QStringLiteral("détail info"), QStringLiteral("info"));
    panel.appendLog(QStringLiteral("étape réussie"), QStringLiteral("success"));
    panel.appendLog(QStringLiteral("premier avertissement"), QStringLiteral("warning"));
    panel.appendLog(QStringLiteral("second avertissement"), QStringLiteral("avertissement"));
    panel.appendLog(QStringLiteral("échec critique"), QStringLiteral("error"));

    EXPECT_EQ(infoBox->text(), QStringLiteral("Info (1)"));
    EXPECT_EQ(successBox->text(), QStringLiteral("Succès (1)"));
    EXPECT_EQ(warningBox->text(), QStringLiteral("Avertissement (2)"));
    EXPECT_EQ(errorBox->text(), QStringLiteral("Erreur (1)"));
    EXPECT_TRUE(clearButton->isEnabled());

    panel.clearLog();
    EXPECT_EQ(infoBox->text(), QStringLiteral("Info (0)"));
    EXPECT_EQ(successBox->text(), QStringLiteral("Succès (0)"));
    EXPECT_EQ(warningBox->text(), QStringLiteral("Avertissement (0)"));
    EXPECT_EQ(errorBox->text(), QStringLiteral("Erreur (0)"));
    EXPECT_FALSE(clearButton->isEnabled());
}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen"); // NOLINT(misc-include-cleaner)
    QApplication app(argc, argv); // NOLINT(misc-include-cleaner)
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
