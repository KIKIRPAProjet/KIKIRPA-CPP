// src/frontend/project_serializer.cpp
/*
 * .cpp : le POURQUOI
 * - choix de conception : utiliser JSON rend les projets lisibles et transportables entre environnements ;
 * - cas limite : un fichier absent, invalide ou partiellement écrit doit produire une erreur explicite ;
 * - unité ou repère : les chemins sont stockés comme chaînes compatibles avec le système de fichiers ;
 * - raison non évidente : QSaveFile évite de laisser un projet corrompu si l'écriture est interrompue.
 */
/*
 * Header : le QUOI
 * Charge et enregistre les projets au format JSON.
 * - ce que ça fait : lit les données d'un fichier JSON ou écrit les données du projet dans un fichier ;
 * - ce que ça renvoie : true ou false selon la réussite de l'opération, avec un message d'erreur si besoin ;
 * - quand ça lève une exception : si l'accès au fichier ou la conversion des données échoue.
 */
//  charge et enregistre les projets au format JSON
#include "project_serializer.h"

#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QSaveFile>

#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr int LAST_PROJECT_MODE = 4;   // 0 Projet, 1 Tuiles, 2 Alignement, 3 Ligne de couture, 4 Image finale
// Anciens fichiers : la clé "mode" comptait aussi les pages Masques (2) et Assemblage (5), retirées depuis.
constexpr std::array<int, 7> LEGACY_MODE_TO_PAGE = {0, 1, 1, 2, 3, 3, 4};

// Les anciens projets n'ont pas de script ; ils restent consultables avec le mode par défaut.
bool readResumeData(const QJsonObject &project, ProjectData &loaded, QString *errorMessage)
{
    const bool legacy = !project.contains(QStringLiteral("page"));
    const QJsonValue mode = project.value(legacy ? QStringLiteral("mode") : QStringLiteral("page"));
    const int lastMode = legacy ? static_cast<int>(LEGACY_MODE_TO_PAGE.size()) - 1 : LAST_PROJECT_MODE;
    if (!mode.isUndefined() && (!mode.isDouble() || mode.toDouble() != mode.toInt(-1) ||
                               mode.toInt(-1) < 0 || mode.toInt(-1) > lastMode)) {
        if (errorMessage) *errorMessage = QStringLiteral("La page de travail enregistrée est invalide.");
        return false;
    }
    loaded.mode = legacy ? LEGACY_MODE_TO_PAGE.at(static_cast<std::size_t>(mode.toInt(0))) : mode.toInt(0);
    if (!project.contains(QStringLiteral("backendScript"))) return true;
    const QJsonValue script = project.value(QStringLiteral("backendScript"));
    if (!script.isObject()) {
        if (errorMessage) *errorMessage = QStringLiteral("Le script backend enregistré est invalide.");
        return false;
    }
    try {
        loaded.backendScript = nlohmann::json::parse(
            QJsonDocument(script.toObject()).toJson().toStdString());
    } catch (const std::exception &) {
        if (errorMessage) *errorMessage = QStringLiteral("Le script backend enregistré est corrompu.");
        return false;
    }
    return true;
}

QJsonArray pointsToJson(const std::vector<std::array<double, 2>> &points)
{
    QJsonArray json;
    for (const auto &point : points) json.append(QJsonArray{point[0], point[1]});
    return json;
}

// Points [[x, y], ...] ; un point mal formé est ignoré.
std::vector<std::array<double, 2>> pointsFromJson(const QJsonArray &json)
{
    std::vector<std::array<double, 2>> points;
    for (const QJsonValue &value : json) {
        const QJsonArray point = value.toArray();
        if (point.size() == 2 && point.at(0).isDouble() && point.at(1).isDouble())
            points.push_back({point.at(0).toDouble(), point.at(1).toDouble()});
    }
    return points;
}

