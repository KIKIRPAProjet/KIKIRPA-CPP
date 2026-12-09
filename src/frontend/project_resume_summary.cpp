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
#include <map>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

// Valeur de paramètre abrégée pour le message : un paramètre peut être un long JSON (liste de tuiles, par exemple).
QString shortValue(const nlohmann::json &value)
{
    constexpr int MAX_LENGTH = 60;
    QString text = QString::fromStdString(value.dump());
    if (text.size() > MAX_LENGTH) text = text.left(MAX_LENGTH) + QStringLiteral("…");
    return text;
}

// Premières différences entre la configuration du projet et celle du dernier calcul (steps ajoutés ou retirés,
// paramètres modifiés) : sans elles, « la configuration a changé » ne dit pas quoi vérifier.
QStringList describeDifferences(const nlohmann::json &current, const nlohmann::json &saved)
{
    constexpr int MAX_DIFFERENCES = 6;
    using StepMap = std::map<std::string, nlohmann::json>;
    const auto stepsOf = [](const nlohmann::json &pipeline) {
        StepMap steps;
        if (!pipeline.is_object() || !pipeline.contains("steps") || !pipeline.at("steps").is_array()) return steps;
        for (const auto &step : pipeline.at("steps"))
            if (step.is_object() && step.contains("name") && step.at("name").is_string())
                steps[step.at("name").get<std::string>()] = step;
        return steps;
    };
    const auto parametersOf = [](const nlohmann::json &step) {
        StepMap parameters;
        if (!step.contains("parameters") || !step.at("parameters").is_array()) return parameters;
        for (const auto &parameter : step.at("parameters"))
            if (parameter.is_object() && parameter.contains("name") && parameter.at("name").is_string())
                parameters[parameter.at("name").get<std::string>()] = parameter.value("value", nlohmann::json());
        return parameters;
    };

    const StepMap currentSteps = stepsOf(current);
    const StepMap savedSteps = stepsOf(saved);
    QStringList differences;
    for (const auto &[name, step] : currentSteps) {
        const QString label = QString::fromStdString(name);
        const auto savedStep = savedSteps.find(name);
        if (savedStep == savedSteps.end()) {
            differences.append(QStringLiteral("step ajouté : %1").arg(label));
            continue;
        }
        const StepMap currentParameters = parametersOf(step);
        const StepMap savedParameters = parametersOf(savedStep->second);
        for (const auto &[parameter, value] : currentParameters) {
            const auto before = savedParameters.find(parameter);
            if (before == savedParameters.end() || before->second != value)
                differences.append(QStringLiteral("%1.%2 : %3 → %4")
                    .arg(label, QString::fromStdString(parameter),
                         before == savedParameters.end() ? QStringLiteral("absent") : shortValue(before->second),
                         shortValue(value)));
        }
    }
    for (const auto &[name, step] : savedSteps)
        if (currentSteps.find(name) == currentSteps.end())
            differences.append(QStringLiteral("step retiré : %1").arg(QString::fromStdString(name)));

    if (differences.size() > MAX_DIFFERENCES) {
        const auto hidden = differences.size() - MAX_DIFFERENCES;
        differences = differences.mid(0, MAX_DIFFERENCES);
        differences.append(QStringLiteral("… et %1 autre(s)").arg(hidden));
    }
    return differences;
}

// run.json est plus récent que le projet, mais n'est réutilisable que pour la même configuration.
// Le projet enregistre la configuration *actuelle* (corrections manuelles comprises), run.json celle du *dernier
// calcul* : elles diffèrent dès qu'on a modifié les réglages sans relancer avant d'enregistrer. Ce n'est pas une
// erreur : les résultats du dernier calcul existent toujours sur le disque et doivent rester ouvrables. On renvoie
// alors le script de ce calcul (celui qui a produit les résultats) et `configurationChanged` le signale, pour que
// l'appelant interdise la reprise (qui repartirait d'une configuration périmée) et prévienne l'utilisateur.
nlohmann::json latestScript(const ProjectData &project, bool &configurationChanged, QStringList &differences)
{
    configurationChanged = false;
    auto script = project.backendScript;
    const std::string directory = script.value("run", nlohmann::json::object())
                                       .value("checkpointDirectory", std::string());
    QFile file(QDir(QString::fromStdString(directory)).filePath(QStringLiteral("run.json")));
    if (directory.empty() || !file.exists()) return script;
    if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("cannot read run.json");
    auto saved = nlohmann::json::parse(file.readAll().toStdString());
    // Le backend exporte aussi les paramètres par défaut : comparer les configurations normalisées.
    const auto expectedPipeline = PipelineNs::buildPipeline(script).exportConfig();
    const auto savedPipeline = PipelineNs::buildPipeline(saved).exportConfig();
    configurationChanged = savedPipeline.at("pipeline") != expectedPipeline.at("pipeline");
    if (configurationChanged) {
        differences = describeDifferences(expectedPipeline.at("pipeline"), savedPipeline.at("pipeline"));
        script = std::move(saved);
    } else {
        script["run"] = saved.at("run");
    }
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
    if (!projectData.backendScript.is_object()) {
        summary.issues.append(QStringLiteral("Ancien projet : aucun script backend enregistré. Configurez puis lancez le pipeline."));
        return summary;
    }
    for (const QString &path : projectData.gridState.tilePaths)
        if (!QFileInfo(path).isFile())
            summary.issues.append(QStringLiteral("Image absente : %1").arg(path));
    try {
        bool configurationChanged = false;
        QStringList differences;
        summary.backendScript = latestScript(projectData, configurationChanged, differences);
        summary.configurationChanged = configurationChanged;
        const auto pipeline = PipelineNs::buildPipeline(summary.backendScript);
        inspectSteps(pipeline, summary);
        if (configurationChanged)
            summary.issues.append(QStringLiteral(
                "La configuration du projet a changé depuis le dernier calcul (%1) : les résultats ouverts sont "
                "ceux du dernier calcul. Relancez le calcul pour les mettre à jour.")
                .arg(differences.isEmpty() ? QStringLiteral("différence hors paramètres") : differences.join(QStringLiteral(" ; "))));
        summary.canResume = summary.issues.isEmpty() && !summary.isComplete;
    } catch (const std::exception &exception) {
        summary.issues.append(QString::fromUtf8(exception.what()));
    }
    return summary;
}

QString ProjectResumeSummary::text() const
{
    return QStringLiteral("État : %1\nRésultats disponibles : %2/%3\nÀ jour : %4\nÀ recalculer : %5\nNon terminées : %6\n%7")
        .arg(isComplete ? QStringLiteral("Terminé — ouverture sans recalcul") : runStatus)
        .arg(restoredStepCount).arg(totalStepCount)
        .arg(upToDateSteps.join(QStringLiteral(", ")),
             stepsToVerify.join(QStringLiteral(", ")), neverRunSteps.join(QStringLiteral(", ")),
             issues.join(QLatin1Char('\n')));
}
