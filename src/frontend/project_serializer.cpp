// src/frontend/project_serializer.cpp
/*
 * Charge et enregistre les projets au format binaire natif Polyptik.
 * Les fichiers au format ancien ne sont pas pris en charge.
 */
#include "project_serializer.h"

#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"

#include <QDataStream>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>

#include <cstddef>
#include <filesystem>
#include <string>
#include <utility>

namespace {

constexpr char PROJECT_MAGIC[] = "POLYPTIK_PROJECT";
constexpr quint32 PROJECT_FORMAT_VERSION = 1;
constexpr int LAST_PROJECT_MODE = 4;
constexpr quint32 MAX_GRID_TILE_COUNT = 400;
constexpr quint32 MAX_CORRECTION_COUNT = 10000;
constexpr quint32 MAX_CORRECTION_POINT_COUNT = 100000;

bool writeProjectData(QDataStream &stream, const QString &projectName,
                      const QString &cacheKey, const QString &lastExportDirectory,
                      int mode, const ProjectGrid::State &gridState,
                      const nlohmann::json &backendScript)
{
    stream << QByteArray(PROJECT_MAGIC) << PROJECT_FORMAT_VERSION;
    stream << projectName << cacheKey << lastExportDirectory << mode;
    stream << gridState.tileDirectory << gridState.tilePaths;
    stream << gridState.gridRows << gridState.gridColumns << gridState.captureOrder;
    stream << gridState.horizontalOverlap << gridState.verticalOverlap;
    stream << gridState.overlapsLinked << gridState.uncertaintyMargin;
    stream << gridState.automaticUncertainty << gridState.referenceImagePath;

    stream << static_cast<quint32>(gridState.gridTiles.size());
    for (const GridTile &tile : gridState.gridTiles)
        stream << tile.path << tile.empty;

    const auto &choices = gridState.pipelineChoices;
    stream << choices.estimateOverlap;
    stream << QString::fromStdString(choices.matchingStep)
           << QString::fromStdString(choices.intensityMethod)
           << QString::fromStdString(choices.seamStep);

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

    const bool hasBackendScript = backendScript.is_object();
    stream << hasBackendScript;
    if (hasBackendScript)
        stream << QByteArray::fromStdString(backendScript.dump());
    return stream.status() == QDataStream::Ok;
}

bool readProjectData(QDataStream &stream, ProjectData *projectData,
                     QString *errorMessage)
{
    QByteArray magic;
    quint32 version = 0;
    stream >> magic >> version;
    if (stream.status() != QDataStream::Ok || magic != QByteArray(PROJECT_MAGIC) ||
        version != PROJECT_FORMAT_VERSION) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Ce fichier n'est pas un projet Polyptik valide.");
        return false;
    }

    ProjectData loaded;
    int mode = 0;
    stream >> loaded.projectName >> loaded.cacheKey >> loaded.lastExportDirectory >> mode;
    stream >> loaded.gridState.tileDirectory >> loaded.gridState.tilePaths;
    stream >> loaded.gridState.gridRows >> loaded.gridState.gridColumns >> loaded.gridState.captureOrder;
    stream >> loaded.gridState.horizontalOverlap >> loaded.gridState.verticalOverlap;
    stream >> loaded.gridState.overlapsLinked >> loaded.gridState.uncertaintyMargin;
    stream >> loaded.gridState.automaticUncertainty >> loaded.gridState.referenceImagePath;