QJsonArray correctionsToJson(const std::vector<FrontendNs::ManualCorrection> &corrections)
{
    QJsonArray json;
    for (const FrontendNs::ManualCorrection &correction : corrections) {
        json.append(QJsonObject{{QStringLiteral("tileIdA"), correction.tileIdA},
                                {QStringLiteral("tileIdB"), correction.tileIdB},
                                {QStringLiteral("pointsInA"), pointsToJson(correction.pointsInA)},
                                {QStringLiteral("pointsInB"), pointsToJson(correction.pointsInB)}});
    }
    return json;
}

// Une correction sans point, ou aux listes de tailles différentes, est ignorée : manual-matches la refuserait.
std::vector<FrontendNs::ManualCorrection> correctionsFromJson(const QJsonArray &json)
{
    std::vector<FrontendNs::ManualCorrection> corrections;
    for (const QJsonValue &value : json) {
        const QJsonObject object = value.toObject();
        FrontendNs::ManualCorrection correction{object.value(QStringLiteral("tileIdA")).toInt(-1),
                                                object.value(QStringLiteral("tileIdB")).toInt(-1),
                                                pointsFromJson(object.value(QStringLiteral("pointsInA")).toArray()),
                                                pointsFromJson(object.value(QStringLiteral("pointsInB")).toArray())};
        const bool valid = correction.tileIdA >= 0 && correction.tileIdB >= 0 && !correction.pointsInA.empty() &&
                           correction.pointsInA.size() == correction.pointsInB.size();
        if (valid) corrections.push_back(std::move(correction));
    }
    return corrections;
}

// Méthodes de l'onglet Chaîne, enregistrées dans l'objet "pipeline" du projet.
QJsonObject pipelineChoicesToJson(const FrontendNs::PipelineChoices &choices)
{
    QJsonObject json;
    json.insert(QStringLiteral("estimateOverlap"), choices.estimateOverlap);
    json.insert(QStringLiteral("matchingStep"), QString::fromStdString(choices.matchingStep));
    json.insert(QStringLiteral("intensityMethod"), QString::fromStdString(choices.intensityMethod));
    json.insert(QStringLiteral("seamStep"), QString::fromStdString(choices.seamStep));
    json.insert(QStringLiteral("verificationStep"), QString::fromStdString(choices.verificationStep));
    json.insert(QStringLiteral("manualCorrections"), correctionsToJson(choices.manualCorrections));
    json.insert(QStringLiteral("lightGlueMinConfidence"), choices.lightGlueMinConfidence);
    return json;
}

// Une clé absente (projet enregistré avant cet ajout) ou une méthode inconnue garde la valeur par défaut.
FrontendNs::PipelineChoices pipelineChoicesFromJson(const QJsonObject &json)
{
    FrontendNs::PipelineChoices choices;
    const auto text = [&json](const char *key, const std::string &fallback) {
        return json.value(QLatin1String(key)).toString(QString::fromStdString(fallback)).toStdString();
    };
    choices.estimateOverlap = json.value(QStringLiteral("estimateOverlap")).toBool(choices.estimateOverlap);
    choices.matchingStep = text("matchingStep", choices.matchingStep);
    choices.intensityMethod = text("intensityMethod", choices.intensityMethod);
    choices.seamStep = text("seamStep", choices.seamStep);
    choices.verificationStep = text("verificationStep", choices.verificationStep);
    choices.manualCorrections = correctionsFromJson(json.value(QStringLiteral("manualCorrections")).toArray());
    choices.lightGlueMinConfidence =
        json.value(QStringLiteral("lightGlueMinConfidence")).toDouble(choices.lightGlueMinConfidence);
    return FrontendNs::validatedChoices(choices);
}

}

