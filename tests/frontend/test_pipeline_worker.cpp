// tests/frontend/test_pipeline_worker.cpp
// Tests unitaires de PipelineWorkerClass et PipelineRunnerClass :
// Couvre l'exécution complète, la pause puis la reprise, l'arrêt (annulation),
// et l'intégration asynchrone multi-thread sur deux tuiles générées.
#include "artworkcanvas.h"
#include "dialog_helpers.h"
#include "frontendutils.h"
#include "homepage.h"
#include "image_layer.h"
#include "image_layer_loader.h"
#include "mainwindow.h"
#include "masks_tab.h"
#include "menubar_manager.h"
#include "pipeline_results.h"
#include "pipeline_worker.h"
#include "pipeline_runner.h"
#include "project_serializer.h"
#include "alignment_tab.h"
#include "grid_tab.h"
#include "logpanel.h"
#include "right_panel.h"
#include "top_toolbars.h"
#include "projectgrid.h"
#include "project_setup_model.h"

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

#include <QtCore/QElapsedTimer>
#include <QtCore/QEventLoop>
#include <QtCore/QByteArray>
#include <QtCore/QObject>
#include <QtCore/QRectF>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
#include <QtCore/QThread>
#include <QtCore/QThreadPool>
#include <QtCore/QUrl>
#include <QtCore/qglobal.h>
#include <QtGui/QAction>
#include <QtGui/QColor>
#include <QtGui/QImage>
#include <QtGui/QKeyEvent>
#include <QtGui/QMouseEvent>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QTableWidget>
#include <QtWidgets/QProgressDialog>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSlider>
#include <QtWidgets/QStackedWidget>
#include <QtWidgets/QStatusBar>
#include <QtWidgets/QTextBrowser>
#include <QtWidgets/QToolButton>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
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
    constexpr int MODAL_POLL_INTERVAL_MS = 10;
    constexpr int UNEXPECTED_MODAL_POLL_MS = 50;
    constexpr int LAST_STEP_INDEX = 6;
    constexpr int FINAL_IMAGE_MODE = 4;
    constexpr double MANUAL_POINT_PX = 10.0;

    // Correction manuelle arbitraire entre les deux tuiles : seul compte qu'elle change les choix du pipeline.
    FrontendNs::ManualCorrection makeManualCorrection() {
        FrontendNs::ManualCorrection correction;
        correction.tileIdA = 0;
        correction.tileIdB = 1;
        correction.pointsInA.push_back({MANUAL_POINT_PX, MANUAL_POINT_PX});
        correction.pointsInB.push_back({MANUAL_POINT_PX, MANUAL_POINT_PX});
        return correction;
    }

    void recordAndCloseUnexpectedModal(QStringList& unexpectedModals) {
        if (QWidget* modal = QApplication::activeModalWidget()) {
            const QString title = modal->windowTitle().isEmpty()
                ? QString::fromLatin1(modal->metaObject()->className())
                : modal->windowTitle();
            unexpectedModals.append(title);
            modal->close();
        }
    }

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

    // Deux tuiles 16 bits 800x400 (recouvrement de 160 px > 2 × borderMargin de intensity-correction)
    // pour exécuter de bout en bout la chaîne complète construite par MainWindow.
    constexpr int FULL_PIPELINE_TILE_WIDTH = 800;
    constexpr int FULL_PIPELINE_TILE_HEIGHT = 400;
    constexpr int FULL_PIPELINE_TILE_SHIFT = 640;

    void writeFullPipelineTiles(const fs::path& directory, const std::string& prefix = "img_") {
        fs::create_directories(directory);
        cv::Mat texture(FULL_PIPELINE_TILE_HEIGHT, FULL_PIPELINE_TILE_SHIFT + FULL_PIPELINE_TILE_WIDTH, CV_32F);
        cv::RNG randomGenerator(TEXTURE_SEED);
        randomGenerator.fill(texture, cv::RNG::UNIFORM, 0.0, 1.0);
        cv::GaussianBlur(texture, texture, cv::Size(), TEXTURE_SIGMA);
        cv::normalize(texture, texture, PIXEL_MINIMUM, PIXEL_MAXIMUM, cv::NORM_MINMAX);
        cv::Mat texture16;
        texture.convertTo(texture16, CV_16U);
        IONs::writeImage(directory / IONs::pathFromUtf8(prefix + "C00_R00.tif"),
                         texture16(cv::Rect(0, 0, FULL_PIPELINE_TILE_WIDTH, FULL_PIPELINE_TILE_HEIGHT)));
        IONs::writeImage(directory / IONs::pathFromUtf8(prefix + "C01_R00.tif"),
                         texture16(cv::Rect(FULL_PIPELINE_TILE_SHIFT, 0, FULL_PIPELINE_TILE_WIDTH, FULL_PIPELINE_TILE_HEIGHT)));
    }

    // Renomme une tuile que le canevas est peut-être en train de lire. Sous Windows, un fichier dont un fil
    // d'aperçu tient encore le descripteur ne peut pas être renommé : on attend qu'il le relâche au lieu de
    // laisser échouer le test au hasard de l'ordonnancement.
    constexpr int RENAME_TIMEOUT_MS = 5000;
    constexpr int RENAME_RETRY_MS = 10;

    bool renameWhenReleased(const fs::path& from, const fs::path& to) {
        QElapsedTimer timeout;
        timeout.start();
        while (timeout.elapsed() < RENAME_TIMEOUT_MS) {
            QThreadPool::globalInstance()->waitForDone();
            QApplication::processEvents();
            std::error_code error;
            fs::rename(from, to, error);
            if (!error) return true;
            QThread::msleep(RENAME_RETRY_MS);
        }
        return false;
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

    // Même organisation que les projets réels : <travail>/.cache/<clé>, propre à chaque jeu de tuiles.
    fs::path cacheFor(const fs::path& tilesDirectory) {
        return tilesDirectory.parent_path() / ".cache" / IONs::pathFromUtf8(IONs::pathToUtf8(tilesDirectory.filename()) + "_cache");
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
                checkpointDirectory = cacheFor(tilesDirectory) / "checkpoints";
                previousWorkDirectory = qgetenv("POLYPTIK_WORK_DIRECTORY");
                qputenv("POLYPTIK_WORK_DIRECTORY", QString::fromStdString(IONs::pathToUtf8(rootDirectory)).toUtf8());

                fs::create_directories(tilesDirectory);
                fs::create_directories(outputDirectory);
                fs::create_directories(checkpointDirectory);

                writeTiles(tilesDirectory);
            }

            void TearDown() override {
                if (previousWorkDirectory.isNull()) qunsetenv("POLYPTIK_WORK_DIRECTORY");
                else qputenv("POLYPTIK_WORK_DIRECTORY", previousWorkDirectory);
                std::error_code errorCode;
                fs::remove_all(rootDirectory, errorCode);
            }

            fs::path rootDirectory;
            fs::path tilesDirectory;
            fs::path outputDirectory;
            fs::path checkpointDirectory;
            QByteArray previousWorkDirectory;

            Json makeFrontendScript() const {
                FrontendNs::ProjectSetup setup;
                setup.projectName = "Saved";
                setup.inputDirectory = tilesDirectory;
                setup.cacheDirectory = cacheFor(tilesDirectory);
                setup.gridRows = 1;
                setup.gridColumns = 2;
                setup.overlap = FrontendNs::DEFAULT_OVERLAP;
                setup.verticalOverlap = FrontendNs::DEFAULT_OVERLAP;
                setup.railMargin = 0.0;
                setup.pipelineChoices = ProjectGrid::State{}.pipelineChoices;
                setup.lightGlueModelPath = FrontendUtils::lightGlueModelPath();
                setup.tiles = {
                    {tilesDirectory / "img_C00_R00.tif", 0, 0},
                    {tilesDirectory / "img_C01_R00.tif", 0, 1},
                };
                FrontendNs::ProjectSetupModelClass model;
                model.setSetup(setup);
                return model.createBackendScript();
            }

            ProjectData saveAndReopen(const Json& script) {
                const QString path = QString::fromStdString(IONs::pathToUtf8(rootDirectory / "saved.projetpolyptik"));
                ProjectGrid::State grid;
                grid.gridRows = 1;
                grid.gridColumns = 2;
                grid.tileDirectory = QString::fromStdString(IONs::pathToUtf8(tilesDirectory));
                grid.tilePaths = {QString::fromStdString(IONs::pathToUtf8(tilesDirectory / "img_C00_R00.tif")),
                                  QString::fromStdString(IONs::pathToUtf8(tilesDirectory / "img_C01_R00.tif"))};
                const QString output = QString::fromStdString(IONs::pathToUtf8(outputDirectory));
                EXPECT_TRUE(ProjectSerializer::saveToFile(path, QStringLiteral("Saved"), QStringLiteral("tiles_cache"), output,
                                                         FINAL_IMAGE_MODE, grid, nullptr, script));
                ProjectData project;
                EXPECT_TRUE(ProjectSerializer::loadFromFile(path, &project));
                return project;
            }

            // Ouvre saved.projetpolyptik par le bouton openButton du dialogue (« Ouvrir » par défaut), puis attend la fin du
            // chargement des résultats. Délai écoulé : le dialogue encore ouvert est refusé, pour que le test échoue au
            // lieu de bloquer.
            bool openSavedProject(MainWindow& window, bool& complete, bool& resumeButtonVisible,
                                  const QString& openButton = QStringLiteral("Ouvrir")) const {
                auto* runner = window.findChild<PipelineRunnerClass*>();
                if (runner == nullptr) return false;
                bool loaded = false;
                QEventLoop loop;
                QObject::connect(runner, &PipelineRunnerClass::savedResultsLoaded, &loop,
                                 [&](bool success, bool isComplete, const QString&) {
                    loaded = success;
                    complete = isComplete;
                    loop.quit();
                });
                QTimer chooseOpen;
                QObject::connect(&chooseOpen, &QTimer::timeout, [&]() {
                    auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                    if (dialog == nullptr) return;
                    const auto buttons = dialog->findChildren<QPushButton*>();
                    for (auto* button : buttons)
                        if (button->text() == QStringLiteral("Ouvrir et reprendre")) resumeButtonVisible = !button->isHidden();
                    for (auto* button : buttons) {
                        if (button->text() != openButton) continue;
                        chooseOpen.stop();
                        button->click();
                        return;
                    }
                });
                chooseOpen.start(1);
                const QString path = QString::fromStdString(IONs::pathToUtf8(rootDirectory / "saved.projetpolyptik"));
                if (!QMetaObject::invokeMethod(&window, "applyLoadedProject", Qt::QueuedConnection, Q_ARG(QString, path)))
                    return false;
                QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &loop, [&]() {
                    if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) dialog->reject();
                    loop.quit();
                });
                loop.exec();
                return loaded;
            }

            // Rouvre saved.projetpolyptik, clique sur « Tout lancer » et appelle onStep à chaque étape du calcul en cours.
            bool runReopenedProject(MainWindow& window, const std::function<void(int)>& onStep) const {
                bool complete = false;
                bool resumeButtonVisible = false;
                auto* runner = window.findChild<PipelineRunnerClass*>();
                auto* runButton = window.findChild<QPushButton*>(QStringLiteral("runPipelineButton"));
                if (runner == nullptr || runButton == nullptr || !openSavedProject(window, complete, resumeButtonVisible))
                    return false;
                bool succeeded = false;
                QEventLoop loop;
                const QMetaObject::Connection stepConnection = QObject::connect(
                    runner, &PipelineRunnerClass::stepChanged, &loop, [&onStep](int step, const QString&) { onStep(step); });
                QObject::connect(runner, &PipelineRunnerClass::runSucceeded, &loop, [&succeeded]() { succeeded = true; });
                QObject::connect(runner, &PipelineRunnerClass::runFinished, &loop, &QEventLoop::quit);
                QStringList unexpectedModals;
                QTimer dismissUnexpectedModal;
                QObject::connect(&dismissUnexpectedModal, &QTimer::timeout,
                                 [&unexpectedModals]() { recordAndCloseUnexpectedModal(unexpectedModals); });
                dismissUnexpectedModal.start(UNEXPECTED_MODAL_POLL_MS);
                QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &loop, &QEventLoop::quit);
                runButton->click();
                loop.exec();
                QObject::disconnect(stepConnection);
                return succeeded && unexpectedModals.isEmpty();
            }

            // Appelle start, qui lance un calcul (rien si un calcul tourne déjà), et attend sa fin. Faux si le calcul
            // échoue, n'arrive pas à terme ou ouvre un dialogue.
            static bool waitForRun(MainWindow& window, const std::function<void()>& start) {
                auto* runner = window.findChild<PipelineRunnerClass*>();
                if (runner == nullptr) return false;
                bool succeeded = false;
                QEventLoop loop;
                QObject::connect(runner, &PipelineRunnerClass::runSucceeded, &loop, [&succeeded]() { succeeded = true; });
                QObject::connect(runner, &PipelineRunnerClass::runFinished, &loop, &QEventLoop::quit);
                QStringList unexpectedModals;
                QTimer dismissUnexpectedModal;
                QObject::connect(&dismissUnexpectedModal, &QTimer::timeout,
                                 [&unexpectedModals]() { recordAndCloseUnexpectedModal(unexpectedModals); });
                dismissUnexpectedModal.start(UNEXPECTED_MODAL_POLL_MS);
                QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &loop, &QEventLoop::quit);
                start();
                loop.exec();
                return succeeded && unexpectedModals.isEmpty();
            }

            // Calcul complet de saved.projetpolyptik, puis une correction cohérente avec le décalage des tuiles, ajoutée après
            // ce calcul et enregistrée avec le projet : les résultats du cache ne l'appliquent pas encore.
            bool runThenSavePendingCorrection(MainWindow& window, FrontendNs::ManualCorrection& correction) const {
                if (!runReopenedProject(window, [](int) {})) return false;
                auto* grid = window.findChild<ProjectGrid*>();
                auto* menu = window.findChild<MenuBarManager*>();
                if (grid == nullptr || menu == nullptr) return false;
                correction = makeManualCorrection();
                correction.pointsInA.front()[0] += FULL_PIPELINE_TILE_SHIFT;
                auto choices = grid->state().pipelineChoices;
                choices.manualCorrections.push_back(correction);
                grid->setPipelineChoices(choices);
                emit menu->saveProjectRequested();
                return true;
            }

            std::map<fs::path, fs::file_time_type> fileTimes() const {
                std::map<fs::path, fs::file_time_type> times;
                for (const auto& entry : fs::recursive_directory_iterator(rootDirectory))
                    if (entry.is_regular_file()) times.emplace(entry.path(), entry.last_write_time());
                return times;
            }

    };

}

