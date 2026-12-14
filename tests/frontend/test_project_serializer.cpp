// tests/frontend/test_project_serializer.cpp
#include "project_serializer.h"

#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"

#include <gtest/gtest.h>

#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

namespace {

class ProjectSerializerTestClass : public ::testing::Test {
protected:
    QTemporaryDir directory;
    ProjectGrid::State state;

    QString projectPath() const { return directory.filePath(QStringLiteral("étude.projetpolyptik")); }

    nlohmann::json script() const {
        return {{"pipeline", {{"steps", {{{"name", "import"}}}}}},
                {"run", {{"checkpointDirectory", directory.filePath(QStringLiteral("checkpoints")).toStdString()}}}};
    }

    void writeJson(const QString &path, const nlohmann::json &json) {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        const auto bytes = QByteArray::fromStdString(json.dump());
        ASSERT_EQ(file.write(bytes), bytes.size());
    }

    ProjectData project() const {
        ProjectData data;
        data.backendScript = script();
        return data;
    }
};

TEST_F(ProjectSerializerTestClass, RoundTripsModeScriptAndChainChoices) {
    state.pipelineChoices.matchingStep = "sift";
    state.pipelineChoices.manualCorrections = {{0, 1, {{500.5, 40.0}, {510.0, 300.0}}, {{20.5, 42.0}, {30.0, 302.0}}}};
    ASSERT_TRUE(ProjectSerializer::saveToFile(projectPath(), QStringLiteral("Étude"),
        QStringLiteral("Étude_3f9a2c1b"), directory.filePath(QStringLiteral("exports")), 3, state, nullptr, script()));
    ProjectData loaded;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    EXPECT_EQ(loaded.cacheKey, QStringLiteral("Étude_3f9a2c1b"));
    EXPECT_EQ(loaded.lastExportDirectory, directory.filePath(QStringLiteral("exports")));
    EXPECT_EQ(loaded.mode, 3);
    EXPECT_EQ(loaded.backendScript, script());
    EXPECT_EQ(loaded.gridState.pipelineChoices, state.pipelineChoices);
}

TEST_F(ProjectSerializerTestClass, RejectsUnreasonablyLargeSerializedCounts) {
    const auto rejectsCounts = [&](quint32 gridTileCount, quint32 correctionCount,
                                   quint32 pointACount, quint32 pointBCount) {
        QFile file(projectPath());
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        QDataStream stream(&file);
        stream.setVersion(QDataStream::Qt_6_0);
        stream << QByteArray("POLYPTIK_PROJECT") << quint32(1);
        stream << QStringLiteral("Test") << QStringLiteral("Test_0000") << QString() << 0;
        stream << QString() << QStringList();
        stream << 3 << 2 << 0;
        stream << 20 << 20 << true << 0.0;
        stream << true << QString();
        stream << gridTileCount;
        if (gridTileCount == 0) {
            stream << QString() << QString() << QString() << QString();
            stream << correctionCount;
            if (correctionCount == 1) {
                stream << 0 << 1 << pointACount;
                if (pointACount == 0)
                    stream << pointBCount;
            }
        }
        file.close();

        ProjectData loaded;
        QString error;
        EXPECT_FALSE(ProjectSerializer::loadFromFile(projectPath(), &loaded, &error));
        EXPECT_FALSE(error.isEmpty());
    };

    rejectsCounts(1000000000, 0, 0, 0);
    rejectsCounts(0, 1000000000, 0, 0);
    rejectsCounts(0, 1, 1000000000, 0);
    rejectsCounts(0, 1, 0, 1000000000);
}

TEST_F(ProjectSerializerTestClass, RejectsMalformedEmbeddedScript) {
    const QByteArray scriptBytes = QByteArray::fromStdString(script().dump());
    ASSERT_TRUE(ProjectSerializer::saveToFile(projectPath(), QStringLiteral("Test"),
        QStringLiteral("Test_0000"), QString(), 0, state, nullptr, script()));
    QFile file(projectPath());
    ASSERT_TRUE(file.open(QIODevice::ReadWrite));
    ASSERT_TRUE(file.seek(file.size() - scriptBytes.size()));
    ASSERT_EQ(file.write("X", 1), 1);
    file.close();

    ProjectData loaded;
    QString error;
    EXPECT_FALSE(ProjectSerializer::loadFromFile(projectPath(), &loaded, &error));
    EXPECT_FALSE(error.isEmpty());
}

TEST_F(ProjectSerializerTestClass, RejectsLegacyProjectWithoutScriptOrMode) {
    writeJson(projectPath(), {{"project_name", "Ancien projet"}, {"grid_rows", 3}});
    ProjectData loaded;
    QString error;
    EXPECT_FALSE(ProjectSerializer::loadFromFile(projectPath(), &loaded, &error));
    EXPECT_FALSE(error.isEmpty());
}

TEST_F(ProjectSerializerTestClass, RejectsLegacyModeToCurrentPage) {
    writeJson(projectPath(), {{"mode", 6}});
    ProjectData loaded;
    EXPECT_FALSE(ProjectSerializer::loadFromFile(projectPath(), &loaded));

    writeJson(projectPath(), {{"mode", 5}});
    EXPECT_FALSE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
}

TEST_F(ProjectSerializerTestClass, RejectsInvalidJsonMode) {
    writeJson(projectPath(), {{"mode", 100}});
    ProjectData loaded;
    EXPECT_FALSE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
}

TEST_F(ProjectSerializerTestClass, RejectsMalformedJsonScript) {
    ProjectData loaded;
    writeJson(projectPath(), {{"backendScript", "invalid"}});
    EXPECT_FALSE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
}

TEST_F(ProjectSerializerTestClass, SummarizesNeverRunPipeline) {
    const auto summary = ProjectSerializer::summarize(project());
    EXPECT_TRUE(summary.canResume) << summary.text().toStdString();
    EXPECT_EQ(summary.neverRunSteps, QStringList{QStringLiteral("import")});
}

TEST_F(ProjectSerializerTestClass, ReadsLatestPausedStateAndFlagsMissingCheckpoint) {
    auto data = project();
    auto saved = script();
    saved["run"]["status"] = "paused";
    saved["run"]["completedSteps"] = {"import"};
    ASSERT_TRUE(QDir().mkpath(directory.filePath(QStringLiteral("checkpoints"))));
    writeJson(directory.filePath(QStringLiteral("checkpoints/run.json")), saved);
    const auto summary = ProjectSerializer::summarize(data);
    EXPECT_EQ(summary.runStatus, QStringLiteral("paused"));
    EXPECT_TRUE(summary.upToDateSteps.isEmpty());
    EXPECT_EQ(summary.stepsToVerify, QStringList{QStringLiteral("import")});
}

TEST_F(ProjectSerializerTestClass, RefusesSidecarFromDifferentPipeline) {
    auto saved = script();
    saved["pipeline"]["steps"] = {{{"name", "unknown"}}};
    ASSERT_TRUE(QDir().mkpath(directory.filePath(QStringLiteral("checkpoints"))));
    writeJson(directory.filePath(QStringLiteral("checkpoints/run.json")), saved);
    EXPECT_FALSE(ProjectSerializer::summarize(project()).canResume);
}

TEST_F(ProjectSerializerTestClass, ReportsMissingImage) {
    auto data = project();
    data.gridState.tilePaths.append(directory.filePath(QStringLiteral("absente.tif")));
    const auto summary = ProjectSerializer::summarize(data);
    EXPECT_FALSE(summary.canResume);
    EXPECT_EQ(summary.issues.size(), 1);
}

// Un projet d'avant le dossier de travail n'a pas de clé de cache : elle est lue vide, et l'interface en tire une
// nouvelle (pas de reprise de l'ancien cache, qui était à côté des photos).
TEST_F(ProjectSerializerTestClass, LoadsAnEmptyCacheKeyFromAnOlderProject) {
    writeJson(projectPath(), {{"projectName", "Ancien"}, {"outputDirectory", "C:/ancien/output"}});
    ProjectData loaded;
    EXPECT_FALSE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
}

TEST_F(ProjectSerializerTestClass, ReportsMalformedRunState) {
    ASSERT_TRUE(QDir().mkpath(directory.filePath(QStringLiteral("checkpoints"))));
    writeJson(directory.filePath(QStringLiteral("checkpoints/run.json")), {{"invalid", true}});
    EXPECT_FALSE(ProjectSerializer::summarize(project()).canResume);
}


// Revue de la #268 : un projet sans cache valide ne doit ni viser un autre dossier, ni reprendre un calcul dont les
// checkpoints sont ailleurs. Clé « .. » (fichier modifié) : clé neuve, script retiré.
TEST_F(ProjectSerializerTestClass, BindingReplacesAnInvalidKeyAndDropsTheScript) {
    ProjectData data = project();
    data.projectName = QStringLiteral("Étude");
    data.cacheKey = QStringLiteral("..");

    EXPECT_TRUE(ProjectSerializer::bindToProjectCache(data));

    EXPECT_TRUE(IONs::isValidCacheKey(data.cacheKey.toStdString())) << data.cacheKey.toStdString();
    EXPECT_TRUE(data.backendScript.is_null());
    EXPECT_FALSE(ProjectSerializer::summarize(data).canResume);
}

// Ancien projet (sans clé) avec un script : pas de reprise, le calcul sera refait dans le nouveau cache.
TEST_F(ProjectSerializerTestClass, BindingGivesALegacyProjectAKeyWithoutResume) {
    ProjectData data = project();
    data.projectName = QStringLiteral("Ancien");

    EXPECT_TRUE(ProjectSerializer::bindToProjectCache(data));

    EXPECT_TRUE(data.cacheKey.startsWith(QStringLiteral("Ancien_")));
    EXPECT_TRUE(data.backendScript.is_null());
    EXPECT_FALSE(ProjectSerializer::summarize(data).canResume);
}

// Clé valide, script écrit pour ce cache : rien ne change, la reprise reste possible.
TEST_F(ProjectSerializerTestClass, BindingKeepsAScriptWrittenForThisCache) {
    ProjectData data = project();
    data.cacheKey = QStringLiteral("Etude_0a1b2c3d");
    data.backendScript["run"]["checkpointDirectory"] =
        IONs::pathToUtf8(IONs::cacheDirectoryForKey("Etude_0a1b2c3d") / "checkpoints");
    const nlohmann::json saved = data.backendScript;

    EXPECT_FALSE(ProjectSerializer::bindToProjectCache(data));

    EXPECT_EQ(data.cacheKey, QStringLiteral("Etude_0a1b2c3d"));
    EXPECT_EQ(data.backendScript, saved);
}

// Clé valide, mais script dont les checkpoints sont ailleurs (projet copié d'une autre machine) : script retiré.
TEST_F(ProjectSerializerTestClass, BindingDropsAScriptWhoseCheckpointsAreElsewhere) {
    ProjectData data = project();   // checkpoints dans le dossier temporaire du test
    data.cacheKey = QStringLiteral("Etude_0a1b2c3d");

    EXPECT_FALSE(ProjectSerializer::bindToProjectCache(data));

    EXPECT_EQ(data.cacheKey, QStringLiteral("Etude_0a1b2c3d"));
    EXPECT_TRUE(data.backendScript.is_null());
}

// "run" mal formé (fichier modifié à la main) : aucune exception ne doit sortir, le script est retiré.
TEST_F(ProjectSerializerTestClass, BindingDropsAScriptWithMalformedRunMetadata) {
    for (const nlohmann::json &run : {nlohmann::json("invalide"), nlohmann::json{{"checkpointDirectory", 42}},
                                      nlohmann::json::object()}) {
        ProjectData data = project();
        data.cacheKey = QStringLiteral("Etude_0a1b2c3d");
        data.backendScript["run"] = run;

        EXPECT_NO_THROW(EXPECT_FALSE(ProjectSerializer::bindToProjectCache(data))) << run.dump();

        EXPECT_EQ(data.cacheKey, QStringLiteral("Etude_0a1b2c3d"));
        EXPECT_TRUE(data.backendScript.is_null()) << run.dump();
    }
}

}