bool ProjectSerializer::loadFromFile(const QString &path, ProjectData *projectData,
                                     QString *errorMessage)
{
    if (!projectData) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Aucune destination n'a été fournie pour le projet.");
        return false;
    }

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Le fichier ne peut pas être lu.");
        return false;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Ce fichier n'est pas un projet JSON valide.");
        return false;
    }

    const QJsonObject project = document.object();
    const auto valueFor = [&project](const QString &camelCaseKey,
                                     const QString &legacyKey) {
        return project.contains(camelCaseKey) ? project.value(camelCaseKey)
                                              : project.value(legacyKey);
    };
    ProjectData loadedProject;
    loadedProject.projectName = valueFor(QStringLiteral("projectName"),
                                         QStringLiteral("project_name"))
                                    .toString(QFileInfo(path).completeBaseName());
    loadedProject.cacheKey = project.value(QStringLiteral("cacheKey")).toString();
    loadedProject.lastExportDirectory = project.value(QStringLiteral("lastExportDirectory")).toString();
    // Conserver aussi les versions inconnues pour éviter de perdre
    // l'historique lors d'un nouvel enregistrement du projet.
    const QJsonValue reportValue =
        project.value(QStringLiteral("assemblyReport"));

    if (reportValue.isObject()) {
        loadedProject.assemblyReportJson = QString::fromUtf8(
            QJsonDocument(reportValue.toObject()).toJson(QJsonDocument::Compact));
    }
    if (!readResumeData(project, loadedProject, errorMessage)) return false;
    const auto results = project.value(QStringLiteral("resultsConfiguration")).toObject();
    const auto resultsScript = results.value(QStringLiteral("script"));
    const auto resultsChoices = results.value(QStringLiteral("pipeline"));
    if (resultsScript.isObject() && resultsChoices.isObject()) {
        try {
            loadedProject.resultsConfiguration.script = nlohmann::json::parse(
                QJsonDocument(resultsScript.toObject()).toJson().toStdString());
        } catch (const std::exception &) {
            if (errorMessage) *errorMessage = QStringLiteral("La configuration des résultats enregistrée est corrompue.");
            return false;
        }
        loadedProject.resultsConfiguration.choices = pipelineChoicesFromJson(resultsChoices.toObject());
    }

    ProjectGrid::State &gridState = loadedProject.gridState;
    gridState.tileDirectory =
        valueFor(QStringLiteral("tileDirectory"), QStringLiteral("tile_directory")).toString();
    gridState.gridRows = qBound(
        1, valueFor(QStringLiteral("gridRows"), QStringLiteral("grid_rows")).toInt(3), 20);
    gridState.gridColumns = qBound(
        1, valueFor(QStringLiteral("gridColumns"), QStringLiteral("grid_columns")).toInt(2), 20);
    gridState.captureOrder = qBound(
        0, valueFor(QStringLiteral("captureOrder"), QStringLiteral("capture_order")).toInt(0), 5);
    gridState.customTileOrder =
        valueFor(QStringLiteral("customTileOrder"), QStringLiteral("custom_tile_order")).toBool(false);
    gridState.horizontalOverlap = qBound(
        1, valueFor(QStringLiteral("horizontalOverlap"),
                    QStringLiteral("horizontal_overlap")).toInt(20), 90);
    gridState.verticalOverlap = qBound(
        1, valueFor(QStringLiteral("verticalOverlap"),
                    QStringLiteral("vertical_overlap")).toInt(20), 90);
    gridState.overlapsLinked =
        valueFor(QStringLiteral("overlapsLinked"), QStringLiteral("overlaps_linked")).toBool(true);
    if (gridState.overlapsLinked)
        gridState.verticalOverlap = gridState.horizontalOverlap;
    gridState.uncertaintyMargin = qMax(
        0.0, valueFor(QStringLiteral("uncertaintyMargin"),
                      QStringLiteral("uncertainty_margin")).toDouble());
    gridState.automaticUncertainty =
        valueFor(QStringLiteral("automaticUncertainty"),
                 QStringLiteral("automatic_uncertainty")).toBool(true);
    gridState.referenceImagePath =
        valueFor(QStringLiteral("referenceImage"), QStringLiteral("reference_image")).toString();
    const QJsonObject offset = project.value(QStringLiteral("referenceOffset")).toObject();
    gridState.referenceOffset = QPointF(offset.value(QStringLiteral("x")).toDouble(),
                                       offset.value(QStringLiteral("y")).toDouble());
    gridState.referenceScale = qBound(ProjectGrid::kMinReferenceScale,
                                      project.value(QStringLiteral("referenceScale")).toDouble(1.0),
                                      ProjectGrid::kMaxReferenceScale);
    gridState.pipelineChoices = pipelineChoicesFromJson(project.value(QStringLiteral("pipeline")).toObject());
    for (const QJsonValue &tile : project.value(QStringLiteral("tiles")).toArray())
        gridState.tilePaths.append(tile.toString());

    const QJsonArray grid =
        valueFor(QStringLiteral("gridTiles"), QStringLiteral("grid_tiles")).toArray();
    if (!grid.isEmpty()) {
        gridState.gridTiles.reserve(qMax(gridState.gridRows * gridState.gridColumns,
                                         static_cast<int>(grid.size())));
        for (const QJsonValue &cellValue : grid) {
            const QJsonObject cell = cellValue.toObject();
            GridTile tile;
            tile.path = cell.value(QStringLiteral("path")).toString();
            tile.empty = cell.value(QStringLiteral("empty")).toBool();
            gridState.gridTiles.append(tile);
        }
    }
    gridState.selectedGridCell = 0;
    gridState.gridValidated = false;

    *projectData = std::move(loadedProject);
    return true;
}

