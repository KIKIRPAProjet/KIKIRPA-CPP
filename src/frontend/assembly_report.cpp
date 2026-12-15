// src/frontend/assembly_report.cpp
#include "assembly_report.h"
#include "core/io/unicode_path.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QMap>
#include <QStringList>

#include <QtCore/qcontainerfwd.h>
#include <QtCore/qglobal.h>
#include <tiff.h>
#include <tiffio.h>

#include <QtCore/qnamespace.h>
#include <QtCore/qstringlist.h>
#include <QtCore/qstringliteral.h>
#include <cmath>
#include <cstddef>
#include <utility>

#include <cstdint>
#include <memory>

namespace {
constexpr int VALUE_PRECISION = 15;
constexpr int ROTATION_PRECISION = 6;
constexpr int GAIN_PRECISION = 4;

QString escaped(const QString &text) { return text.toHtmlEscaped(); }

QString number(const QJsonValue &value, int decimals = 2) {
    if (!value.isDouble() || !std::isfinite(value.toDouble()))
        return QStringLiteral("Non disponible");

    return QString::number(value.toDouble(), 'f', decimals);
}

QString tableRow(const QStringList &values) {
    QString html = QStringLiteral("<tr>");
    for (const QString &value : values)
        html += QStringLiteral("<td>") + escaped(value) + QStringLiteral("</td>");
    return html + QStringLiteral("</tr>");
}

QString jsonDetails(const QJsonObject &object) {
    return escaped(QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Indented)));
}

constexpr std::pair<const char *, const char *> STEP_LABELS[] = {
    {"import", "Importation des tuiles"},
    {"overlap-estimation", "Estimation du recouvrement"},
    {"phase-correlation", "Appariement par corrélation de phase"},
    {"sift", "Appariement SIFT"},
    {"lightglue", "Appariement LightGlue"},
    {"vote-2d", "Rejet des correspondances"},
    {"manual-matches", "Corrections manuelles"},
    {"absolute-pos", "Positionnement global"},
    {"intensity-correction", "Correction de luminosité"},
    {"graphcut", "Coutures GraphCut"},
    {"dynamic-programming-dijkstra", "Coutures par programmation dynamique"},
    {"fusion", "Fusion des tuiles"},
    {"export", "Export du pipeline"}};

template <std::size_t Size>
QString translated(const std::pair<const char *, const char *> (&labels)[Size], const QString &key,
                   const char *fallback) {
    for (const auto &entry : labels)
        if (key == QString::fromUtf8(entry.first))
            return QString::fromUtf8(entry.second);
    return QString::fromUtf8(fallback);
}

QString stepLabel(const QString &name) {
    const auto label = translated(STEP_LABELS, name, "");
    return label.isEmpty() ? name : label;
}

QString readableDate(const QString &isoDate) {
    QDateTime date = QDateTime::fromString(isoDate, Qt::ISODateWithMs);
    if (!date.isValid())
        date = QDateTime::fromString(isoDate, Qt::ISODate);

    if (!date.isValid())
        return QStringLiteral("Non disponible");

    const QDateTime localDate = date.toLocalTime();
    return localDate.toString(QStringLiteral("dd/MM/yyyy à HH:mm:ss '(UTC'ttt')'"));
}

QString intensityMethodLabel(const QString &method) {
    if (method == QStringLiteral("gain"))
        return QStringLiteral("Gains de luminosité");
    if (method == QStringLiteral("gain-and-field"))
        return QStringLiteral("Gains et correction d’éclairage");
    return method.isEmpty() ? QStringLiteral("Méthode non disponible") : method;
}

constexpr std::pair<const char *, const char *> STEP_DESCRIPTIONS[] = {
    {"import", "Préparation des tuiles et de leur représentation "
               "pyramidale pour le traitement."},
    {"overlap-estimation", "Mesure des zones communes entre les tuiles voisines "
                           "afin de guider leur appariement."},
    {"phase-correlation", "Recherche du déplacement entre tuiles voisines "
                          "par corrélation de leurs images."},
    {"sift", "Recherche et mise en correspondance de points "
             "caractéristiques entre les tuiles."},
    {"lightglue", "Mise en correspondance des caractéristiques des "
                  "tuiles à l’aide du modèle LightGlue."},
    {"vote-2d", "Filtrage des correspondances pour écarter celles "
                "qui ne concordent pas avec le déplacement retenu."},
    {"manual-matches", "Application des corrections manuelles enregistrées "
                       "pour les paires concernées."},
    {"absolute-pos", "Calcul des positions globales des tuiles à partir "
                     "des liaisons entre voisines."},
    {"intensity-correction", "Estimation des corrections de luminosité à appliquer "
                             "aux pixels lors de la fusion."},
    {"graphcut", "Détermination des coutures par GraphCut et des zones "
                 "de contribution des tuiles."},
    {"dynamic-programming-dijkstra", "Recherche des chemins de couture par programmation "
                                     "dynamique et détermination des zones de contribution."},
    {"fusion", "Composition de la mosaïque à partir des tuiles "
               "positionnées, de leurs territoires et des corrections "
               "d’intensité disponibles."},
    {"export", "Production du fichier de sortie du pipeline. "
               "Le recadrage demandé ensuite dans l’interface "
               "est décrit séparément."}};

QString stepExplanation(const QString &name) {

    return translated(STEP_DESCRIPTIONS, name,
                      "Voir les paramètres et le compte rendu "
                      "enregistrés pour cette étape.");
}

QString manualCorrectionsHtml(const QJsonObject &result) {
    const auto value = result.value(QStringLiteral("correctedPairs"));
    if (!value.isArray())
        return {};
    const auto pairs = value.toArray();
    QString html = QStringLiteral("<p>Paires corrigées manuellement : %1.</p>").arg(pairs.size());
    if (pairs.isEmpty())
        return html;
    html +=
        QStringLiteral("<table><thead><tr><th>Tuile A</th><th>Tuile B</th><th>Intervention</th></tr></thead><tbody>");
    for (const auto &entry : pairs) {
        const auto pair = entry.toObject();
        const auto added = pair.value(QStringLiteral("added"));
        QString action = QStringLiteral("Non disponible");
        if (added.isBool())
            action =
                added.toBool() ? QStringLiteral("Ajout d’une liaison") : QStringLiteral("Modification d’une liaison");
        html += tableRow(
            {number(pair.value(QStringLiteral("idA")), 0), number(pair.value(QStringLiteral("idB")), 0), action});
    }
    return html + QStringLiteral("</tbody></table>");
}

