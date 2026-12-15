// tests/frontend/test_pipeline_error_alert.cpp
// Tests unitaires dédiés à l'alerte d'échec du pipeline :
// libellés des étapes, signal pipelineFailed / runFailed avec explication lisible,
// absence de faux positifs (succès, annulation) et comportement de DialogHelpers::showPipelineErrorDialog.
#include "assembly_tab.h"
#include "dialog_helpers.h"
#include "frontendutils.h"
#include "logpanel.h"
#include "mainwindow.h"
#include "pipeline_runner.h"
#include "pipeline_worker.h"
#include "projectgrid.h"

#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp> // NOLINT(misc-include-cleaner)
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/imgproc.hpp>

#include <QtCore/QByteArray>
#include <QtCore/QEventLoop>
#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>
#include <QtCore/qglobal.h>
#include <QtWidgets/QApplication>
#include <QtWidgets/QDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QStackedWidget>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;
using Json = nlohmann::json; // NOLINT(misc-include-cleaner)

namespace {

    constexpr int TILE_WIDTH = 400;
    constexpr int TILE_HEIGHT = 300;
    constexpr int TILE_SHIFT = 320;
    constexpr int UNIFORM_PIXEL_VALUE = 1000;
    constexpr int TEXTURE_SEED = 12345;
    constexpr double TEXTURE_SIGMA = 3.0;
    constexpr double PIXEL_MINIMUM = 2000.0;
    constexpr double PIXEL_MAXIMUM = 60000.0;
    constexpr int ASYNC_WAIT_TIMEOUT_MS = 15000;
    constexpr int MODAL_WATCHDOG_TIMEOUT_MS = 3000;

    void writeUniformTiles(const fs::path& directory) {
        fs::create_directories(directory);
        const cv::Mat blank(TILE_HEIGHT, TILE_WIDTH, CV_16U, cv::Scalar(UNIFORM_PIXEL_VALUE));
        IONs::writeImage(directory / IONs::pathFromUtf8("img_C00_R00.tif"), blank);
        IONs::writeImage(directory / IONs::pathFromUtf8("img_C01_R00.tif"), blank);
    }

    void writeTexturedTiles(const fs::path& directory) {
        fs::create_directories(directory);
        cv::Mat texture(TILE_HEIGHT, TILE_SHIFT + TILE_WIDTH, CV_32F);
        cv::RNG randomGenerator(TEXTURE_SEED);
        randomGenerator.fill(texture, cv::RNG::UNIFORM, 0.0, 1.0);
        cv::GaussianBlur(texture, texture, cv::Size(), TEXTURE_SIGMA);
        cv::normalize(texture, texture, PIXEL_MINIMUM, PIXEL_MAXIMUM, cv::NORM_MINMAX);
        cv::Mat texture16;
        texture.convertTo(texture16, CV_16U);
        IONs::writeImage(directory / IONs::pathFromUtf8("img_C00_R00.tif"),
                         texture16(cv::Rect(0, 0, TILE_WIDTH, TILE_HEIGHT)));
        IONs::writeImage(directory / IONs::pathFromUtf8("img_C01_R00.tif"),
                         texture16(cv::Rect(TILE_SHIFT, 0, TILE_WIDTH, TILE_HEIGHT)));
    }

    Json stringParameter(const std::string& name, const std::string& value) {
        return {{"valueType", "string"}, {"name", name}, {"value", value}};
    }

    Json makeMatchingScript(const fs::path& tilesDirectory, const fs::path& cacheDirectory) {
        const Json steps = Json::array({
            {{"name", "import"},
             {"parameters", Json::array({
                 stringParameter("path", IONs::pathToUtf8(tilesDirectory)),
                 stringParameter("cacheDirectory", IONs::pathToUtf8(cacheDirectory))
             })}},
            {{"name", "phase-correlation"}}
        });
        return {{"pipeline", {{"steps", steps}}}};
    }

    QPushButton* findButtonByText(QDialog* dialog, const QString& expectedText) {
        if (!dialog) return nullptr;
        for (QPushButton* button : dialog->findChildren<QPushButton*>()) {
            if (button->text().remove(QLatin1Char('&')) == expectedText) {
                return button;
            }
        }
        return nullptr;
    }

    QStringList collectLabelTexts(QDialog* dialog) {
        QStringList texts;
        if (!dialog) return texts;
        for (const QLabel* label : dialog->findChildren<QLabel*>()) {
            if (!label->text().isEmpty()) {
                texts.append(label->text());
            }
        }
        return texts;
    }

