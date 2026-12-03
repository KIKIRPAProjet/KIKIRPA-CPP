#include "mainwindow.h"
#include "pipeline_runner.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QEventLoop>
#include <QMetaObject>
#include <QTimer>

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
    completion.exec();
    EXPECT_FALSE(runner->isRunning());
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
