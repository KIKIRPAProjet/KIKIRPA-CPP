// tests/frontend/test_project_serializer.cpp
#include "project_serializer.h"
#include "assembly_report.h"
#include <QJsonArray>
#include <QtCore/qstringliteral.h>

#include "core/io/file_fingerprint.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"

#include <gtest/gtest.h>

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

    QString projectPath() const { return directory.filePath(QStringLiteral("étude.projPolyptik")); }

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
    state.pipelineChoices.verificationStep = "final-verification";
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

TEST_F(ProjectSerializerTestClass, RoundTripsCustomTileOrder) {
    state.customTileOrder = true;
    ASSERT_TRUE(ProjectSerializer::saveToFile(projectPath(), QStringLiteral("Grille"), {}, {}, 0, state));
    ProjectData loaded;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    EXPECT_TRUE(loaded.gridState.customTileOrder);
}

TEST_F(ProjectSerializerTestClass, LoadsLegacyProjectWithoutScriptOrMode) {
    writeJson(projectPath(), {{"project_name", "Ancien projet"}, {"grid_rows", 3}});
    ProjectData loaded;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    EXPECT_EQ(loaded.projectName, QStringLiteral("Ancien projet"));
    EXPECT_EQ(loaded.mode, 0);
    EXPECT_FALSE(loaded.gridState.customTileOrder);
    EXPECT_TRUE(loaded.backendScript.is_null());
    EXPECT_FALSE(ProjectSerializer::summarize(loaded).canResume);
}

TEST_F(ProjectSerializerTestClass, ConvertsLegacyModeToCurrentPage) {
    writeJson(projectPath(), {{"mode", 6}});
    ProjectData loaded;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    EXPECT_EQ(loaded.mode, 4);   // ancienne page Image finale

    writeJson(projectPath(), {{"mode", 5}});
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    EXPECT_EQ(loaded.mode, 3);   // ancienne page Assemblage : Ligne de couture
}

TEST_F(ProjectSerializerTestClass, RejectsInvalidMode) {
    writeJson(projectPath(), {{"mode", 100}});
    ProjectData loaded;
    EXPECT_FALSE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
}

TEST_F(ProjectSerializerTestClass, RejectsMalformedScript) {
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
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    EXPECT_TRUE(loaded.cacheKey.isEmpty());
    EXPECT_TRUE(loaded.lastExportDirectory.isEmpty());
}