    template <typename DialogCall, typename Callback>
    auto executeModalWithWatchdog(DialogCall&& showDialog, Callback&& onDialogOpened, bool& watchdogTriggered) {
        watchdogTriggered = false;
        QTimer watchdog;
        watchdog.setSingleShot(true);
        QObject::connect(&watchdog, &QTimer::timeout, [&]() {
            watchdogTriggered = true;
            if (auto* modal = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
                modal->reject();
            }
        });
        watchdog.start(MODAL_WATCHDOG_TIMEOUT_MS);

        QTimer::singleShot(0, [&]() {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            EXPECT_NE(dialog, nullptr);
            if (!dialog) return;
            onDialogOpened(dialog);
            if (dialog->isVisible()) {
                dialog->reject();
            }
        });

        return showDialog();
    }

    class PipelineErrorAlertTestClass : public ::testing::Test {
        protected:
            fs::path rootDirectory;
            fs::path tilesDirectory;
            fs::path cacheDirectory;

            void SetUp() override {
                const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
                rootDirectory = fs::temp_directory_path() / ("kikirpa_error_alert_test_" + std::to_string(stamp));
                tilesDirectory = rootDirectory / "tiles";
                cacheDirectory = rootDirectory / "cache";
                fs::create_directories(tilesDirectory);
                fs::create_directories(cacheDirectory);
            }

            void TearDown() override {
                std::error_code errorCode;
                fs::remove_all(rootDirectory, errorCode);
            }
    };

}

TEST(FrontendUtilsStepNameTest, TranslatesKnownStepsAndFallsBackForUnknown) {
    const QString siftLabel = FrontendUtils::stepDisplayName("sift");
    const QString phaseLabel = FrontendUtils::stepDisplayName("phase-correlation");
    EXPECT_FALSE(siftLabel.isEmpty());
    EXPECT_NE(siftLabel, QStringLiteral("sift"));
    EXPECT_FALSE(phaseLabel.isEmpty());
    EXPECT_NE(phaseLabel, QStringLiteral("phase-correlation"));
    EXPECT_EQ(FrontendUtils::stepDisplayName("custom-unknown-step"),
              QStringLiteral("custom-unknown-step"));
}

TEST_F(PipelineErrorAlertTestClass, WorkerEmitsPipelineFailedWithStepAndExplanationWhenMatchingFails) {
    writeUniformTiles(tilesDirectory);
    const QString scriptText = QString::fromStdString(makeMatchingScript(tilesDirectory, cacheDirectory).dump());

    PipelineWorkerClass worker;
    int failureCount = 0;
    int failedStepNumber = 0;
    QString failedStepName;
    QString explanation;
    bool finishedSuccess = true;

    QObject::connect(&worker, &PipelineWorkerClass::pipelineFailed,
                     [&](int stepNumber, const QString& stepTechnicalName, const QString& reason) {
                         ++failureCount;
                         failedStepNumber = stepNumber;
                         failedStepName = stepTechnicalName;
                         explanation = reason;
                     });
    QObject::connect(&worker, &PipelineWorkerClass::pipelineFinished,
                     [&](bool success, const QString& /*error*/, const QImage& /*preview*/) {
                         finishedSuccess = success;
                     });

    worker.runPipeline(scriptText, QString(), true, false);

    EXPECT_FALSE(finishedSuccess);
    EXPECT_EQ(failureCount, 1);
    EXPECT_EQ(failedStepNumber, 2);
    EXPECT_EQ(failedStepName, QStringLiteral("phase-correlation"));
    EXPECT_FALSE(explanation.isEmpty());
    EXPECT_FALSE(explanation.contains(QLatin1Char('{')));
    EXPECT_FALSE(explanation.contains(QStringLiteral("no pair could be measured"), Qt::CaseInsensitive));
    // La traduction reconnaît le message anglais du backend : s'il change, ce test le signale au lieu d'un repli silencieux sur l'explication générique.
    EXPECT_TRUE(explanation.startsWith(QStringLiteral("Aucune correspondance fiable")));
}

