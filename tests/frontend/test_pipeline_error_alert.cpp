// tests/frontend/test_pipeline_error_alert.cpp
// Tests unitaires dédiés à l'alerte d'échec du pipeline :
// libellés des étapes, signal pipelineFailed / runFailed avec explication lisible,
// absence de faux positifs (succès, annulation) et comportement de DialogHelpers::showPipelineErrorDialog.
#include "dialog_helpers.h"
#include "frontendutils.h"
#include "pipeline_runner.h"
#include "pipeline_worker.h"

#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp> // NOLINT(misc-include-cleaner)
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/imgproc.hpp>

#include <QtCore/QEventLoop>
#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
#include <QtCore/qglobal.h>
#include <QtWidgets/QApplication>
#include <QtWidgets/QDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QPushButton>

#include <chrono>
#include <filesystem>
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
    QTimer::singleShot(0, [&]() {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(dialog, nullptr);
        observedLabels = collectLabelTexts(dialog);
        QPushButton* logButton = findButtonByText(dialog, QStringLiteral("Afficher le journal"));
        ASSERT_NE(logButton, nullptr);
        logButton->click();
    });

    const DialogHelpers::PipelineErrorAction logAction =
        DialogHelpers::showPipelineErrorDialog(nullptr, infoWithAlignment);
    EXPECT_EQ(logAction, DialogHelpers::PipelineErrorAction::OpenLog);
    EXPECT_TRUE(observedLabels.join(QLatin1Char('\n')).contains(QStringLiteral("Appariement (SIFT)")));
    EXPECT_TRUE(observedLabels.join(QLatin1Char('\n')).contains(infoWithAlignment.explanation));

    QTimer::singleShot(0, [&]() {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(dialog, nullptr);
        QPushButton* alignButton = findButtonByText(dialog, QStringLiteral("Voir l'alignement"));
        ASSERT_NE(alignButton, nullptr);
        alignButton->click();
    });

    const DialogHelpers::PipelineErrorAction alignAction =
        DialogHelpers::showPipelineErrorDialog(nullptr, infoWithAlignment);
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
    QTimer::singleShot(0, [&]() {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(dialog, nullptr);
        hasAlignmentButton = findButtonByText(dialog, QStringLiteral("Voir l'alignement")) != nullptr;
        QPushButton* closeButton = findButtonByText(dialog, QStringLiteral("Fermer"));
        ASSERT_NE(closeButton, nullptr);
        closeButton->click();
    });

    const DialogHelpers::PipelineErrorAction closeAction =
        DialogHelpers::showPipelineErrorDialog(nullptr, infoWithoutPairs);
    EXPECT_FALSE(hasAlignmentButton);
    EXPECT_EQ(closeAction, DialogHelpers::PipelineErrorAction::Close);
}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen"); // NOLINT(misc-include-cleaner)
    QApplication app(argc, argv); // NOLINT(misc-include-cleaner)
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