// Suppression d'un projet (#383) : la clé lue désigne le cache à vider, elle ne doit viser rien d'autre.
TEST_F(ProjectSerializerTestClass, ReadsOnlyAValidCacheKey) {
    writeJson(projectPath(), {{"projectName", "Étude"}, {"cacheKey", "Etude_0123abcd"}});
    EXPECT_EQ(ProjectSerializer::readCacheKey(projectPath()), QStringLiteral("Etude_0123abcd"));
    for (const char *invalidKey : {"..", "../Autre_0123abcd", "C:/Windows", ""}) {
        writeJson(projectPath(), {{"projectName", "Étude"}, {"cacheKey", invalidKey}});
        EXPECT_TRUE(ProjectSerializer::readCacheKey(projectPath()).isEmpty()) << invalidKey;
    }
    writeJson(projectPath(), {{"projectName", "Ancien"}});
    EXPECT_TRUE(ProjectSerializer::readCacheKey(projectPath()).isEmpty());
    EXPECT_TRUE(ProjectSerializer::readCacheKey(directory.filePath(QStringLiteral("absent.projPolyptik"))).isEmpty());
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


namespace {
QString renderReport(const nlohmann::json& report, const QRect& crop = {}) {
    FrontendNs::AssemblyReportExport info;
    info.projectName = QStringLiteral("<Projet & étude>");
    info.imageFile = QStringLiteral("sortie.tif");
    info.crop = crop;
    return FrontendNs::buildAssemblyReportHtml(QString::fromStdString(report.dump()), info);
}

nlohmann::json reportTile() {
    return {{"id", 0}, {"source", "image.tif"}, {"width", 100}, {"height", 100}, {"row", 0}, {"column", 0}};
}
}

TEST_F(ProjectSerializerTestClass, RoundTripsAssemblyHistoryWithoutChangingIt) {
    const nlohmann::json history = {{"schemaVersion", 1}, {"capturedAtUtc", "2026-01-01T10:00:00Z"},
        {"tiles", {reportTile()}}, {"softwareBuild", "test revision"},
        {"mosaicPlacements", {{{"tileId", 0}, {"x", 0}, {"y", 11}}}}};
    const QString snapshot = QString::fromStdString(history.dump());
    ASSERT_TRUE(ProjectSerializer::saveToFile(projectPath(), QStringLiteral("Étude"), {}, {}, 0,
        state, nullptr, script(), {}, snapshot));
    ProjectData loaded;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    EXPECT_EQ(nlohmann::json::parse(loaded.assemblyReportJson.toStdString()), history);
}

TEST_F(ProjectSerializerTestClass, InvalidHistoryDoesNotOverwriteAnExistingProject) {
    ASSERT_TRUE(ProjectSerializer::saveToFile(projectPath(), QStringLiteral("Original"), {}, {}, 0, state));
    QString error;
    EXPECT_FALSE(ProjectSerializer::saveToFile(projectPath(), QStringLiteral("Changed"), {}, {}, 0,
        state, &error, script(), {}, QStringLiteral("{invalid}")));
    EXPECT_FALSE(error.isEmpty());
    ProjectData loaded;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    EXPECT_EQ(loaded.projectName, QStringLiteral("Original"));
}

TEST_F(ProjectSerializerTestClass, UnknownHistoryVersionSurvivesSaveAndReload) {
    const nlohmann::json history = {
        {"schemaVersion", 999},
        {"futureData", {{"message", "À conserver"}}}
    };
    writeJson(projectPath(), {
        {"projectName", "Future"},
        {"assemblyReport", history}
        });

    ProjectData loaded;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    ASSERT_FALSE(loaded.assemblyReportJson.isEmpty());
    EXPECT_EQ(
        nlohmann::json::parse(loaded.assemblyReportJson.toStdString()),
        history);

    ASSERT_TRUE(ProjectSerializer::saveToFile(
        projectPath(), loaded.projectName, {}, {}, 0,
        state, nullptr, script(), {}, loaded.assemblyReportJson));

    ProjectData reloaded;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &reloaded));
    ASSERT_FALSE(reloaded.assemblyReportJson.isEmpty());
    EXPECT_EQ(
        nlohmann::json::parse(reloaded.assemblyReportJson.toStdString()),
        history);
}

TEST(AssemblyReportTest, EscapesHtmlAndDoesNotInventMissingMeasurements) {
    const auto html = renderReport({{"schemaVersion", 1}, {"tiles", {reportTile()}},
        {"softwareBuild", "<script>alert(1)</script>"}});
    EXPECT_TRUE(html.contains(QStringLiteral("&lt;Projet &amp; étude&gt;")));
    EXPECT_FALSE(html.contains(QStringLiteral("<script>")));
    EXPECT_TRUE(html.contains(QStringLiteral("Non disponible")));
    EXPECT_TRUE(html.contains(QStringLiteral("Mesures non disponibles")));
}

TEST(AssemblyReportTest, ExportCoordinatesUseRecordedPlacementAndCrop) {
    const auto html = renderReport({{"schemaVersion", 1}, {"tiles", {reportTile()}},
        {"positions", {{{"tileId", 0}, {"x", 0.0}, {"y", 0.0}, {"rotationRadians", 0.0}}}},
        {"mosaicPlacements", {{{"tileId", 0}, {"x", 0}, {"y", 11}}}}}, QRect(3, 5, 80, 90));
    EXPECT_TRUE(html.contains(QStringLiteral("<td>0</td><td>11</td><td>-3</td><td>6</td>")));
    EXPECT_TRUE(html.contains(QStringLiteral("80 × 90 pixels")));
}

TEST(AssemblyReportTest, EmptyTileParameterDoesNotClaimZeroImportedTiles) {
    const auto html = renderReport({{"schemaVersion", 1}, {"tiles", {reportTile()}}, {"steps", {
        {{"configuration", {{"name", "import"}, {"parameters", {{{"name", "tiles"}, {"value", nlohmann::json::array()}}}}}},
         {"result", {{"tiles", 1}}}}}}});
    EXPECT_TRUE(html.contains(QStringLiteral("Liste explicite non fournie")));
    EXPECT_FALSE(html.contains(QStringLiteral("0 tuiles —")));
}