TEST_F(PipelineErrorAlertTestClass, WorkerEmitsPipelineFailedAtStepZeroWhenScriptIsInvalid) {
    PipelineWorkerClass worker;
    int failureCount = 0;
    int failedStepNumber = -1;
    QString failedStepName;
    QString explanation;

    QObject::connect(&worker, &PipelineWorkerClass::pipelineFailed,
                     [&](int stepNumber, const QString& stepTechnicalName, const QString& reason) {
                         ++failureCount;
                         failedStepNumber = stepNumber;
                         failedStepName = stepTechnicalName;
                         explanation = reason;
                     });

    worker.runPipeline(QStringLiteral(R"({ "invalid": true })"), QString(), true, false);

    EXPECT_EQ(failureCount, 1);
    EXPECT_EQ(failedStepNumber, 0);
    EXPECT_TRUE(failedStepName.isEmpty());
    EXPECT_FALSE(explanation.isEmpty());
}

TEST_F(PipelineErrorAlertTestClass, RunnerEmitsRunFailedAfterRunFinishedWhenStepFails) {
    writeUniformTiles(tilesDirectory);
    PipelineRunnerClass runner;
    runner.setScriptJson(QString::fromStdString(makeMatchingScript(tilesDirectory, cacheDirectory).dump()));

    std::vector<std::string> eventOrder;
    bool runningDuringRunFailed = true;
    int failedStepNumber = 0;
    QString failedStepName;
    QString explanation;

    QEventLoop loop;
    QObject::connect(&runner, &PipelineRunnerClass::runFinished, [&]() {
        eventOrder.emplace_back("finished");
    });
    QObject::connect(&runner, &PipelineRunnerClass::runFailed,
                     [&](int stepNumber, const QString& stepTechnicalName, const QString& reason) {
                         eventOrder.emplace_back("failed");
                         runningDuringRunFailed = runner.isRunning();
                         failedStepNumber = stepNumber;
                         failedStepName = stepTechnicalName;
                         explanation = reason;
                         loop.quit();
                     });

    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    timeout.start(ASYNC_WAIT_TIMEOUT_MS);

    runner.startRun();
    loop.exec();

    ASSERT_EQ(eventOrder.size(), 2U);
    EXPECT_EQ(eventOrder[0], "finished");
    EXPECT_EQ(eventOrder[1], "failed");
    EXPECT_FALSE(runningDuringRunFailed);
    EXPECT_EQ(failedStepNumber, 2);
    EXPECT_EQ(failedStepName, QStringLiteral("phase-correlation"));
    EXPECT_FALSE(explanation.isEmpty());
}

TEST_F(PipelineErrorAlertTestClass, RunnerDoesNotEmitRunFailedOnSuccess) {
    writeTexturedTiles(tilesDirectory);
    PipelineRunnerClass runner;
    runner.setScriptJson(QString::fromStdString(makeMatchingScript(tilesDirectory, cacheDirectory).dump()));

    bool runFinishedEmitted = false;
    bool runFailedEmitted = false;

    QEventLoop loop;
    QObject::connect(&runner, &PipelineRunnerClass::runFinished, [&]() {
        runFinishedEmitted = true;
        loop.quit();
    });
    QObject::connect(&runner, &PipelineRunnerClass::runFailed, [&]() {
        runFailedEmitted = true;
    });

    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    timeout.start(ASYNC_WAIT_TIMEOUT_MS);

    runner.startRun();
    loop.exec();

    EXPECT_TRUE(runFinishedEmitted);
    EXPECT_FALSE(runFailedEmitted);
}

TEST_F(PipelineErrorAlertTestClass, RunnerDoesNotEmitRunFailedOnCancel) {
    writeTexturedTiles(tilesDirectory);
    PipelineRunnerClass runner;
    runner.setScriptJson(QString::fromStdString(makeMatchingScript(tilesDirectory, cacheDirectory).dump()));

    bool runCancelledEmitted = false;
    bool runFailedEmitted = false;

    QEventLoop loop;
    QObject::connect(&runner, &PipelineRunnerClass::stepChanged, [&](int stepNumber, const QString& /*stepName*/) {
        if (stepNumber == 1) {
            runner.cancelRun();
        }
    });
    QObject::connect(&runner, &PipelineRunnerClass::runCancelled, [&]() {
        runCancelledEmitted = true;
        loop.quit();
    });
    QObject::connect(&runner, &PipelineRunnerClass::runFailed, [&]() {
        runFailedEmitted = true;
    });

    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    timeout.start(ASYNC_WAIT_TIMEOUT_MS);

    runner.startRun();
    loop.exec();

    EXPECT_TRUE(runCancelledEmitted);
    EXPECT_FALSE(runFailedEmitted);
}

