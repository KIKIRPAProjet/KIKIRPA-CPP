// src/frontend/project_serializer.cpp
/*
- Charge et enregistre les projets au format binaire natif Polyptik.
- Les fichiers au format ancien ne sont pas pris en charge.
 */
#include "project_serializer.h"

#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"

#include <QDataStream>
#include <QFile>
#include <QSaveFile>

#include <cstddef>
#include <filesystem>
#include <string>
#include <utility>

namespace {

constexpr char PROJECT_MAGIC[] = "POLYPTIK_PROJECT";
constexpr quint32 PROJECT_FORMAT_VERSION = 3;
constexpr quint32 MIN_SUPPORTED_PROJECT_FORMAT_VERSION = 1;
constexpr int LAST_PROJECT_MODE = 4;
constexpr quint32 MAX_GRID_TILE_COUNT = 400;
constexpr quint32 MAX_CORRECTION_COUNT = 10000;
constexpr quint32 MAX_CORRECTION_POINT_COUNT = 100000;

quint64 maximumSerializedGridEntries(const ProjectGrid::State &gridState)
{
    // Cleared cells remain holes while overflow entries are retained.
    return qMax(static_cast<quint64>(MAX_GRID_TILE_COUNT),
                static_cast<quint64>(gridState.tilePaths.size())) +
           MAX_GRID_TILE_COUNT;
}

bool pipelineChoicesWithinSerializedLimits(const FrontendNs::PipelineChoices &choices)
{
    for (const FrontendNs::ManualCorrection &correction : choices.manualCorrections) {
        if (static_cast<quint64>(correction.pointsInA.size()) > MAX_CORRECTION_POINT_COUNT ||
            static_cast<quint64>(correction.pointsInB.size()) > MAX_CORRECTION_POINT_COUNT)
            return false;
    }
    return true;
}


void writePipelineChoices(QDataStream &stream, const FrontendNs::PipelineChoices &choices)
{
    stream << choices.estimateOverlap
           << QString::fromStdString(choices.matchingStep)
           << QString::fromStdString(choices.intensityMethod)
           << QString::fromStdString(choices.seamStep)
           << QString::fromStdString(choices.verificationStep)
           << choices.lightGlueMinConfidence;

    stream << static_cast<quint32>(choices.manualCorrections.size());
    for (const FrontendNs::ManualCorrection &correction : choices.manualCorrections) {
        stream << correction.tileIdA << correction.tileIdB;
        stream << static_cast<quint32>(correction.pointsInA.size());
        for (const auto &point : correction.pointsInA)
            stream << point[0] << point[1];
        stream << static_cast<quint32>(correction.pointsInB.size());
        for (const auto &point : correction.pointsInB)
            stream << point[0] << point[1];
    }
}

bool readPipelineChoices(QDataStream &stream, FrontendNs::PipelineChoices &choices,
                         bool hasExtendedChoices, QString *errorMessage)
{
    const auto invalidData = [errorMessage]() {
        if (errorMessage)
            *errorMessage = QStringLiteral("Le contenu du projet Polyptik est invalide.");
        return false;
    };

    QString matchingStep;
    QString intensityMethod;
    QString seamStep;
    stream >> choices.estimateOverlap >> matchingStep >> intensityMethod >> seamStep;
    choices.matchingStep = matchingStep.toStdString();
    choices.intensityMethod = intensityMethod.toStdString();
    choices.seamStep = seamStep.toStdString();
    if (hasExtendedChoices) {
        QString verificationStep;
        stream >> verificationStep >> choices.lightGlueMinConfidence;
        choices.verificationStep = verificationStep.toStdString();
    }

    quint32 correctionCount = 0;
    stream >> correctionCount;
    if (stream.status() != QDataStream::Ok || correctionCount > MAX_CORRECTION_COUNT)
        return invalidData();

    choices.manualCorrections.clear();
    choices.manualCorrections.reserve(static_cast<std::size_t>(correctionCount));
    for (quint32 index = 0; index < correctionCount; ++index) {
        FrontendNs::ManualCorrection correction;
        quint32 aCount = 0;
        quint32 bCount = 0;
        stream >> correction.tileIdA >> correction.tileIdB >> aCount;
        if (stream.status() != QDataStream::Ok || aCount > MAX_CORRECTION_POINT_COUNT)
            return invalidData();

        correction.pointsInA.reserve(static_cast<std::size_t>(aCount));
        for (quint32 pointIndex = 0; pointIndex < aCount; ++pointIndex) {
            double x = 0.0;
            double y = 0.0;
            stream >> x >> y;
            if (stream.status() != QDataStream::Ok)
                return invalidData();
            correction.pointsInA.push_back({x, y});
        }

        stream >> bCount;
        if (stream.status() != QDataStream::Ok || bCount > MAX_CORRECTION_POINT_COUNT)
            return invalidData();
        correction.pointsInB.reserve(static_cast<std::size_t>(bCount));
        for (quint32 pointIndex = 0; pointIndex < bCount; ++pointIndex) {
            double x = 0.0;
            double y = 0.0;
            stream >> x >> y;
            if (stream.status() != QDataStream::Ok)
                return invalidData();
            correction.pointsInB.push_back({x, y});
        }
        choices.manualCorrections.push_back(std::move(correction));
    }
    return stream.status() == QDataStream::Ok;
}

bool writeProjectData(QDataStream &stream, const QString &projectName,
                      const QString &cacheKey, const QString &lastExportDirectory,
                      int mode, const ProjectGrid::State &gridState,
                      const nlohmann::json &backendScript,
                      const ProjectResultsConfiguration &resultsConfiguration,
                      const QString &assemblyReportJson)
{
    stream << QByteArray(PROJECT_MAGIC) << PROJECT_FORMAT_VERSION;
    stream << projectName << cacheKey << lastExportDirectory << mode;
    stream << gridState.tileDirectory << gridState.tilePaths;
    stream << gridState.gridRows << gridState.gridColumns << gridState.captureOrder;
    stream << gridState.horizontalOverlap << gridState.verticalOverlap;
    stream << gridState.overlapsLinked << gridState.uncertaintyMargin;
    stream << gridState.automaticUncertainty << gridState.referenceImagePath
           << gridState.referenceOffset;

    stream << static_cast<quint32>(gridState.gridTiles.size());
    for (const GridTile &tile : gridState.gridTiles)
        stream << tile.path << tile.empty;

    writePipelineChoices(stream, gridState.pipelineChoices);

    const bool hasBackendScript = backendScript.is_object();
    stream << hasBackendScript;
    if (hasBackendScript)
        stream << QByteArray::fromStdString(backendScript.dump());

    const bool hasResultsConfiguration = resultsConfiguration.script.is_object();
    stream << hasResultsConfiguration;
    if (hasResultsConfiguration) {
        stream << QByteArray::fromStdString(resultsConfiguration.script.dump());
        writePipelineChoices(stream, resultsConfiguration.choices);
    }
    stream << assemblyReportJson;
    return stream.status() == QDataStream::Ok;
}

bool readProjectData(QDataStream &stream, ProjectData *projectData,
                     QString *errorMessage)
{
    QByteArray magic;
    quint32 version = 0;
    stream >> magic >> version;
    if (stream.status() != QDataStream::Ok || magic != QByteArray(PROJECT_MAGIC) ||
        version < MIN_SUPPORTED_PROJECT_FORMAT_VERSION || version > PROJECT_FORMAT_VERSION) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Ce fichier n'est pas un projet Polyptik valide.");
        return false;
    }