    quint32 gridTileCount = 0;
    stream >> gridTileCount;
    if (stream.status() != QDataStream::Ok || gridTileCount > MAX_GRID_TILE_COUNT) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Le contenu du projet Polyptik est invalide.");
        return false;
    }
    loaded.gridState.gridTiles.reserve(static_cast<int>(gridTileCount));
    for (quint32 index = 0; index < gridTileCount; ++index) {
        GridTile tile;
        stream >> tile.path >> tile.empty;
        if (stream.status() != QDataStream::Ok) {
            if (errorMessage)
                *errorMessage = QStringLiteral("Le contenu du projet Polyptik est invalide.");
            return false;
        }
        loaded.gridState.gridTiles.append(tile);
    }

    auto &choices = loaded.gridState.pipelineChoices;
    QString matchingStep;
    QString intensityMethod;
    QString seamStep;
    stream >> choices.estimateOverlap >> matchingStep >> intensityMethod >> seamStep;
    choices.matchingStep = matchingStep.toStdString();
    choices.intensityMethod = intensityMethod.toStdString();
    choices.seamStep = seamStep.toStdString();

    quint32 correctionCount = 0;
    stream >> correctionCount;
    if (stream.status() != QDataStream::Ok || correctionCount > MAX_CORRECTION_COUNT) {
        if (errorMessage)
            *errorMessage = QStringLiteral("Le contenu du projet Polyptik est invalide.");
        return false;
    }
    choices.manualCorrections.clear();
    choices.manualCorrections.reserve(static_cast<std::size_t>(correctionCount));
    for (quint32 index = 0; index < correctionCount; ++index) {
        FrontendNs::ManualCorrection correction;
        quint32 aCount = 0;
        quint32 bCount = 0;
        stream >> correction.tileIdA >> correction.tileIdB >> aCount;
        if (stream.status() != QDataStream::Ok ||
            aCount > MAX_CORRECTION_POINT_COUNT) {
            if (errorMessage)
                *errorMessage = QStringLiteral("Le contenu du projet Polyptik est invalide.");
            return false;
        }
        correction.pointsInA.reserve(static_cast<std::size_t>(aCount));
        for (quint32 pointIndex = 0; pointIndex < aCount; ++pointIndex) {
            double x = 0.0;
            double y = 0.0;
            stream >> x >> y;
            if (stream.status() != QDataStream::Ok) {
                if (errorMessage)
                    *errorMessage = QStringLiteral("Le contenu du projet Polyptik est invalide.");
                return false;
            }
            correction.pointsInA.push_back({x, y});
        }
        stream >> bCount;
        if (stream.status() != QDataStream::Ok || bCount > MAX_CORRECTION_POINT_COUNT) {
            if (errorMessage)
                *errorMessage = QStringLiteral("Le contenu du projet Polyptik est invalide.");
            return false;
        }
        correction.pointsInB.reserve(static_cast<std::size_t>(bCount));
        for (quint32 pointIndex = 0; pointIndex < bCount; ++pointIndex) {
            double x = 0.0;
            double y = 0.0;
            stream >> x >> y;
            if (stream.status() != QDataStream::Ok) {
                if (errorMessage)
                    *errorMessage = QStringLiteral("Le contenu du projet Polyptik est invalide.");
                return false;
            }
            correction.pointsInB.push_back({x, y});
        }
        choices.manualCorrections.push_back(std::move(correction));
    }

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
        if (loaded.backendScript.is_discarded()) {
            if (errorMessage)
                *errorMessage = QStringLiteral("Le script backend enregistré est invalide.");
            return false;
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
    loaded.gridState.tilePaths = loaded.gridState.tilePaths;
    loaded.gridState.pipelineChoices = FrontendNs::validatedChoices(choices);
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

bool ProjectSerializer::bindToProjectCache(ProjectData &projectData)
{
    const std::string key = projectData.cacheKey.toStdString();
    if (!IONs::isValidCacheKey(key)) {
        projectData.cacheKey =
            QString::fromStdString(IONs::newProjectCacheKey(projectData.projectName.toStdString()));
        projectData.backendScript = nullptr;
        return true;
    }
    if (!projectData.backendScript.is_object())
        return false;
    const auto run = projectData.backendScript.find("run");
    const bool hasCheckpointDirectory = run != projectData.backendScript.end() && run->is_object() &&
                                        run->contains("checkpointDirectory") &&
                                        run->at("checkpointDirectory").is_string();
    if (!hasCheckpointDirectory) {
        projectData.backendScript = nullptr;
        return false;
    }
    const std::string savedCheckpoints = run->at("checkpointDirectory").get<std::string>();
    const std::filesystem::path expectedCheckpoints =
        (IONs::cacheDirectoryForKey(key) / "checkpoints").lexically_normal();
    if (savedCheckpoints.empty() || IONs::pathFromUtf8(savedCheckpoints).lexically_normal() != expectedCheckpoints)
        projectData.backendScript = nullptr;
    return false;
}

bool ProjectSerializer::saveToFile(const QString &path, const QString &projectName,
                                   const QString &cacheKey, const QString &lastExportDirectory, int mode,
                                   const ProjectGrid::State &gridState,
                                   QString *errorMessage,
                                   const nlohmann::json &backendScript)
{
    if (mode < 0 || mode > LAST_PROJECT_MODE) {
        if (errorMessage) *errorMessage = QStringLiteral("La page de travail est invalide.");
        return false;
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
                          mode, gridState, backendScript) || !file.commit()) {
        if (errorMessage)
            *errorMessage = file.errorString();
        return false;
    }
    return true;
}
