#include "mainwindow.h"
#include "pipeline_runner.h"
#include "project_serializer.h"
#include "projectgrid.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QEventLoop>
#include <QMetaObject>
#include <QProgressBar>
#include <QTemporaryDir>
#include <QTimer>
#include <QWidget>

class MainWindowManualCorrectionAutoSaveTestFixture
{
public:
    static void setProjectPath(MainWindow &window, const QString &path)
    {
        window.projectPath = path;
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

TEST(MainWindowManualCorrectionAutoSaveTest, SavesCorrectionsToTheProjectFile)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());

    MainWindow window;
    MainWindowManualCorrectionAutoSaveTestFixture::setProjectPath(
        window, directory.filePath(QStringLiteral("corrections.kikproj")));
    auto *grid = window.findChild<ProjectGrid *>();
    ASSERT_NE(grid, nullptr);

    const std::vector<FrontendNs::ManualCorrection> corrections{
        {0, 1, {{10.5, 20.0}, {15.0, 25.0}}, {{30.5, 40.0}, {35.0, 45.0}}},
        {1, 2, {{50.0, 60.0}}, {{70.0, 80.0}}}
    };
    FrontendNs::PipelineChoices choices = grid->state().pipelineChoices;
    choices.manualCorrections = corrections;
    grid->setPipelineChoices(choices);

    QEventLoop saved;
    QTimer::singleShot(1500, &saved, &QEventLoop::quit);
    saved.exec();

    ProjectData loaded;
    QString error;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(
        directory.filePath(QStringLiteral("corrections.kikproj")), &loaded, &error))
        << error.toStdString();
    EXPECT_EQ(loaded.gridState.pipelineChoices.manualCorrections, corrections);
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