    ProjectData loaded;
    const auto invalidData = [errorMessage]() {
        if (errorMessage)
            *errorMessage = QStringLiteral("Le contenu du projet Polyptik est invalide.");
        return false;
    };
    int mode = 0;
    stream >> loaded.projectName >> loaded.cacheKey >> loaded.lastExportDirectory >> mode;
    stream >> loaded.gridState.tileDirectory;
    quint32 tilePathCount = 0;
    stream >> tilePathCount;
    const qint64 remainingBytes = stream.device() ? stream.device()->bytesAvailable() : -1;
    if (stream.status() != QDataStream::Ok || remainingBytes < 0 ||
        static_cast<quint64>(tilePathCount) > static_cast<quint64>(remainingBytes / 4))
        return invalidData();
    for (quint32 index = 0; index < tilePathCount; ++index) {
        QString tilePath;
        stream >> tilePath;
        if (stream.status() != QDataStream::Ok)
            return invalidData();
        loaded.gridState.tilePaths.append(tilePath);
    }
    stream >> loaded.gridState.gridRows >> loaded.gridState.gridColumns >> loaded.gridState.captureOrder;
    stream >> loaded.gridState.horizontalOverlap >> loaded.gridState.verticalOverlap;
    stream >> loaded.gridState.overlapsLinked >> loaded.gridState.uncertaintyMargin;
    stream >> loaded.gridState.automaticUncertainty >> loaded.gridState.referenceImagePath;
    if (version >= 3)
        stream >> loaded.gridState.referenceOffset;

    quint32 gridTileCount = 0;
    stream >> gridTileCount;
    if (stream.status() != QDataStream::Ok ||
        static_cast<quint64>(gridTileCount) > maximumSerializedGridEntries(loaded.gridState))
        return invalidData();
    loaded.gridState.gridTiles.reserve(static_cast<int>(gridTileCount));
    for (quint32 index = 0; index < gridTileCount; ++index) {
        GridTile tile;
        stream >> tile.path >> tile.empty;
        if (stream.status() != QDataStream::Ok)
            return invalidData();
        loaded.gridState.gridTiles.append(tile);
    }

    if (!readPipelineChoices(stream, loaded.gridState.pipelineChoices, version >= 2, errorMessage))
        return false;

    bool hasBackendScript = false;
    stream >> hasBackendScript;
    if (hasBackendScript) {
        QByteArray script;
        stream >> script;
        if (stream.status() != QDataStream::Ok) {
            if (errorMessage)
                *errorMessage = QStringLiteral("Le script backend enregistré est invalide.");
            return false;
        }
        loaded.backendScript = nlohmann::json::parse(script.toStdString(), nullptr, false);
        if (loaded.backendScript.is_discarded() || !loaded.backendScript.is_object()) {
            if (errorMessage)
                *errorMessage = QStringLiteral("Le script backend enregistré est invalide.");
            return false;
        }
    }

