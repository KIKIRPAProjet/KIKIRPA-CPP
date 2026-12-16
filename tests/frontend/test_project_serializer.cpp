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

#include <string>
#include <vector>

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
QString renderReport(const nlohmann::json& report) {
    FrontendNs::AssemblyReportExport info;
    info.projectName = QStringLiteral("<Projet & étude>");
    info.imageFile = QStringLiteral("sortie.tif");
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

namespace {
nlohmann::json reportStep(const char *name, const nlohmann::json &result) {
    return {{"configuration", {{"name", name}}}, {"result", result}};
}

// Grille de 10 colonnes ; les fichiers s'appellent photo0.tif, photo1.tif, etc.
nlohmann::json reportWithTiles(int tileCount, const std::vector<nlohmann::json> &steps) {
    nlohmann::json tiles = nlohmann::json::array();
    for (int id = 0; id < tileCount; ++id)
        tiles.push_back({{"id", id}, {"source", "C:/photos/photo" + std::to_string(id) + ".tif"},
                         {"row", id / 10}, {"column", id % 10}});
    return {{"schemaVersion", 1}, {"tiles", tiles}, {"steps", steps}};
}
}

TEST(AssemblyReportTest, EscapesHtmlAndDoesNotInventMissingMeasurements) {
    const auto html = renderReport({{"schemaVersion", 1}, {"tiles", {{{"id", 0}, {"source", "<script>.tif"}}}},
        {"steps", {reportStep("overlap-estimation", nlohmann::json::object()),
                   reportStep("sift", nlohmann::json::object())}}});
    EXPECT_TRUE(html.contains(QStringLiteral("&lt;Projet &amp; étude&gt;")));
    EXPECT_TRUE(html.contains(QStringLiteral("&lt;script&gt;.tif")));
    EXPECT_FALSE(html.contains(QStringLiteral("<script>")));
    EXPECT_EQ(html.count(QStringLiteral("<td>Non disponible</td>")), 3);   // dimensions, recouvrement, appariement
}

// Une œuvre de 200 tuiles, avec un historique enregistré avant l'allègement (contours complets).
TEST(AssemblyReportTest, StaysShortForALargeArtworkWithRecordedContours) {
    nlohmann::json confidence = nlohmann::json::array();
    nlohmann::json warnings = nlohmann::json::array();
    for (int id = 0; id + 1 < 200; ++id) {
        confidence.push_back({{"idA", id}, {"idB", id + 1}, {"etat", "ambigu"}});
        warnings.push_back("seam between tiles " + std::to_string(id) + " kept its reduced-grid outline");
    }
    auto report = reportWithTiles(200, {reportStep("phase-correlation", {{"pairs", 199}, {"confidence", confidence}}),
                                        reportStep("graphcut", {{"warnings", warnings}})});
    report["territories"] = {{{"tileId", 0}, {"contours", nlohmann::json(50000, {12345, 67890})}}};

    const auto html = renderReport(report);

    EXPECT_LT(html.size(), 30000);
    EXPECT_FALSE(html.contains(QStringLiteral("12345")));
    EXPECT_TRUE(html.contains(QStringLiteral("199 paires de tuiles à l’alignement incertain")));
    EXPECT_TRUE(html.contains(QStringLiteral("et 191 autres")));
    EXPECT_TRUE(html.contains(QStringLiteral("199 coutures au tracé simplifié")));
    EXPECT_FALSE(html.contains(QStringLiteral("seam between")));
}

TEST(AssemblyReportTest, SaysWhenNothingNeedsChecking) {
    const auto html = renderReport(reportWithTiles(2, {reportStep("phase-correlation",
        {{"pairs", 1}, {"confidence", {{{"idA", 0}, {"idB", 1}, {"etat", "fiable"}}}}})}));
    EXPECT_TRUE(html.contains(QStringLiteral("aucun problème")));
    EXPECT_FALSE(html.contains(QStringLiteral("Points à vérifier")));
    EXPECT_TRUE(html.contains(QStringLiteral("1 paire alignée sur 1")));
}

TEST(AssemblyReportTest, NamesTilesByTheirFileAndCountsAFailedPairOnce) {
    const auto html = renderReport(reportWithTiles(2, {reportStep("phase-correlation",
        {{"pairs", 0}, {"failures", {{{"idA", 0}, {"idB", 1}, {"reason", "no peak"}}}},
         {"confidence", {{{"idA", 0}, {"idB", 1}, {"etat", "rejete"}}}}})}));
    EXPECT_TRUE(html.contains(QStringLiteral("1 paire de tuiles sans alignement direct : photo0 – photo1.")));
    EXPECT_TRUE(html.contains(QStringLiteral("0 paire alignée sur 1")));
}

TEST(AssemblyReportTest, GroupsFailedPairsByReasonInFrench) {
    const auto failure = [](int idA, const std::string &reason) {
        return nlohmann::json{{"idA", idA}, {"idB", idA + 1}, {"reason", reason}};
    };
    const auto html = renderReport(reportWithTiles(4, {
        reportStep("sift", {{"pairs", 2}, {"failures", nlohmann::json::array({failure(0, "<new> reason")})}}),
        reportStep("vote-2d", {{"failures", nlohmann::json::array({
            failure(1, "insufficient valid correspondences or inliers"),
            failure(2, "insufficient valid correspondences or inliers")})}})}));
    EXPECT_TRUE(html.contains(QStringLiteral(
        "2 paires de tuiles sans alignement direct : photo1 – photo2, photo2 – photo3. Trop peu de points communs")));
    EXPECT_TRUE(html.contains(QStringLiteral("photo0 – photo1. &lt;new&gt; reason")));
    EXPECT_FALSE(html.contains(QStringLiteral("insufficient")));
}

// Une raison inconnue avec une mesure diffère à chaque paire : elle ne doit pas rallonger le rapport sans fin.
TEST(AssemblyReportTest, LimitsTheNumberOfDistinctFailureReasons) {
    nlohmann::json failures = nlohmann::json::array();
    for (int id = 0; id + 1 < 200; ++id)
        failures.push_back({{"idA", id}, {"idB", id + 1}, {"reason", "measure " + std::to_string(id)}});
    const auto html = renderReport(reportWithTiles(200, {reportStep("sift", {{"pairs", 0}, {"failures", failures}})}));
    EXPECT_EQ(html.count(QStringLiteral("sans alignement direct")), 9);
    EXPECT_TRUE(html.contains(QStringLiteral("191 paires de tuiles sans alignement direct")));
}

TEST(AssemblyReportTest, DistinguishesTilesWithTheSameFileName) {
    const nlohmann::json tiles = {{{"id", 0}, {"source", "C:/recto/photo.tif"}, {"row", 0}, {"column", 0}},
                                  {{"id", 1}, {"source", "C:/verso/photo.tif"}, {"row", 0}, {"column", 1}}};
    // Séparateurs du système : sous Windows, l'avertissement peut citer le fichier avec des « \ », pas sous Linux.
    const std::string warnedFile = QDir::toNativeSeparators(QStringLiteral("C:/verso/photo.tif")).toStdString();
    const nlohmann::json warnings =
        nlohmann::json::array({{{"file", warnedFile}, {"reason", "no ICC profile: colors may be wrong"}}});
    const auto html = renderReport({{"schemaVersion", 1}, {"tiles", tiles},
        {"steps", nlohmann::json::array({reportStep("fusion", {{"warnings", warnings}})})}});
    EXPECT_TRUE(html.contains(QStringLiteral("inexactes : photo (ligne 1, colonne 2).")));
    EXPECT_FALSE(html.contains(QStringLiteral("photo (ligne 1, colonne 1)")));
}

TEST(AssemblyReportTest, ManuallyCorrectedPairIsNoLongerAnIssue) {
    const auto html = renderReport(reportWithTiles(2, {
        reportStep("phase-correlation", {{"pairs", 0}, {"confidence", {{{"idA", 0}, {"idB", 1}, {"etat", "rejete"}}}}}),
        reportStep("manual-matches", {{"correctedPairs", {{{"idA", 1}, {"idB", 0}, {"added", true}}}}})}));
    EXPECT_FALSE(html.contains(QStringLiteral("sans alignement direct")));
    EXPECT_TRUE(html.contains(QStringLiteral("<td>1 paire : photo0 – photo1</td>")));
}

TEST(AssemblyReportTest, GroupsWarningsByReasonAndKeepsUnknownOnes) {
    const auto html = renderReport(reportWithTiles(3, {reportStep("fusion", {
        {"rendering", {{"intensityClippedPixelRate", 0.025}}},
        {"warnings", {
            {{"file", "C:/photos/photo0.tif"}, {"reason", "no ICC profile: colors are read with the mosaic profile"}},
            {{"file", "C:/photos/photo2.tif"}, {"reason", "no ICC profile: colors are read with the mosaic profile"}},
            {{"file", "C:/cache/mosaic_image.tif"}, {"reason", "intensity correction clips highlights: 1 of 40 pixels"}},
            {{"file", "C:/photos/photo1.tif"}, {"reason", "<new> reason"}}}}})}));
    EXPECT_TRUE(html.contains(QStringLiteral("les couleurs peuvent être inexactes : photo0, photo2.")));
    EXPECT_TRUE(html.contains(QStringLiteral("correction de luminosité : 2,50 % des pixels.")));
    EXPECT_TRUE(html.contains(QStringLiteral("&lt;new&gt; reason : photo1.")));
}

TEST(AssemblyReportTest, ShowsQualityVerdictsOnlyWhenTheAuditCompleted) {
    nlohmann::json quality = {{"status", "completed"},
        {"coverage", {{"verdict", "ok"}, {"measured", true}, {"validPercent", 100.0}}},
        {"positioning", {{"verdict", "echec"}, {"measured", true}, {"maxResidualPx", 8.03}}},
        {"seams", {{"verdict", "a_verifier"}, {"measured", true}, {"problematicSeams", {{{"tileIdA", 0}}}}}},
        {"saturation", {{"verdict", "a_verifier"}, {"measured", false}}}};
    const auto html = renderReport(reportWithTiles(1, {reportStep("final-verification", {{"quality", quality}})}));
    EXPECT_TRUE(html.contains(QStringLiteral("à revoir : positionnement (échec), coutures.")));
    EXPECT_FALSE(html.contains(QStringLiteral("aucun problème")));
    EXPECT_TRUE(html.contains(QStringLiteral("Correct (100,00 % de l’œuvre)")));
    EXPECT_TRUE(html.contains(QStringLiteral("Échec (écart maximal de 8,0 px)")));
    EXPECT_TRUE(html.contains(QStringLiteral("À vérifier (1 tronçon visible)")));
    EXPECT_TRUE(html.contains(QStringLiteral("Non mesuré")));

    quality["status"] = "not_computed";
    EXPECT_FALSE(renderReport(reportWithTiles(1, {reportStep("final-verification", {{"quality", quality}})}))
                     .contains(QStringLiteral("Contrôle qualité")));
}

TEST(AssemblyReportTest, InvalidSnapshotStillDescribesTheExportedImage) {
    FrontendNs::AssemblyReportExport info;
    info.imageFile = QStringLiteral("export.jpg");
    const auto html = FrontendNs::buildAssemblyReportHtml(QStringLiteral("broken"), info);
    EXPECT_TRUE(html.contains(QStringLiteral("Données de traitement non disponibles")));
    EXPECT_TRUE(html.contains(QStringLiteral("export.jpg")));
    EXPECT_FALSE(html.contains(QStringLiteral("aucun problème")));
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
        EXPECT_FALSE(html.contains(QStringLiteral("Caractéristiques du TIFF")));
    }

    info.imageFile = QStringLiteral("missing.TIFF");
    info.tiffMetadata = FrontendNs::readReportTiffMetadata(info.imageFile);
    EXPECT_TRUE(info.tiffMetadata.contains(QStringLiteral("error")));
    EXPECT_TRUE(FrontendNs::buildAssemblyReportHtml({}, info).contains(QStringLiteral("Lecture impossible")));
}