QString countersHtml(const QJsonObject &result) {
    QString html;
    const QMap<QString, QString> counters = {{QStringLiteral("tiles"), QStringLiteral("Tuiles")},
                                             {QStringLiteral("tileCount"), QStringLiteral("Tuiles")},
                                             {QStringLiteral("pairs"), QStringLiteral("Paires")},
                                             {QStringLiteral("pairCount"), QStringLiteral("Paires")},
                                             {QStringLiteral("positions"), QStringLiteral("Positions calculées")},
                                             {QStringLiteral("kept"), QStringLiteral("Éléments conservés")},
                                             {QStringLiteral("removed"), QStringLiteral("Éléments rejetés")},
                                             {QStringLiteral("blockCount"), QStringLiteral("Blocs de mosaïque")}};

    QStringList measures;
    for (auto it = counters.cbegin(); it != counters.cend(); ++it) {
        const QJsonValue value = result.value(it.key());
        if (value.isDouble())
            measures.append(it.value() + QStringLiteral(" : ") + number(value, 0));
    }

    if (!measures.isEmpty()) {
        html += QStringLiteral("<p>") + escaped(measures.join(QStringLiteral(" · "))) + QStringLiteral("</p>");
    }

    return html;
}

QString stepSummaryHtml(const QString &name, const QJsonObject &result) {
    QString html = QStringLiteral("<p>") + escaped(stepExplanation(name)) + QStringLiteral("</p>");

    if (name == QStringLiteral("intensity-correction")) {
        html += QStringLiteral("<p><strong>Méthode :</strong> ") +
                escaped(intensityMethodLabel(result.value(QStringLiteral("method")).toString())) +
                QStringLiteral("</p>");
    }

    html += countersHtml(result);

    html += manualCorrectionsHtml(result);

    const QJsonValue isolated = result.value(QStringLiteral("isolatedTiles"));
    if (isolated.isArray() && !isolated.toArray().isEmpty()) {
        html += QStringLiteral("<p class=\"notice\">%1 tuile(s) isolée(s) : "
                               "leur luminosité n’a pas pu être égalisée.</p>")
                    .arg(isolated.toArray().size());
    }

    return html;
}

QString parameterValueText(const QJsonValue &value) {
    if (value.isUndefined() || value.isNull())
        return QStringLiteral("Non disponible");

    if (value.isBool())
        return value.toBool() ? QStringLiteral("Oui") : QStringLiteral("Non");

    if (value.isDouble())
        return QString::number(value.toDouble(), 'g', VALUE_PRECISION);

    if (value.isString())
        return value.toString().isEmpty() ? QStringLiteral("(vide)") : value.toString();

    QStringList parts;

    if (value.isArray()) {
        for (const auto &item : value.toArray())
            parts.append(parameterValueText(item));

        return parts.isEmpty() ? QStringLiteral("Liste vide") : parts.join(QStringLiteral(" ; "));
    }

    const QJsonObject object = value.toObject();
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
        parts.append(it.key() + QStringLiteral(" : ") + parameterValueText(it.value()));
    }

    return parts.isEmpty() ? QStringLiteral("Aucune donnée") : parts.join(QStringLiteral(" ; "));
}

constexpr std::pair<const char *, const char *> PARAMETER_LABELS[] = {
    {"overlap", "Recouvrement horizontal initial"},
    {"verticalOverlap", "Recouvrement vertical initial"},
    {"overlapCalibration", "Mesure du recouvrement"},
    {"allowMissingOverlaps", "Poursuivre sans recouvrement estimé"},
    {"smoothingSigma", "Lissage (sigma)"},
    {"minimumPeakRatio", "Rapport minimal entre les pics"},
    {"railMargin", "Marge de recherche"},
    {"minimumValidFraction", "Fraction valide minimale"},
    {"niveau", "Niveau de pyramide"},
    {"lissage", "Lissage global"},
    {"seuilRapport", "Seuil du rapport entre les pics"},
    {"lissageLocal", "Lissage local"},
    {"ecartMax", "Écart maximal"},
    {"espacementMin", "Espacement minimal"},
    {"marge", "Marge"},
    {"fractionValideMin", "Fraction valide minimale"},
    {"nbPoints", "Nombre de points"},
    {"fenetre", "Taille de fenêtre"},
    {"facteurDft", "Facteur DFT"},
    {"nccMin", "Corrélation NCC minimale"},
    {"dispersionMax", "Dispersion maximale"},
    {"autosimMax", "Autosimilarité maximale"},
    {"referenceTileId", "Identifiant de la tuile de référence"},
    {"method", "Méthode"},
    {"blurSigma", "Lissage (sigma)"},
    {"borderMargin", "Marge aux bords"},
    {"lowThreshold", "Seuil inférieur"},
    {"highThreshold", "Seuil supérieur"},
    {"iterationCount", "Nombre d’itérations"},
    {"huberThreshold", "Seuil de Huber"},
    {"gaugeWeight", "Poids de la contrainte de référence"},
    {"scale", "Échelle de calcul"},
    {"path", "Dossier source"},
    {"format", "Motif des noms de fichiers"},
    {"columns", "Nombre de colonnes configuré"},
    {"cacheMaxAgeDays", "Durée du cache (jours)"},
    {"cacheDirectory", "Dossier du cache"},
    {"outputDirectory", "Dossier de sortie du calcul"},
    {"filename", "Nom de base de la sortie du calcul"},
    {"tiles", "Tuiles"},
    {"removeMosaicCache", "Suppression du cache de la mosaïque"},
    {"seuil", "Seuil de tolérance (px)"},
    {"case", "Taille de cellule (px)"}};

QString parameterLabel(const QString &stepName, const QString &name) {
    if (stepName == QStringLiteral("export") && name == QStringLiteral("format"))
        return QStringLiteral("Format de sortie");
    const auto label = translated(PARAMETER_LABELS, name, "");
    return label.isEmpty() ? name : label;
}