TEST_F(PipelineWorkerTestClass, ReopenCompletedProjectRestoresResultsWithoutRunningOrWriting) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    PipelineWorkerClass initial;
    PipelineResults expected;
    QImage expectedPreview;
    QObject::connect(&initial, &PipelineWorkerClass::resultsReady,
                     [&](const PipelineResults& results) { expected = results; });
    QObject::connect(&initial, &PipelineWorkerClass::pipelineFinished,
                     [&](bool success, const QString&, const QImage& preview) {
        EXPECT_TRUE(success);
        expectedPreview = preview;
    });
    initial.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    ASSERT_FALSE(expected.pairs.isEmpty());
    const auto project = saveAndReopen(script);
    const auto before = fileTimes();
    const auto summary = ProjectSerializer::summarize(project);
    ASSERT_TRUE(summary.isComplete) << summary.text().toStdString();
    EXPECT_FALSE(summary.canResume);
    EXPECT_EQ(summary.restoredStepCount, TOTAL_PIPELINE_STEPS);
    PipelineRunnerClass reopened;
    bool loaded = false;
    bool started = false;
    bool receivedResults = false;
    bool receivedPreview = false;
    bool receivedLayers = false;
    QEventLoop loop;
    QObject::connect(&reopened, &PipelineRunnerClass::runStarted, [&]() { started = true; });
    QObject::connect(&reopened, &PipelineRunnerClass::resultsReady, [&](const PipelineResults& results) {
        receivedResults = true;
        ASSERT_FALSE(results.pairs.isEmpty());
        EXPECT_FALSE(results.seams.isEmpty());
        EXPECT_EQ(results.tiles.size(), 2);
        EXPECT_EQ(results.pairs.front().pointsInA, expected.pairs.front().pointsInA);
        EXPECT_EQ(results.pairs.front().status, expected.pairs.front().status);
        EXPECT_EQ(results.pairs.front().statusReason, expected.pairs.front().statusReason);
        EXPECT_EQ(results.pairs.front().nccScore, expected.pairs.front().nccScore);
        EXPECT_EQ(results.seams.lines, expected.seams.lines);
    });
    QObject::connect(&reopened, &PipelineRunnerClass::savedPreviewReady,
                     [&](const QImage& image) { receivedPreview = true; EXPECT_EQ(image, expectedPreview); });
    QObject::connect(&reopened, &PipelineRunnerClass::imageLayersReady,
                     [&](const QVector<ImageLayer>& layers, const QRectF& bounds) {
        receivedLayers = !layers.isEmpty() && !bounds.isEmpty();
    });
    QObject::connect(&reopened, &PipelineRunnerClass::savedResultsLoaded,
                     [&](bool success, bool complete, const QString& error) {
        loaded = true;
        EXPECT_TRUE(success) << error.toStdString();
        EXPECT_TRUE(complete);
        loop.quit();
    });
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &loop, [&]() {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) dialog->reject();
        loop.quit();
    });
    reopened.loadSavedResults(QString::fromStdString(summary.backendScript.dump()));
    loop.exec();
    EXPECT_TRUE(loaded);
    EXPECT_TRUE(receivedResults && receivedPreview && receivedLayers);
    EXPECT_FALSE(started);
    EXPECT_FALSE(reopened.isBusy());
    EXPECT_EQ(fileTimes(), before);
}

TEST_F(PipelineWorkerTestClass, ReopenPartialProjectLoadsPairsBeforeResumingRemainingSteps) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    PipelineWorkerClass initial;
    QObject::connect(&initial, &PipelineWorkerClass::stepCompleted,
                     [&](int step, int, const QString&) { if (step == 3) initial.requestPause(); });
    initial.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    const auto summary = ProjectSerializer::summarize(saveAndReopen(script));
    ASSERT_FALSE(summary.isComplete);
    ASSERT_TRUE(summary.canResume) << summary.text().toStdString();
    ASSERT_EQ(summary.restoredStepCount, 3);
    PipelineWorkerClass reopened;
    bool loaded = false;
    QObject::connect(&reopened, &PipelineWorkerClass::savedResultsLoaded,
                     [&](bool success, bool complete, const QString&) { loaded = success && !complete; });
    QObject::connect(&reopened, &PipelineWorkerClass::resultsReady, [&](const PipelineResults& results) {
        EXPECT_FALSE(results.pairs.isEmpty());
    });
    const auto before = fileTimes();
    reopened.loadSavedResults(QString::fromStdString(summary.backendScript.dump()));
    EXPECT_TRUE(loaded);
    EXPECT_EQ(fileTimes(), before);
    std::vector<int> executed;
    QObject::connect(&reopened, &PipelineWorkerClass::stepCompleted,
                     [&](int step, int, const QString&) { executed.push_back(step); });
    reopened.runPipeline(QString::fromStdString(summary.backendScript.dump()), QString(), true, true);
    EXPECT_EQ(executed, (std::vector<int>{4, 5, 6}));
    EXPECT_TRUE(fs::exists(outputDirectory / "mosaic.tif"));
}

TEST_F(PipelineWorkerTestClass, MissingCheckpointOutputRestoresPrefixAndRecalculatesFromDamagedStep) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    PipelineWorkerClass initial;
    initial.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    ASSERT_TRUE(fs::remove(checkpointDirectory / "01_phase-correlation" / "matches.json"));
    const auto summary = ProjectSerializer::summarize(saveAndReopen(script));
    // Le résumé ne lit que les manifestes : la sortie manquante n'apparaît qu'au chargement, dans le worker.
    EXPECT_EQ(summary.restoredStepCount, static_cast<int>(TOTAL_PIPELINE_STEPS));
    PipelineWorkerClass reopened;
    bool loadedPrefix = false;
    bool loadedComplete = true;
    QObject::connect(&reopened, &PipelineWorkerClass::resultsReady, [&](const PipelineResults& results) {
        loadedPrefix = loadedPrefix || (results.tiles.size() == 2 && results.pairs.isEmpty());
    });
    QObject::connect(&reopened, &PipelineWorkerClass::savedResultsLoaded,
                     [&](bool, bool complete, const QString&) { loadedComplete = complete; });
    reopened.loadSavedResults(QString::fromStdString(summary.backendScript.dump()));
    EXPECT_TRUE(loadedPrefix);
    EXPECT_FALSE(loadedComplete);
    std::vector<int> executed;
    QObject::connect(&reopened, &PipelineWorkerClass::stepCompleted,
                     [&](int step, int, const QString&) { executed.push_back(step); });
    reopened.runPipeline(QString::fromStdString(summary.backendScript.dump()), QString(), true, true);
    EXPECT_EQ(executed, (std::vector<int>{2, 3, 4, 5, 6}));
}

// Disque des photos débranché pendant une reprise : l'import échoue, mais l'historique et les checkpoints restent.
// Une fois le dossier revenu, la reprise retrouve tout sans rien recalculer.
TEST_F(PipelineWorkerTestClass, FailedResumeKeepsHistoryUntilTheImagesAreBack) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    const QString scriptText = QString::fromStdString(script.dump());
    PipelineWorkerClass initial;
    initial.runPipeline(scriptText, QString(), true, false);

    const fs::path unpluggedDirectory = rootDirectory / "unplugged";
    fs::rename(tilesDirectory, unpluggedDirectory);
    PipelineWorkerClass failing;
    int failedStep = 0;
    QObject::connect(&failing, &PipelineWorkerClass::pipelineFailed,
                     [&](int step, const QString&, const QString&) { failedStep = step; });
    failing.runPipeline(scriptText, QString(), true, true);
    EXPECT_EQ(failedStep, 1);
    Json saved;
    std::ifstream(checkpointDirectory / "run.json") >> saved;
    EXPECT_EQ(saved.at("run").at("completedSteps").size(), TOTAL_PIPELINE_STEPS);

    fs::rename(unpluggedDirectory, tilesDirectory);
    PipelineWorkerClass resumed;
    std::vector<int> executed;
    bool succeeded = false;
    QObject::connect(&resumed, &PipelineWorkerClass::stepCompleted,
                     [&](int step, int, const QString&) { executed.push_back(step); });
    QObject::connect(&resumed, &PipelineWorkerClass::pipelineFinished,
                     [&](bool success, const QString&, const QImage&) { succeeded = success; });
    resumed.runPipeline(scriptText, QString(), true, true);
    EXPECT_TRUE(succeeded);
    EXPECT_TRUE(executed.empty());
}

// Supprimer l'image fusionnée change l'empreinte du step fusion : le projet n'est plus terminé et la reprise
// recalcule fusion et export.
TEST_F(PipelineWorkerTestClass, MissingFusedMosaicMakesProjectResumableFromFusion) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    PipelineWorkerClass initial;
    initial.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    ASSERT_TRUE(fs::remove(cacheFor(tilesDirectory) / "mosaic" / "mosaic_image.tif"));
    const auto summary = ProjectSerializer::summarize(saveAndReopen(script));
    EXPECT_FALSE(summary.isComplete);
    EXPECT_TRUE(summary.canResume) << summary.text().toStdString();
    EXPECT_EQ(summary.restoredStepCount, 4);
    PipelineWorkerClass reopened;
    std::vector<int> executed;
    QObject::connect(&reopened, &PipelineWorkerClass::stepCompleted,
                     [&](int step, int, const QString&) { executed.push_back(step); });
    reopened.runPipeline(QString::fromStdString(summary.backendScript.dump()), QString(), true, true);
    EXPECT_EQ(executed, (std::vector<int>{5, 6}));
}

// MainWindow lance la reprise depuis savedResultsLoaded (resumeLoadedProject) : le runner doit l'accepter.
TEST_F(PipelineWorkerTestClass, AsyncReopenPublishesPartialResultsBeforeStartingRequestedResume) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    PipelineWorkerClass initial;
    QObject::connect(&initial, &PipelineWorkerClass::stepCompleted,
                     [&](int step, int, const QString&) { if (step == 3) initial.requestPause(); });
    initial.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    const auto summary = ProjectSerializer::summarize(saveAndReopen(script));
    ASSERT_TRUE(summary.canResume);
    PipelineRunnerClass reopened;
    bool loaded = false;
    bool started = false;
    bool finished = false;
    QEventLoop loop;
    const QString savedScript = QString::fromStdString(summary.backendScript.dump());
    QObject::connect(&reopened, &PipelineRunnerClass::savedResultsLoaded,
                     [&](bool success, bool complete, const QString&) {
        loaded = success && !complete;
        reopened.setScriptJson(savedScript);
        reopened.startRun(1, true);
    });
    QObject::connect(&reopened, &PipelineRunnerClass::runStarted, [&]() {
        EXPECT_TRUE(loaded);
        started = true;
    });
    QObject::connect(&reopened, &PipelineRunnerClass::runFinished, [&]() { finished = true; loop.quit(); });
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &loop, &QEventLoop::quit);
    reopened.loadSavedResults(savedScript);
    loop.exec();
    EXPECT_TRUE(loaded && started && finished);
    EXPECT_TRUE(fs::exists(outputDirectory / "mosaic.tif"));
}

TEST_F(PipelineWorkerTestClass, OpenButtonRestoresCompletedProjectViewsAndHidesResume) {
    writeFullPipelineTiles(tilesDirectory);
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    PipelineWorkerClass initial;
    initial.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    saveAndReopen(script);
    MainWindow window;
    bool complete = false;
    bool resumeButtonVisible = true;
    ASSERT_TRUE(openSavedProject(window, complete, resumeButtonVisible));
    EXPECT_TRUE(complete);
    EXPECT_FALSE(resumeButtonVisible);
    auto* canvas = window.findChild<ArtworkCanvas*>();
    ASSERT_NE(canvas, nullptr);
    EXPECT_FALSE(canvas->mosaicPreview().isNull());
    for (int mode = 2; mode <= FINAL_IMAGE_MODE; ++mode) {
        auto* button = window.findChild<QPushButton*>(QStringLiteral("mode%1").arg(mode));
        ASSERT_NE(button, nullptr);
        EXPECT_TRUE(button->isEnabled());
    }
    EXPECT_TRUE(window.findChild<QPushButton*>(QStringLiteral("mode4"))->isChecked());

    auto *alignment = window.findChild<AlignmentTab *>();
    auto *grid = window.findChild<ProjectGrid *>();
    auto *table = window.findChild<QTableWidget *>(QStringLiteral("pairTable"));
    auto *pairMode = window.findChild<QPushButton *>(QStringLiteral("mode2"));
    auto *finalMode = window.findChild<QPushButton *>(QStringLiteral("mode4"));
    ASSERT_NE(alignment, nullptr);
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(table, nullptr);
    ASSERT_NE(pairMode, nullptr);
    ASSERT_NE(finalMode, nullptr);
    const int pairCount = table->rowCount();
    ASSERT_GT(pairCount, 0);

    pairMode->click();
    emit alignment->manualOffsetApplied(0, 318.0, 1.0);

    EXPECT_EQ(grid->state().pipelineChoices.manualCorrections.size(), 1U);
    EXPECT_EQ(table->rowCount(), pairCount);
    EXPECT_TRUE(pairMode->isChecked());
    // Une correction ne périme pas les résultats : l'image finale reste consultable, à recalculer (#396).
    EXPECT_TRUE(finalMode->isEnabled());
    EXPECT_FALSE(canvas->mosaicPreview().isNull());

    auto *recalculate = alignment->findChild<QPushButton *>(QStringLiteral("recalculatePairsButton"));
    ASSERT_NE(recalculate, nullptr);
    FrontendUtils::PairAlignmentInfo originalPair;
    originalPair.pairIndex = 0;
    emit alignment->manualPairEditReverted(0, originalPair, {});
    EXPECT_TRUE(grid->state().pipelineChoices.manualCorrections.empty());
    // La correction retirée, les choix sont de nouveau ceux de l'image affichée : rien à recalculer (#289).
    EXPECT_TRUE(recalculate->parentWidget()->isHidden());

    auto *runner = window.findChild<PipelineRunnerClass *>();
    ASSERT_NE(runner, nullptr);
    // Un échec émet runFinished sans runSucceeded ; un arrêt émet runCancelled : Recalculer reste disponible.
    emit runner->runScheduled();
    emit runner->runStarted();
    emit runner->runFinished();
    EXPECT_FALSE(recalculate->parentWidget()->isHidden());

    emit runner->runScheduled();
    emit runner->runStarted();
    emit runner->runCancelled();
    EXPECT_FALSE(recalculate->parentWidget()->isHidden());

    // Cliquer sur Recalculer valide automatiquement la grille et lance le calcul sans popup de validation.
    ASSERT_FALSE(grid->state().gridValidated);
    bool scheduled = false;
    bool succeeded = false;
    QString failureMessage;
    QEventLoop recalculateLoop;
    QObject::connect(runner, &PipelineRunnerClass::runScheduled, &window, [&scheduled]() { scheduled = true; });
    QObject::connect(runner, &PipelineRunnerClass::runSucceeded, &window, [&succeeded]() { succeeded = true; });
    QObject::connect(runner, &PipelineRunnerClass::runFailed, &window,
                     [&failureMessage](int, const QString &step, const QString &reason) {
                         failureMessage = step + QStringLiteral(": ") + reason;
                     });
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &recalculateLoop, &QEventLoop::quit);
    QStringList unexpectedModals;
    QTimer dismissUnexpectedModal;
    QObject::connect(&dismissUnexpectedModal, &QTimer::timeout,
                     [&unexpectedModals]() { recordAndCloseUnexpectedModal(unexpectedModals); });
    dismissUnexpectedModal.start(UNEXPECTED_MODAL_POLL_MS);
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &recalculateLoop, &QEventLoop::quit);
    recalculate->click();
    EXPECT_TRUE(grid->state().gridValidated);
    EXPECT_TRUE(scheduled);
    recalculateLoop.exec();
    dismissUnexpectedModal.stop();
    EXPECT_TRUE(unexpectedModals.isEmpty()) << unexpectedModals.join(QStringLiteral(", ")).toStdString();
    EXPECT_TRUE(failureMessage.isEmpty()) << failureMessage.toStdString();
    EXPECT_TRUE(succeeded);
    EXPECT_TRUE(recalculate->parentWidget()->isHidden());
}

// Points ajoutés pendant un calcul (#396) : le calcul garde son image finale au lieu de la déclarer périmée, la relance
// reste grisée tant qu'il tourne, puis les corrections restent à appliquer.
TEST_F(PipelineWorkerTestClass, CorrectionAddedDuringRunKeepsFinalImageAndStaysToApply) {
    writeFullPipelineTiles(tilesDirectory);
    saveAndReopen(makeScript(tilesDirectory, outputDirectory, checkpointDirectory));
    MainWindow window;
    auto *grid = window.findChild<ProjectGrid *>();
    auto *recalculate = window.findChild<QPushButton *>(QStringLiteral("recalculatePairsButton"));
    auto *canvas = window.findChild<ArtworkCanvas *>();
    auto *alignment = window.findChild<AlignmentTab *>();
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(recalculate, nullptr);
    ASSERT_NE(canvas, nullptr);
    ASSERT_NE(alignment, nullptr);

    // isEnabledTo(alignment) : l'état du bouton lui-même. En mode Image finale, l'onglet Paire entier est désactivé
    // (MainWindow::setMode), ce qui rend isEnabled() faux quel que soit l'état du bouton.
    bool edited = false;
    bool relaunchEnabledDuringRun = true;
    ASSERT_TRUE(runReopenedProject(window, [&](int step) {
        if (edited || step < 2)
            return;
        edited = true;
        FrontendNs::PipelineChoices choices = grid->state().pipelineChoices;
        choices.manualCorrections.push_back(makeManualCorrection());
        grid->setPipelineChoices(choices);
        relaunchEnabledDuringRun = recalculate->isEnabledTo(alignment);
    }));

    ASSERT_TRUE(edited);
    EXPECT_FALSE(relaunchEnabledDuringRun);
    EXPECT_FALSE(canvas->mosaicPreview().isNull());
    EXPECT_TRUE(window.findChild<QPushButton *>(QStringLiteral("mode4"))->isEnabled());
    EXPECT_TRUE(recalculate->isEnabledTo(alignment));
    EXPECT_FALSE(recalculate->parentWidget()->isHidden());
    EXPECT_EQ(recalculate->text(), QStringLiteral("Appliquer et recalculer"));

    // La retirer après le calcul ramène aux choix de l'image affichée : rien à recalculer (#289).
    FrontendNs::PipelineChoices choices = grid->state().pipelineChoices;
    choices.manualCorrections.clear();
    grid->setPipelineChoices(choices);
    EXPECT_TRUE(recalculate->parentWidget()->isHidden());
    EXPECT_FALSE(canvas->mosaicPreview().isNull());
}