    if (version >= 2) {
        bool hasResultsConfiguration = false;
        stream >> hasResultsConfiguration;
        if (hasResultsConfiguration) {
            QByteArray script;
            stream >> script;
            if (stream.status() != QDataStream::Ok) {
                if (errorMessage)
                    *errorMessage = QStringLiteral("La configuration des résultats enregistrée est invalide.");
                return false;
            }
            loaded.resultsConfiguration.script =
                nlohmann::json::parse(script.toStdString(), nullptr, false);
            if (loaded.resultsConfiguration.script.is_discarded() ||
                !loaded.resultsConfiguration.script.is_object()) {
                if (errorMessage)
                    *errorMessage = QStringLiteral("La configuration des résultats enregistrée est invalide.");
                return false;
            }
            if (!readPipelineChoices(stream, loaded.resultsConfiguration.choices, true, errorMessage))
                return false;
            loaded.resultsConfiguration.choices =
                FrontendNs::validatedChoices(loaded.resultsConfiguration.choices);
        }

        stream >> loaded.assemblyReportJson;
        if (stream.status() != QDataStream::Ok) {
            if (errorMessage)
                *errorMessage = QStringLiteral("Le contenu du projet Polyptik est invalide.");
            return false;
        }
        if (!loaded.assemblyReportJson.isEmpty()) {
            const auto report = nlohmann::json::parse(
                loaded.assemblyReportJson.toUtf8().toStdString(), nullptr, false);
            if (report.is_discarded() || !report.is_object()) {
                if (errorMessage)
                    *errorMessage = QStringLiteral("Le rapport d'assemblage enregistré est invalide.");
                return false;
            }
        }
    }

    if (stream.status() != QDataStream::Ok || mode < 0 || mode > LAST_PROJECT_MODE ||
        loaded.gridState.gridRows < 1 || loaded.gridState.gridRows > 20 ||
        loaded.gridState.gridColumns < 1 || loaded.gridState.gridColumns > 20) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Le contenu du projet Polyptik est invalide.");
        return false;
    }

    loaded.mode = mode;
    loaded.gridState.selectedGridCell = 0;
    loaded.gridState.gridValidated = false;
    loaded.gridState.pipelineChoices =
        FrontendNs::validatedChoices(loaded.gridState.pipelineChoices);
    *projectData = std::move(loaded);
    return true;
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

    QDataStream stream(&file);
    stream.setVersion(QDataStream::Qt_6_0);
    return readProjectData(stream, projectData, errorMessage);
}

QString ProjectSerializer::readCacheKey(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};

    QDataStream stream(&file);
    stream.setVersion(QDataStream::Qt_6_0);
    QByteArray magic;
    quint32 version = 0;
    QString projectName;
    QString cacheKey;
    stream >> magic >> version;
    if (stream.status() != QDataStream::Ok || magic != QByteArray(PROJECT_MAGIC) ||
        version < MIN_SUPPORTED_PROJECT_FORMAT_VERSION || version > PROJECT_FORMAT_VERSION)
        return {};

    stream >> projectName >> cacheKey;
    if (stream.status() != QDataStream::Ok || !IONs::isValidCacheKey(cacheKey.toStdString()))
        return {};
    return cacheKey;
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
    if (static_cast<quint64>(gridState.gridTiles.size()) > maximumSerializedGridEntries(gridState)) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Le nombre d'entrées de grille ne correspond pas aux tuiles enregistrées.");
        return false;
    }
    if (!pipelineChoicesWithinSerializedLimits(gridState.pipelineChoices) ||
        (resultsConfiguration.script.is_object() &&
         !pipelineChoicesWithinSerializedLimits(resultsConfiguration.choices))) {
        if (errorMessage)
            *errorMessage = QStringLiteral(
                "Les corrections manuelles dépassent les limites autorisées.");
        return false;
    }
    if (!assemblyReportJson.isEmpty()) {
        const auto report =
            nlohmann::json::parse(assemblyReportJson.toUtf8().toStdString(), nullptr, false);
        if (report.is_discarded() || !report.is_object()) {
            if (errorMessage)
                *errorMessage = QStringLiteral("Les données du rapport d'assemblage sont invalides.");
            return false;
        }
    }

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (errorMessage)
            *errorMessage = file.errorString();
        return false;
    }

    QDataStream stream(&file);
    stream.setVersion(QDataStream::Qt_6_0);
    if (!writeProjectData(stream, projectName, cacheKey, lastExportDirectory,
                          mode, gridState, backendScript, resultsConfiguration,
                          assemblyReportJson)) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Le projet Polyptik n'a pas pu être sérialisé.");
        return false;
    }
    if (!file.commit()) {
        if (errorMessage)
            *errorMessage = file.errorString();
        return false;
    }
    return true;
}