QString importParameterText(const QString &key, const QJsonValue &value, bool listed) {
    if (key == QStringLiteral("columns") && listed)
        return QStringLiteral("Non utilisé : disposition définie par la liste des tuiles (valeur : %1).")
            .arg(parameterValueText(value));
    if (key != QStringLiteral("tiles"))
        return parameterValueText(value);
    if (!value.isArray())
        return QStringLiteral("Non disponible");
    if (value.toArray().isEmpty())
        return QStringLiteral("Liste explicite non fournie : import depuis le dossier et les noms de fichiers.");
    return QStringLiteral("%1 tuiles — fichiers et disposition détaillés dans le tableau des transformations.")
        .arg(value.toArray().size());
}

bool disabledControl(const QString &key, const QJsonValue &value) {
    if (!value.isDouble())
        return false;
    return ((key == QStringLiteral("dispersionMax") || key == QStringLiteral("nccMin")) && value.toDouble() <= 0.0) ||
           (key == QStringLiteral("autosimMax") && value.toDouble() >= 1.0);
}

QString vote2DParameterText(const QString &key, const QJsonValue &value) {
    if ((key == QStringLiteral("seuil") || key == QStringLiteral("case")) && value.isDouble() &&
        value.toDouble() == 0.0) {
        return QStringLiteral("Automatique (adapté à la taille des tuiles)");
    }
    return parameterValueText(value);
}

QString parameterText(const QString &name, const QJsonObject &parameter, bool listed) {
    const QString key = parameter.value(QStringLiteral("name")).toString();
    const auto value = parameter.value(QStringLiteral("value"));
    if (name == QStringLiteral("import"))
        return importParameterText(key, value, listed);
    if (name == QStringLiteral("vote-2d"))
        return vote2DParameterText(key, value);
    if (name == QStringLiteral("phase-correlation") && disabledControl(key, value))
        return QStringLiteral("Contrôle désactivé (valeur : %1)").arg(parameterValueText(value));
    if (name == QStringLiteral("absolute-pos") && key == QStringLiteral("referenceTileId") && value.isDouble() &&
        value.toDouble() == -1.0)
        return QStringLiteral("Sélection automatique");
    if (name == QStringLiteral("export") && key == QStringLiteral("filename") && value.isString() &&
        value.toString().isEmpty())
        return QStringLiteral(
            "mosaic.tif par défaut, éventuellement numéroté ; l’export utilisateur est indiqué en tête du rapport.");
    if (name == QStringLiteral("intensity-correction") && key == QStringLiteral("method") && value.isString())
        return intensityMethodLabel(value.toString());
    if ((key == QStringLiteral("overlap") || key == QStringLiteral("verticalOverlap")) && value.isDouble())
        return QString::number(value.toDouble() * 100.0, 'g', VALUE_PRECISION) + QStringLiteral(" %");
    return parameterValueText(value);
}

bool isTechnicalParameter(const QString &step, const QString &key) {
    return key == QStringLiteral("cacheDirectory") || key == QStringLiteral("cacheMaxAgeDays") ||
           key == QStringLiteral("removeMosaicCache") ||
           (step == QStringLiteral("export") &&
            (key == QStringLiteral("filename") || key == QStringLiteral("outputDirectory")));
}

bool hasListedTiles(const QJsonArray &parameters) {
    for (const auto &entry : parameters) {
        const auto parameter = entry.toObject();
        if (parameter.value(QStringLiteral("name")).toString() == QStringLiteral("tiles"))
            return !parameter.value(QStringLiteral("value")).toArray().isEmpty();
    }
    return false;
}

QString parameterRows(const QJsonObject &configuration, bool technical) {
    const QString name = configuration.value(QStringLiteral("name")).toString();
    const auto parameters = configuration.value(QStringLiteral("parameters")).toArray();
    const bool listed = hasListedTiles(parameters);
    QString rows;
    for (const auto &entry : parameters) {
        const auto parameter = entry.toObject();
        const QString key = parameter.value(QStringLiteral("name")).toString();
        if (isTechnicalParameter(name, key) == technical)
            rows += tableRow({parameterLabel(name, key), parameterText(name, parameter, listed)});
    }
    return rows;
}

QString parametersHtml(const QJsonArray &steps, bool technical = false) {
    QString html;
    if (!technical)
        html = QStringLiteral("<h2>Paramètres de l’assemblage</h2><p>Algorithmes "
                              "et valeurs enregistrés lors du calcul, "
                              "y compris les étapes reprises. Les paramètres sans "
                              "traduction gardent leur nom technique.</p>");
    for (const auto &entry : steps) {
        const auto configuration = entry.toObject().value(QStringLiteral("configuration")).toObject();
        const QString rows = parameterRows(configuration, technical);
        if (technical && rows.isEmpty())
            continue;
        html += QStringLiteral("<h3>") + escaped(stepLabel(configuration.value(QStringLiteral("name")).toString())) +
                QStringLiteral("</h3>");
        if (rows.isEmpty()) {
            html += QStringLiteral("<p>Aucun paramètre de traitement supplémentaire enregistré.</p>");
            continue;
        }
        html += QStringLiteral("<table><thead><tr><th>Paramètre</th><th>Valeur "
                               "utilisée</th></tr></thead><tbody>") +
                rows + QStringLiteral("</tbody></table>");
    }
    return html;
}

bool manuallyCorrected(const QJsonObject &report, const QJsonObject &pair) {
    for (const auto &value : report.value(QStringLiteral("steps")).toArray()) {
        const auto step = value.toObject();
        if (step.value(QStringLiteral("configuration")).toObject().value(QStringLiteral("name")).toString() !=
            QStringLiteral("manual-matches"))
            continue;
        const auto result = value.toObject().value(QStringLiteral("result")).toObject();
        for (const auto &entry : result.value(QStringLiteral("correctedPairs")).toArray()) {
            const auto corrected = entry.toObject();
            const auto a = pair.value(QStringLiteral("idA"));
            const auto b = pair.value(QStringLiteral("idB"));
            if ((a == corrected.value(QStringLiteral("idA")) && b == corrected.value(QStringLiteral("idB"))) ||
                (b == corrected.value(QStringLiteral("idA")) && a == corrected.value(QStringLiteral("idB"))))
                return true;
        }
    }
    return false;
}