// Une correction ajoutée puis retirée pendant le calcul ramène les choix à ceux de son script : rien à recalculer.
TEST_F(PipelineWorkerTestClass, CorrectionAddedThenRemovedDuringRunLeavesNothingToRecalculate) {
    writeFullPipelineTiles(tilesDirectory);
    saveAndReopen(makeScript(tilesDirectory, outputDirectory, checkpointDirectory));
    MainWindow window;
    auto *grid = window.findChild<ProjectGrid *>();
    auto *recalculate = window.findChild<QPushButton *>(QStringLiteral("recalculatePairsButton"));
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(recalculate, nullptr);

    FrontendNs::PipelineChoices original;
    int editStep = 0;
    ASSERT_TRUE(runReopenedProject(window, [&](int step) {
        if (step < 2 || step == editStep)
            return;
        if (editStep == 0) {
            original = grid->state().pipelineChoices;
            FrontendNs::PipelineChoices choices = original;
            choices.manualCorrections.push_back(makeManualCorrection());
            grid->setPipelineChoices(choices);
            editStep = step;
        } else if (grid->state().pipelineChoices.manualCorrections.size() == 1) {
            grid->setPipelineChoices(original);
        }
    }));

    ASSERT_NE(editStep, 0);
    EXPECT_TRUE(grid->state().pipelineChoices.manualCorrections.empty());
    EXPECT_TRUE(recalculate->parentWidget()->isHidden());
}

TEST_F(PipelineWorkerTestClass, ReopenedMosaicKeepsPendingCorrectionAndRecalculationAppliesIt) {
    writeFullPipelineTiles(tilesDirectory);
    saveAndReopen(makeScript(tilesDirectory, outputDirectory, checkpointDirectory));
    auto correction = makeManualCorrection();
    correction.pointsInA.front()[0] += FULL_PIPELINE_TILE_SHIFT;

    {
        MainWindow window;
        auto *grid = window.findChild<ProjectGrid *>();
        ASSERT_NE(grid, nullptr);
        bool edited = false;
        ASSERT_TRUE(runReopenedProject(window, [&](int step) {
            if (edited || step < 2)
                return;
            auto choices = grid->state().pipelineChoices;
            choices.manualCorrections.push_back(correction);
            grid->setPipelineChoices(choices);
            edited = true;
        }));
        ASSERT_TRUE(edited);
        auto *menu = window.findChild<MenuBarManager *>();
        ASSERT_NE(menu, nullptr);
        emit menu->saveProjectRequested();
    }

    MainWindow reopened;
    bool complete = false;
    bool resumeVisible = false;
    ASSERT_TRUE(openSavedProject(reopened, complete, resumeVisible));
    EXPECT_TRUE(complete);
    EXPECT_TRUE(resumeVisible);
    auto *canvas = reopened.findChild<ArtworkCanvas *>();
    auto *grid = reopened.findChild<ProjectGrid *>();
    auto *pairMode = reopened.findChild<QPushButton *>(QStringLiteral("mode2"));
    auto *recalculate = reopened.findChild<QPushButton *>(QStringLiteral("recalculatePairsButton"));
    auto *runner = reopened.findChild<PipelineRunnerClass *>();
    ASSERT_NE(canvas, nullptr);
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(pairMode, nullptr);
    ASSERT_NE(recalculate, nullptr);
    ASSERT_NE(runner, nullptr);
    EXPECT_FALSE(canvas->mosaicPreview().isNull());
    EXPECT_EQ(grid->state().pipelineChoices.manualCorrections,
              (std::vector<FrontendNs::ManualCorrection>{correction}));
    ASSERT_TRUE(pairMode->isEnabled());
    pairMode->click();
    ASSERT_TRUE(recalculate->isEnabled());
    EXPECT_FALSE(recalculate->parentWidget()->isHidden());
    EXPECT_EQ(recalculate->text(), QStringLiteral("Appliquer et recalculer"));

    bool succeeded = false;
    bool pointApplied = false;
    QEventLoop loop;
    QObject::connect(runner, &PipelineRunnerClass::runSucceeded, &loop, [&]() { succeeded = true; });
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &loop, &QEventLoop::quit);
    QObject::connect(runner, &PipelineRunnerClass::resultsReady, &loop, [&](const PipelineResults &results) {
        for (const auto &pair : results.pairs) {
            if (pair.tileIndexA == correction.tileIdA && pair.tileIndexB == correction.tileIdB)
                pointApplied = pair.status == FrontendUtils::PairStatus::Validated && pair.totalMatches == 1;
        }
    });
    QStringList unexpectedModals;
    QTimer handleModal;
    QObject::connect(&handleModal, &QTimer::timeout, [&]() {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (dialog == nullptr)
            return;
        for (auto *button : dialog->findChildren<QPushButton *>()) {
            if (button->text() == QStringLiteral("Lancer")) {
                button->click();
                return;
            }
        }
        recordAndCloseUnexpectedModal(unexpectedModals);
    });
    handleModal.start(UNEXPECTED_MODAL_POLL_MS);
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &loop, &QEventLoop::quit);
    recalculate->click();
    ASSERT_TRUE(runner->isRunning());
    loop.exec();

    EXPECT_TRUE(unexpectedModals.isEmpty()) << unexpectedModals.join(QStringLiteral(", ")).toStdString();
    EXPECT_TRUE(succeeded);
    EXPECT_TRUE(pointApplied);
    EXPECT_FALSE(canvas->mosaicPreview().isNull());
    EXPECT_EQ(recalculate->text(), QStringLiteral("Recalculer"));
}

// Point ajouté après la fin du calcul puis enregistré : la réouverture relit les résultats du cache (mosaïque comprise)
// avec le script qui les a produits, et le point reste à appliquer.
TEST_F(PipelineWorkerTestClass, CorrectionAddedAfterRunIsPendingAfterReopening) {
    writeFullPipelineTiles(tilesDirectory);
    saveAndReopen(makeScript(tilesDirectory, outputDirectory, checkpointDirectory));
    FrontendNs::ManualCorrection correction;
    {
        MainWindow window;
        ASSERT_TRUE(runThenSavePendingCorrection(window, correction));
        // Dans la session aussi, le point ajouté après le calcul laisse la mosaïque et l'export disponibles.
        auto *canvas = window.findChild<ArtworkCanvas *>();
        auto *finalMode = window.findChild<QPushButton *>(QStringLiteral("mode4"));
        ASSERT_NE(canvas, nullptr);
        ASSERT_NE(finalMode, nullptr);
        EXPECT_FALSE(canvas->mosaicPreview().isNull());
        EXPECT_TRUE(finalMode->isEnabled());
    }

    MainWindow reopened;
    bool complete = false;
    bool resumeVisible = false;
    ASSERT_TRUE(openSavedProject(reopened, complete, resumeVisible));
    EXPECT_TRUE(complete);
    EXPECT_TRUE(resumeVisible);
    auto *canvas = reopened.findChild<ArtworkCanvas *>();
    auto *grid = reopened.findChild<ProjectGrid *>();
    auto *alignment = reopened.findChild<AlignmentTab *>();
    auto *pairMode = reopened.findChild<QPushButton *>(QStringLiteral("mode2"));
    auto *recalculate = reopened.findChild<QPushButton *>(QStringLiteral("recalculatePairsButton"));
    ASSERT_NE(canvas, nullptr);
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(alignment, nullptr);
    ASSERT_NE(pairMode, nullptr);
    ASSERT_NE(recalculate, nullptr);
    EXPECT_FALSE(canvas->mosaicPreview().isNull());
    EXPECT_EQ(grid->state().pipelineChoices.manualCorrections,
              (std::vector<FrontendNs::ManualCorrection>{correction}));
    ASSERT_TRUE(pairMode->isEnabled());
    pairMode->click();
    EXPECT_TRUE(recalculate->isEnabledTo(alignment));
    EXPECT_FALSE(recalculate->parentWidget()->isHidden());
    EXPECT_EQ(recalculate->text(), QStringLiteral("Appliquer et recalculer"));
}

// « Ouvrir et reprendre » sur ce même projet : le calcul repart des choix actuels en réutilisant les checkpoints encore
// valables, et le point est appliqué.
TEST_F(PipelineWorkerTestClass, ResumingReopenedProjectAppliesPendingCorrection) {
    writeFullPipelineTiles(tilesDirectory);
    saveAndReopen(makeScript(tilesDirectory, outputDirectory, checkpointDirectory));
    FrontendNs::ManualCorrection correction;
    {
        MainWindow window;
        ASSERT_TRUE(runThenSavePendingCorrection(window, correction));
    }

    MainWindow reopened;
    bool complete = false;
    bool resumeVisible = false;
    ASSERT_TRUE(openSavedProject(reopened, complete, resumeVisible, QStringLiteral("Ouvrir et reprendre")));
    auto *runner = reopened.findChild<PipelineRunnerClass *>();
    ASSERT_NE(runner, nullptr);
    ASSERT_TRUE(runner->isRunning());
    ASSERT_TRUE(waitForRun(reopened, []() {}));

    auto *canvas = reopened.findChild<ArtworkCanvas *>();
    auto *recalculate = reopened.findChild<QPushButton *>(QStringLiteral("recalculatePairsButton"));
    ASSERT_NE(canvas, nullptr);
    ASSERT_NE(recalculate, nullptr);
    EXPECT_FALSE(canvas->mosaicPreview().isNull());
    EXPECT_EQ(recalculate->text(), QStringLiteral("Recalculer"));
}

// Ctrl+S pendant la lecture des résultats d'un projet rouvert : l'enregistrement garde le script des résultats du cache,
// sans quoi la réouverture suivante ne relirait plus la mosaïque.
TEST_F(PipelineWorkerTestClass, SavingWhileResultsLoadKeepsTheirConfiguration) {
    writeFullPipelineTiles(tilesDirectory);
    saveAndReopen(makeScript(tilesDirectory, outputDirectory, checkpointDirectory));
    FrontendNs::ManualCorrection correction;
    {
        MainWindow window;
        ASSERT_TRUE(runThenSavePendingCorrection(window, correction));
    }

    MainWindow reopened;
    auto *runner = reopened.findChild<PipelineRunnerClass *>();
    auto *menu = reopened.findChild<MenuBarManager *>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(menu, nullptr);
    bool savedDuringLoad = false;
    QObject::connect(runner, &PipelineRunnerClass::statusChanged, &reopened, [&](const QString &status) {
        if (savedDuringLoad || !runner->isBusy() || !status.startsWith(QStringLiteral("Chargement des résultats")))
            return;
        savedDuringLoad = true;
        emit menu->saveProjectRequested();
    });
    bool complete = false;
    bool resumeVisible = false;
    ASSERT_TRUE(openSavedProject(reopened, complete, resumeVisible));
    ASSERT_TRUE(savedDuringLoad);

    ProjectData saved;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(
        QString::fromStdString(IONs::pathToUtf8(rootDirectory / "saved.projetpolyptik")), &saved));
    EXPECT_TRUE(saved.resultsConfiguration.script.is_object());
    EXPECT_TRUE(saved.resultsConfiguration.choices.manualCorrections.empty());
    EXPECT_EQ(saved.gridState.pipelineChoices.manualCorrections,
              (std::vector<FrontendNs::ManualCorrection>{correction}));
}

// Grille changée pendant la lecture des résultats : ceux-ci sont périmés, et l'enregistrement qui suit ne doit plus
// annoncer le script qui les a produits (la réouverture relirait une mosaïque de l'ancienne grille).
TEST_F(PipelineWorkerTestClass, GridChangedWhileResultsLoadDropsTheirConfiguration) {
    writeFullPipelineTiles(tilesDirectory);
    saveAndReopen(makeScript(tilesDirectory, outputDirectory, checkpointDirectory));
    FrontendNs::ManualCorrection correction;
    {
        MainWindow window;
        ASSERT_TRUE(runThenSavePendingCorrection(window, correction));
    }

    MainWindow reopened;
    auto *runner = reopened.findChild<PipelineRunnerClass *>();
    auto *grid = reopened.findChild<ProjectGrid *>();
    auto *menu = reopened.findChild<MenuBarManager *>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(menu, nullptr);
    bool gridChangedDuringLoad = false;
    QObject::connect(runner, &PipelineRunnerClass::statusChanged, &reopened, [&](const QString &status) {
        if (gridChangedDuringLoad || !runner->isBusy() || !status.startsWith(QStringLiteral("Chargement des résultats")))
            return;
        gridChangedDuringLoad = true;
        grid->swapGridTiles(0, 1);
    });
    bool complete = false;
    bool resumeVisible = false;
    ASSERT_TRUE(openSavedProject(reopened, complete, resumeVisible));
    ASSERT_TRUE(gridChangedDuringLoad);
    auto *canvas = reopened.findChild<ArtworkCanvas *>();
    ASSERT_NE(canvas, nullptr);
    EXPECT_TRUE(canvas->mosaicPreview().isNull());

    emit menu->saveProjectRequested();
    ProjectData saved;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(
        QString::fromStdString(IONs::pathToUtf8(rootDirectory / "saved.projetpolyptik")), &saved));
    EXPECT_TRUE(saved.resultsConfiguration.script.is_null());
}

// Projet rouvert dont un checkpoint précédant manual-matches est illisible : « Appliquer et recalculer » ne peut pas
// partir de manual-matches (le backend le refuse) et reprend donc au premier step à refaire.
TEST_F(PipelineWorkerTestClass, RelaunchWithCorrectionsAfterDamagedPrefixRestartsAtFirstInvalidStep) {
    writeFullPipelineTiles(tilesDirectory);
    saveAndReopen(makeScript(tilesDirectory, outputDirectory, checkpointDirectory));
    FrontendNs::ManualCorrection correction;
    {
        MainWindow window;
        ASSERT_TRUE(runThenSavePendingCorrection(window, correction));
    }
    // Les dossiers de checkpoint sont nommés <rang>_<step> : celui de la corrélation de phase précède manual-matches.
    const std::string suffix = "_phase-correlation";
    bool removedManifest = false;
    for (const auto &entry : fs::directory_iterator(cacheFor(tilesDirectory) / "checkpoints")) {
        const std::string name = IONs::pathToUtf8(entry.path().filename());
        if (entry.is_directory() && name.size() > suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0)
            removedManifest = fs::remove(entry.path() / "manifest.json");
    }
    ASSERT_TRUE(removedManifest);

    MainWindow reopened;
    bool complete = true;
    bool resumeVisible = false;
    ASSERT_TRUE(openSavedProject(reopened, complete, resumeVisible));
    EXPECT_FALSE(complete);
    auto *alignment = reopened.findChild<AlignmentTab *>();
    ASSERT_NE(alignment, nullptr);
    ASSERT_TRUE(waitForRun(reopened, [alignment]() { emit alignment->relaunchWithCorrectionsRequested(); }));

    auto *canvas = reopened.findChild<ArtworkCanvas *>();
    auto *recalculate = reopened.findChild<QPushButton *>(QStringLiteral("recalculatePairsButton"));
    ASSERT_NE(canvas, nullptr);
    ASSERT_NE(recalculate, nullptr);
    EXPECT_FALSE(canvas->mosaicPreview().isNull());
    EXPECT_EQ(recalculate->text(), QStringLiteral("Recalculer"));
}

