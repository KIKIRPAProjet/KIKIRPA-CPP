#pragma once

#include "frontendutils.h"
#include "project_setup_model.h"

#include <QString>
#include <cstdint>
#include <optional>
#include <vector>

class QImage;
class QWidget;

namespace DialogHelpers
{
void showReferenceComparisonDialog(QWidget *parent, const QString &referencePath,
                                   const QString &tilePath, const QImage &referenceImage,
                                   const QImage &tileImage);
// Confirme une relance à partir de firstStep (1-indexé) et laisse changer les options des étapes recalculées, étape de
// départ comprise. Renvoie les choix à appliquer (ceux des étapes réutilisées inchangés), ou rien si l'opérateur annule.
std::optional<FrontendNs::PipelineChoices> confirmRunRestart(QWidget *parent, int firstStep,
                                                             const FrontendNs::PipelineChoices &currentChoices);
// Demande confirmation avant une modification de la grille, qui efface les résultats existants du pipeline.
bool confirmPipelineInvalidation(QWidget *parent, const QString &actionDescription);
void showCreditsDialog(QWidget *parent);
void showUserGuideDialog(QWidget *parent);

enum class PipelineErrorAction : std::uint8_t
{
    Close,
    OpenLog,
    OpenAlignment,
    ContinueWithNominalOverlap
};

struct PipelineErrorInfo
{
    int stepNumber = 0;
    QString stepDisplayName;
    QString explanation;
    bool canOpenAlignment = false;
    bool canContinueWithNominalOverlap = false;
    QString continueWarning;
};

// Affiche une alerte d'échec du pipeline et renvoie l'action demandée par l'utilisateur.
PipelineErrorAction showPipelineErrorDialog(QWidget *parent, const PipelineErrorInfo &info);
}