QString qualityRowHtml(const QJsonObject &report, const QJsonObject &pair) {

    QString state = pair.value(QStringLiteral("etat")).toString();

    if (state.isEmpty())
        state = QStringLiteral("Non disponible");
    else if (state == QStringLiteral("fiable"))
        state = QStringLiteral("Fiable");
    else if (state == QStringLiteral("rejete"))
        state = QStringLiteral("Rejetée");
    else if (state == QStringLiteral("non_verifie"))
        state = QStringLiteral("Non vérifiée");
    else if (state == QStringLiteral("ambigu"))
        state = QStringLiteral("Ambiguë");
    else if (state == QStringLiteral("douteux"))
        state = QStringLiteral("Douteuse");

    return tableRow({number(pair.value(QStringLiteral("idA")), 0), number(pair.value(QStringLiteral("idB")), 0), state,
                     number(pair.value(QStringLiteral("ncc")), 3), number(pair.value(QStringLiteral("dispersion")), 3),
                     manuallyCorrected(report, pair) ? QStringLiteral("Corrigée manuellement ensuite ; "
                                                                      "scores ci-contre non réévalués")
                                                     : QStringLiteral("Aucune correction manuelle "
                                                                      "enregistrée pour cette paire")});
}

QString qualityLegendHtml() {
    return QStringLiteral("</tbody></table></div>"
                          "<p>La NCC médiane mesure la ressemblance des zones "
                          "appariées : une valeur proche de 1 indique une forte "
                          "ressemblance. La dispersion mesure l’écart médian entre "
                          "les déplacements des points et la translation retenue, "
                          "en pixels à pleine résolution. Elle ne représente pas "
                          "une mesure de l’erreur globale de la mosaïque. Les scores décrivent "
                          "l’étape automatique avant filtrage et corrections manuelles.</p>");
}

QString qualityStepHtml(const QJsonObject &report, const QJsonValue &stepValue) {
    const auto step = stepValue.toObject();

    const QJsonObject configuration = step.value(QStringLiteral("configuration")).toObject();
    const QJsonObject result = step.value(QStringLiteral("result")).toObject();
    const QJsonArray confidence = result.value(QStringLiteral("confidence")).toArray();

    if (confidence.isEmpty())
        return {};

    QString html;
    int reliable = 0;
    for (const auto &entry : confidence) {
        if (entry.toObject().value(QStringLiteral("etat")).toString() == QStringLiteral("fiable")) {
            ++reliable;
        }
    }

    html += QStringLiteral("<h3>") + escaped(stepLabel(configuration.value(QStringLiteral("name")).toString())) +
            QStringLiteral("</h3>");

    html += QStringLiteral("<p>%1 paires évaluées lors de l’appariement automatique "
                           "initial, dont %2 classées fiables "
                           "par l’algorithme. Cette appréciation automatique ne remplace "
                           "pas la vérification visuelle de la mosaïque.</p>")
                .arg(confidence.size())
                .arg(reliable);

    html += QStringLiteral("<div class=\"table-scroll\"><table><thead><tr>"
                           "<th>Tuile A</th><th>Tuile B</th><th>État automatique</th>"
                           "<th>NCC médiane initiale</th><th>Dispersion initiale "
                           "(px)</th><th>Correction ultérieure</th>"
                           "</tr></thead><tbody>");

    for (const auto &entry : confidence)
        html += qualityRowHtml(report, entry.toObject());

    html += qualityLegendHtml();
    return html;
}

QString qualityHtml(const QJsonObject &report) {
    QString html = QStringLiteral("<h2>Synthèse du calcul</h2>");

    html += QStringLiteral("<p>%1 tuiles enregistrées dans cet assemblage.</p>")
                .arg(report.value(QStringLiteral("tiles")).toArray().size());

    bool hasConfidence = false;

    for (const auto &value : report.value(QStringLiteral("steps")).toArray()) {
        const QString details = qualityStepHtml(report, value);
        hasConfidence = hasConfidence || !details.isEmpty();
        html += details;
    }
    if (!hasConfidence) {
        html += QStringLiteral("<p>Indicateurs de confiance par paire non disponibles "
                               "dans cet historique. Leur absence ne signifie pas "
                               "que l’alignement est validé.</p>");
    }

    return html;
}

QString measuredOverlapsHtml(const QJsonObject &report) {
    QString html = QStringLiteral("<h2>Recouvrements mesurés</h2>");
    const QJsonValue stored = report.value(QStringLiteral("overlapEstimates"));

    if (!stored.isArray()) {
        return html + QStringLiteral("<p>Mesures non disponibles dans cet historique de calcul.</p>");
    }

    const QJsonArray estimates = stored.toArray();
    if (estimates.isEmpty()) {
        return html + QStringLiteral("<p>Aucune mesure de recouvrement enregistrée.</p>");
    }

    html += QStringLiteral("<p>Estimations de la première passe, utilisées pour guider "
                           "l’appariement. Elles peuvent différer des recouvrements "
                           "initiaux configurés et des déplacements finaux après "
                           "positionnement global. Le pourcentage est mesuré dans "
                           "le sens du déplacement entre les tuiles.</p>"
                           "<div class=\"table-scroll\"><table><thead><tr>"
                           "<th>Tuile A</th><th>Tuile B</th><th>Direction de B depuis A</th>"
                           "<th>Recouvrement (%)</th><th>Déplacement X (px)</th>"
                           "<th>Déplacement Y (px)</th>"
                           "</tr></thead><tbody>");

    const QMap<QString, QString> directions = {{QStringLiteral("Right"), QStringLiteral("À droite")},
                                               {QStringLiteral("Bottom"), QStringLiteral("En dessous")},
                                               {QStringLiteral("Left"), QStringLiteral("À gauche")},
                                               {QStringLiteral("Top"), QStringLiteral("Au-dessus")}};

    for (const auto &entry : estimates) {
        const QJsonObject pair = entry.toObject();
        html += tableRow(
            {number(pair.value(QStringLiteral("idA")), 0), number(pair.value(QStringLiteral("idB")), 0),
             directions.value(pair.value(QStringLiteral("direction")).toString(), QStringLiteral("Non disponible")),
             number(pair.value(QStringLiteral("percent")), 2), number(pair.value(QStringLiteral("dx")), 2),
             number(pair.value(QStringLiteral("dy")), 2)});
    }

    return html + QStringLiteral("</tbody></table></div>");
}