// Point enregistré en attente, puis appliqué par un recalcul que le projet n'a pas enregistré : run.json suit alors les
// choix du projet, pas les résultats enregistrés, et la réouverture ne demande plus de recalcul.
TEST_F(PipelineWorkerTestClass, RecalculationFinishedAfterSavingLeavesNothingPendingAfterReopening) {
    writeFullPipelineTiles(tilesDirectory);
    saveAndReopen(makeScript(tilesDirectory, outputDirectory, checkpointDirectory));
    FrontendNs::ManualCorrection correction;
    {
        MainWindow window;
        ASSERT_TRUE(runThenSavePendingCorrection(window, correction));
        auto *runButton = window.findChild<QPushButton *>(QStringLiteral("runPipelineButton"));
        ASSERT_NE(runButton, nullptr);
        ASSERT_TRUE(waitForRun(window, [runButton]() { runButton->click(); }));
    }

    MainWindow reopened;
    bool complete = false;
    bool resumeVisible = true;
    ASSERT_TRUE(openSavedProject(reopened, complete, resumeVisible));
    EXPECT_TRUE(complete);
    EXPECT_FALSE(resumeVisible);
    auto *canvas = reopened.findChild<ArtworkCanvas *>();
    auto *pairMode = reopened.findChild<QPushButton *>(QStringLiteral("mode2"));
    auto *recalculate = reopened.findChild<QPushButton *>(QStringLiteral("recalculatePairsButton"));
    ASSERT_NE(canvas, nullptr);
    ASSERT_NE(pairMode, nullptr);
    ASSERT_NE(recalculate, nullptr);
    EXPECT_FALSE(canvas->mosaicPreview().isNull());
    pairMode->click();
    EXPECT_EQ(recalculate->text(), QStringLiteral("Recalculer"));
}

// Sortie supprimée dans le cache d'un projet terminé : les manifestes la cachent au dialogue, le chargement la voit.
// La reprise est alors proposée et peut être déclenchée directement par « Tout lancer » (validation auto, #287 / #354).
TEST_F(PipelineWorkerTestClass, DamagedCheckpointFoundAtLoadOffersResumeAfterGridValidation) {
    writeFullPipelineTiles(tilesDirectory);
    const Json script = makeFrontendScript();
    PipelineWorkerClass initial;
    initial.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    ASSERT_TRUE(fs::remove(checkpointDirectory / "02_phase-correlation" / "matches.json"));
    saveAndReopen(script);
    MainWindow window;
    bool complete = true;
    bool resumeButtonVisible = true;
    ASSERT_TRUE(openSavedProject(window, complete, resumeButtonVisible));
    EXPECT_FALSE(resumeButtonVisible);
    EXPECT_FALSE(complete);
    auto *runner = window.findChild<PipelineRunnerClass *>();
    auto *grid = window.findChild<ProjectGrid *>();
    auto *runButton = window.findChild<QPushButton *>(QStringLiteral("runPipelineButton"));
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(runButton, nullptr);
    EXPECT_FALSE(runner->isBusy());
    EXPECT_TRUE(window.statusBar()->currentMessage().contains(QStringLiteral("validez la grille")));

    bool succeeded = false;
    QString failureMessage;
    std::vector<int> completedSteps;
    QEventLoop resumeLoop;
    QObject::connect(runner, &PipelineRunnerClass::stepChanged, &window,
                     [&completedSteps](int step, const QString &stepName) {
                         if (step > 0 && stepName.endsWith(QStringLiteral(" OK")))
                             completedSteps.push_back(step);
                     });
    QObject::connect(runner, &PipelineRunnerClass::runSucceeded, &window, [&succeeded]() { succeeded = true; });
    QObject::connect(runner, &PipelineRunnerClass::runFailed, &window,
                     [&failureMessage](int, const QString &step, const QString &reason) {
                         failureMessage = step + QStringLiteral(": ") + reason;
                     });
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &resumeLoop, &QEventLoop::quit);
    QStringList unexpectedModals;
    QTimer dismissUnexpectedModal;
    QObject::connect(&dismissUnexpectedModal, &QTimer::timeout,
                     [&unexpectedModals]() { recordAndCloseUnexpectedModal(unexpectedModals); });
    dismissUnexpectedModal.start(UNEXPECTED_MODAL_POLL_MS);
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &resumeLoop, &QEventLoop::quit);
    runButton->click();
    EXPECT_TRUE(grid->state().gridValidated);
    resumeLoop.exec();
    dismissUnexpectedModal.stop();
    EXPECT_TRUE(unexpectedModals.isEmpty()) << unexpectedModals.join(QStringLiteral(", ")).toStdString();
    EXPECT_TRUE(failureMessage.isEmpty()) << failureMessage.toStdString();
    EXPECT_TRUE(succeeded);
    EXPECT_EQ(completedSteps, (std::vector<int>{3, 4, 5, 6, 7, 8}));
    EXPECT_TRUE(fs::exists(cacheFor(tilesDirectory) / "mosaic.tif"));
}

// Annuler le sélecteur « Relancer à partir de… » ou sa confirmation ne doit pas perdre la reprise sauvegardée :
// un clic ultérieur sur « Tout lancer » (même si la grille est désormais validée) reprend toujours les checkpoints.
TEST_F(PipelineWorkerTestClass, CancellingRelaunchDialogsPreservesPendingResume) {
    writeFullPipelineTiles(tilesDirectory);
    const Json script = makeFrontendScript();
    PipelineWorkerClass initial;
    initial.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    ASSERT_TRUE(fs::remove(checkpointDirectory / "02_phase-correlation" / "matches.json"));
    saveAndReopen(script);
    MainWindow window;
    bool complete = true;
    bool resumeButtonVisible = true;
    ASSERT_TRUE(openSavedProject(window, complete, resumeButtonVisible));
    EXPECT_FALSE(complete);

    auto *runner = window.findChild<PipelineRunnerClass *>();
    auto *grid = window.findChild<ProjectGrid *>();
    auto *runButton = window.findChild<QPushButton *>(QStringLiteral("runPipelineButton"));
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(runButton, nullptr);
    QAction *relaunchFromAction = nullptr;
    for (QAction *action : window.findChildren<QAction *>()) {
        if (action->text() == QStringLiteral("Relancer à partir de…")) {
            relaunchFromAction = action;
            break;
        }
    }
    ASSERT_NE(relaunchFromAction, nullptr);
    ASSERT_FALSE(grid->state().gridValidated);

    // 1. Ouvrir « Relancer à partir de… » (grille non validée) puis annuler le sélecteur.
    bool selectorCancelled = false;
    QTimer::singleShot(0, &window, [&selectorCancelled]() {
        if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
            selectorCancelled = dialog->windowTitle() == QStringLiteral("Relancer à partir de…");
            dialog->reject();
        }
    });
    relaunchFromAction->trigger();
    QApplication::processEvents();
    EXPECT_TRUE(selectorCancelled);
    EXPECT_TRUE(grid->state().gridValidated);
    EXPECT_FALSE(runner->isBusy());

    // 2. Choisir une étape ultérieure puis annuler la confirmation de relance.
    bool stepTwoSelected = false;
    bool restartConfirmCancelled = false;
    QTimer handleDialogs;
    QObject::connect(&handleDialogs, &QTimer::timeout, [&]() {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        if (!stepTwoSelected && dialog->windowTitle() == QStringLiteral("Relancer à partir de…")) {
            if (auto *combo = dialog->findChild<QComboBox *>()) {
                combo->setCurrentIndex(1);
                stepTwoSelected = true;
            }
            dialog->accept();
        } else if (stepTwoSelected && dialog->windowTitle().startsWith(QStringLiteral("Relancer à partir de «"))) {
            restartConfirmCancelled = true;
            handleDialogs.stop();
            dialog->reject();
        }
    });
    handleDialogs.start(MODAL_POLL_INTERVAL_MS);
    relaunchFromAction->trigger();
    handleDialogs.stop();
    QApplication::processEvents();
    EXPECT_TRUE(stepTwoSelected);
    EXPECT_TRUE(restartConfirmCancelled);
    EXPECT_FALSE(runner->isBusy());

    // 3. Cliquer ensuite sur « Tout lancer » alors que gridValidated vaut déjà true : la reprise sauvegardée s'exécute.
    bool succeeded = false;
    QString failureMessage;
    std::vector<int> completedSteps;
    QEventLoop resumeLoop;
    QObject::connect(runner, &PipelineRunnerClass::stepChanged, &window,
                     [&completedSteps](int step, const QString &stepName) {
                         if (step > 0 && stepName.endsWith(QStringLiteral(" OK")))
                             completedSteps.push_back(step);
                     });
    QObject::connect(runner, &PipelineRunnerClass::runSucceeded, &window, [&succeeded]() { succeeded = true; });
    QObject::connect(runner, &PipelineRunnerClass::runFailed, &window,
                     [&failureMessage](int, const QString &step, const QString &reason) {
                         failureMessage = step + QStringLiteral(": ") + reason;
                     });
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &resumeLoop, &QEventLoop::quit);
    QStringList unexpectedModals;
    QTimer dismissUnexpectedModal;
    QObject::connect(&dismissUnexpectedModal, &QTimer::timeout,
                     [&unexpectedModals]() { recordAndCloseUnexpectedModal(unexpectedModals); });
    dismissUnexpectedModal.start(UNEXPECTED_MODAL_POLL_MS);
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &resumeLoop, &QEventLoop::quit);
    runButton->click();
    resumeLoop.exec();
    dismissUnexpectedModal.stop();
    EXPECT_TRUE(unexpectedModals.isEmpty()) << unexpectedModals.join(QStringLiteral(", ")).toStdString();
    EXPECT_TRUE(failureMessage.isEmpty()) << failureMessage.toStdString();
    EXPECT_TRUE(succeeded);
    EXPECT_EQ(completedSteps, (std::vector<int>{3, 4, 5, 6, 7, 8}));
    EXPECT_TRUE(fs::exists(cacheFor(tilesDirectory) / "mosaic.tif"));
}

// Choisir l'étape 1 dans « Relancer à partir de… » déclenche également la reprise sauvegardée des checkpoints.
TEST_F(PipelineWorkerTestClass, SelectingFirstStepInRelaunchDialogResumesPendingProject) {
    writeFullPipelineTiles(tilesDirectory);
    const Json script = makeFrontendScript();
    PipelineWorkerClass initial;
    initial.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    ASSERT_TRUE(fs::remove(checkpointDirectory / "02_phase-correlation" / "matches.json"));
    saveAndReopen(script);
    MainWindow window;
    bool complete = true;
    bool resumeButtonVisible = true;
    ASSERT_TRUE(openSavedProject(window, complete, resumeButtonVisible));
    EXPECT_FALSE(complete);

    auto *runner = window.findChild<PipelineRunnerClass *>();
    auto *grid = window.findChild<ProjectGrid *>();
    auto *runButton = window.findChild<QPushButton *>(QStringLiteral("runPipelineButton"));
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(runButton, nullptr);
    QAction *relaunchFromAction = nullptr;
    for (QAction *action : window.findChildren<QAction *>()) {
        if (action->text() == QStringLiteral("Relancer à partir de…")) {
            relaunchFromAction = action;
            break;
        }
    }
    ASSERT_NE(relaunchFromAction, nullptr);
    ASSERT_FALSE(grid->state().gridValidated);

    bool succeeded = false;
    QString failureMessage;
    std::vector<int> completedSteps;
    QEventLoop resumeLoop;
    QObject::connect(runner, &PipelineRunnerClass::stepChanged, &window,
                     [&completedSteps](int step, const QString &stepName) {
                         if (step > 0 && stepName.endsWith(QStringLiteral(" OK")))
                             completedSteps.push_back(step);
                     });
    QObject::connect(runner, &PipelineRunnerClass::runSucceeded, &window, [&succeeded]() { succeeded = true; });
    QObject::connect(runner, &PipelineRunnerClass::runFailed, &window,
                     [&failureMessage](int, const QString &step, const QString &reason) {
                         failureMessage = step + QStringLiteral(": ") + reason;
                     });
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &resumeLoop, &QEventLoop::quit);

    bool selectorAccepted = false;
    QStringList unexpectedModals;
    QTimer handleModals;
    QObject::connect(&handleModals, &QTimer::timeout, [&]() {
        QWidget *modal = QApplication::activeModalWidget();
        if (!modal)
            return;
        if (!selectorAccepted && modal->windowTitle() == QStringLiteral("Relancer à partir de…")) {
            if (auto *dialog = qobject_cast<QDialog *>(modal)) {
                selectorAccepted = true;
                dialog->accept();
                return;
            }
        }
        recordAndCloseUnexpectedModal(unexpectedModals);
    });
    handleModals.start(MODAL_POLL_INTERVAL_MS);
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &resumeLoop, &QEventLoop::quit);
    relaunchFromAction->trigger();
    EXPECT_TRUE(selectorAccepted);
    EXPECT_TRUE(grid->state().gridValidated);
    resumeLoop.exec();
    handleModals.stop();
    EXPECT_TRUE(unexpectedModals.isEmpty()) << unexpectedModals.join(QStringLiteral(", ")).toStdString();
    EXPECT_TRUE(failureMessage.isEmpty()) << failureMessage.toStdString();
    EXPECT_TRUE(succeeded);
    EXPECT_EQ(completedSteps, (std::vector<int>{3, 4, 5, 6, 7, 8}));
    EXPECT_TRUE(fs::exists(cacheFor(tilesDirectory) / "mosaic.tif"));
}

// « Tout lancer » valide automatiquement une grille valide (et écrit le JSON backend) sans demander de clic préalable.
TEST_F(PipelineWorkerTestClass, RunButtonAutoValidatesGridAndStartsPipelineWithoutDialog) {
    writeFullPipelineTiles(tilesDirectory);
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    saveAndReopen(script);
    MainWindow window;
    bool complete = false;
    bool resumeButtonVisible = false;
    ASSERT_TRUE(openSavedProject(window, complete, resumeButtonVisible));

    auto *grid = window.findChild<ProjectGrid *>();
    auto *runner = window.findChild<PipelineRunnerClass *>();
    auto *runButton = window.findChild<QPushButton *>(QStringLiteral("runPipelineButton"));
    auto *projectMode = window.findChild<QPushButton *>(QStringLiteral("mode0"));
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(runButton, nullptr);
    ASSERT_NE(projectMode, nullptr);

    projectMode->click();
    ASSERT_FALSE(grid->state().gridValidated);

    bool scheduled = false;
    bool succeeded = false;
    QString failureMessage;
    QEventLoop loop;
    QObject::connect(runner, &PipelineRunnerClass::runScheduled, &window, [&scheduled]() { scheduled = true; });
    QObject::connect(runner, &PipelineRunnerClass::runSucceeded, &window, [&succeeded]() { succeeded = true; });
    QObject::connect(runner, &PipelineRunnerClass::runFailed, &window,
                     [&failureMessage](int, const QString &step, const QString &reason) {
                         failureMessage = step + QStringLiteral(": ") + reason;
                     });
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &loop, &QEventLoop::quit);
    QStringList unexpectedModals;
    QTimer dismissUnexpectedModal;
    QObject::connect(&dismissUnexpectedModal, &QTimer::timeout,
                     [&unexpectedModals]() { recordAndCloseUnexpectedModal(unexpectedModals); });
    dismissUnexpectedModal.start(UNEXPECTED_MODAL_POLL_MS);
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &loop, &QEventLoop::quit);

    runButton->click();
    EXPECT_TRUE(grid->state().gridValidated);
    EXPECT_TRUE(scheduled);
    EXPECT_TRUE(fs::exists(cacheFor(tilesDirectory) / "Saved.json"));

    loop.exec();
    dismissUnexpectedModal.stop();
    EXPECT_TRUE(unexpectedModals.isEmpty()) << unexpectedModals.join(QStringLiteral(", ")).toStdString();
    EXPECT_TRUE(failureMessage.isEmpty()) << failureMessage.toStdString();
    EXPECT_TRUE(succeeded);
    EXPECT_TRUE(fs::exists(cacheFor(tilesDirectory) / "mosaic.tif"));
}