QString ProjectSerializer::readCacheKey(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
    if (!document.isObject())
        return {};
    const QString cacheKey = document.object().value(QStringLiteral("cacheKey")).toString();
    // Le fichier peut avoir été modifié à la main : une clé « .. » ou un chemin ferait viser un autre dossier.
    return IONs::isValidCacheKey(cacheKey.toStdString()) ? cacheKey : QString();
}

bool ProjectSerializer::bindToProjectCache(ProjectData &projectData)
{
    const std::string key = projectData.cacheKey.toStdString();
    if (!IONs::isValidCacheKey(key)) {
        projectData.cacheKey =
            QString::fromStdString(IONs::newProjectCacheKey(projectData.projectName.toStdString()));
        projectData.backendScript = nullptr;
        projectData.resultsConfiguration = {};
        return true;
    }
    const auto expectedCheckpoints =
        (IONs::cacheDirectoryForKey(key) / "checkpoints").lexically_normal();
    const auto usesProjectCache = [&expectedCheckpoints](const nlohmann::json &script) {
        const auto run = script.find("run");
        if (run == script.end() || !run->is_object())
            return false;
        const auto directory = run->find("checkpointDirectory");
        if (directory == run->end() || !directory->is_string())
            return false;
        const auto &path = directory->get_ref<const std::string &>();
        return !path.empty() && IONs::pathFromUtf8(path).lexically_normal() == expectedCheckpoints;
    };
    if (!usesProjectCache(projectData.backendScript))
        projectData.backendScript = nullptr;
    if (!usesProjectCache(projectData.resultsConfiguration.script))
        projectData.resultsConfiguration = {};
    return false;
}

