// include/frontend/project_serializer.h
#pragma once

#include "projectgrid.h"

#include <QString>
#include <QStringList>
#include <nlohmann/json.hpp>

struct ProjectResultsConfiguration
{
    nlohmann::json script;
    FrontendNs::PipelineChoices choices;
};

struct ProjectData
{
    QString projectName;
    // Nom du dossier de cache du projet sous <travail>/.cache (IONs::newProjectCacheKey) : tiré à la création, il ne
    // change plus, même si le projet est renommé ou déplacé. Vide pour un projet d'avant le dossier de travail.
    QString cacheKey;
    // Dernier dossier où le projet a été exporté, reproposé à l'export suivant. Aucun effet sur le calcul.
    QString lastExportDirectory;
    QString assemblyReportJson;
    ProjectGrid::State gridState;
    int mode = 0;
    nlohmann::json backendScript;
    ProjectResultsConfiguration resultsConfiguration;
};

// État consultable avant de lancer un calcul ; les checkpoints sont contrôlés sans les modifier.
struct ProjectResumeSummary
{
    QStringList upToDateSteps;
    QStringList stepsToVerify;
    QStringList neverRunSteps;
    QStringList issues;
    QString runStatus;
    nlohmann::json backendScript; // configuration accompagnée de l'état le plus récent de run.json
    int restoredStepCount = 0;
    int totalStepCount = 0;
    bool isComplete = false;
    bool canResume = false;
    bool resultsNeedRecalculation = false;
    bool usesResultsConfiguration = false;
    QString text() const;
};

class ProjectSerializer
{
public:
    static bool loadFromFile(const QString &path, ProjectData *projectData,
                             QString *errorMessage = nullptr);
    static ProjectResumeSummary summarize(const ProjectData &projectData);
    // Lie un projet ouvert à son cache sous le dossier de travail, avant toute reprise :
    // - clé absente (projet d'avant le dossier de travail) ou invalide (« .. », chemin, nom réservé : un .projetpolyptik
    //   modifié ne doit jamais faire viser un autre dossier) : une clé neuve est tirée, et le script enregistré est
    //   retiré — il désigne d'autres dossiers, la reprise est donc impossible ;
    // - clé valide mais script dont les checkpoints ne sont pas dans <cache du projet>/checkpoints (projet copié
    //   depuis une autre machine, ou modifié à la main) : le script est retiré, la clé est gardée.
    // Rend true si la clé a été tirée à nouveau : le projet doit alors être enregistré.
    static bool bindToProjectCache(ProjectData &projectData);
    // Clé de cache enregistrée dans le fichier `path`, sans charger le projet. Vide si le fichier est illisible, si
    // la clé manque (projet d'avant le dossier de travail) ou si elle n'est pas valide (IONs::isValidCacheKey) : une
    // clé rendue ici ne désigne jamais qu'un sous-dossier direct de <travail>/.cache.
    static QString readCacheKey(const QString &path);
    static bool saveToFile(const QString &path, const QString &projectName,
                           const QString &cacheKey, const QString &lastExportDirectory, int mode,
                           const ProjectGrid::State &gridState,
                           QString *errorMessage = nullptr,
                           const nlohmann::json &backendScript = nullptr,
                           const ProjectResultsConfiguration &resultsConfiguration = {},
                           const QString &assemblyReportJson = {});
};