// En cas d'erreur de grille, « Tout lancer » bloque le calcul, redirige vers l'onglet Grille
// et laisse le bouton « Valider la grille » accessible pour re-valider après correction.
TEST_F(PipelineWorkerTestClass, RunButtonWithInvalidGridRedirectsToGridTabAndKeepsValidateButton) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    saveAndReopen(script);
    MainWindow window;
    bool complete = false;
    bool resumeButtonVisible = false;
    ASSERT_TRUE(openSavedProject(window, complete, resumeButtonVisible));

    auto *grid = window.findChild<ProjectGrid *>();
    auto *runner = window.findChild<PipelineRunnerClass *>();
    auto *runButton = window.findChild<QPushButton *>(QStringLiteral("runPipelineButton"));
    auto *parametersButton = window.findChild<QPushButton *>(QStringLiteral("parametersButton"));
    auto *projectMode = window.findChild<QPushButton *>(QStringLiteral("mode0"));
    auto *gridMode = window.findChild<QPushButton *>(QStringLiteral("mode1"));
    auto *rightPanel = window.findChild<RightPanel *>();
    auto *validateButton = window.findChild<QPushButton *>(QStringLiteral("validateGridButton"));
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(runButton, nullptr);
    ASSERT_NE(parametersButton, nullptr);
    ASSERT_NE(projectMode, nullptr);
    ASSERT_NE(gridMode, nullptr);
    ASSERT_NE(rightPanel, nullptr);
    ASSERT_NE(validateButton, nullptr);

    // Masque le panneau latéral, bascule sur l'onglet Chaîne puis en mode Projet pour vérifier la redirection complète.
    gridMode->click();
    rightPanel->setCurrentIndex(1);
    parametersButton->click();
    ASSERT_TRUE(rightPanel->isHidden());
    projectMode->click();
    ASSERT_TRUE(projectMode->isChecked());

    // Rend une tuile introuvable pour provoquer une erreur de validation tout en gardant toutes les cases remplies.
    const fs::path missingTile = tilesDirectory / "img_C01_R00.tif";
    const fs::path backupTile = rootDirectory / "img_C01_R00_backup.tif";
    ASSERT_TRUE(renameWhenReleased(missingTile, backupTile));

    bool warningShown = false;
    QTimer::singleShot(0, &window, [&warningShown]() {
        if (auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            warningShown = dialog->windowTitle() == QStringLiteral("Grille à corriger");
            dialog->accept();
        }
    });

    runButton->click();
    QApplication::processEvents();

    EXPECT_TRUE(warningShown);
    EXPECT_FALSE(grid->state().gridValidated);
    EXPECT_FALSE(runner->isBusy());
    EXPECT_TRUE(gridMode->isChecked());
    EXPECT_FALSE(rightPanel->isHidden());
    EXPECT_EQ(rightPanel->currentWidget(), rightPanel->gridTab());
    EXPECT_TRUE(validateButton->isEnabled());

    // Après correction (fichier restauré), l'utilisateur peut toujours cliquer sur « Valider la grille ».
    ASSERT_TRUE(renameWhenReleased(backupTile, missingTile));
    bool infoShown = false;
    QTimer::singleShot(0, &window, [&infoShown]() {
        if (auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            infoShown = dialog->windowTitle() == QStringLiteral("Grille validée");
            dialog->accept();
        }
    });
    validateButton->click();
    QApplication::processEvents();

    EXPECT_TRUE(infoShown);
    EXPECT_TRUE(grid->state().gridValidated);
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

// 1 bis. Progression interne de l'étape import : remonte "Préparation des TIFF pyramidaux : X/N" sans multiplier stepStarted.
TEST_F(PipelineWorkerTestClass, ReportsPyramidProgressDuringImportStep) {
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    const QString scriptText = QString::fromStdString(script.dump());

    PipelineWorkerClass worker;

    struct ProgressUpdate {
        int stepIndex = 0;
        QString label;
        int percentage = 0;
    };
    std::vector<ProgressUpdate> updates;
    int stepStartedCount = 0;

    QObject::connect(&worker, &PipelineWorkerClass::stepStarted, [&](int /*stepIndex*/, int /*total*/, const QString& /*name*/) {
        ++stepStartedCount;
    });
    QObject::connect(&worker, &PipelineWorkerClass::stepProgressChanged,
                     [&](int stepIndex, const QString& label, int percentage) {
                         updates.push_back({stepIndex, label, percentage});
                     });

    worker.runPipeline(scriptText, QString(), true, false);

    EXPECT_EQ(static_cast<std::size_t>(stepStartedCount), TOTAL_PIPELINE_STEPS);
    ASSERT_EQ(updates.size(), 3U);
    EXPECT_EQ(updates[0].stepIndex, 1);
    EXPECT_EQ(updates[0].label, QStringLiteral("Préparation des TIFF pyramidaux : 0/2"));
    EXPECT_EQ(updates[0].percentage, 0);
    EXPECT_EQ(updates[1].label, QStringLiteral("Préparation des TIFF pyramidaux : 1/2"));
    EXPECT_EQ(updates[2].label, QStringLiteral("Préparation des TIFF pyramidaux : 2/2"));
    EXPECT_EQ(updates[2].percentage, FULL_PROGRESS_PERCENT / static_cast<int>(TOTAL_PIPELINE_STEPS));
}

TEST_F(PipelineWorkerTestClass, PauseRequestedBeforeStartupIsHonored)
{
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    PipelineWorkerClass worker;
    int pausedAtStep = -1;
    QObject::connect(&worker, &PipelineWorkerClass::pipelinePaused,
                     [&](int atStep, const QString &) { pausedAtStep = atStep; });

    worker.requestPause();
    worker.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);

    EXPECT_EQ(pausedAtStep, 0);
}

TEST_F(PipelineWorkerTestClass, StartupPausePreservesTheConfirmedRestart)
{
    Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    PipelineWorkerClass initial;
    bool initialSuccess = false;
    QObject::connect(&initial, &PipelineWorkerClass::pipelineFinished,
                     [&](bool success, const QString &, const QImage &) { initialSuccess = success; });
    initial.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    ASSERT_TRUE(initialSuccess);

    const QString restartStep = QStringLiteral("phase-correlation");
    script["run"]["completedSteps"] = Json::array({"import"});
    PipelineRunnerClass runner;
    runner.setScriptJson(QString::fromStdString(script.dump()));
    runner.setStartFromStepName(restartStep);

    QEventLoop pauseLoop;
    QObject::connect(&runner, &PipelineRunnerClass::pausedStateChanged, &pauseLoop, &QEventLoop::quit);
    const auto pauseAtStartup = QObject::connect(&runner, &PipelineRunnerClass::runScheduled,
                                                 &runner, &PipelineRunnerClass::pauseRun);
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &pauseLoop, &QEventLoop::quit);
    runner.startRun(2);
    pauseLoop.exec();
    QObject::disconnect(pauseAtStartup);
    ASSERT_TRUE(runner.isPaused());
    EXPECT_EQ(runner.getStartFromStepName(), restartStep);

    QStringList logs;
    bool resumedSuccess = false;
    QEventLoop resumeLoop;
    QObject::connect(&runner, &PipelineRunnerClass::logMessage, &resumeLoop,
                     [&](const QString &message) { logs.append(message); });
    QObject::connect(&runner, &PipelineRunnerClass::runSucceeded, &resumeLoop, [&]() { resumedSuccess = true; });
    QObject::connect(&runner, &PipelineRunnerClass::runFinished, &resumeLoop, &QEventLoop::quit);
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &resumeLoop, &QEventLoop::quit);
    runner.resumeRun();
    resumeLoop.exec();

    EXPECT_TRUE(resumedSuccess);
    EXPECT_TRUE(logs.join(QLatin1Char('\n')).contains(QStringLiteral("Step 2/%1 OK").arg(TOTAL_PIPELINE_STEPS)));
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
    const QString projectPath = QString::fromStdString(IONs::pathToUtf8(rootDirectory / "resume.projetpolyptik"));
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

    // --- Phase 2 : Reprise (isResume = true, skipCompleted = true) ---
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

TEST(LogPanelNavigationTest, ReopenButtonInStatusBarMirrorsJournalVisibility) {
    MainWindow window;
    auto *mode = window.findChild<QPushButton *>(QStringLiteral("mode0"));
    ASSERT_NE(mode, nullptr);
    mode->click();

    auto *journal = window.findChild<LogPanel *>();
    auto *action = window.findChild<QAction *>(QStringLiteral("toggleLogAction"));
    auto *minimizeButton = window.findChild<QToolButton *>(QStringLiteral("minimizeLogButton"));
    auto *openButton = window.findChild<QPushButton *>(QStringLiteral("openLogButton"));
    ASSERT_NE(journal, nullptr);
    ASSERT_NE(action, nullptr);
    ASSERT_NE(minimizeButton, nullptr);
    ASSERT_NE(openButton, nullptr);

    // Journal fermé par défaut : le bouton de réouverture est visible.
    EXPECT_TRUE(journal->isHidden());
    EXPECT_FALSE(openButton->isHidden());

    // Clic sur le bouton en bas à droite : ouvre le journal, coche le menu, masque le bouton.
    openButton->click();
    EXPECT_FALSE(journal->isHidden());
    EXPECT_TRUE(action->isChecked());
    EXPECT_TRUE(openButton->isHidden());

    // Réduction via « − » : referme le journal et réaffiche le bouton.
    minimizeButton->click();
    EXPECT_TRUE(journal->isHidden());
    EXPECT_FALSE(action->isChecked());
    EXPECT_FALSE(openButton->isHidden());

    // Basculement via le menu : garde le bouton synchronisé.
    action->trigger();
    EXPECT_FALSE(journal->isHidden());
    EXPECT_TRUE(openButton->isHidden());
    action->trigger();
    EXPECT_TRUE(journal->isHidden());
    EXPECT_FALSE(openButton->isHidden());
}

