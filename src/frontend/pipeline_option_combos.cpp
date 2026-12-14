// src/frontend/pipeline_option_combos.cpp
#include "pipeline_option_combos.h"

#include "frontendutils.h"

#include "core/io/unicode_path.h"

#include <algorithm>
#include <filesystem>
#include <QAbstractItemView>
#include <QBrush>
#include <QColor>
#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QVariant>

namespace
{
using FrontendNs::PipelineOption;

QString translate(const char *text)
{
    return QCoreApplication::translate("PipelineOptionCombos", text);
}

// Nom affiché d'une entrée sans la mention « indisponible », pour pouvoir la remettre ou l'enlever.
constexpr int BASE_TEXT_ROLE = Qt::UserRole + 1;

void addMethod(QComboBox *combo, const QString &text, const QString &data)
{
    combo->addItem(text, data);
    combo->setItemData(combo->count() - 1, text, BASE_TEXT_ROLE);
}

// Rend une entrée choisissable ou non. Indisponible, elle est grisée, marquée et ne peut pas être sélectionnée ;
// la raison est dans l'infobulle.
void setMethodAvailable(QComboBox *combo, int row, bool available, const QString &reason)
{
    auto *model = qobject_cast<QStandardItemModel *>(combo->model());
    if (!model || row < 0 || row >= model->rowCount())
        return;
    QStandardItem *item = model->item(row);
    const QString baseText = item->data(BASE_TEXT_ROLE).toString();
    item->setEnabled(available);
    item->setText(available ? baseText : baseText + translate("  (indisponible)"));
    if (available)
        item->setData(QVariant(), Qt::ForegroundRole);   // couleur du thème
    else
        item->setForeground(QBrush(QColor(QStringLiteral("#6f6f6f"))));
    item->setToolTip(available ? QString() : reason);
}

void fill(QComboBox *combo, PipelineOption option)
{
    switch (option) {
    case PipelineOption::Overlap:
        addMethod(combo, translate("Réglage de la grille"), QString());
        addMethod(combo, translate("Mesuré"), QStringLiteral("overlap-estimation"));
        break;
    case PipelineOption::Matching: {
        addMethod(combo, translate("Corrélation de phase"), QStringLiteral("phase-correlation"));
        addMethod(combo, QStringLiteral("SIFT"), QStringLiteral("sift"));
        addMethod(combo, QStringLiteral("LightGlue"), QStringLiteral("lightglue"));
        // Sans modèle, LightGlue échouerait au moment du calcul : mieux vaut ne pas le proposer.
        const std::filesystem::path modelPath = FrontendUtils::lightGlueModelPath();
        setMethodAvailable(combo, combo->findData(QStringLiteral("lightglue")),
                           PipelineOptionCombos::isLightGlueAvailable(),
                           translate("Modèle introuvable : %1. Il est téléchargé dans le dossier de build quand les "
                                     "tests sont activés.").arg(QString::fromStdString(IONs::pathToUtf8(modelPath))));
        break;
    }
    case PipelineOption::Intensity:
        addMethod(combo, translate("Gains et éclairage"), QStringLiteral("gain-and-field"));
        addMethod(combo, translate("Gains seuls"), QStringLiteral("gain"));
        break;
    case PipelineOption::Seam:
        addMethod(combo, translate("Coupe de graphe"), QStringLiteral("graphcut"));
        addMethod(combo, translate("Programmation dynamique"), QStringLiteral("dynamic-programming-dijkstra"));
        break;
    case PipelineOption::Verification:
        addMethod(combo, translate("Aucune"), QString());
        addMethod(combo, translate("Contrôle qualité"), QStringLiteral("final-verification"));
        combo->setItemData(combo->count() - 1,
                           translate("Couverture, positionnement, coutures et saturation de l'image finale."),
                           Qt::ToolTipRole);
        addMethod(combo, translate("Image de référence"), QStringLiteral("final-verification-reference"));
        setMethodAvailable(combo, combo->count() - 1, false,
                           translate("Demande une image de référence, pas encore réglable ici."));
        break;
    }
}

std::string currentValue(PipelineOption option, const FrontendNs::PipelineChoices &choices)
{
    switch (option) {
    case PipelineOption::Overlap:      return choices.estimateOverlap ? "overlap-estimation" : "";
    case PipelineOption::Matching:     return choices.matchingStep;
    case PipelineOption::Intensity:    return choices.intensityMethod;
    case PipelineOption::Seam:         return choices.seamStep;
    case PipelineOption::Verification: return choices.verificationStep;
    }
    return {};
}
}

namespace PipelineOptionCombos
{
QString title(PipelineOption option)
{
    switch (option) {
    case PipelineOption::Overlap:      return translate("Recouvrement");
    case PipelineOption::Matching:     return translate("Appariement");
    case PipelineOption::Intensity:    return translate("Égalisation");
    case PipelineOption::Seam:         return translate("Couture");
    case PipelineOption::Verification: return translate("Vérification");
    }
    return {};
}

QComboBox *create(PipelineOption option, QWidget *parent)
{
    auto *combo = new QComboBox(parent);
    // Largeur imposée par le panneau, pas par l'entrée la plus longue du menu.
    combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    combo->setMinimumContentsLength(6);
    fill(combo, option);
    // Le menu ouvert montre les entrées en entier, même si le menu fermé est étroit.
    int widest = 0;
    for (int row = 0; row < combo->count(); ++row)
        widest = std::max(widest, combo->fontMetrics().horizontalAdvance(combo->itemText(row)));
    combo->view()->parentWidget()->setMinimumWidth(widest + 40);   // conteneur du menu ouvert
    return combo;
}

void select(QComboBox *combo, PipelineOption option, const FrontendNs::PipelineChoices &choices)
{
    const QSignalBlocker blocker(combo);
    const int index = combo->findData(QString::fromStdString(currentValue(option, choices)));
    if (index >= 0)
        combo->setCurrentIndex(index);
}

void apply(const QComboBox *combo, PipelineOption option, FrontendNs::PipelineChoices &choices)
{
    const std::string value = combo->currentData().toString().toStdString();
    switch (option) {
    case PipelineOption::Overlap:      choices.estimateOverlap = value == "overlap-estimation"; break;
    case PipelineOption::Matching:     choices.matchingStep = value; break;
    case PipelineOption::Intensity:    choices.intensityMethod = value; break;
    case PipelineOption::Seam:         choices.seamStep = value; break;
    case PipelineOption::Verification: choices.verificationStep = value; break;
    }
}

QDoubleSpinBox *createLightGlueConfidenceSpin(QWidget *parent)
{
    auto *spin = new QDoubleSpinBox(parent);
    spin->setRange(0.0, 1.0);
    spin->setDecimals(2);
    spin->setSingleStep(0.05);
    spin->setToolTip(translate("Les correspondances LightGlue moins sûres que ce seuil sont écartées."));
    return spin;
}

bool isLightGlueAvailable()
{
    return std::filesystem::is_regular_file(FrontendUtils::lightGlueModelPath());
}
}