TEST(PipelineErrorDialogTest, DisplaysStepAndReturnsChosenAction) {
    const DialogHelpers::PipelineErrorInfo infoWithAlignment{
        3,
        FrontendUtils::stepDisplayName("sift"),
        QStringLiteral("Aucune correspondance fiable n'a pu être trouvée entre les tuiles voisines."),
        true
    };

    QStringList observedLabels;
    bool watchdogTriggered = false;
    const DialogHelpers::PipelineErrorAction logAction = executeModalWithWatchdog(
        [&]() { return DialogHelpers::showPipelineErrorDialog(nullptr, infoWithAlignment); },
        [&](QDialog* dialog) {
            observedLabels = collectLabelTexts(dialog);
            QPushButton* logButton = findButtonByText(dialog, QStringLiteral("Afficher le journal"));
            ASSERT_NE(logButton, nullptr);
            logButton->click();
        },
        watchdogTriggered);
    EXPECT_FALSE(watchdogTriggered);
    EXPECT_EQ(logAction, DialogHelpers::PipelineErrorAction::OpenLog);
    EXPECT_TRUE(observedLabels.join(QLatin1Char('\n')).contains(QStringLiteral("Appariement (SIFT)")));
    EXPECT_TRUE(observedLabels.join(QLatin1Char('\n')).contains(infoWithAlignment.explanation));

    const DialogHelpers::PipelineErrorAction alignAction = executeModalWithWatchdog(
        [&]() { return DialogHelpers::showPipelineErrorDialog(nullptr, infoWithAlignment); },
        [&](QDialog* dialog) {
            QPushButton* alignButton = findButtonByText(dialog, QStringLiteral("Voir l'alignement"));
            ASSERT_NE(alignButton, nullptr);
            alignButton->click();
        },
        watchdogTriggered);
    EXPECT_FALSE(watchdogTriggered);
    EXPECT_EQ(alignAction, DialogHelpers::PipelineErrorAction::OpenAlignment);
}

TEST(PipelineErrorDialogTest, HidesAlignmentButtonWhenNoPairsAndReturnsClose) {
    const DialogHelpers::PipelineErrorInfo infoWithoutPairs{
        0,
        QString(),
        QStringLiteral("La configuration du pipeline est invalide ou incomplète."),
        false
    };

    bool hasAlignmentButton = true;
    bool watchdogTriggered = false;
    const DialogHelpers::PipelineErrorAction closeAction = executeModalWithWatchdog(
        [&]() { return DialogHelpers::showPipelineErrorDialog(nullptr, infoWithoutPairs); },
        [&](QDialog* dialog) {
            hasAlignmentButton = findButtonByText(dialog, QStringLiteral("Voir l'alignement")) != nullptr;
            QPushButton* closeButton = findButtonByText(dialog, QStringLiteral("Fermer"));
            ASSERT_NE(closeButton, nullptr);
            closeButton->click();
        },
        watchdogTriggered);
    EXPECT_FALSE(watchdogTriggered);
    EXPECT_FALSE(hasAlignmentButton);
    EXPECT_EQ(closeAction, DialogHelpers::PipelineErrorAction::Close);
}

TEST_F(PipelineErrorAlertTestClass, WorkerReportsStepZeroWhenCheckpointRestoreFails) {
    writeUniformTiles(tilesDirectory);
    const fs::path checkpointDirectory = rootDirectory / "checkpoints";
    Json script = makeMatchingScript(tilesDirectory, cacheDirectory);
    script["run"] = {{"checkpointDirectory", IONs::pathToUtf8(checkpointDirectory)}};
    const QString scriptText = QString::fromStdString(script.dump());

    PipelineWorkerClass firstWorker;
    firstWorker.runPipeline(scriptText, QString(), true, false);
    ASSERT_TRUE(fs::remove(checkpointDirectory / "00_import" / "tiles.json"));

    PipelineWorkerClass resumeWorker;
    int failedStepNumber = -1;
    QString failedStepName = QStringLiteral("sentinel");
    QString explanation;
    QObject::connect(&resumeWorker, &PipelineWorkerClass::pipelineFailed,
                     [&](int stepNumber, const QString& stepTechnicalName, const QString& reason) {
                         failedStepNumber = stepNumber;
                         failedStepName = stepTechnicalName;
                         explanation = reason;
                     });
    // Le script annonce l'import terminé : run() doit relire sa sortie, et échoue. (La reprise relirait d'abord
    // les checkpoints et recalculerait l'import : #260.)
    script["run"]["completedSteps"] = Json::array({"import"});
    resumeWorker.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    EXPECT_EQ(failedStepNumber, 0);
    EXPECT_TRUE(failedStepName.isEmpty());
    EXPECT_TRUE(explanation.contains(QStringLiteral("première étape"), Qt::CaseInsensitive));
}