TEST(AssemblyReportTest, ResizedExportDistinguishesWrittenSizeFromSourceCrop) {
    FrontendNs::AssemblyReportExport info;
    info.crop = QRect(10, 20, 80, 90);
    info.writtenSize = QSize(40, 45);
    const auto html = FrontendNs::buildAssemblyReportHtml({}, info);
    EXPECT_TRUE(html.contains(QStringLiteral("<td>40 × 45 pixels</td>")));
    EXPECT_TRUE(html.contains(QStringLiteral("80 × 90 pixels, à partir de X = 10 et Y = 20 dans la mosaïque")));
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

TEST_F(ProjectSerializerTestClass, RoundTripsReferenceOffsetAndScale) {
    state.referenceImagePath = QStringLiteral("reference.png");
    state.referenceOffset = QPointF(10.5, -7.25);
    ASSERT_TRUE(ProjectSerializer::saveToFile(projectPath(), QStringLiteral("Étude"),
        QStringLiteral("Étude_3f9a2c1b"), {}, 3, state));
    ProjectData loaded;
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    EXPECT_EQ(loaded.gridState.referenceOffset, state.referenceOffset);
    EXPECT_EQ(loaded.gridState.referenceScale, 1.0);   // projet sans échelle enregistrée

    state.referenceScale = 0.625;
    ASSERT_TRUE(ProjectSerializer::saveToFile(projectPath(), QStringLiteral("Étude"),
        QStringLiteral("Étude_3f9a2c1b"), {}, 3, state));
    ASSERT_TRUE(ProjectSerializer::loadFromFile(projectPath(), &loaded));
    EXPECT_EQ(loaded.gridState.referenceScale, state.referenceScale);
}
