// src/frontend/project_resume_summary.cpp
#include "project_serializer.h"

#include "core/checkpoint/checkpoint.h"
#include "core/io/unicode_path.h"
#include "core/pipeline/pipeline.h"
#include "core/pipeline/pipeline_builder.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <cstddef>
#include <exception>
#include <stdexcept>
#include <string>

namespace {

// run.json est plus récent que le projet, mais n'est réutilisable que pour la même configuration.
nlohmann::json latestScript(const ProjectData &project, bool &usesResultsConfiguration)
{
    usesResultsConfiguration = project.resultsConfiguration.script.is_object();
    auto script = usesResultsConfiguration ? project.resultsConfiguration.script : project.backendScript;
    const std::string directory = script.value("run", nlohmann::json::object())
                                       .value("checkpointDirectory", std::string());
    QFile file(QDir(QString::fromStdString(directory)).filePath(QStringLiteral("run.json")));
    if (directory.empty() || !file.exists()) return script;
    if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("cannot read run.json");
    const auto saved = nlohmann::json::parse(file.readAll().toStdString());
    // Le backend exporte aussi les paramètres par défaut : comparer les configurations normalisées.
    const auto expectedPipeline = PipelineNs::buildPipeline(script).exportConfig();
    const auto savedPipeline = PipelineNs::buildPipeline(saved).exportConfig();
    if (savedPipeline.at("pipeline") != expectedPipeline.at("pipeline")) {
        // Un recalcul terminé après le dernier enregistrement peut déjà avoir appliqué les choix du projet.
        if (!usesResultsConfiguration || !project.backendScript.is_object() ||
            savedPipeline.at("pipeline") != PipelineNs::buildPipeline(project.backendScript).exportConfig().at("pipeline"))
            throw std::runtime_error("run.json belongs to a different pipeline configuration");
        script = project.backendScript;
        usesResultsConfiguration = false;
    }
    script["run"] = saved.at("run");
    // Le dossier reste celui que bindToProjectCache a validé, quel que soit celui inscrit dans run.json.
    script["run"]["checkpointDirectory"] = directory;
    return script;
}

// Manifestes seulement : appelé sur le thread de l'interface, avant le dialogue. Les sorties sont lues ensuite par
// PipelineWorkerClass::loadSavedResults, dans un thread.
void inspectSteps(const PipelineNs::PipelineClass &pipeline, ProjectResumeSummary &summary)
{
    const auto &state = pipeline.getRunState();
    summary.runStatus = QString::fromStdString(nlohmann::json(state.status).get<std::string>());
    CheckpointNs::CheckpointClass checkpoint(IONs::pathFromUtf8(state.checkpointDirectory));
    bool invalidPrefix = false;
    const auto &steps = pipeline.getSteps();
    for (std::size_t index = 0; index < steps.size(); ++index) {
        const std::string name = steps[index]->getConfigJson().at("name");
        const QString label = QString::fromStdString(name);
        if (index >= state.completedSteps.size() || state.completedSteps[index] != name) {
            summary.neverRunSteps.append(label);
            invalidPrefix = true;
        } else if (!invalidPrefix && checkpoint.valid(index, *steps[index])) {
            summary.upToDateSteps.append(label);
        } else {
            summary.stepsToVerify.append(label);
            invalidPrefix = true;
        }
    }
    summary.restoredStepCount = static_cast<int>(summary.upToDateSteps.size());
    summary.totalStepCount = static_cast<int>(steps.size());
    summary.isComplete = !steps.empty() && summary.restoredStepCount == summary.totalStepCount;
}

}

ProjectResumeSummary ProjectSerializer::summarize(const ProjectData &projectData)
{
    ProjectResumeSummary summary;
    const auto &results = projectData.resultsConfiguration;
    const auto &script = results.script.is_object() ? results.script : projectData.backendScript;
    if (!script.is_object()) {
        summary.issues.append(QStringLiteral("Ancien projet : aucun script backend enregistré. Configurez puis lancez le pipeline."));
        return summary;
    }
    for (const QString &path : projectData.gridState.tilePaths)
        if (!QFileInfo(path).isFile())
            summary.issues.append(QStringLiteral("Image absente : %1").arg(path));
    try {
        summary.backendScript = latestScript(projectData, summary.usesResultsConfiguration);
        const auto pipeline = PipelineNs::buildPipeline(summary.backendScript);
        inspectSteps(pipeline, summary);
        summary.resultsNeedRecalculation = summary.usesResultsConfiguration &&
            !(results.choices == projectData.gridState.pipelineChoices);
        summary.canResume = summary.issues.isEmpty() &&
            (!summary.isComplete || summary.resultsNeedRecalculation);
    } catch (const std::exception &exception) {
        summary.issues.append(QString::fromUtf8(exception.what()));
    }
    return summary;
}

QString ProjectResumeSummary::text() const
{
    return QStringLiteral("État : %1\nRésultats disponibles : %2/%3\nÀ jour : %4\nÀ recalculer : %5\nNon terminées : %6\n%7")
        .arg(resultsNeedRecalculation ? QStringLiteral("Les résultats enregistrés sont à recalculer")
             : isComplete ? QStringLiteral("Terminé : ouverture sans recalcul") : runStatus)
        .arg(restoredStepCount).arg(totalStepCount)
        .arg(upToDateSteps.join(QStringLiteral(", ")),
             stepsToVerify.join(QStringLiteral(", ")), neverRunSteps.join(QStringLiteral(", ")),
             issues.join(QLatin1Char('\n')));
}