TEST_F(PipelineErrorAlertTestClass, WorkerReportsStepZeroWhenCheckpointPathContainsWarning) {
    writeUniformTiles(tilesDirectory);
    const fs::path checkpointDirectory = rootDirectory / "warning-checkpoints";
    Json script = makeMatchingScript(tilesDirectory, cacheDirectory);
    script["run"] = {{"checkpointDirectory", IONs::pathToUtf8(checkpointDirectory)}};
    const QString scriptText = QString::fromStdString(script.dump());

    PipelineWorkerClass firstWorker;
    firstWorker.runPipeline(scriptText, QString(), true, false);
    ASSERT_TRUE(fs::remove(checkpointDirectory / "00_import" / "tiles.json"));

    PipelineWorkerClass resumeWorker;
    int failedStepNumber = -1;
    QString failedStepName = QStringLiteral("sentinel");
    QString explanation;
    QString restoreLogSeverity;
    QObject::connect(&resumeWorker, &PipelineWorkerClass::logMessageReceived,
                     [&](const QString& message, const QString& severity) {
                         if (message.startsWith(QStringLiteral("cannot restore checkpoint:"), Qt::CaseInsensitive)) {
                             restoreLogSeverity = severity;
                         }
                     });
    QObject::connect(&resumeWorker, &PipelineWorkerClass::pipelineFailed,
                     [&](int stepNumber, const QString& stepTechnicalName, const QString& reason) {
                         failedStepNumber = stepNumber;
                         failedStepName = stepTechnicalName;
                         explanation = reason;
                     });
    // Le script annonce l'import terminé : run() doit relire sa sortie, et échoue. (La reprise relirait d'abord
    // les checkpoints et recalculerait l'import : #260.)
    script["run"]["completedSteps"] = Json::array({"import"});
    resumeWorker.runPipeline(QString::fromStdString(script.dump()), QString(), true, false);
    EXPECT_EQ(restoreLogSeverity, QStringLiteral("error"));
    EXPECT_EQ(failedStepNumber, 0);
    EXPECT_TRUE(failedStepName.isEmpty());
    EXPECT_TRUE(explanation.contains(QStringLiteral("première étape"), Qt::CaseInsensitive));
}

TEST(PipelineErrorDialogTest, MainWindowOpensWorkspaceBeforeShowingLogOnError) {
    MainWindow window;
    auto* runner = window.findChild<PipelineRunnerClass*>();
    auto* pages = window.findChild<QStackedWidget*>();
    auto* journal = window.findChild<LogPanel*>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(pages, nullptr);
    ASSERT_NE(journal, nullptr);
    ASSERT_EQ(pages->currentIndex(), 0);

    bool watchdogTriggered = false;
    executeModalWithWatchdog(
        [&]() {
            emit runner->runFailed(1, QStringLiteral("import"), QStringLiteral("Erreur test."));
            return 0;
        },
        [&](QDialog* dialog) {
            QPushButton* logButton = findButtonByText(dialog, QStringLiteral("Afficher le journal"));
            ASSERT_NE(logButton, nullptr);
            logButton->click();
        },
        watchdogTriggered);
    EXPECT_FALSE(watchdogTriggered);
    EXPECT_EQ(pages->currentIndex(), 1);
    EXPECT_FALSE(journal->isHidden());
}