TEST(AssemblyReportTest, ManualCorrectionIsDistinctFromInitialAutomaticConfidence) {
    const auto html = renderReport({{"schemaVersion", 1}, {"steps", {
        {{"configuration", {{"name", "phase-correlation"}}}, {"result", {{"confidence", {
            {{"idA", 0}, {"idB", 1}, {"etat", "rejete"}, {"ncc", 0.1}}}}}}},
        {{"configuration", {{"name", "manual-matches"}}}, {"result", {{"correctedPairs", {
            {{"idA", 1}, {"idB", 0}, {"added", false}}}}}}}}}});
    EXPECT_TRUE(html.contains(QStringLiteral("appariement automatique initial")));
    EXPECT_TRUE(html.contains(QStringLiteral("Rejetée")));
    EXPECT_TRUE(html.contains(QStringLiteral("Corrigée manuellement")));
    EXPECT_TRUE(html.contains(QStringLiteral("Modification d’une liaison")));
}

TEST(AssemblyReportTest, CacheParametersAppearOnlyInAppendix) {
    const auto html = renderReport({{"schemaVersion", 1}, {"steps", {
        {{"configuration", {{"name", "fusion"}, {"parameters", {{{"name", "cacheDirectory"}, {"value", "private-cache"}}}}}},
         {"result", nlohmann::json::object()}}}}});
    const auto appendix = html.indexOf(QStringLiteral("<h2>Annexe technique</h2>"));
    ASSERT_GE(appendix, 0);
    EXPECT_FALSE(html.left(appendix).contains(QStringLiteral("private-cache")));
    EXPECT_TRUE(html.mid(appendix).contains(QStringLiteral("private-cache")));
    EXPECT_FALSE(html.contains(QStringLiteral("<tbody></tbody>")));
}

TEST(AssemblyReportTest, InvalidSnapshotProducesUnavailableNotice) {
    FrontendNs::AssemblyReportExport info;
    const auto html = FrontendNs::buildAssemblyReportHtml(QStringLiteral("broken"), info);
    EXPECT_TRUE(html.contains(QStringLiteral("Données de traitement non disponibles")));
    EXPECT_FALSE(html.contains(QStringLiteral("<h2>Synthèse du calcul</h2>")));
}

TEST(AssemblyReportTest, NonTiffExportsDoNotDisplayATiffReadError) {
    FrontendNs::AssemblyReportExport info;
    for (const QString &file : {QStringLiteral("export.jpg"), QStringLiteral("export.psd"),
                                QStringLiteral("export.psb")}) {
        info.imageFile = file;
        info.tiffMetadata = FrontendNs::readReportTiffMetadata(file);
        EXPECT_TRUE(info.tiffMetadata.isEmpty());
        const auto html = FrontendNs::buildAssemblyReportHtml({}, info);
        EXPECT_TRUE(html.contains(file));
        EXPECT_FALSE(html.contains(QStringLiteral("Caractéristiques du TIFF exporté")));
    }

    info.imageFile = QStringLiteral("missing.TIFF");
    info.tiffMetadata = FrontendNs::readReportTiffMetadata(info.imageFile);
    EXPECT_TRUE(info.tiffMetadata.contains(QStringLiteral("error")));
    EXPECT_TRUE(FrontendNs::buildAssemblyReportHtml({}, info).contains(
        QStringLiteral("Caractéristiques du TIFF exporté")));
}

TEST(AssemblyReportTest, ShowsDifferentLabelsForImportAndExportFormatsAndSurfacesWarnings) {
    const auto format = [](const char *name, const char *value) {
        return nlohmann::json{{"name", name}, {"parameters", {{{"name", "format"}, {"value", value}}}}};
    };
    const auto html = renderReport({{"schemaVersion", 1}, {"steps", {
        {{"configuration", format("import", "tile_{row}_{column}.tif")}},
        {{"configuration", format("export", "tiff")}},
        {{"configuration", {{"name", "fusion"}}}, {"result", {{"warnings", {
            {{"file", "<tuile>.tif"}, {"reason", "ICC différent"}}}}}}}
    }}});
    const auto summary = html.left(html.indexOf(QStringLiteral("<h2>Annexe technique</h2>")));
    EXPECT_TRUE(summary.contains(QStringLiteral("Motif des noms de fichiers")));
    EXPECT_TRUE(summary.contains(QStringLiteral("Format de sortie")));
    EXPECT_TRUE(summary.contains(QStringLiteral("&lt;tuile&gt;.tif : ICC différent")));
}