QString warningListHtml(const QJsonArray &warnings) {
    if (warnings.isEmpty()) return {};
    QString html = QStringLiteral("<p class=\"notice\">%1 avertissement(s).</p><ul>").arg(warnings.size());
    for (const auto &entry : warnings) {
        const auto warning = entry.toObject();
        const QString file = warning.value(QStringLiteral("file")).toString();
        const QString reason = warning.value(QStringLiteral("reason")).toString(entry.toString());
        if (reason.isEmpty()) continue;
        html += QStringLiteral("<li>") +
                escaped(file.isEmpty() ? reason : file + QStringLiteral(" : ") + reason) + QStringLiteral("</li>");
    }
    return html + QStringLiteral("</ul>");
}

QString stepWarningsHtml(const QJsonObject &result) {
    QString html;
    const auto error = result.value(QStringLiteral("error")).toString();
    if (!error.isEmpty())
        html += QStringLiteral("<p class=\"notice\">") + escaped(error) + QStringLiteral("</p>");
    html += warningListHtml(result.value(QStringLiteral("warnings")).toArray());
    const auto failures = result.value(QStringLiteral("failures")).toArray();
    if (failures.isEmpty())
        return html;
    html += QStringLiteral("<p class=\"notice\">%1 échec(s) signalé(s).</p><ul>").arg(failures.size());
    for (const auto &entry : failures) {
        const auto failure = entry.toObject();
        const QString pair = number(failure.value(QStringLiteral("idA")), 0) + QStringLiteral(" / ") +
                             number(failure.value(QStringLiteral("idB")), 0);
        const QString reason =
            failure.value(QStringLiteral("reason")).toString(QStringLiteral("Détail dans l’annexe technique"));
        html += QStringLiteral("<li>") + escaped(pair + QStringLiteral(" : ") + reason) + QStringLiteral("</li>");
    }
    return html + QStringLiteral("</ul>");
}

QString stepsHtml(const QJsonArray &steps) {
    QString html = QStringLiteral("<h2>Traitements du calcul</h2>");

    if (steps.isEmpty())
        return html + QStringLiteral("<p>Données non disponibles.</p>");

    html += QStringLiteral("<p>Les paramètres et résultats ci-dessous proviennent du calcul "
                           "terminé, y compris les étapes reprises depuis un point de reprise.</p>"
                           "<ol>");

    for (const auto &value : steps) {
        const QJsonObject step = value.toObject();
        const QJsonObject configuration = step.value(QStringLiteral("configuration")).toObject();
        const QString name = configuration.value(QStringLiteral("name")).toString();
        const QJsonObject result = step.value(QStringLiteral("result")).toObject();

        html += QStringLiteral("<li><strong>") + escaped(stepLabel(name)) + QStringLiteral("</strong>");

        html += stepSummaryHtml(name, result);

        html += stepWarningsHtml(result);
        html += QStringLiteral("</li>");
    }

    return html + QStringLiteral("</ol>");
}

QString reportIntensityMethod(const QJsonObject &report) {
    QString intensityMethod;

    for (const auto &value : report.value(QStringLiteral("steps")).toArray()) {
        const QJsonObject step = value.toObject();
        const QJsonObject configuration = step.value(QStringLiteral("configuration")).toObject();

        if (configuration.value(QStringLiteral("name")).toString() == QStringLiteral("intensity-correction")) {
            intensityMethod =
                step.value(QStringLiteral("result")).toObject().value(QStringLiteral("method")).toString();
            break;
        }
    }

    return intensityMethod;
}

QJsonObject tileData(const QJsonArray &values, const QJsonValue &id) {
    if (!id.isDouble())
        return {};
    for (const auto &value : values) {
        const auto candidate = value.toObject();
        if (candidate.value(QStringLiteral("tileId")) == id)
            return candidate;
    }
    return {};
}

QString correctionText(const QJsonObject &report, qsizetype index) {
    const auto intensity = report.value(QStringLiteral("intensityCorrection")).toObject();
    for (const auto &value : intensity.value(QStringLiteral("isolatedTileIndices")).toArray()) {
        if (value.isDouble() && value.toDouble() == static_cast<double>(index))
            return QStringLiteral("Non égalisée : tuile isolée");
    }
    const auto gains = intensity.value(QStringLiteral("tileGains")).toArray();
    if (index >= gains.size() || !gains.at(index).isDouble())
        return QStringLiteral("Non disponible");
    return intensityMethodLabel(reportIntensityMethod(report));
}

QString exportCoordinate(const QJsonValue &value, int offset, double scale) {
    return value.isDouble() ? number((value.toDouble() - offset) * scale, 0) : QStringLiteral("Non disponible");
}

QString tileRowHtml(const QJsonObject &report, qsizetype index, const FrontendNs::AssemblyReportExport &exportInfo) {
    const QRect &crop = exportInfo.crop;
    const auto tile = report.value(QStringLiteral("tiles")).toArray().at(index).toObject();
    const auto tileId = tile.value(QStringLiteral("id"));
    const auto position = tileData(report.value(QStringLiteral("positions")).toArray(), tileId);
    const auto placement = tileData(report.value(QStringLiteral("mosaicPlacements")).toArray(), tileId);
    const auto gains =
        report.value(QStringLiteral("intensityCorrection")).toObject().value(QStringLiteral("tileGains")).toArray();
    const auto gain = index < gains.size() ? gains.at(index) : QJsonValue();
    return tableRow({number(tileId, 0), QFileInfo(tile.value(QStringLiteral("source")).toString()).fileName(),
                     number(tile.value(QStringLiteral("row")), 0) + QStringLiteral(" / ") +
                         number(tile.value(QStringLiteral("column")), 0),
                     number(tile.value(QStringLiteral("width")), 0) + QStringLiteral(" × ") +
                         number(tile.value(QStringLiteral("height")), 0),
                     number(position.value(QStringLiteral("x"))), number(position.value(QStringLiteral("y"))),
                     number(position.value(QStringLiteral("rotationRadians")), ROTATION_PRECISION),
                     number(gain, GAIN_PRECISION), correctionText(report, index),
                     number(placement.value(QStringLiteral("x")), 0), number(placement.value(QStringLiteral("y")), 0),
                     exportCoordinate(placement.value(QStringLiteral("x")), crop.isValid() ? crop.x() : 0,
                                      exportInfo.exportScale),
                     exportCoordinate(placement.value(QStringLiteral("y")), crop.isValid() ? crop.y() : 0,
                                      exportInfo.exportScale)});
}