TEST(LogPanelNavigationTest, ReopenButtonDoesNotToggleParametersPanel) {
    MainWindow window;
    auto *pages = window.findChild<QStackedWidget *>();
    auto *toolbars = window.findChild<TopToolbars *>();
    auto *parameters = window.findChild<QPushButton *>(QStringLiteral("parametersButton"));
    auto *journal = window.findChild<LogPanel *>();
    auto *minimizeButton = window.findChild<QToolButton *>(QStringLiteral("minimizeLogButton"));
    auto *openButton = window.findChild<QPushButton *>(QStringLiteral("openLogButton"));
    ASSERT_NE(pages, nullptr);
    ASSERT_NE(toolbars, nullptr);
    ASSERT_NE(parameters, nullptr);
    ASSERT_NE(journal, nullptr);
    ASSERT_NE(minimizeButton, nullptr);
    ASSERT_NE(openButton, nullptr);

    pages->setCurrentIndex(1);
    auto *tiles = toolbars->findChild<QPushButton *>(QStringLiteral("mode1"));
    ASSERT_NE(tiles, nullptr);
    toolbars->setModeEnabled(1, true);
    tiles->click();
    window.show();
    QApplication::processEvents();

    EXPECT_EQ(openButton->focusPolicy(), Qt::NoFocus);
    ASSERT_TRUE(parameters->isChecked());
    ASSERT_TRUE(journal->isHidden());
    ASSERT_FALSE(openButton->isHidden());

    // Paramètres ouverts + Journal fermé : un seul clic ouvre le Journal sans fermer Paramètres.
    const QPoint buttonCenter = openButton->rect().center();
    QMouseEvent press(QEvent::MouseButtonPress, buttonCenter, openButton->mapToGlobal(buttonCenter),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent release(QEvent::MouseButtonRelease, buttonCenter, openButton->mapToGlobal(buttonCenter),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(openButton, &press);
    QApplication::sendEvent(openButton, &release);
    QApplication::processEvents();

    EXPECT_FALSE(journal->isHidden());
    EXPECT_TRUE(openButton->isHidden());
    EXPECT_TRUE(parameters->isChecked());

    // Focus dans le Journal puis réduction via « − » : Paramètres reste ouvert.
    auto *text = journal->findChild<QTextBrowser *>();
    ASSERT_NE(text, nullptr);
    text->setFocus();
    QApplication::processEvents();
    minimizeButton->click();
    QApplication::processEvents();

    EXPECT_TRUE(journal->isHidden());
    EXPECT_FALSE(openButton->isHidden());
    EXPECT_TRUE(parameters->isChecked());

    // Paramètres fermés + Journal fermé : le clic sur Journal ouvre uniquement le Journal.
    parameters->click();
    QApplication::processEvents();
    ASSERT_FALSE(parameters->isChecked());

    QApplication::sendEvent(openButton, &press);
    QApplication::sendEvent(openButton, &release);
    QApplication::processEvents();

    EXPECT_FALSE(journal->isHidden());
    EXPECT_TRUE(openButton->isHidden());
    EXPECT_FALSE(parameters->isChecked());
}

TEST(TopToolbarsAvailabilityTest, ParametersControlReflectsTheCurrentMode) {
    MainWindow window;
    auto *toolbars = window.findChild<TopToolbars *>();
    auto *parameters = window.findChild<QPushButton *>(QStringLiteral("parametersButton"));
    ASSERT_NE(toolbars, nullptr);
    ASSERT_NE(parameters, nullptr);
    auto *tiles = toolbars->findChild<QPushButton *>(QStringLiteral("mode1"));
    auto *seams = toolbars->findChild<QPushButton *>(QStringLiteral("mode3"));
    ASSERT_NE(tiles, nullptr);
    ASSERT_NE(seams, nullptr);
    toolbars->setModeEnabled(1, true);
    toolbars->setModeEnabled(3, true);
    const auto pressTab = [tiles]() {
        // Tab simple sur un bouton : il passe par la navigation du focus (focusNextPrevChild), pas par keyPressEvent.
        QKeyEvent event(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
        QApplication::sendEvent(tiles, &event);
    };

    tiles->click();   // Tuiles
    ASSERT_TRUE(parameters->isEnabled());
    ASSERT_TRUE(parameters->isChecked());

    seams->click();   // Ligne de couture
    EXPECT_TRUE(parameters->isEnabled());
    EXPECT_TRUE(parameters->isChecked());
    pressTab();
    EXPECT_FALSE(parameters->isChecked());

    tiles->click();
    ASSERT_TRUE(parameters->isEnabled());
    EXPECT_FALSE(parameters->isChecked());

    pressTab();
    EXPECT_TRUE(parameters->isChecked());
    seams->click();
    EXPECT_TRUE(parameters->isEnabled());
    EXPECT_TRUE(parameters->isChecked());
    pressTab();
    tiles->click();
    EXPECT_TRUE(parameters->isEnabled());
    EXPECT_FALSE(parameters->isChecked());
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

namespace {

// Fenêtre ouverte sur l'espace de travail, avec l'action « Retour à l'accueil » du menu Fichier (#301).
class HomeNavigationTestClass : public ::testing::Test {
protected:
    void SetUp() override {
        pages = qobject_cast<QStackedWidget *>(window.centralWidget());
        home = window.findChild<HomePage *>();
        homeAction = window.findChild<QAction *>(QStringLiteral("homeAction"));
        ASSERT_NE(pages, nullptr);
        ASSERT_NE(home, nullptr);
        ASSERT_NE(homeAction, nullptr);
        workspace = pages->widget(1);
        ASSERT_NE(workspace, nullptr);
        ASSERT_NE(workspace, home);
        pages->setCurrentWidget(workspace);
    }

    bool markProjectModified() {
        auto *projectGrid = window.findChild<ProjectGrid *>();
        if (projectGrid == nullptr)
            return false;
        emit projectGrid->gridUpdated();
        return window.isWindowModified();
    }

    // Répond à la prochaine boîte modale avec le bouton du rôle donné, et dit si elle s'est ouverte.
    // Le minuteur part dans la boucle de exec() ; sans boîte, il part au processEvents() du test.
    void answerNextQuestion(QMessageBox::ButtonRole role) {
        questionShown = false;
        QTimer::singleShot(0, &window, [this, role]() {
            auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (dialog == nullptr)
                return;
            questionShown = true;
            for (QAbstractButton *button : dialog->buttons()) {
                if (dialog->buttonRole(button) == role) {
                    button->click();
                    return;
                }
            }
            dialog->reject();
        });
    }

    PipelineRunnerClass *runner() const { return window.findChild<PipelineRunnerClass *>(); }

    // Occupe le moteur sans dérouler un vrai calcul : seul l'état « occupé » qu'il installe est en jeu ici.
    // Le script est illisible, la lecture comme le calcul échoueront, ce que les tests attendent.
    bool startSavedResultsLoad() {
        runner()->loadSavedResults(QStringLiteral("{}"));
        return runner()->isBusy() && !runner()->isRunning();
    }

    bool startRun() {
        runner()->setScriptJson(QStringLiteral("{}"));
        runner()->setStartFromStepName(QString());
        // L'échec du script illisible ouvrirait la boîte « Échec du pipeline » par-dessus la question posée
        // ici : c'est la navigation qu'on teste, pas le rapport d'erreur.
        QObject::disconnect(runner(), &PipelineRunnerClass::runFailed, &window, nullptr);
        runner()->startRun(1);
        return runner()->isRunning();
    }

    // Rend la main quand le moteur s'est libéré. La boîte d'attente est modale : un poll ferme les boîtes
    // d'erreur que le script illisible provoque, sans toucher à celle que le test observe.
    bool waitUntilIdle() {
        // Les boîtes modales traversées par ces tests font tourner la boucle d'événements : le moteur peut
        // s'être déjà libéré, et attendre un signal déjà passé coûterait tout le délai d'attente.
        if (!runner()->isBusy())
            return true;
        QEventLoop loop;
        QTimer poll;
        QObject::connect(&poll, &QTimer::timeout, []() {
            QWidget *modal = QApplication::activeModalWidget();
            if (modal != nullptr && qobject_cast<QProgressDialog *>(modal) == nullptr)
                modal->close();
        });
        poll.start(MODAL_POLL_INTERVAL_MS);
        QObject::connect(runner(), &PipelineRunnerClass::savedResultsLoaded, &loop, [&loop]() { loop.quit(); });
        QObject::connect(runner(), &PipelineRunnerClass::runFinished, &loop, [&loop]() { loop.quit(); });
        QObject::connect(runner(), &PipelineRunnerClass::runCancelled, &loop, [&loop]() { loop.quit(); });
        QObject::connect(runner(), &PipelineRunnerClass::pausedStateChanged, &loop, [&loop](bool isPaused) {
            if (isPaused)
                loop.quit();
        });
        QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &loop, &QEventLoop::quit);
        loop.exec();
        QApplication::processEvents();
        return !runner()->isBusy();
    }

    QProgressDialog *waitDialog() const { return window.findChild<QProgressDialog *>(); }

    void goHome(QMessageBox::ButtonRole answer) {
        answerNextQuestion(answer);
        homeAction->trigger();
        QApplication::processEvents();
    }

    MainWindow window;
    QStackedWidget *pages = nullptr;
    HomePage *home = nullptr;
    QAction *homeAction = nullptr;
    QWidget *workspace = nullptr;
    bool questionShown = false;
};

} // namespace

TEST_F(HomeNavigationTestClass, UnmodifiedProjectReturnsHomeWithoutQuestion) {
    ASSERT_FALSE(window.isWindowModified());

    goHome(QMessageBox::RejectRole);

    EXPECT_FALSE(questionShown);
    EXPECT_EQ(pages->currentWidget(), home);
}

TEST_F(HomeNavigationTestClass, AlreadyOnHomeAsksNothing) {
    ASSERT_TRUE(markProjectModified());
    pages->setCurrentWidget(home);

    goHome(QMessageBox::RejectRole);

    EXPECT_FALSE(questionShown);
    EXPECT_EQ(pages->currentWidget(), home);
}

TEST_F(HomeNavigationTestClass, CancelKeepsTheWorkspaceOpen) {
    ASSERT_TRUE(markProjectModified());

    goHome(QMessageBox::RejectRole);

    EXPECT_TRUE(questionShown);
    EXPECT_EQ(pages->currentWidget(), workspace);
}

// Le projet reste ouvert derrière l'accueil : l'action suivante (ici quitter) ne repose pas la question.
TEST_F(HomeNavigationTestClass, DiscardReturnsHomeAndIsNotAskedAgain) {
    ASSERT_TRUE(markProjectModified());
    goHome(QMessageBox::DestructiveRole);
    ASSERT_TRUE(questionShown);
    EXPECT_EQ(pages->currentWidget(), home);

    answerNextQuestion(QMessageBox::RejectRole);
    EXPECT_TRUE(window.close());
    QApplication::processEvents();
    EXPECT_FALSE(questionShown);
}

// Revenu au projet par la carte « Projet courant », l'utilisateur doit de nouveau être prévenu.
TEST_F(HomeNavigationTestClass, ResumingTheProjectAsksAgain) {
    ASSERT_TRUE(markProjectModified());
    goHome(QMessageBox::DestructiveRole);
    ASSERT_TRUE(questionShown);

    emit home->currentProjectRequested();
    ASSERT_EQ(pages->currentWidget(), workspace);

    goHome(QMessageBox::RejectRole);
    EXPECT_TRUE(questionShown);
    EXPECT_EQ(pages->currentWidget(), workspace);
}

// setMode sans changement de mode (comme à la fin d'un calcul déjà en mode Export) ramène l'espace de travail
// sans marquer le projet modifié : quitter doit quand même reposer la question.
TEST_F(HomeNavigationTestClass, WorkspaceShownAgainWithoutModeChangeAsksAgain) {
    auto *currentModeButton = window.findChild<QPushButton *>(QStringLiteral("mode0"));
    ASSERT_NE(currentModeButton, nullptr);
    ASSERT_TRUE(markProjectModified());
    goHome(QMessageBox::DestructiveRole);
    ASSERT_TRUE(questionShown);

    currentModeButton->click();
    ASSERT_EQ(pages->currentWidget(), workspace);

    answerNextQuestion(QMessageBox::RejectRole);
    EXPECT_FALSE(window.close());
    QApplication::processEvents();
    EXPECT_TRUE(questionShown);
}

// La gravité d'un log de step dépend d'abord du statut ("Step X/Y OK/warning/failed") et non du JSON en suffixe.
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
    ASSERT_FALSE(results.excludedMaskOverlay.isNull());
    ASSERT_EQ(results.excludedMaskOverlay.size(), results.seams.frame);
    constexpr double pyramidScale = 8.0;
    EXPECT_NEAR((layers[1].worldRect.left() - layers[0].worldRect.left()) * pyramidScale, TILE_SHIFT, 2.0);
    EXPECT_NEAR((layers[1].worldRect.top() - layers[0].worldRect.top()) * pyramidScale, 0.0, 2.0);

    const auto firstPyramid = IONs::pyramidCachePath(IONs::pyramidCacheDirectory(cacheFor(tilesDirectory)), firstPath);
    ASSERT_TRUE(fs::exists(firstPyramid));
    auto correctionTile = std::make_shared<DataNs::TileClass>(0, firstPath, firstPyramid,
                                                              TILE_WIDTH, TILE_HEIGHT, CV_16UC1);
    const DataNs::TileList correctionTiles{correctionTile};
    const std::vector<DataNs::TilePositionData> correctionPositions{{0, cv::Point2d(0.0, 0.0), 0.0}};
    DataNs::IntensityCorrection correction;
    correction.tileGains = {2.0};
    const QVector<ImageLayer> correctedPreview = buildImageLayers(
        correctionTiles, correctionPositions, 3, nullptr, {}, &correction);
    ASSERT_EQ(correctedPreview.size(), 1);
    ASSERT_FALSE(correctedPreview.front().correctedImage.isNull());
    EXPECT_NE(correctedPreview.front().image.pixelColor(correctedPreview.front().image.rect().center()),
              correctedPreview.front().correctedImage.pixelColor(
                  correctedPreview.front().correctedImage.rect().center()));

    auto *assembly = window.findChild<QPushButton *>(QStringLiteral("mode4"));   // Image finale
    auto *fused = window.findChild<QCheckBox *>(QStringLiteral("fusedMosaicCheck"));
    auto *global = window.findChild<QSlider *>(QStringLiteral("globalOpacitySlider"));
    auto *individual = window.findChild<QSlider *>(QStringLiteral("layerOpacitySlider"));
    auto *selector = window.findChild<QComboBox *>(QStringLiteral("layerSelector"));
    auto *visible = window.findChild<QCheckBox *>(QStringLiteral("layerVisibilityCheck"));
    auto *referenceLayer = window.findChild<QCheckBox *>(QStringLiteral("referenceLayerCheck"));
    auto *tileOutlines = window.findChild<QCheckBox *>(QStringLiteral("tileOutlinesCheck"));
    auto *excludedMask = window.findChild<QCheckBox *>(QStringLiteral("excludedMaskCheck"));
    auto *controlPoints = window.findChild<QCheckBox *>(QStringLiteral("controlPointsCheck"));
    auto *alignmentErrors = window.findChild<QCheckBox *>(QStringLiteral("alignmentErrorCheck"));
    auto *seamLines = window.findChild<QCheckBox *>(QStringLiteral("seamLinesCheck"));
    auto *provenance = window.findChild<QCheckBox *>(QStringLiteral("tileProvenanceCheck"));
    auto *brightnessCorrection = window.findChild<QCheckBox *>(QStringLiteral("brightnessCorrectionCheck"));
    auto *masks = window.findChild<MasksTab *>();
    ASSERT_NE(assembly, nullptr);
    ASSERT_NE(fused, nullptr);
    ASSERT_NE(global, nullptr);
    ASSERT_NE(individual, nullptr);
    ASSERT_NE(selector, nullptr);
    ASSERT_NE(visible, nullptr);
    ASSERT_NE(referenceLayer, nullptr);
    ASSERT_NE(tileOutlines, nullptr);
    ASSERT_NE(excludedMask, nullptr);
    ASSERT_NE(controlPoints, nullptr);
    ASSERT_NE(alignmentErrors, nullptr);
    ASSERT_NE(seamLines, nullptr);
    ASSERT_NE(provenance, nullptr);
    ASSERT_NE(brightnessCorrection, nullptr);
    ASSERT_NE(masks, nullptr);
    for (QCheckBox *check : {referenceLayer, tileOutlines, excludedMask, controlPoints,
                            alignmentErrors, seamLines, provenance, brightnessCorrection})
        EXPECT_TRUE(check->testAttribute(Qt::WA_LayoutUsesWidgetRect));

    ASSERT_TRUE(assembly->isEnabled());
    assembly->click();
    ASSERT_TRUE(fused->isChecked());
    canvas->setFixedSize(768, 400);
    canvas->fitToWindow();
    window.show();
    QApplication::processEvents();

    EXPECT_FALSE(controlPoints->isVisible());
    EXPECT_FALSE(alignmentErrors->isVisible());

    const QImage mosaicWithoutTileOutlines = canvas->grab().toImage();
    ASSERT_TRUE(tileOutlines->isEnabled());
    tileOutlines->setChecked(true);
    EXPECT_NE(canvas->grab().toImage(), mosaicWithoutTileOutlines);
    tileOutlines->setChecked(false);

    QImage reference(32, 32, QImage::Format_RGB32);
    reference.fill(QColor(220, 20, 20));
    const fs::path referencePath = rootDirectory / "reference.png";
    ASSERT_TRUE(reference.save(QString::fromStdString(IONs::pathToUtf8(referencePath))));
    grid->importReferenceImage(QString::fromStdString(IONs::pathToUtf8(referencePath)));
    ASSERT_TRUE(referenceLayer->isEnabled());
    const QImage mosaicWithoutReference = canvas->grab().toImage();
    referenceLayer->setChecked(true);
    EXPECT_NE(canvas->grab().toImage(), mosaicWithoutReference);
    const QImage redReference = canvas->grab().toImage();
    reference.fill(Qt::blue);
    ASSERT_TRUE(reference.save(QString::fromStdString(IONs::pathToUtf8(referencePath))));
    grid->importReferenceImage(QString::fromStdString(IONs::pathToUtf8(referencePath)));
    EXPECT_NE(canvas->grab().toImage(), redReference);
    referenceLayer->setChecked(false);

    QImage maskOverlay(canvas->mosaicPreview().size(), QImage::Format_ARGB32);
    maskOverlay.fill(Qt::transparent);
    maskOverlay.setPixelColor(maskOverlay.rect().center(), QColor(255, 0, 0, 180));
    masks->setExcludedMaskOverlay(maskOverlay);
    ASSERT_TRUE(excludedMask->isEnabled());
    const QImage mosaicWithoutMask = canvas->grab().toImage();
    excludedMask->setChecked(true);
    EXPECT_NE(canvas->grab().toImage(), mosaicWithoutMask);
    excludedMask->setChecked(false);
    masks->setExcludedMaskOverlay(results.excludedMaskOverlay);

    fused->click();   // passe aux calques superposés pour tester leurs contrôles d'opacité/visibilité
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
    QVector<ImageLayer> layersWithCorrection = layers;
    layersWithCorrection[0].correctedImage = layersWithCorrection[0].image.convertToFormat(QImage::Format_RGB32);
    layersWithCorrection[0].correctedImage.fill(Qt::red);
    const QRectF layerBounds = layers[0].worldRect.united(layers[1].worldRect);
    masks->setImageLayers(layersWithCorrection, layerBounds);
    ASSERT_TRUE(brightnessCorrection->isEnabled());
    fused->setChecked(true);
    brightnessCorrection->setChecked(true);
    EXPECT_FALSE(fused->isChecked());
    const QImage correctedTiles = canvas->grab().toImage();
    EXPECT_NE(correctedTiles.pixelColor(firstPixel), opaque.pixelColor(firstPixel));
    masks->setExcludedMaskOverlay(maskOverlay);
    for (QCheckBox *overlay : {referenceLayer, excludedMask, tileOutlines, provenance}) {
        overlay->setChecked(true);
        EXPECT_NE(canvas->grab().toImage(), correctedTiles) << overlay->objectName().toStdString();
        overlay->setChecked(false);
        EXPECT_EQ(canvas->grab().toImage(), correctedTiles) << overlay->objectName().toStdString();
    }
    masks->setExcludedMaskOverlay(results.excludedMaskOverlay);
    brightnessCorrection->setChecked(false);

    canvas->setZoom(DOUBLE_ZOOM);
    const QPoint zoomedProbe(canvas->width() / 8, firstPixel.y());
    EXPECT_NE(grayAt(opaque, zoomedProbe), FIRST_TIFF_GRAY);
    EXPECT_EQ(grayAt(canvas->grab().toImage(), zoomedProbe), FIRST_TIFF_GRAY);

    canvas->fitToWindow();
    const QImage beforeGridChange = canvas->grab().toImage();
    EXPECT_EQ(grayAt(beforeGridChange, firstPixel), FIRST_TIFF_GRAY);
    auto *alignment = window.findChild<QPushButton *>(QStringLiteral("mode2"));
    ASSERT_NE(alignment, nullptr);
    auto *seamMode = window.findChild<QPushButton *>(QStringLiteral("mode3"));
    ASSERT_NE(seamMode, nullptr);
    auto *seamProvenance = window.findChild<QPushButton *>(QStringLiteral("tileProvenanceButton"));
    ASSERT_NE(seamProvenance, nullptr);
    fused->setChecked(true);
    seamMode->click();
    const QImage mosaicWithoutProvenance = canvas->grab().toImage();
    seamProvenance->click();
    EXPECT_NE(canvas->grab().toImage(), mosaicWithoutProvenance);
    EXPECT_FALSE(provenance->isChecked());
    seamProvenance->click();
    EXPECT_EQ(canvas->grab().toImage(), mosaicWithoutProvenance);

    ASSERT_FALSE(results.pairs.isEmpty());
    FrontendUtils::PairAlignmentInfo pairWithRejectedPoint = results.pairs.front();
    pairWithRejectedPoint.totalMatches = 2;
    pairWithRejectedPoint.pointsInA = {QPointF(100, 100), QPointF(200, 150)};
    pairWithRejectedPoint.pointsInB = {QPointF(100, 100), QPointF(200, 150)};
    pairWithRejectedPoint.isInlier = {true, false};
    auto *pairMode = window.findChild<QPushButton *>(QStringLiteral("mode2"));
    ASSERT_NE(pairMode, nullptr);
    ASSERT_TRUE(pairMode->isEnabled());
    pairMode->click();
    canvas->setAlignmentOverview(results.tiles, {pairWithRejectedPoint});
    canvas->fitToWindow();
    QApplication::processEvents();
    ASSERT_TRUE(controlPoints->isVisible());
    ASSERT_TRUE(alignmentErrors->isVisible());
    ASSERT_TRUE(controlPoints->isEnabled());
    ASSERT_TRUE(alignmentErrors->isEnabled());
    ASSERT_TRUE(controlPoints->isChecked());
    ASSERT_TRUE(canvas->areControlPointsVisible());
    const QImage alignmentWithPoints = canvas->grab().toImage();
    controlPoints->click();
    ASSERT_FALSE(canvas->areControlPointsVisible());
    EXPECT_NE(canvas->grab().toImage(), alignmentWithPoints);
    controlPoints->click();
    const QImage alignmentWithError = canvas->grab().toImage();
    alignmentErrors->click();
    EXPECT_NE(canvas->grab().toImage(), alignmentWithError);
    EXPECT_FALSE(canvas->isAlignmentErrorVisible());
    alignmentErrors->click();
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
    auto *fused = window.findChild<QCheckBox *>(QStringLiteral("fusedMosaicCheck"));
    auto *global = window.findChild<QSlider *>(QStringLiteral("globalOpacitySlider"));
    auto *individual = window.findChild<QSlider *>(QStringLiteral("layerOpacitySlider"));
    auto *selector = window.findChild<QComboBox *>(QStringLiteral("layerSelector"));
    auto *visible = window.findChild<QCheckBox *>(QStringLiteral("layerVisibilityCheck"));
    auto *cropButton = window.findChild<QPushButton *>(QStringLiteral("cropButton"));
    ASSERT_NE(assembly, nullptr);
    ASSERT_NE(fused, nullptr);
    ASSERT_NE(global, nullptr);
    ASSERT_NE(individual, nullptr);
    ASSERT_NE(selector, nullptr);
    ASSERT_NE(visible, nullptr);
    ASSERT_NE(cropButton, nullptr);

    ASSERT_TRUE(assembly->isEnabled());
    assembly->click();
    ASSERT_TRUE(fused->isChecked());
    fused->click();   // passe aux calques superposés pour tester leurs contrôles d'opacité/visibilité
    canvas->setFixedSize(768, 400);
    canvas->fitToWindow();
    window.show();
    QApplication::processEvents();
    const QImage originalMosaic = canvas->mosaicPreview();

    auto selectMode = [&](const char *name) {
        auto *button = window.findChild<QPushButton *>(QString::fromLatin1(name));
        ASSERT_NE(button, nullptr);
        ASSERT_TRUE(button->isEnabled());
        button->click();
    };
    selectMode("mode4");   // Image finale, mosaïque fusionnée active par défaut : lignes de couture masquées par défaut
    EXPECT_FALSE(canvas->isSeamVisible());
    fused = window.findChild<QCheckBox *>(QStringLiteral("fusedMosaicCheck"));
    ASSERT_NE(fused, nullptr);
    if (!fused->isChecked())
        fused->click();
    EXPECT_TRUE(fused->isChecked());
    const QImage fusedWithoutSeams = canvas->grab().toImage();
    canvas->setSeamVisible(true);   // la case « Lignes de couture » agit aussi sur la mosaïque fusionnée
    EXPECT_NE(canvas->grab().toImage(), fusedWithoutSeams);
    canvas->setSeamVisible(false);

    fused->click();   // passe aux calques superposés
    const QImage withoutSeams = canvas->grab().toImage();
    canvas->setSeamVisible(true);
    const QImage withSeams = canvas->grab().toImage();
    EXPECT_NE(withSeams, withoutSeams);
    canvas->setSeamVisible(false);
    selectMode("mode3");   // Ligne de couture
    EXPECT_FALSE(cropButton->isVisible());
    const QImage seamViewBeforeCrop = canvas->grab().toImage();
    EXPECT_NE(seamViewBeforeCrop, fusedWithoutSeams);
    selectMode("mode2");   // Alignement
    EXPECT_NE(canvas->grab().toImage(), fusedWithoutSeams);
    selectMode("mode4");   // Image finale
    EXPECT_TRUE(cropButton->isVisible());
    EXPECT_EQ(canvas->mosaicPreview(), originalMosaic);

    cropButton->click();
    ASSERT_TRUE(cropButton->isChecked());
    ASSERT_TRUE(canvas->isCropToolActive());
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
    canvas->setZoom(100);   // zoom de seamViewBeforeCrop (fitToWindow)
    EXPECT_EQ(canvas->grab().toImage(), seamViewBeforeCrop);
    selectMode("mode4");
    ASSERT_TRUE(canvas->isCropped());
    canvas->resetCrop();
    EXPECT_EQ(canvas->mosaicPreview(), originalMosaic);
}

// Une référence initialement absente reste rechargeable depuis le même chemin Unicode.
TEST_F(PipelineWorkerTestClass, ReferenceLoadFailureCanBeRetriedAtTheSamePath) {
    ArtworkCanvas canvas;
    MasksTab masks(nullptr, &canvas);
    const QString path = QString::fromStdString(IONs::pathToUtf8(rootDirectory / "référence_作品.png"));
    masks.setReferenceImagePath(path);
    EXPECT_FALSE(canvas.hasReferenceImage());

    QImage reference(32, 32, QImage::Format_RGB32);
    reference.fill(Qt::red);
    ASSERT_TRUE(reference.save(path));
    masks.setReferenceImagePath(path);
    EXPECT_TRUE(canvas.hasReferenceImage());
    masks.reloadReferenceImage(QString());
    EXPECT_FALSE(canvas.hasReferenceImage());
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
// Une lecture des résultats enregistrés occupe le moteur sans qu'un calcul tourne : partir à l'accueil sans
// l'attendre y laissait la création et l'ouverture d'un projet refusées en silence (#387).
TEST_F(HomeNavigationTestClass, ReturningHomeWaitsForASavedResultsLoad) {
    ASSERT_TRUE(startSavedResultsLoad());

    answerNextQuestion(QMessageBox::YesRole);   // aucune question ne doit s'ouvrir : rien à mettre en pause
    homeAction->trigger();

    EXPECT_FALSE(questionShown);
    EXPECT_EQ(pages->currentWidget(), workspace);
    ASSERT_NE(waitDialog(), nullptr);

    EXPECT_TRUE(waitUntilIdle());
    EXPECT_EQ(pages->currentWidget(), home);
}

// Refuser la mise en pause laisse le calcul et l'espace de travail intacts.
TEST_F(HomeNavigationTestClass, RefusingThePauseKeepsTheWorkspace) {
    ASSERT_TRUE(startRun());

    answerNextQuestion(QMessageBox::NoRole);
    homeAction->trigger();

    EXPECT_TRUE(questionShown);
    EXPECT_EQ(waitDialog(), nullptr);
    EXPECT_EQ(pages->currentWidget(), workspace);

    waitUntilIdle();
    EXPECT_EQ(pages->currentWidget(), workspace);
}

// Fermer la boîte d'attente renonce au retour à l'accueil : l'opérateur ne doit pas y être emporté plus tard,
// à la fin d'une étape qui peut durer plusieurs minutes.
TEST_F(HomeNavigationTestClass, ClosingTheWaitDialogGivesUpOnGoingHome) {
    ASSERT_TRUE(startSavedResultsLoad());

    homeAction->trigger();
    ASSERT_NE(waitDialog(), nullptr);
    waitDialog()->close();

    EXPECT_TRUE(waitUntilIdle());
    EXPECT_EQ(pages->currentWidget(), workspace);
}

// Le refus d'un moteur occupé passait par la barre d'état, masquée sur l'accueil : le bouton paraissait mort.
TEST_F(HomeNavigationTestClass, ABusyEngineRefusesANewProjectVisibly) {
    ASSERT_TRUE(startSavedResultsLoad());

    answerNextQuestion(QMessageBox::AcceptRole);
    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "initializeNewProject", Qt::DirectConnection,
                                          Q_ARG(QString, QStringLiteral("Essai")), Q_ARG(QString, QString()),
                                          Q_ARG(QStringList, QStringList())));

    EXPECT_TRUE(questionShown);
    EXPECT_TRUE(waitUntilIdle());
}

// La confirmation « Relancer à partir de… » nomme les vraies étapes de la chaîne, sans numéro ni mention de maquette
// (#208).
TEST(RunRestartConfirmationTest, ListsTheRealStepNames) {
    constexpr int FIRST_STEP = 3;
    const auto steps = FrontendUtils::pipelineSteps(FrontendNs::PipelineChoices{});
    ASSERT_GT(steps.size(), static_cast<std::size_t>(FIRST_STEP));
    QWidget parent;
    QString title;
    QStringList kept;
    QStringList recalculated;
    QStringList labels;
    QTimer::singleShot(0, &parent, [&]() {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (dialog == nullptr)
            return;
        title = dialog->windowTitle();
        const auto lists = dialog->findChildren<QListWidget *>();
        if (lists.size() == 2) {
            for (int row = 0; row < lists[0]->count(); ++row)
                kept.append(lists[0]->item(row)->text());
            for (int row = 0; row < lists[1]->count(); ++row)
                recalculated.append(lists[1]->item(row)->text());
        }
        for (const QLabel *label : dialog->findChildren<QLabel *>())
            labels.append(label->text());
        dialog->reject();
    });

    EXPECT_FALSE(DialogHelpers::confirmRunRestart(&parent, FIRST_STEP, FrontendNs::PipelineChoices{}).has_value());

    EXPECT_EQ(title, QStringLiteral("Relancer à partir de « %1 »").arg(steps[FIRST_STEP - 1].displayName));
    ASSERT_EQ(kept.size(), FIRST_STEP - 1);
    ASSERT_EQ(recalculated.size(), static_cast<int>(steps.size()) - FIRST_STEP + 1);
    for (std::size_t index = 0; index < steps.size(); ++index) {
        const bool isKept = static_cast<int>(index) < FIRST_STEP - 1;
        const QString expected = isKept ? QStringLiteral("%1 : résultat conservé").arg(steps[index].displayName)
                                        : QStringLiteral("%1 : résultat recalculé").arg(steps[index].displayName);
        const QString actual = isKept ? kept[static_cast<int>(index)]
                                      : recalculated[static_cast<int>(index) - FIRST_STEP + 1];
        EXPECT_EQ(actual, expected);
    }
    EXPECT_FALSE(labels.join(QStringLiteral(" ")).contains(QStringLiteral("maquette")));
}

// La confirmation propose les options des étapes recalculées (étape de départ comprise), pas celles des étapes
// réutilisées, et renvoie les choix modifiés ; la liste des étapes recalculées suit le changement.
TEST(RunRestartConfirmationTest, LetsTheOperatorChangeTheOptionsOfRecalculatedSteps) {
    FrontendNs::PipelineChoices choices;
    choices.estimateOverlap = true;
    const auto steps = FrontendUtils::pipelineSteps(choices);
    const auto seamStep = std::find_if(steps.cbegin(), steps.cend(), [&choices](const auto &step) {
        return step.technicalName == choices.seamStep;
    });
    ASSERT_NE(seamStep, steps.cend());
    const int firstStep = static_cast<int>(seamStep - steps.cbegin()) + 1;

    QWidget parent;
    int comboCount = -1;
    QString title;
    QStringList recalculated;
    QTimer::singleShot(0, &parent, [&]() {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (dialog == nullptr)
            return;
        const auto combos = dialog->findChildren<QComboBox *>();
        comboCount = static_cast<int>(combos.size());
        for (QComboBox *combo : combos) {
            const int index = combo->findData(QStringLiteral("dynamic-programming-dijkstra"));
            if (index >= 0)
                combo->setCurrentIndex(index);
        }
        title = dialog->windowTitle();
        const auto lists = dialog->findChildren<QListWidget *>();
        if (lists.size() == 2) {
            for (int row = 0; row < lists[1]->count(); ++row)
                recalculated.append(lists[1]->item(row)->text());
        }
        dialog->accept();
    });

    const auto result = DialogHelpers::confirmRunRestart(&parent, firstStep, choices);

    EXPECT_EQ(comboCount, 2);   // couture et vérification
    ASSERT_TRUE(result.has_value());
    const FrontendNs::PipelineChoices restart = result.value_or(FrontendNs::PipelineChoices{});
    EXPECT_EQ(restart.seamStep, "dynamic-programming-dijkstra");
    EXPECT_EQ(restart.matchingStep, choices.matchingStep);
    EXPECT_TRUE(restart.estimateOverlap);
    const auto newSteps = FrontendUtils::pipelineSteps(restart);
    EXPECT_EQ(title, QStringLiteral("Relancer à partir de « %1 »")
                         .arg(newSteps[static_cast<std::size_t>(firstStep - 1)].displayName));
    ASSERT_FALSE(recalculated.isEmpty());
    EXPECT_EQ(recalculated.front(),
              QStringLiteral("%1 : résultat recalculé").arg(newSteps[static_cast<std::size_t>(firstStep - 1)].displayName));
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

TEST(LogPanelClearConfirmationTest, KeepsEntriesOnCancelAndClearsThemAfterConfirmation) {
    LogPanel panel(nullptr);
    panel.appendLog(QStringLiteral("entrée à conserver ou supprimer"), QStringLiteral("info"));
    auto *clearButton = panel.findChild<QPushButton *>();
    auto *infoBox = panel.findChild<QCheckBox *>();
    ASSERT_NE(clearButton, nullptr);
    ASSERT_NE(infoBox, nullptr);

    const auto clickClearAndAnswer = [&panel, clearButton](QMessageBox::StandardButton answer) {
        bool confirmationShown = false;
        QTimer::singleShot(0, &panel, [&confirmationShown, answer]() {
            auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            ASSERT_NE(dialog, nullptr);
            confirmationShown = true;
            EXPECT_TRUE(dialog->text().contains(
                QStringLiteral("Toutes les entrées du journal seront définitivement effacées.")));
            ASSERT_NE(dialog->button(answer), nullptr);
            dialog->button(answer)->click();
        });
        clearButton->click();
        EXPECT_TRUE(confirmationShown);
    };

    clickClearAndAnswer(QMessageBox::No);
    EXPECT_EQ(infoBox->text(), QStringLiteral("Info (1)"));
    EXPECT_TRUE(clearButton->isEnabled());

    clickClearAndAnswer(QMessageBox::Yes);
    EXPECT_EQ(infoBox->text(), QStringLiteral("Info (0)"));
    EXPECT_FALSE(clearButton->isEnabled());
}

TEST(AlignmentTabTest, UpdatesFilteredMembershipAndKeepsSortedRowCellsTogether)
{
    AlignmentTab tab(nullptr, nullptr);
    auto *table = tab.findChild<QTableWidget *>(QStringLiteral("pairTable"));
    auto *filter = tab.findChild<QCheckBox *>();
    ASSERT_NE(table, nullptr);
    ASSERT_NE(filter, nullptr);

    FrontendUtils::PairAlignmentInfo first;
    first.pairIndex = 0;
    FrontendUtils::PairAlignmentInfo second;
    second.pairIndex = 1;
    second.totalMatches = 2;
    second.optimizationErrorPx = 15.0;
    tab.setPairs({first, second}, 0);

    filter->setChecked(true);
    ASSERT_EQ(table->rowCount(), 1);
    first.totalMatches = 3;
    first.optimizationErrorPx = 10.0;
    tab.updatePair(first);
    EXPECT_EQ(table->rowCount(), 0);
    first.totalMatches = 0;
    tab.updatePair(first);
    ASSERT_EQ(table->rowCount(), 1);
    EXPECT_EQ(table->item(0, 0)->data(Qt::UserRole).toInt(), 0);

    filter->setChecked(false);
    table->sortByColumn(1, Qt::AscendingOrder);
    const QString firstError = table->item(0, 2)->text();
    const QString secondError = table->item(1, 2)->text();
    ASSERT_NE(firstError, secondError);
    first.totalMatches = 4;
    tab.updatePair(first);
    EXPECT_EQ(table->item(0, 0)->data(Qt::UserRole).toInt(), 1);
    EXPECT_EQ(table->item(0, 2)->text(), secondError);
    EXPECT_EQ(table->item(1, 0)->data(Qt::UserRole).toInt(), 0);
    EXPECT_EQ(table->item(1, 2)->text(), firstError);
}

// Un calcul en cours ou en pause refuse une relance : le bouton reste visible pour annoncer les corrections, mais grisé.
TEST(AlignmentTabTest, RelaunchButtonIsGreyedWhileTheEngineIsBusy)
{
    AlignmentTab tab(nullptr, nullptr);
    auto *relaunch = tab.findChild<QPushButton *>(QStringLiteral("recalculatePairsButton"));
    ASSERT_NE(relaunch, nullptr);
    tab.setPairs({FrontendUtils::PairAlignmentInfo()}, 0);

    tab.setManualCorrectionState(1, true, false);
    EXPECT_FALSE(relaunch->parentWidget()->isHidden());
    EXPECT_FALSE(relaunch->isEnabled());

    tab.setManualCorrectionState(1, true);
    EXPECT_TRUE(relaunch->isEnabled());
}

// Vérifie que drawSeamLines trace les coutures purement verticales et horizontales (rectangle englobant d'épaisseur 0)
// et respecte le bouton bascule de visibilité du mode Ligne de couture.
TEST(PipelineWorkerTest, ArtworkCanvasSeamRenderingDrawsStraightLinesAndRespectsToggle) {
    ArtworkCanvas canvas;
    canvas.resize(400, 300);
    QImage mosaic(200, 200, QImage::Format_RGB32);
    mosaic.fill(Qt::black);
    canvas.setImagePaths({QStringLiteral("dummy.tif")});
    canvas.setMosaicPreview(mosaic);
    canvas.setMode(FrontendUtils::kModeSeam);
    canvas.setZoom(100);

    SeamLines seams;
    seams.frame = QSize(200, 200);
    seams.lines.append(QPolygonF({QPointF(100.0, 0.0), QPointF(100.0, 200.0)}));
    seams.lines.append(QPolygonF({QPointF(0.0, 100.0), QPointF(200.0, 100.0)}));
    seams.lines.append(QPolygonF({QPointF(5000.0, 0.0), QPointF(5000.0, 200.0)}));
    canvas.setSeamLines(seams);

    const QRect r = canvas.mosaicDisplayedRect();
    ASSERT_FALSE(r.isEmpty());
    const QPoint verticalSample(r.center().x(), r.top() + r.height() / 4);
    const QPoint horizontalSample(r.left() + r.width() / 4, r.center().y());
    const QPoint backgroundSample(r.left() + r.width() / 4, r.top() + r.height() / 4);

    QImage withSeams(canvas.size(), QImage::Format_ARGB32);
    canvas.render(&withSeams);
    EXPECT_GT(withSeams.pixelColor(verticalSample).red(), 150);
    EXPECT_GT(withSeams.pixelColor(horizontalSample).red(), 150);
    EXPECT_LT(withSeams.pixelColor(backgroundSample).red(), 20);

    canvas.setSeamModeLineVisible(false);
    QImage withoutSeams(canvas.size(), QImage::Format_ARGB32);
    canvas.render(&withoutSeams);
    EXPECT_LT(withoutSeams.pixelColor(verticalSample).red(), 20);
    EXPECT_LT(withoutSeams.pixelColor(horizontalSample).red(), 20);
}

TEST_F(PipelineWorkerTestClass, PausedMainWindowBlocksNewRunAndResumesAfterGridValidation) {
    MainWindow window;
    auto *grid = window.findChild<ProjectGrid *>();
    auto *runner = window.findChild<PipelineRunnerClass *>();
    auto *runBtn = window.findChild<QPushButton *>(QStringLiteral("runPipelineButton"));
    auto *stopBtn = window.findChild<QPushButton *>(QStringLiteral("stopPipelineButton"));
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(runBtn, nullptr);
    ASSERT_NE(stopBtn, nullptr);

    const fs::path wideTilesDir = rootDirectory / "wide_tiles";
    fs::create_directories(wideTilesDir);
    constexpr int wideShift = 240;
    cv::Mat wideTexture(TILE_HEIGHT, wideShift + TILE_WIDTH, CV_32F);
    cv::RNG randomGenerator(TEXTURE_SEED);
    randomGenerator.fill(wideTexture, cv::RNG::UNIFORM, 0.0, 1.0);
    cv::GaussianBlur(wideTexture, wideTexture, cv::Size(), 2.0);
    cv::normalize(wideTexture, wideTexture, PIXEL_MINIMUM, PIXEL_MAXIMUM, cv::NORM_MINMAX);
    cv::Mat wideTexture16;
    wideTexture.convertTo(wideTexture16, CV_16U);
    IONs::writeImage(wideTilesDir / "img_C00_R00.tif", wideTexture16(cv::Rect(0, 0, TILE_WIDTH, TILE_HEIGHT)));
    IONs::writeImage(wideTilesDir / "img_C01_R00.tif", wideTexture16(cv::Rect(wideShift, 0, TILE_WIDTH, TILE_HEIGHT)));

    const QString tileDir = QString::fromStdString(IONs::pathToUtf8(wideTilesDir));
    const QStringList tilePaths = {
        QString::fromStdString(IONs::pathToUtf8(wideTilesDir / "img_C00_R00.tif")),
        QString::fromStdString(IONs::pathToUtf8(wideTilesDir / "img_C01_R00.tif"))};
    ASSERT_TRUE(QMetaObject::invokeMethod(
        &window, "initializeNewProject", Qt::DirectConnection,
        Q_ARG(QString, QStringLiteral("PauseResumeTest")),
        Q_ARG(QString, tileDir),
        Q_ARG(QStringList, tilePaths)));
    ProjectGrid::State gridState = grid->state();
    gridState.horizontalOverlap = 40;
    grid->setState(gridState);

    const auto validateGridClosingModal = [&]() {
        bool sawValidated = false;
        QTimer modalWatcher;
        QObject::connect(&modalWatcher, &QTimer::timeout, &window, [&]() {
            if (auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                sawValidated = dialog->windowTitle() == QStringLiteral("Grille validée");
                modalWatcher.stop();
                dialog->accept();
            }
        });
        modalWatcher.start(1);
        grid->validateGrid();
        QApplication::processEvents();
        ASSERT_TRUE(sawValidated);
        ASSERT_TRUE(grid->state().gridValidated);
    };
    validateGridClosingModal();

    QEventLoop pauseLoop;
    bool sawStopVisibleDuringRun = false;
    QString runButtonTextDuringRun;
    QMetaObject::Connection runStartedConn = QObject::connect(
        runner, &PipelineRunnerClass::runStarted, &window, [&]() {
            sawStopVisibleDuringRun = !stopBtn->isHidden();
            runButtonTextDuringRun = runBtn->text();
            EXPECT_EQ(window.findChild<QPushButton *>(QStringLiteral("cancelRunButton")), nullptr);
        });
    bool pauseRequestedAfterStep1 = false;
    QMetaObject::Connection pauseOnStepConn = QObject::connect(
        runner, &PipelineRunnerClass::stepChanged, &window, [&](int stepNumber, const QString &) {
            if (!pauseRequestedAfterStep1 && stepNumber >= 2) {
                pauseRequestedAfterStep1 = true;
                runner->pauseRun();
            }
        });
    QObject::connect(runner, &PipelineRunnerClass::pausedStateChanged, &pauseLoop, [&](bool isPaused) {
        if (isPaused)
            pauseLoop.quit();
    });
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &pauseLoop, &QEventLoop::quit);
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &pauseLoop, &QEventLoop::quit);

    runBtn->click();
    pauseLoop.exec();
    QObject::disconnect(runStartedConn);
    QObject::disconnect(pauseOnStepConn);

    EXPECT_TRUE(sawStopVisibleDuringRun);
    EXPECT_EQ(runButtonTextDuringRun, QStringLiteral("Pause"));
    ASSERT_TRUE(pauseRequestedAfterStep1);
    ASSERT_TRUE(runner->isPaused());
    EXPECT_FALSE(runner->isRunning());
    EXPECT_FALSE(stopBtn->isHidden());
    EXPECT_EQ(runBtn->text(), QStringLiteral("Reprendre"));
    EXPECT_EQ(window.findChild<QPushButton *>(QStringLiteral("cancelRunButton")), nullptr);

    QAction *runAllAction = nullptr;
    for (QAction *action : window.findChildren<QAction *>()) {
        if (action->text() == QStringLiteral("Tout lancer")) {
            runAllAction = action;
            break;
        }
    }
    ASSERT_NE(runAllAction, nullptr);
    runAllAction->trigger();
    EXPECT_TRUE(runner->isPaused());
    EXPECT_FALSE(runner->isRunning());
    EXPECT_TRUE(window.statusBar()->currentMessage().contains(QStringLiteral("en pause")));

    grid->invalidateGrid();
    ASSERT_FALSE(grid->state().gridValidated);

    bool sawGridWarning = false;
    QTimer warningWatcher;
    QObject::connect(&warningWatcher, &QTimer::timeout, &window, [&]() {
        if (auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            sawGridWarning = dialog->windowTitle() == QStringLiteral("Grille non validée");
            warningWatcher.stop();
            dialog->accept();
        }
    });
    warningWatcher.start(1);
    runBtn->click();
    QApplication::processEvents();
    EXPECT_TRUE(sawGridWarning);
    EXPECT_TRUE(runner->isPaused());
    EXPECT_FALSE(runner->isRunning());

    validateGridClosingModal();

    QEventLoop resumeLoop;
    bool finished = false;
    QString mosaicPath;
    QStringList resumeLogs;
    QString failedDetails;
    QObject::connect(runner, &PipelineRunnerClass::logMessage, &window,
                     [&](const QString &msg) { resumeLogs.append(msg); });
    QObject::connect(runner, &PipelineRunnerClass::runFailed, &window,
                     [&](int step, const QString &name, const QString &explanation) {
                         failedDetails = QStringLiteral("step=%1 name=%2 msg=%3").arg(step).arg(name, explanation);
                     });
    QTimer unexpectedModalWatcher;
    QObject::connect(&unexpectedModalWatcher, &QTimer::timeout, &window, [&]() {
        if (QWidget *modal = QApplication::activeModalWidget()) {
            ADD_FAILURE() << "Unexpected modal dialog during resume: " << modal->windowTitle().toStdString()
                          << " | " << failedDetails.toStdString()
                          << " | logs=" << resumeLogs.join(QStringLiteral(" ; ")).toStdString();
            unexpectedModalWatcher.stop();
            modal->close();
        }
    });
    unexpectedModalWatcher.start(5);
    QObject::connect(runner, &PipelineRunnerClass::mosaicFileReady, &window,
                     [&](const QString &path) { mosaicPath = path; });
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &resumeLoop, [&]() {
        finished = true;
        resumeLoop.quit();
    });
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &resumeLoop, &QEventLoop::quit);

    runBtn->click();
    resumeLoop.exec();
    unexpectedModalWatcher.stop();

    ASSERT_TRUE(finished) << failedDetails.toStdString();
    const bool reusedCheckpoint = std::any_of(resumeLogs.cbegin(), resumeLogs.cend(), [](const QString &line) {
        return line.startsWith(QStringLiteral("resuming at step "));
    });
    EXPECT_TRUE(reusedCheckpoint) << resumeLogs.join(QStringLiteral(" ; ")).toStdString();
    EXPECT_FALSE(runner->isPaused());
    EXPECT_TRUE(stopBtn->isHidden());
    EXPECT_FALSE(mosaicPath.isEmpty());
    EXPECT_TRUE(fs::is_regular_file(IONs::pathFromUtf8(mosaicPath.toStdString())));

    // Vérifie le clic sur « Arrêter » depuis une pause, puis pendant une exécution active.
    QEventLoop secondPauseLoop;
    bool secondPauseRequested = false;
    QMetaObject::Connection secondPauseConn = QObject::connect(
        runner, &PipelineRunnerClass::stepChanged, &window, [&](int stepNumber, const QString &) {
            if (!secondPauseRequested && stepNumber >= 2) {
                secondPauseRequested = true;
                runner->pauseRun();
            }
        });
    QMetaObject::Connection secondPauseStateConn = QObject::connect(
        runner, &PipelineRunnerClass::pausedStateChanged, &secondPauseLoop, [&](bool isPaused) {
            if (isPaused)
                secondPauseLoop.quit();
        });
    QMetaObject::Connection secondPauseFinishConn = QObject::connect(
        runner, &PipelineRunnerClass::runFinished, &secondPauseLoop, &QEventLoop::quit);
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &secondPauseLoop, &QEventLoop::quit);

    runBtn->click();
    secondPauseLoop.exec();
    QObject::disconnect(secondPauseConn);
    QObject::disconnect(secondPauseStateConn);
    QObject::disconnect(secondPauseFinishConn);

    ASSERT_TRUE(runner->isPaused());
    stopBtn->click();
    EXPECT_FALSE(runner->isPaused());
    EXPECT_TRUE(stopBtn->isHidden());
    EXPECT_EQ(runBtn->text(), QStringLiteral("Tout lancer"));

    QEventLoop cancelLoop;
    bool activeCancelClicked = false;
    bool cancelled = false;
    QMetaObject::Connection activeCancelConn = QObject::connect(
        runner, &PipelineRunnerClass::runStarted, &window, [&]() {
            if (!activeCancelClicked) {
                activeCancelClicked = true;
                stopBtn->click();
            }
        });
    QObject::connect(runner, &PipelineRunnerClass::runCancelled, &cancelLoop, [&]() {
        cancelled = true;
        cancelLoop.quit();
    });
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &cancelLoop, &QEventLoop::quit);
    QTimer::singleShot(ASYNC_WAIT_TIMEOUT_MS, &cancelLoop, &QEventLoop::quit);

    runAllAction->trigger();
    cancelLoop.exec();
    QObject::disconnect(activeCancelConn);

    EXPECT_TRUE(activeCancelClicked);
    EXPECT_TRUE(cancelled);
    EXPECT_FALSE(runner->isRunning());
    EXPECT_FALSE(runner->isPaused());
    EXPECT_TRUE(stopBtn->isHidden());
}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen"); // NOLINT(misc-include-cleaner)
    QApplication app(argc, argv); // NOLINT(misc-include-cleaner)
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}


