// include/frontend/pipeline_option_combos.h
#pragma once

#include "project_setup_model.h"

#include <QString>

class QComboBox;
class QDoubleSpinBox;
class QWidget;

// Menus des méthodes de la chaîne, partagés par l'onglet Chaîne et la fenêtre « Relancer à partir de… » : mêmes
// entrées, mêmes méthodes indisponibles. La donnée de chaque entrée est le nom du step du registre (ou du paramètre
// method d'intensity-correction) envoyé au backend.
namespace PipelineOptionCombos
{
// Intitulé de l'étape réglée par l'option (« Appariement », « Couture »…).
QString title(FrontendNs::PipelineOption option);

// Menu rempli des méthodes de l'option, LightGlue grisé si son modèle manque.
QComboBox *create(FrontendNs::PipelineOption option, QWidget *parent);

// Affiche dans le menu la méthode de ces choix, sans émettre de signal.
void select(QComboBox *combo, FrontendNs::PipelineOption option, const FrontendNs::PipelineChoices &choices);

// Reporte dans choices la méthode affichée par le menu.
void apply(const QComboBox *combo, FrontendNs::PipelineOption option, FrontendNs::PipelineChoices &choices);

// Champ du seuil de confiance LightGlue, dans [0, 1].
QDoubleSpinBox *createLightGlueConfidenceSpin(QWidget *parent);

// Modèle LightGlue présent à côté de l'exécutable (FrontendUtils::lightGlueModelPath).
bool isLightGlueAvailable();
}
