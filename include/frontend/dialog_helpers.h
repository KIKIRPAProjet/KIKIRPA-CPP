#pragma once

#include "frontendutils.h"

#include <QString>
#include <cstdint>
#include <vector>

class QImage;
class PipelineRunnerClass;
class QWidget;

namespace DialogHelpers
{
void showReferenceComparisonDialog(QWidget *parent, const QString &referencePath,
                                   const QString &tilePath, const QImage &referenceImage,
                                   const QImage &tileImage);
void showComparisonDialog(QWidget *parent, PipelineRunnerClass *pipelineRunner);
bool confirmRunRestart(QWidget *parent, int firstStep,
                       const std::vector<FrontendUtils::PipelineStepInfo> &steps);
enum class PipelineInvalidationScope : std::uint8_t
{
    FullGrid,
    DownstreamChoices
};

// Demande confirmation avant une modification qui invalide des résultats existants du pipeline.
bool confirmPipelineInvalidation(QWidget *parent, PipelineInvalidationScope scope,
                                 const QString &actionDescription);
void showCreditsDialog(QWidget *parent);

enum class PipelineErrorAction : std::uint8_t
{
    Close,
    OpenLog,
    OpenAlignment
};

struct PipelineErrorInfo
{
    int stepNumber = 0;
    QString stepDisplayName;
    QString explanation;
    bool canOpenAlignment = false;
};

// Affiche une alerte d'échec du pipeline et renvoie l'action demandée par l'utilisateur.
PipelineErrorAction showPipelineErrorDialog(QWidget *parent, const PipelineErrorInfo &info);
}