TEST_F(PipelineWorkerTestClass, AssemblyHistorySurvivesCheckpointResume) {
    PipelineWorkerClass worker;
    QString snapshot;
    QObject::connect(&worker, &PipelineWorkerClass::resultsReady, [&](const PipelineResults& results) {
        if (!results.assemblyReportJson.isEmpty()) snapshot = results.assemblyReportJson;
    });
    const Json script = makeScript(tilesDirectory, outputDirectory, checkpointDirectory);
    worker.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    ASSERT_FALSE(snapshot.isEmpty());
    const Json first = Json::parse(snapshot.toStdString());
    ASSERT_EQ(first.at("tiles").size(), 2U);
    ASSERT_EQ(first.at("mosaicPlacements").size(), 2U);
    EXPECT_EQ(first.at("mosaicPlacements").at(0).at("x"), 0);
    EXPECT_FALSE(first.contains("softwareBuild"));
    snapshot.clear();
    worker.runPipeline(QString::fromStdString(script.dump()), QString(), true, true);
    ASSERT_FALSE(snapshot.isEmpty());
    const Json resumed = Json::parse(snapshot.toStdString());
    EXPECT_EQ(resumed.at("tiles"), first.at("tiles"));
    EXPECT_EQ(resumed.at("positions"), first.at("positions"));
    EXPECT_EQ(resumed.at("mosaicPlacements"), first.at("mosaicPlacements"));
    EXPECT_EQ(resumed.at("steps"), first.at("steps"));
}