TEST(PipelineErrorDialogTest, ShowsContinueWithNominalOverlapButtonAndWarningWhenAllowed) {
    const DialogHelpers::PipelineErrorInfo info{
        2,
        FrontendUtils::stepDisplayName("overlap-estimation"),
        QStringLiteral("Le recouvrement n'a pas été trouvé pour certaines paires de tuiles."),
        false,
        true,
        QStringLiteral("Avertissement : vérifiez le résultat dans l'onglet Alignement.")
    };

    QStringList observedLabels;
    bool watchdogTriggered = false;
    bool stopLeftOfContinue = false;
    const DialogHelpers::PipelineErrorAction action = executeModalWithWatchdog(
        [&]() { return DialogHelpers::showPipelineErrorDialog(nullptr, info); },
        [&](QDialog* dialog) {
            observedLabels = collectLabelTexts(dialog);
            QPushButton* stopButton = findButtonByText(dialog, QStringLiteral("Arrêter l'assemblage"));
            QPushButton* continueButton = findButtonByText(dialog, QStringLiteral("Continuer quand même"));
            ASSERT_NE(stopButton, nullptr);
            ASSERT_NE(continueButton, nullptr);
            stopLeftOfContinue = stopButton->geometry().left() < continueButton->geometry().left();
            continueButton->click();
        },
        watchdogTriggered);

    EXPECT_FALSE(watchdogTriggered);
    EXPECT_TRUE(stopLeftOfContinue);
    EXPECT_EQ(action, DialogHelpers::PipelineErrorAction::ContinueWithNominalOverlap);
    EXPECT_TRUE(observedLabels.join(QLatin1Char('\n')).contains(info.continueWarning));
}

TEST(PipelineErrorDialogTest, MainWindowAdaptsContinueWarningByMatchingMethodAndHidesOnFatalError) {
    struct ScopedLightGlueModelStub {
        fs::path path = FrontendUtils::lightGlueModelPath();
        bool createdFile = false;
        bool createdDir = false;
        ScopedLightGlueModelStub() {
            if (!fs::exists(path)) {
                createdDir = !fs::exists(path.parent_path()) && fs::create_directories(path.parent_path());
                std::ofstream out(path);
                out << "stub";
                createdFile = out.good();
            }
        }
        ~ScopedLightGlueModelStub() {
            std::error_code ec;
            if (createdFile) fs::remove(path, ec);
            if (createdDir) fs::remove(path.parent_path(), ec);
        }
    } modelStub;

    MainWindow window;
    auto* runner = window.findChild<PipelineRunnerClass*>();
    auto* grid = window.findChild<ProjectGrid*>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(grid, nullptr);

    const auto triggerOverlapError = [&](const std::string& matchingStep, const QString& explanation,
                                         bool expectContinueButton, const QString& expectedSnippet) {
        ProjectGrid::State state = grid->state();
        state.pipelineChoices.matchingStep = matchingStep;
        grid->setState(state);

        bool hasContinueButton = false;
        QString labelsText;
        bool watchdogTriggered = false;
        executeModalWithWatchdog(
            [&]() {
                emit runner->runFailed(2, QStringLiteral("overlap-estimation"), explanation);
                return 0;
            },
            [&](QDialog* dialog) {
                labelsText = collectLabelTexts(dialog).join(QLatin1Char('\n'));
                QPushButton* continueButton = findButtonByText(dialog, QStringLiteral("Continuer quand même"));
                hasContinueButton = continueButton != nullptr;
                QPushButton* dismissButton = findButtonByText(
                    dialog,
                    expectContinueButton ? QStringLiteral("Arrêter l'assemblage") : QStringLiteral("Fermer"));
                ASSERT_NE(dismissButton, nullptr);
                dismissButton->click();
            },
            watchdogTriggered);
        EXPECT_FALSE(watchdogTriggered);
        EXPECT_EQ(hasContinueButton, expectContinueButton);
        if (!expectedSnippet.isEmpty()) {
            EXPECT_TRUE(labelsText.contains(expectedSnippet)) << labelsText.toStdString();
        }
    };

    const QString missingMsg = QStringLiteral("Le recouvrement n'a pas été trouvé pour certaines paires de tuiles.");
    triggerOverlapError("lightglue", missingMsg, true, QStringLiteral("LightGlue tentera"));
    triggerOverlapError("sift", missingMsg, true, QStringLiteral("risque de faire échouer"));
    triggerOverlapError("phase-correlation", missingMsg, true, QStringLiteral("onglet Alignement"));
    triggerOverlapError("lightglue", QStringLiteral("Erreur fatale de lecture disque."), false, QString());
}