QString intensityExplanationHtml(const QJsonObject &intensity) {
    QString html;
    html += QStringLiteral("<p>Le gain représente la luminosité relative de la tuile : "
                           "la correction divise les valeurs par ce gain. "
                           "Une donnée absente n’est pas assimilée à un gain de 1.</p>"
                           "<p>Coefficient du champ d’éclairage : <strong>") +
            escaped(number(intensity.value(QStringLiteral("fieldStrength")), ROTATION_PRECISION)) +
            QStringLiteral("</strong>. Un coefficient de 0 signifie que "
                           "le champ d’éclairage n’ajoute pas de correction.</p>");

    if (intensity.value(QStringLiteral("fieldStrength")).isDouble()) {
        html += QStringLiteral("<p>La correction combine un gain propre à chaque tuile et "
                               "un champ d’éclairage commun. Le gain ajuste la luminosité "
                               "globale ; le champ fait varier la correction selon la position "
                               "du pixel dans la tuile. Un coefficient négatif renforce "
                               "davantage la luminosité vers les bords et les coins ; "
                               "un coefficient positif l’atténue davantage dans ces zones.</p>"
                               "<details><summary>Formule de correction de luminosité</summary>"
                               "<p>Facteur multiplicatif : "
                               "exp(−c × (u² + v²)) / gain, "
                               "où c est le coefficient d’éclairage et u, v les coordonnées "
                               "normalisées du centre du pixel dans la tuile, entre −1 et 1. "
                               "Cette formule décrit la correction avant conversion "
                               "vers les valeurs de sortie.</p></details>");
    }

    return html;
}

QString tileSourcesHtml(const QJsonArray &tiles) {
    QString html;
    if (!tiles.isEmpty()) {
        html += QStringLiteral("<details><summary>Chemins complets des fichiers "
                               "sources</summary><ul>");

        for (const auto &value : tiles) {
            const QJsonObject tile = value.toObject();
            html += QStringLiteral("<li>") + escaped(tile.value(QStringLiteral("source")).toString()) +
                    QStringLiteral("</li>");
        }

        html += QStringLiteral("</ul></details>");
    }

    if (tiles.isEmpty())
        html += QStringLiteral("<p>Aucune donnée de tuile disponible.</p>");

    return html;
}

QString tilesHtml(const QJsonObject &report, const FrontendNs::AssemblyReportExport &exportInfo) {
    const QJsonArray tiles = report.value(QStringLiteral("tiles")).toArray();
    if (tiles.isEmpty())
        return QStringLiteral("<h2>Transformations par tuile</h2><p>Aucune donnée de tuile disponible.</p>");
    QString html = QStringLiteral("<h2>Transformations par tuile</h2>"
                                  "<p>Les lignes et colonnes commencent à 0. X et Y indiquent la position "
                                  "calculée du coin supérieur gauche de chaque tuile, en pixels, "
                                  "par rapport à l’origine du positionnement. Ces coordonnées précèdent "
                                  "le recadrage de l’image exportée. Les rotations calculées sont en "
                                  "radians ; la fusion actuelle applique des translations.</p>"
                                  "<p>Le placement dans la mosaïque soustrait les minima X/Y des positions "
                                  "calculées, puis arrondit au pixel avec la même règle que la fusion. "
                                  "Le placement dans le fichier exporté tient compte du recadrage et de la mise à échelle. "
                                  "Des coordonnées négatives indiquent un coin situé hors du recadrage ; "
                                  "elles ne signifient pas que toute la tuile est exclue. Les positions "
                                  "de placement sont indisponibles dans les anciens historiques.</p>"
                                  "<div class=\"table-scroll\"><table><thead><tr>"
                                  "<th>ID</th><th>Fichier source</th><th>Ligne / colonne</th>"
                                  "<th>Dimensions</th><th>X</th><th>Y</th><th>Rotation</th>"
                                  "<th>Gain</th><th>Égalisation</th><th>X mosaïque (px)</th><th>Y mosaïque "
                                  "(px)</th>"
                                  "<th>X export (px)</th><th>Y export (px)</th>"
                                  "</tr></thead><tbody>");

    for (qsizetype index = 0; index < tiles.size(); ++index)
        html += tileRowHtml(report, index, exportInfo);

    html += QStringLiteral("</tbody></table></div>");
    html += tileSourcesHtml(tiles);
    html += intensityExplanationHtml(report.value(QStringLiteral("intensityCorrection")).toObject());

    return html;
}

} // namespace