TEST(AssemblyReportTest, ResizedExportDistinguishesWrittenSizeFromSourceCrop) {
    const nlohmann::json report = {{"schemaVersion", 1}, {"tiles", {reportTile()}},
        {"mosaicPlacements", {{{"tileId", 0}, {"x", 20}, {"y", 30}}}}};
    FrontendNs::AssemblyReportExport info;
    info.crop = QRect(10, 10, 80, 90);
    info.writtenSize = QSize(40, 45);
    info.exportScale = 0.5;
    const auto html = FrontendNs::buildAssemblyReportHtml(QString::fromStdString(report.dump()), info);
    EXPECT_TRUE(html.contains(QStringLiteral("Dimensions du recadrage source : 80 × 90 pixels")));
    EXPECT_TRUE(html.contains(QStringLiteral("Dimensions exportées : 40 × 45 pixels")));
    EXPECT_TRUE(html.contains(QStringLiteral("<td>20</td><td>30</td><td>5</td><td>10</td>")));
}

TEST(AssemblyReportTest, MatchesOnlyTheMosaicCapturedInTheReport) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("mosaic.tif"));
    QFile mosaic(path);
    ASSERT_TRUE(mosaic.open(QIODevice::WriteOnly));
    ASSERT_GT(mosaic.write("calculation A"), 0);
    mosaic.close();

    const auto fingerprint = IONs::computeFileFingerprint(IONs::pathFromUtf8(path.toStdString()));
    const nlohmann::json report = {{"schemaVersion", 1}, {"mosaic", {{"fingerprint", fingerprint}}}};
    const QString snapshot = QString::fromStdString(report.dump());
    EXPECT_EQ(FrontendNs::matchAssemblyReport(snapshot, path), FrontendNs::AssemblyReportMatch::Match);

    ASSERT_TRUE(mosaic.open(QIODevice::WriteOnly | QIODevice::Truncate));
    ASSERT_GT(mosaic.write("a different calculation B"), 0);
    mosaic.close();
    EXPECT_EQ(FrontendNs::matchAssemblyReport(snapshot, path), FrontendNs::AssemblyReportMatch::Mismatch);
    EXPECT_EQ(FrontendNs::matchAssemblyReport(snapshot, {}), FrontendNs::AssemblyReportMatch::Unverified);
    for (const QString &unverified : {QStringLiteral(R"({"schemaVersion":1})"),
                                      QStringLiteral(R"({"schemaVersion":999})")}) {
        EXPECT_EQ(FrontendNs::matchAssemblyReport(unverified, path), FrontendNs::AssemblyReportMatch::Unverified);
    }
}

TEST(AssemblyReportTest, FormatsAutoVote2DThresholdsCleanly) {
    const auto makeReport = [](double seuil, double cellSize) {
        return nlohmann::json{
            {"schemaVersion", 1},
            {"steps", nlohmann::json::array({
                {{"configuration", {
                    {"name", "vote-2d"},
                    {"parameters", nlohmann::json::array({
                        {{"name", "seuil"}, {"value", seuil}},
                        {{"name", "case"}, {"value", cellSize}}
                    })}
                }}}
            })}
        };
    };

    const auto autoHtml = renderReport(makeReport(0.0, 0.0));
    EXPECT_TRUE(autoHtml.contains(QStringLiteral("Seuil de tolérance (px)")));
    EXPECT_TRUE(autoHtml.contains(QStringLiteral("Taille de cellule (px)")));
    EXPECT_TRUE(autoHtml.contains(QStringLiteral("Automatique (adapté à la taille des tuiles)")));

    const auto explicitHtml = renderReport(makeReport(2.5, 1.5));
    EXPECT_TRUE(explicitHtml.contains(QStringLiteral("<td>Seuil de tolérance (px)</td><td>2.5</td>")));
    EXPECT_TRUE(explicitHtml.contains(QStringLiteral("<td>Taille de cellule (px)</td><td>1.5</td>")));
    EXPECT_FALSE(explicitHtml.contains(QStringLiteral("Automatique (adapté à la taille des tuiles)")));
}

TEST_F(ProjectSerializerTestClass, RoundTripsReferenceOffset) {
    state.referenceImagePath = QStringLiteral("reference.png");
    state.referenceOffset = QPointF(10.5, -7.25);
    ASSERT_TRUE(ProjectSerializer::saveToFile(projectPath(), QStringLiteral("Étude"),
        QStringLiteral("Étude_3f9a2c1b"), {}, 3, state));
    ProjectData loaded;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    EXPECT_EQ(loaded.gridState.referenceOffset, state.referenceOffset);
}