TEST(PipelineErrorDialogTest, ContinueAfterMissingOverlapsTracksCurrentChoicesAndPreservesCheckpoint) {
    struct ScopedTempEnv {
        fs::path root;
        ScopedTempEnv() {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            root = fs::temp_directory_path() / ("kikirpa-error-continue-test-" + std::to_string(stamp));
            fs::create_directories(root / "tiles");
            qputenv("KIKIRPA_WORK_DIRECTORY", QByteArray::fromStdString(IONs::pathToUtf8(root / "work")));
        }
        ~ScopedTempEnv() {
            QThreadPool::globalInstance()->waitForDone();
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    } env;

    struct ScopedLightGlueModelStub {
        fs::path path = FrontendUtils::lightGlueModelPath();
        bool createdFile = false;
        bool createdDir = false;
        ScopedLightGlueModelStub() {
            if (!fs::exists(path)) {
                createdDir = !fs::exists(path.parent_path()) && fs::create_directories(path.parent_path());
                std::ofstream out(path);
                out << "stub";
                createdFile = out.good();
            }
        }
        ~ScopedLightGlueModelStub() {
            std::error_code ec;
            if (createdFile) fs::remove(path, ec);
            if (createdDir) fs::remove(path.parent_path(), ec);
        }
    } modelStub;

    writeUniformTiles(env.root / "tiles");
    const QString tileDir = QString::fromStdString(IONs::pathToUtf8(env.root / "tiles"));
    const QString path0 = QString::fromStdString(IONs::pathToUtf8(env.root / "tiles" / "img_C00_R00.tif"));
    const QString path1 = QString::fromStdString(IONs::pathToUtf8(env.root / "tiles" / "img_C01_R00.tif"));

    MainWindow window;
    auto* runner = window.findChild<PipelineRunnerClass*>();
    auto* grid = window.findChild<ProjectGrid*>();
    auto* assemblyTab = window.findChild<AssemblyTab*>();
    ASSERT_NE(runner, nullptr);
    ASSERT_NE(grid, nullptr);
    ASSERT_NE(assemblyTab, nullptr);

    ProjectGrid::State state = grid->state();
    state.tileDirectory = tileDir;
    state.tilePaths = {path0, path1};
    state.gridRows = 1;
    state.gridColumns = 2;
    state.gridTiles = {{path0, false}, {path1, false}};
    state.gridValidated = true;
    state.pipelineChoices.estimateOverlap = true;
    state.pipelineChoices.matchingStep = "lightglue";
    grid->setState(state);

    const auto waitForRunIdle = [&]() {
        if (!runner->isBusy()) return;
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(runner, &PipelineRunnerClass::runFinished, &loop, &QEventLoop::quit);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        timeout.start(ASYNC_WAIT_TIMEOUT_MS);
        loop.exec();
        ASSERT_FALSE(runner->isBusy());
    };

    const auto runScriptHasAllowMissing = [&]() -> bool {
        const Json parsed = Json::parse(runner->getScriptJson().toStdString());
        for (const auto& step : parsed.at("pipeline").at("steps")) {
            if (step.value("name", std::string{}) != "overlap-estimation") continue;
            for (const auto& param : step.at("parameters")) {
                if (param.value("name", std::string{}) == "allowMissingOverlaps") {
                    return param.at("value").get<bool>();
                }
            }
        }
        return false;
    };

    const QString missingMsg = QStringLiteral("Le recouvrement n'a pas été trouvé pour certaines paires de tuiles.");

    // 1) Clic sur « Continuer quand même » avec LightGlue : enregistre allowMissingOverlaps=true.
    // Déconnecte temporairement la boîte d'erreur pour les échecs techniques du worker sans checkpoint d'import.
    {
        bool watchdogTriggered = false;
        executeModalWithWatchdog(
            [&]() {
                emit runner->runFailed(2, QStringLiteral("overlap-estimation"), missingMsg);
                return 0;
            },
            [&](QDialog* dialog) {
                QPushButton* continueBtn = findButtonByText(dialog, QStringLiteral("Continuer quand même"));
                ASSERT_NE(continueBtn, nullptr);
                // Coupe le popup pour l'échec attendu de reprise sans checkpoint d'import juste après.
                QObject::disconnect(runner, &PipelineRunnerClass::runFailed, nullptr, nullptr);
                continueBtn->click();
            },
            watchdogTriggered);
        EXPECT_FALSE(watchdogTriggered);
        waitForRunIdle();
        EXPECT_EQ(runner->getStartFromStepName(), QStringLiteral("overlap-estimation"));
        EXPECT_TRUE(runScriptHasAllowMissing());
    }

    // 2) Changement de LightGlue -> SIFT pendant/après le run : l'avertissement reflète SIFT (et non l'ancien run).
    auto choices = grid->state().pipelineChoices;
    choices.matchingStep = "sift";
    grid->setPipelineChoices(choices);
    {
        QObject::connect(runner, &PipelineRunnerClass::runFailed, &window,
                         [&](int stepNum, const QString& stepName, const QString& explanation) {
                             QMetaObject::invokeMethod(&window, "showPipelineError", Qt::DirectConnection,
                                                       Q_ARG(int, stepNum), Q_ARG(QString, stepName),
                                                       Q_ARG(QString, explanation));
                         });
        QString labelsText;
        bool watchdogTriggered = false;
        executeModalWithWatchdog(
            [&]() {
                emit runner->runFailed(2, QStringLiteral("overlap-estimation"), missingMsg);
                return 0;
            },
            [&](QDialog* dialog) {
                labelsText = collectLabelTexts(dialog).join(QLatin1Char('\n'));
                QPushButton* stopBtn = findButtonByText(dialog, QStringLiteral("Arrêter l'assemblage"));
                ASSERT_NE(stopBtn, nullptr);
                stopBtn->click();
            },
            watchdogTriggered);
        EXPECT_FALSE(watchdogTriggered);
        EXPECT_TRUE(labelsText.contains(QStringLiteral("risque de faire échouer"))) << labelsText.toStdString();
    }

    // 3) Relance aval (après overlap-estimation) : préserve allowMissingOverlaps=true pour garder le checkpoint valide.
    {
        auto* stepList = assemblyTab->findChild<QListWidget*>();
        ASSERT_NE(stepList, nullptr);
        ASSERT_GE(stepList->count(), 3);
        QObject::disconnect(runner, &PipelineRunnerClass::runFailed, nullptr, nullptr);
        bool watchdogTriggered = false;
        executeModalWithWatchdog(
            [&]() {
                emit stepList->itemDoubleClicked(stepList->item(2));
                return 0;
            },
            [&](QDialog* dialog) {
                QPushButton* launchBtn = findButtonByText(dialog, QStringLiteral("Lancer"));
                ASSERT_NE(launchBtn, nullptr);
                launchBtn->click();
            },
            watchdogTriggered);
        EXPECT_FALSE(watchdogTriggered);
        waitForRunIdle();
        EXPECT_EQ(runner->getStartFromStepName(), QStringLiteral("sift"));
        EXPECT_TRUE(runScriptHasAllowMissing());
    }

    // 4) Relance depuis l'étape 1 (import) : remet allowMissingOverlaps à false pour un calcul neuf.
    {
        auto* stepList = assemblyTab->findChild<QListWidget*>();
        ASSERT_NE(stepList, nullptr);
        emit stepList->itemDoubleClicked(stepList->item(0));
        waitForRunIdle();
        EXPECT_EQ(runner->getStartFromStepName(), QStringLiteral("import"));
        EXPECT_FALSE(runScriptHasAllowMissing());
    }

    // 5) Opérateur bascule sur « Réglage de la grille » (sans overlap-estimation) puis clique « Continuer quand même » :
    // le handler ne doit pas ignorer silencieusement l'action mais lancer depuis l'étape d'appariement.
    choices = grid->state().pipelineChoices;
    choices.estimateOverlap = false;
    choices.matchingStep = "sift";
    grid->setPipelineChoices(choices);
    {
        QObject::connect(runner, &PipelineRunnerClass::runFailed, &window,
                         [&](int stepNum, const QString& stepName, const QString& explanation) {
                             QMetaObject::invokeMethod(&window, "showPipelineError", Qt::DirectConnection,
                                                       Q_ARG(int, stepNum), Q_ARG(QString, stepName),
                                                       Q_ARG(QString, explanation));
                         });
        bool watchdogTriggered = false;
        executeModalWithWatchdog(
            [&]() {
                emit runner->runFailed(2, QStringLiteral("overlap-estimation"), missingMsg);
                return 0;
            },
            [&](QDialog* dialog) {
                QPushButton* continueBtn = findButtonByText(dialog, QStringLiteral("Continuer quand même"));
                ASSERT_NE(continueBtn, nullptr);
                QObject::disconnect(runner, &PipelineRunnerClass::runFailed, nullptr, nullptr);
                continueBtn->click();
            },
            watchdogTriggered);
        EXPECT_FALSE(watchdogTriggered);
        waitForRunIdle();
        EXPECT_EQ(runner->firstStep(), 2);
        EXPECT_EQ(runner->getStartFromStepName(), QStringLiteral("sift"));
    }
}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen"); // NOLINT(misc-include-cleaner)
    QApplication app(argc, argv); // NOLINT(misc-include-cleaner)
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