namespace FrontendNs {
QString territoriesHtml(const QJsonObject &report);
QString tiffMetadataHtml(const QJsonObject &metadata);

void readIccMetadata(TIFF *tiff, QJsonObject &metadata) {
    std::uint32_t profileSize = 0;
    void *profileData = nullptr;

    const bool hasProfile =
        TIFFGetField(tiff, TIFFTAG_ICCPROFILE, &profileSize, &profileData) && profileData != nullptr && profileSize > 0;

    metadata.insert(QStringLiteral("iccPresent"), hasProfile);

    if (hasProfile) {
        const QByteArray profile =
            QByteArray::fromRawData(static_cast<const char *>(profileData), static_cast<qsizetype>(profileSize));

        metadata.insert(QStringLiteral("iccBytes"), static_cast<double>(profileSize));
        metadata.insert(QStringLiteral("iccSha256"),
                        QString::fromLatin1(QCryptographicHash::hash(profile, QCryptographicHash::Sha256).toHex()));
    }
}

void readTiffTags(TIFF *tiff, QJsonObject &metadata) {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint16_t bits = 0;
    std::uint16_t channels = 0;
    std::uint16_t photometric = 0;
    std::uint16_t compression = 0;

    if (TIFFGetField(tiff, TIFFTAG_IMAGEWIDTH, &width))
        metadata.insert(QStringLiteral("width"), static_cast<double>(width));
    if (TIFFGetField(tiff, TIFFTAG_IMAGELENGTH, &height))
        metadata.insert(QStringLiteral("height"), static_cast<double>(height));
    if (TIFFGetFieldDefaulted(tiff, TIFFTAG_BITSPERSAMPLE, &bits))
        metadata.insert(QStringLiteral("bitsPerSample"), bits);
    if (TIFFGetFieldDefaulted(tiff, TIFFTAG_SAMPLESPERPIXEL, &channels))
        metadata.insert(QStringLiteral("channels"), channels);
    if (TIFFGetField(tiff, TIFFTAG_PHOTOMETRIC, &photometric))
        metadata.insert(QStringLiteral("photometric"), photometric);
    if (TIFFGetFieldDefaulted(tiff, TIFFTAG_COMPRESSION, &compression))
        metadata.insert(QStringLiteral("compression"), compression);

    readIccMetadata(tiff, metadata);
}

QJsonObject readReportTiffMetadata(const QString &imagePath) {
    const QString suffix = QFileInfo(imagePath).suffix();
    if (suffix.compare(QStringLiteral("tif"), Qt::CaseInsensitive) != 0 &&
        suffix.compare(QStringLiteral("tiff"), Qt::CaseInsensitive) != 0)
        return {};
    QJsonObject metadata;
    const auto path = IONs::pathFromUtf8(imagePath.toStdString());

    std::unique_ptr<TIFF, decltype(&TIFFClose)> tiff(IONs::openTiff(path, "r"), &TIFFClose);

    if (!tiff) {
        metadata.insert(QStringLiteral("error"), QStringLiteral("Lecture du TIFF impossible."));
        return metadata;
    }

    readTiffTags(tiff.get(), metadata);
    return metadata;
}

QString documentStartHtml() {
    return QStringLiteral("<!doctype html><html lang=\"fr\"><head>"
                          "<meta charset=\"utf-8\">"
                          "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                          "<title>Rapport d’assemblage Polyptik</title>"
                          "<style>"
                          "body{font-family:Segoe UI,Arial,sans-serif;color:#24313b;"
                          "background:#f3f5f7;margin:0;padding:32px}"
                          "main{max-width:1200px;margin:auto;background:white;padding:32px;"
                          "border:1px solid #dce2e7;border-radius:8px}"
                          "h1{margin-top:0;color:#174966}h2{margin-top:32px;color:#174966}"
                          "p,li{line-height:1.55}li{margin-bottom:16px}"
                          ".table-scroll{overflow-x:auto}"
                          "table{border-collapse:collapse;width:100%;font-size:13px}"
                          "th,td{border:1px solid #dce2e7;padding:9px;text-align:left;"
                          "vertical-align:top;overflow-wrap:anywhere}"
                          "th{background:#edf3f7}tbody tr:nth-child(even){background:#fafbfc}"
                          "details{margin:8px 0}summary{cursor:pointer;color:#285d7b}"
                          "pre{white-space:pre-wrap;overflow-wrap:anywhere;"
                          "background:#f5f7f9;padding:12px;font-size:12px}"
                          ".notice{padding:12px;background:#fff3d9;border-left:4px solid #c38a20}"
                          "@media print{body{background:white;padding:0}"
                          "main{border:0;padding:0;max-width:none}"
                          ".table-scroll{overflow:visible}thead{display:table-header-group}"
                          "tr{break-inside:avoid}}"
                          "</style></head><body><main><h1>Rapport d’assemblage</h1>");
}

QString capturedReportHtml(const QJsonObject &report, const AssemblyReportExport &exportInfo) {
    QString html;

    const QJsonObject mosaic = report.value(QStringLiteral("mosaic")).toObject();
    html += QStringLiteral("<p><strong>Données du calcul capturées le :</strong> ") +
            escaped(readableDate(report.value(QStringLiteral("capturedAtUtc")).toString())) +
            QStringLiteral("<br><strong>Mosaïque avant recadrage :</strong> ") +
            escaped(number(mosaic.value(QStringLiteral("width")), 0)) + QStringLiteral(" × ") +
            escaped(number(mosaic.value(QStringLiteral("height")), 0)) + QStringLiteral(" pixels.</p>");

    // Les anciens historiques peuvent encore contenir une révision enregistrée.
    const auto build = report.value(QStringLiteral("softwareBuild")).toString();
    if (!build.isEmpty()) {
        html += QStringLiteral("<p><strong>Révision du logiciel lors du calcul :</strong> ") +
                escaped(build) + QStringLiteral("</p>");
    }
    html += qualityHtml(report);

    html += parametersHtml(report.value(QStringLiteral("steps")).toArray());

    html += measuredOverlapsHtml(report);
    html += tilesHtml(report, exportInfo);
    html += stepsHtml(report.value(QStringLiteral("steps")).toArray());
    html += territoriesHtml(report);

    return html;
}

QString buildAssemblyReportHtml(const QString &snapshotJson, const AssemblyReportExport &exportInfo) {
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(snapshotJson.toUtf8(), &error);
    const QJsonObject report = document.object();
    const bool available = error.error == QJsonParseError::NoError && document.isObject() &&
                           report.value(QStringLiteral("schemaVersion")).toInt() == 1;

    QString html = documentStartHtml();
    html += QStringLiteral("<p><strong>Projet :</strong> ") + escaped(exportInfo.projectName) +
            QStringLiteral("<br><strong>Fichier exporté :</strong> ") + escaped(exportInfo.imageFile) +
            QStringLiteral("<br><strong>Format :</strong> ") + escaped(exportInfo.format) +
            QStringLiteral("<br><strong>Rapport généré le :</strong> ") +
            escaped(readableDate(QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs))) + QStringLiteral("</p>");

    if (available) {
        html += capturedReportHtml(report, exportInfo);
    } else {
        html += QStringLiteral("<p class=\"notice\">Données de traitement non disponibles. "
                               "Ce rapport ne reconstitue pas l’historique à partir des "
                               "réglages actuellement sélectionnés.</p>");
    }