bool ProjectSerializer::saveToFile(const QString &path, const QString &projectName,
                                   const QString &cacheKey, const QString &lastExportDirectory, int mode,
                                   const ProjectGrid::State &gridState,
                                   QString *errorMessage,
                                   const nlohmann::json &backendScript,
                                   const ProjectResultsConfiguration &resultsConfiguration,
                                   const QString &assemblyReportJson)
{
    if (mode < 0 || mode > LAST_PROJECT_MODE) {
        if (errorMessage) *errorMessage = QStringLiteral("La page de travail est invalide.");
        return false;
    }
    QJsonObject project;
    if (!assemblyReportJson.isEmpty()) {
        QJsonParseError reportError;
        const QJsonDocument reportDocument = QJsonDocument::fromJson(
            assemblyReportJson.toUtf8(), &reportError);

        if (reportError.error != QJsonParseError::NoError ||
            !reportDocument.isObject()) {
            if (errorMessage) {
                *errorMessage = QStringLiteral(
                    "Les données du rapport d'assemblage sont invalides.");
            }
            return false;
        }

        project.insert(QStringLiteral("assemblyReport"),
            reportDocument.object());
    }
    project.insert(QStringLiteral("formatVersion"), QStringLiteral("1.0"));
    project.insert(QStringLiteral("projectName"), projectName);
    project.insert(QStringLiteral("savedAt"), QDateTime::currentDateTime().toString(Qt::ISODate));
    project.insert(QStringLiteral("page"), mode);
    project.insert(QStringLiteral("tileDirectory"), gridState.tileDirectory);
    project.insert(QStringLiteral("cacheKey"), cacheKey);
    project.insert(QStringLiteral("lastExportDirectory"), lastExportDirectory);
    project.insert(QStringLiteral("gridRows"), gridState.gridRows);
    project.insert(QStringLiteral("gridColumns"), gridState.gridColumns);
    project.insert(QStringLiteral("captureOrder"), gridState.captureOrder);
    project.insert(QStringLiteral("customTileOrder"), gridState.customTileOrder);
    project.insert(QStringLiteral("horizontalOverlap"), gridState.horizontalOverlap);
    project.insert(QStringLiteral("verticalOverlap"), gridState.verticalOverlap);
    project.insert(QStringLiteral("overlapsLinked"), gridState.overlapsLinked);
    project.insert(QStringLiteral("uncertaintyMargin"), gridState.uncertaintyMargin);
    project.insert(QStringLiteral("automaticUncertainty"), gridState.automaticUncertainty);
    project.insert(QStringLiteral("referenceImage"), gridState.referenceImagePath);
    if (!gridState.referenceOffset.isNull())
        project.insert(QStringLiteral("referenceOffset"),
                       QJsonObject{{QStringLiteral("x"), gridState.referenceOffset.x()},
                                   {QStringLiteral("y"), gridState.referenceOffset.y()}});
    if (gridState.referenceScale != 1.0)
        project.insert(QStringLiteral("referenceScale"), gridState.referenceScale);
    project.insert(QStringLiteral("pipeline"), pipelineChoicesToJson(gridState.pipelineChoices));
    if (backendScript.is_object())
        project.insert(QStringLiteral("backendScript"), QJsonDocument::fromJson(
            QByteArray::fromStdString(backendScript.dump())).object());

    if (resultsConfiguration.script.is_object()) {
        project.insert(QStringLiteral("resultsConfiguration"), QJsonObject{
            {QStringLiteral("script"), QJsonDocument::fromJson(
                QByteArray::fromStdString(resultsConfiguration.script.dump())).object()},
            {QStringLiteral("pipeline"), pipelineChoicesToJson(resultsConfiguration.choices)}
        });
    }

    QJsonArray tiles;
    for (const QString &tile : gridState.tilePaths)
        tiles.append(tile);
    project.insert(QStringLiteral("tiles"), tiles);

    QJsonArray grid;
    for (const GridTile &tile : gridState.gridTiles) {
        QJsonObject cell;
        cell.insert(QStringLiteral("path"), tile.path);
        cell.insert(QStringLiteral("empty"), tile.empty);
        grid.append(cell);
    }
    project.insert(QStringLiteral("gridTiles"), grid);

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (errorMessage)
            *errorMessage = file.errorString();
        return false;
    }

    const QByteArray json = QJsonDocument(project).toJson(QJsonDocument::Indented);
    if (file.write(json) != json.size() || !file.commit()) {
        if (errorMessage)
            *errorMessage = file.errorString();
        return false;
    }
    return true;
}
