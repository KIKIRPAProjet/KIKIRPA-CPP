// include/frontend/project_serializer.h
#pragma once

#include "projectgrid.h"

#include <QString>
#include <QStringList>
#include <nlohmann/json.hpp>

struct ProjectData
{
    QString projectName;
    // Nom du dossier de cache du projet sous <travail>/.cache (IONs::newProjectCacheKey) : tiré à la création, il ne
    // change plus, même si le projet est renommé ou déplacé. Vide pour un projet d'avant le dossier de travail.
    QString cacheKey;
    // Dernier dossier où le projet a été exporté, reproposé à l'export suivant. Aucun effet sur le calcul.
    QString lastExportDirectory;
    ProjectGrid::State gridState;
    int mode = 0;
    nlohmann::json backendScript;
};

// État consultable avant de lancer un calcul ; les checkpoints sont contrôlés sans les modifier.
struct ProjectResumeSummary
{
    QStringList upToDateSteps;
    QStringList stepsToVerify;
    QStringList neverRunSteps;
    QStringList issues;
    QString runStatus;
    bool canResume = false;
    QString text() const;
};

class ProjectSerializer
{
public:
    static bool loadFromFile(const QString &path, ProjectData *projectData,
                             QString *errorMessage = nullptr);
    static ProjectResumeSummary summarize(const ProjectData &projectData);
    static bool saveToFile(const QString &path, const QString &projectName,
                           const QString &cacheKey, const QString &lastExportDirectory, int mode,
                           const ProjectGrid::State &gridState,
                           QString *errorMessage = nullptr,
                           const nlohmann::json &backendScript = nullptr);
};