    html += QStringLiteral("<h2>Recadrage de l’export</h2>");
    if (exportInfo.crop.isValid()) {
        html += QStringLiteral("<p>Origine dans la mosaïque source : X = %1, Y = %2 pixels."
                               "<br>Dimensions du recadrage source : %3 × %4 pixels.</p>")
                    .arg(exportInfo.crop.x())
                    .arg(exportInfo.crop.y())
                    .arg(exportInfo.crop.width())
                    .arg(exportInfo.crop.height());
    } else {
        html += QStringLiteral("<p>Aucun recadrage appliqué lors de cet export.</p>");
    }
    const QSize writtenSize = exportInfo.writtenSize.isEmpty() ? exportInfo.crop.size() : exportInfo.writtenSize;
    if (!writtenSize.isEmpty()) {
        html += QStringLiteral("<p>Dimensions exportées : %1 × %2 pixels.</p>")
                    .arg(writtenSize.width()).arg(writtenSize.height());
    }
    if (!exportInfo.tiffMetadata.isEmpty())
        html += tiffMetadataHtml(exportInfo.tiffMetadata);
    if (available) {
        html += QStringLiteral("<h2>Annexe technique</h2><details><summary>Paramètres "
                               "techniques du calcul</summary>") +
                parametersHtml(report.value(QStringLiteral("steps")).toArray(), true) + QStringLiteral("</details>");
        html += QStringLiteral("<details><summary>Données techniques détaillées</summary>"
                               "<p>Historique complet destiné au diagnostic : configurations, "
                               "résultats, avertissements et coordonnées des contours. "
                               "Ces données sont conservées au format JSON.</p><pre>") +
                jsonDetails(report) + QStringLiteral("</pre></details>");
    }
    return html + QStringLiteral("</main></body></html>");
}

QString territoriesHtml(const QJsonObject &report) {
    QString html = QStringLiteral("<h2>Contribution des tuiles</h2>");
    const QJsonValue value = report.value(QStringLiteral("territories"));

    if (!value.isArray()) {
        return html + QStringLiteral("<p>Les zones de contribution ne sont pas disponibles "
                                     "dans cet historique de calcul.</p>");
    }

    const QJsonArray territories = value.toArray();
    if (territories.isEmpty()) {
        return html + QStringLiteral("<p>Aucune zone de contribution enregistrée.</p>");
    }

    html += QStringLiteral("<p>Les coutures délimitent les territoires attribués aux tuiles. "
                           "Les surfaces ci-dessous sont les aires géométriques des contours, "
                           "trous soustraits, avant le recadrage d’export. "
                           "Elles ne constituent pas un comptage exact des pixels du TIFF.</p>"
                           "<table><thead><tr>"
                           "<th>ID de tuile</th><th>Zones</th><th>Trous</th>"
                           "<th>Surface géométrique (px²)</th>"
                           "</tr></thead><tbody>");

    for (const auto &entry : territories) {
        const QJsonObject territory = entry.toObject();
        html += tableRow({number(territory.value(QStringLiteral("tileId")), 0),
                          number(territory.value(QStringLiteral("polygonCount")), 0),
                          number(territory.value(QStringLiteral("holeCount")), 0),
                          number(territory.value(QStringLiteral("geometricArea")), 2)});
    }

    return html + QStringLiteral("</tbody></table>");
}

QString tiffColorText(const QJsonObject &metadata) {
    QString color = QStringLiteral("Non disponible");
    const QJsonValue photometric = metadata.value(QStringLiteral("photometric"));

    if (photometric.isDouble()) {
        switch (photometric.toInt()) {
        case PHOTOMETRIC_RGB:
            color = QStringLiteral("RGB");
            break;
        case PHOTOMETRIC_MINISBLACK:
            color = QStringLiteral("Niveaux de gris, noir = 0");
            break;
        case PHOTOMETRIC_MINISWHITE:
            color = QStringLiteral("Niveaux de gris, blanc = 0");
            break;
        default:
            color = QStringLiteral("Code TIFF %1").arg(photometric.toInt());
            break;
        }
    }

    return color;
}

QString tiffCompressionText(const QJsonObject &metadata) {
    QString compression = QStringLiteral("Non disponible");
    const QJsonValue compressionValue = metadata.value(QStringLiteral("compression"));

    if (compressionValue.isDouble()) {
        const int code = compressionValue.toInt();
        if (code == COMPRESSION_NONE)
            compression = QStringLiteral("Aucune");
        else if (code == COMPRESSION_ADOBE_DEFLATE || code == COMPRESSION_DEFLATE)
            compression = QStringLiteral("Deflate, sans perte");
        else if (code == COMPRESSION_LZW)
            compression = QStringLiteral("LZW, sans perte");
        else
            compression = QStringLiteral("Code TIFF %1").arg(code);
    }

    return compression;
}

QString iccRowsHtml(const QJsonObject &metadata) {
    QString html;
    const QJsonValue icc = metadata.value(QStringLiteral("iccPresent"));
    QString profile = QStringLiteral("Non disponible");
    if (icc.isBool())
        profile = icc.toBool() ? QStringLiteral("Présent") : QStringLiteral("Absent");

    html += tableRow({QStringLiteral("Profil ICC incorporé"), profile});

    if (icc.isBool() && icc.toBool()) {
        html += tableRow({QStringLiteral("Taille du profil"),
                          number(metadata.value(QStringLiteral("iccBytes")), 0) + QStringLiteral(" octets")});
        html += tableRow(
            {QStringLiteral("Empreinte SHA-256 du profil"), metadata.value(QStringLiteral("iccSha256")).toString()});
    }

    return html;
}

QString tiffMetadataHtml(const QJsonObject &metadata) {
    QString html = QStringLiteral("<h2>Caractéristiques du TIFF exporté</h2>");

    if (metadata.isEmpty() || metadata.contains(QStringLiteral("error"))) {
        return html + QStringLiteral("<p class=\"notice\">Les caractéristiques du fichier exporté "
                                     "n’ont pas pu être lues.</p>");
    }

    html += QStringLiteral("<table><tbody>");
    html += tableRow({QStringLiteral("Dimensions"),
                      number(metadata.value(QStringLiteral("width")), 0) + QStringLiteral(" × ") +
                          number(metadata.value(QStringLiteral("height")), 0) + QStringLiteral(" pixels")});
    html +=
        tableRow({QStringLiteral("Bits par échantillon"), number(metadata.value(QStringLiteral("bitsPerSample")), 0)});
    html += tableRow({QStringLiteral("Canaux"), number(metadata.value(QStringLiteral("channels")), 0)});
    html += tableRow({QStringLiteral("Interprétation des couleurs"), tiffColorText(metadata)});
    html += tableRow({QStringLiteral("Compression"), tiffCompressionText(metadata)});

    html += iccRowsHtml(metadata);
    return html + QStringLiteral("</tbody></table>"
                                 "<p>Ces caractéristiques ont été lues dans le fichier exporté. "
                                 "La présence d’un profil ICC ne constitue pas, à elle seule, "
                                 "une validation colorimétrique de l’image.</p>");
}

} // namespace FrontendNs
