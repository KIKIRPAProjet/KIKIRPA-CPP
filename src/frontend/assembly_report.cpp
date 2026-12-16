// src/frontend/assembly_report.cpp
#include "assembly_report.h"
#include "core/io/unicode_path.h"
#include "frontendutils.h"
#include "pipeline_results.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLocale>
#include <QMap>
#include <QRect>
#include <QSize>
#include <QString>
#include <QStringList>

#include <QtCore/qcontainerfwd.h>
#include <QtCore/qglobal.h>
#include <tiff.h>
#include <tiffio.h>

#include <QtCore/qnamespace.h>
#include <QtCore/qstringlist.h>
#include <QtCore/qstringliteral.h>
#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

// Le rapport se lit en une page ou deux, quelle que soit la taille de l'œuvre : aucune section n'énumère de mesures par
// paire ni de coordonnées. Seule la liste des tuiles, repliée, suit leur nombre. L'historique complet reste dans le
// fichier du projet.
namespace {
// Au-delà, une liste de tuiles ou de paires se termine par « et N autres ».
constexpr qsizetype MAXIMUM_LISTED_NAMES = 8;
constexpr double MINIMUM_SHOWN_PERCENT = 0.01;
constexpr double PERCENT = 100.0;

using TilePair = std::pair<int, int>; // identifiants rangés : le sens de la paire n'importe pas
using TilePairs = std::set<TilePair>;
using FailedPairs = std::map<TilePair, QString>; // raison donnée par la première étape en échec

// Nom court et sans ambiguïté de chaque tuile, retrouvé par son identifiant ou par le chemin cité dans un avertissement.
struct TileNames {
    QMap<int, QString> byId;
    QMap<QString, QString> byPath;
};

struct ReportStep {
    QString name;
    QJsonObject result;
};

using ReportSteps = std::vector<ReportStep>;

// État final des paires, une fois toutes les étapes passées : une paire corrigée à la main n'est plus un problème.
struct PairFindings {
    FailedPairs unmatched;
    TilePairs uncertain;
    TilePairs setAside;
    TilePairs corrected;
    TilePairs conflicting;
};

// --- Mise en forme ---

QString escaped(const QString &text) { return text.toHtmlEscaped(); }

QString unavailable() { return QStringLiteral("Non disponible"); }

QString formatted(double value, int decimals = 0) {
    return QLocale(QLocale::French).toString(value, 'f', decimals);
}

QString counted(qsizetype count, const QString &singular, const QString &plural) {
    return formatted(static_cast<double>(count)) + QStringLiteral(" ") + (count > 1 ? plural : singular);
}

QString sizeText(const QSize &size) {
    return size.isEmpty() ? unavailable()
                          : QStringLiteral("%1 × %2 pixels").arg(formatted(size.width()), formatted(size.height()));
}

QString percentText(double percent) {
    return percent > 0.0 && percent < MINIMUM_SHOWN_PERCENT ? QStringLiteral("moins de 0,01 %")
                                                            : formatted(percent, 2) + QStringLiteral(" %");
}

QString listed(const QStringList &names) {
    if (names.size() <= MAXIMUM_LISTED_NAMES)
        return names.join(QStringLiteral(", "));
    return names.mid(0, MAXIMUM_LISTED_NAMES).join(QStringLiteral(", ")) + QStringLiteral(" et ") +
           counted(names.size() - MAXIMUM_LISTED_NAMES, QStringLiteral("autre"), QStringLiteral("autres"));
}

QString tableRow(const QString &label, const QString &value) {
    return QStringLiteral("<tr><th>") + escaped(label) + QStringLiteral("</th><td>") + escaped(value) +
           QStringLiteral("</td></tr>");
}

QString section(const QString &title, const QString &rows) {
    return QStringLiteral("<h2>") + escaped(title) + QStringLiteral("</h2><table><tbody>") + rows +
           QStringLiteral("</tbody></table>");
}

QString readableDate(const QString &isoDate) {
    QDateTime date = QDateTime::fromString(isoDate, Qt::ISODateWithMs);
    if (!date.isValid())
        date = QDateTime::fromString(isoDate, Qt::ISODate);
    return date.isValid() ? date.toLocalTime().toString(QStringLiteral("dd/MM/yyyy à HH:mm")) : unavailable();
}

// --- Lecture de l'historique ---

ReportSteps readSteps(const QJsonObject &report) {
    ReportSteps steps;
    for (const auto &value : report.value(QStringLiteral("steps")).toArray()) {
        const auto step = value.toObject();
        const auto configuration = step.value(QStringLiteral("configuration")).toObject();
        steps.push_back({configuration.value(QStringLiteral("name")).toString(),
                         step.value(QStringLiteral("result")).toObject()});
    }
    return steps;
}

QJsonObject stepResult(const ReportSteps &steps, const QString &name) {
    const auto found =
        std::find_if(steps.begin(), steps.end(), [&name](const ReportStep &step) { return step.name == name; });
    return found == steps.end() ? QJsonObject() : found->result;
}

QString sourcePath(const QJsonObject &tile) {
    return QDir::fromNativeSeparators(tile.value(QStringLiteral("source")).toString());
}

// Deux tuiles peuvent porter le même nom (autre dossier, .tif et .tiff) : leur place dans la grille les distingue.
TileNames readTileNames(const QJsonObject &report) {
    const auto tiles = report.value(QStringLiteral("tiles")).toArray();
    QMap<QString, int> occurrences;
    for (const auto &value : tiles)
        ++occurrences[QFileInfo(sourcePath(value.toObject())).completeBaseName().toLower()];
    TileNames names;
    for (const auto &value : tiles) {
        const auto tile = value.toObject();
        const QString path = sourcePath(tile);
        QString name = QFileInfo(path).completeBaseName();
        if (occurrences.value(name.toLower()) > 1)
            name += QStringLiteral(" (ligne %1, colonne %2)")
                        .arg(tile.value(QStringLiteral("row")).toInt() + 1)
                        .arg(tile.value(QStringLiteral("column")).toInt() + 1);
        names.byId.insert(tile.value(QStringLiteral("id")).toInt(), name);
        names.byPath.insert(path, name);
    }
    return names;
}

QString tileName(const TileNames &names, int tileId) {
    return names.byId.value(tileId, QStringLiteral("tuile %1").arg(tileId));
}

QString pairList(const TileNames &names, const TilePairs &pairs) {
    QStringList texts;
    for (const auto &pair : pairs)
        texts.append(tileName(names, pair.first) + QStringLiteral(" – ") + tileName(names, pair.second));
    return listed(texts);
}

TilePair readPair(const QJsonObject &pair) {
    const int idA = pair.value(QStringLiteral("idA")).toInt();
    const int idB = pair.value(QStringLiteral("idB")).toInt();
    return {std::min(idA, idB), std::max(idA, idB)};
}

void insertPairs(TilePairs &pairs, const QJsonObject &result, const QString &key) {
    for (const auto &value : result.value(key).toArray())
        pairs.insert(readPair(value.toObject()));
}

// Phrase de l'interface si la raison est connue, sinon la raison telle quelle.
void insertFailures(FailedPairs &pairs, const QJsonObject &result) {
    for (const auto &value : result.value(QStringLiteral("failures")).toArray()) {
        const auto failure = value.toObject();
        const QString reason = failure.value(QStringLiteral("reason")).toString();
        const QString sentence = FrontendNs::knownReasonSentence(reason);
        pairs.emplace(readPair(failure), sentence.isEmpty() ? reason : sentence);
    }
}

void removePairs(TilePairs &pairs, const TilePairs &removed) {
    for (const auto &pair : removed)
        pairs.erase(pair);
}

// Verdicts de la corrélation de phase ; les autres méthodes d'appariement ne donnent que des échecs.
void insertVerdicts(PairFindings &findings, const QJsonObject &result) {
    for (const auto &value : result.value(QStringLiteral("confidence")).toArray()) {
        const auto pair = value.toObject();
        const auto state = pair.value(QStringLiteral("etat")).toString();
        if (state == QStringLiteral("rejete"))
            findings.unmatched.emplace(readPair(pair), QString());
        else if (state != QStringLiteral("fiable"))
            findings.uncertain.insert(readPair(pair));
    }
}

// Les échecs de la première passe (overlap-estimation) sont ignorés : seul compte ce que l'appariement en a fait.
// Rempli en place plutôt que renvoyé : déplacer des std::set peut lever avec MSVC (bugprone-exception-escape).
void readPairFindings(const ReportSteps &steps, PairFindings &findings) {
    for (const auto &step : steps) {
        if (step.name == QStringLiteral("overlap-estimation"))
            continue;
        insertFailures(findings.unmatched, step.result); // avant les verdicts, qui n'ont pas de raison
        insertVerdicts(findings, step.result);
        insertPairs(findings.setAside, step.result, QStringLiteral("rejectedPairs"));
        insertPairs(findings.corrected, step.result, QStringLiteral("correctedPairs"));
        insertPairs(findings.conflicting, step.result, QStringLiteral("manualPairsInConflict"));
    }
    for (const auto &pair : findings.corrected)
        findings.unmatched.erase(pair);
    for (const auto &failure : findings.unmatched)
        findings.uncertain.erase(failure.first);
    removePairs(findings.uncertain, findings.corrected);
    removePairs(findings.uncertain, findings.setAside);
}

// --- Points à vérifier ---

void addPairIssue(QStringList &issues, const TileNames &names, const TilePairs &pairs, const QString &description) {
    if (pairs.empty())
        return;
    issues.append(counted(static_cast<qsizetype>(pairs.size()), QStringLiteral("paire de tuiles"),
                          QStringLiteral("paires de tuiles")) +
                  QStringLiteral(" ") + description + QStringLiteral(" : ") + pairList(names, pairs) +
                  QStringLiteral("."));
}

// Une ligne par raison. Une raison inconnue peut contenir une mesure, donc différer à chaque paire : au-delà de
// MAXIMUM_LISTED_NAMES raisons, les paires restantes sont réunies sur une dernière ligne, sans raison.
void addFailureIssues(QStringList &issues, const TileNames &names, const FailedPairs &failures) {
    std::map<QString, TilePairs> pairsByReason;
    for (const auto &failure : failures)
        pairsByReason[failure.second].insert(failure.first);
    TilePairs remaining;
    qsizetype shownCount = 0;
    for (const auto &entry : pairsByReason) {
        if (entry.first.isEmpty() || shownCount == MAXIMUM_LISTED_NAMES) {
            remaining.insert(entry.second.begin(), entry.second.end());
            continue;
        }
        addPairIssue(issues, names, entry.second, QStringLiteral("sans alignement direct"));
        issues.last() += QStringLiteral(" ") + entry.first;
        ++shownCount;
    }
    addPairIssue(issues, names, remaining, QStringLiteral("sans alignement direct"));
}

void addTileIssue(QStringList &issues, const QStringList &tiles, const QString &description) {
    if (tiles.isEmpty())
        return;
    issues.append(counted(tiles.size(), QStringLiteral("tuile"), QStringLiteral("tuiles")) + QStringLiteral(" ") +
                  description + QStringLiteral(" : ") + listed(tiles) + QStringLiteral("."));
}

void addPositioningIssues(QStringList &issues, const ReportSteps &steps, const TileNames &names) {
    PairFindings findings;
    readPairFindings(steps, findings);
    addFailureIssues(issues, names, findings.unmatched);
    addPairIssue(issues, names, findings.uncertain, QStringLiteral("à l’alignement incertain"));
    addPairIssue(issues, names, findings.setAside, QStringLiteral("en contradiction avec les autres mesures"));
    addPairIssue(issues, names, findings.conflicting,
                 QStringLiteral("en désaccord avec les autres mesures malgré une correction manuelle"));
    QStringList isolated;
    const auto positioning = stepResult(steps, QStringLiteral("absolute-pos"));
    for (const auto &id : positioning.value(QStringLiteral("isolatedTiles")).toArray())
        isolated.append(tileName(names, id.toInt()));
    addTileIssue(issues, isolated, QStringLiteral("à la position théorique, faute de liaison fiable"));
}

// isolatedTiles donne ici des rangs dans la liste des tuiles, et non des identifiants.
void addIntensityIssues(QStringList &issues, const ReportSteps &steps, const QJsonObject &report,
                        const TileNames &names) {
    const auto tiles = report.value(QStringLiteral("tiles")).toArray();
    const auto result = stepResult(steps, QStringLiteral("intensity-correction"));
    QStringList isolated;
    for (const auto &value : result.value(QStringLiteral("isolatedTiles")).toArray()) {
        const int index = value.toInt(-1);
        if (index >= 0 && index < tiles.size())
            isolated.append(tileName(names, tiles.at(index).toObject().value(QStringLiteral("id")).toInt()));
    }
    addTileIssue(issues, isolated, QStringLiteral("dont la luminosité n’a pas pu être égalisée"));
}

// GraphCut et DP/Dijkstra signalent ces coutures une par une : seul leur nombre intéresse le lecteur.
void addSeamIssues(QStringList &issues, const ReportSteps &steps) {
    const auto graphCut = stepResult(steps, QStringLiteral("graphcut"));
    const auto dijkstra = stepResult(steps, QStringLiteral("dynamic-programming-dijkstra"));
    const qsizetype count = graphCut.value(QStringLiteral("warnings")).toArray().size() +
                            dijkstra.value(QStringLiteral("fallbackPairs")).toArray().size();
    if (count > 0)
        issues.append(counted(count, QStringLiteral("couture au tracé simplifié"),
                              QStringLiteral("coutures au tracé simplifié")) +
                      QStringLiteral(", le calcul fin n’ayant pas abouti."));
}

// Raisons écrites en anglais par les steps, reconnues à leur début. Une raison inconnue est montrée telle quelle.
constexpr const char *CLIPPED_HIGHLIGHTS = "intensity correction clips highlights";
constexpr std::pair<const char *, const char *> WARNING_TEXTS[] = {
    {"low available memory", ""}, // sans effet sur l'image
    {"pixel type differs", "Type de pixels différent des autres tuiles"},
    {"dimensions differ", "Dimensions différentes des autres tuiles"},
    {"ICC profile is not RGB", "Profil ICC non RGB, la mosaïque n’a donc pas de profil"},
    {"no ICC profile", "Profil ICC absent, les couleurs peuvent être inexactes"},
    {"ICC profile differs", "Profil ICC différent de celui de la mosaïque, les couleurs peuvent être inexactes"},
    {CLIPPED_HIGHLIGHTS, "Hautes lumières saturées par la correction de luminosité"}};

QString warningText(const QString &reason, const QJsonObject &result) {
    for (const auto &entry : WARNING_TEXTS) {
        if (!reason.startsWith(QString::fromUtf8(entry.first)))
            continue;
        const auto rate =
            result.value(QStringLiteral("rendering")).toObject().value(QStringLiteral("intensityClippedPixelRate"));
        const QString text = QString::fromUtf8(entry.second);
        return reason.startsWith(QString::fromUtf8(CLIPPED_HIGHLIGHTS)) && rate.isDouble()
                   ? text + QStringLiteral(" : ") + percentText(rate.toDouble() * PERCENT) +
                         QStringLiteral(" des pixels")
                   : text;
    }
    return reason;
}

// Une ligne par raison, suivie des tuiles concernées ; le fichier cité peut aussi être la mosaïque, qui n'est pas listée.
void addWarningIssues(QStringList &issues, const QJsonObject &result, const TileNames &names) {
    QMap<QString, QStringList> tilesByText;
    for (const auto &entry : result.value(QStringLiteral("warnings")).toArray()) {
        const auto warning = entry.toObject();
        const QString text = warningText(warning.value(QStringLiteral("reason")).toString(entry.toString()), result);
        if (text.isEmpty())
            continue;
        const QString path = QDir::fromNativeSeparators(warning.value(QStringLiteral("file")).toString());
        QStringList &tiles = tilesByText[text];
        if (names.byPath.contains(path))
            tiles.append(names.byPath.value(path));
    }
    for (auto it = tilesByText.cbegin(); it != tilesByText.cend(); ++it)
        issues.append(it.value().isEmpty() ? it.key() + QStringLiteral(".")
                                           : it.key() + QStringLiteral(" : ") + listed(it.value()) +
                                                 QStringLiteral("."));
}

QJsonObject completedQuality(const ReportSteps &steps) {
    const auto quality =
        stepResult(steps, QStringLiteral("final-verification")).value(QStringLiteral("quality")).toObject();
    return quality.value(QStringLiteral("status")).toString() == QStringLiteral("completed") ? quality : QJsonObject();
}

constexpr std::pair<const char *, const char *> QUALITY_CRITERIA[] = {{"coverage", "couverture"},
                                                                      {"positioning", "positionnement"},
                                                                      {"seams", "coutures"},
                                                                      {"saturation", "saturation"}};

// Un critère non mesuré n'est pas un problème constaté : le tableau du contrôle qualité le dit.
void addQualityIssues(QStringList &issues, const ReportSteps &steps) {
    const auto quality = completedQuality(steps);
    QStringList criteria;
    for (const auto &entry : QUALITY_CRITERIA) {
        const auto criterion = quality.value(QString::fromUtf8(entry.first)).toObject();
        const auto verdict = criterion.value(QStringLiteral("verdict")).toString();
        if (!criterion.value(QStringLiteral("measured")).toBool() || verdict == QStringLiteral("ok"))
            continue;
        criteria.append(QString::fromUtf8(entry.second) +
                        (verdict == QStringLiteral("echec") ? QStringLiteral(" (échec)") : QString()));
    }
    if (!criteria.isEmpty())
        issues.append(QStringLiteral("Contrôle qualité de la mosaïque à revoir : ") +
                      criteria.join(QStringLiteral(", ")) + QStringLiteral("."));
}

QStringList collectIssues(const QJsonObject &report, const ReportSteps &steps, const TileNames &names) {
    QStringList issues;
    for (const auto &step : steps) {
        const QString error = step.result.value(QStringLiteral("error")).toString();
        if (!error.isEmpty())
            issues.append(FrontendUtils::stepDisplayName(step.name.toStdString()) + QStringLiteral(" : ") + error);
    }
    addQualityIssues(issues, steps);
    addPositioningIssues(issues, steps, names);
    addIntensityIssues(issues, steps, report, names);
    addSeamIssues(issues, steps);
    for (const auto &step : steps)
        if (step.name != QStringLiteral("graphcut")) // déjà résumé par addSeamIssues
            addWarningIssues(issues, step.result, names);
    return issues;
}

QString issuesHtml(const QStringList &issues) {
    if (issues.isEmpty())
        return QStringLiteral("<p class=\"success\">Le calcul n’a signalé aucun problème. "
                              "Un contrôle visuel de l’image reste nécessaire.</p>");
    QString html = QStringLiteral("<h2>Points à vérifier</h2><ul class=\"notice\">");
    for (const QString &issue : issues)
        html += QStringLiteral("<li>") + escaped(issue) + QStringLiteral("</li>");
    return html + QStringLiteral("</ul>");
}

// --- Contrôle qualité (final-verification, facultatif) ---

QString verdictText(const QJsonObject &criterion, const QString &measure) {
    if (!criterion.value(QStringLiteral("measured")).toBool())
        return QStringLiteral("Non mesuré");
    const auto verdict = criterion.value(QStringLiteral("verdict")).toString();
    QString label = QStringLiteral("À vérifier");
    if (verdict == QStringLiteral("ok"))
        label = QStringLiteral("Correct");
    else if (verdict == QStringLiteral("echec"))
        label = QStringLiteral("Échec");
    return label + QStringLiteral(" (") + measure + QStringLiteral(")");
}

QString qualityHtml(const ReportSteps &steps) {
    const auto quality = completedQuality(steps);
    if (quality.isEmpty())
        return {};
    const auto coverage = quality.value(QStringLiteral("coverage")).toObject();
    const auto positioning = quality.value(QStringLiteral("positioning")).toObject();
    const auto seams = quality.value(QStringLiteral("seams")).toObject();
    const auto saturation = quality.value(QStringLiteral("saturation")).toObject();
    const QString covered = percentText(coverage.value(QStringLiteral("validPercent")).toDouble());
    const QString largestGap = formatted(positioning.value(QStringLiteral("maxResidualPx")).toDouble(), 1);
    const auto visibleSeams = seams.value(QStringLiteral("problematicSeams")).toArray().size();
    const QString saturated = percentText(saturation.value(QStringLiteral("clippedRate")).toDouble() * PERCENT);

    const QString rows =
        tableRow(QStringLiteral("Couverture"), verdictText(coverage, covered + QStringLiteral(" de l’œuvre"))) +
        tableRow(QStringLiteral("Positionnement"),
                 verdictText(positioning, QStringLiteral("écart maximal de %1 px").arg(largestGap))) +
        tableRow(QStringLiteral("Coutures"),
                 verdictText(seams, counted(visibleSeams, QStringLiteral("tronçon visible"),
                                            QStringLiteral("tronçons visibles")))) +
        tableRow(QStringLiteral("Saturation"), verdictText(saturation, saturated + QStringLiteral(" des pixels")));
    return section(QStringLiteral("Contrôle qualité de la mosaïque"), rows);
}

// --- Traitements ---

QString importText(const QJsonObject &report) {
    const auto tiles = report.value(QStringLiteral("tiles")).toArray();
    int rows = 0;
    int columns = 0;
    for (const auto &value : tiles) {
        const auto tile = value.toObject();
        rows = std::max(rows, tile.value(QStringLiteral("row")).toInt() + 1);
        columns = std::max(columns, tile.value(QStringLiteral("column")).toInt() + 1);
    }
    return QStringLiteral("%1 (%2 × %3)")
        .arg(counted(tiles.size(), QStringLiteral("tuile"), QStringLiteral("tuiles")),
             counted(rows, QStringLiteral("ligne"), QStringLiteral("lignes")),
             counted(columns, QStringLiteral("colonne"), QStringLiteral("colonnes")));
}

// Vide si aucune paire n'a été mesurée dans ce sens.
QString meanOverlapText(const QJsonArray &estimates, bool betweenRows) {
    double sum = 0.0;
    int count = 0;
    for (const auto &value : estimates) {
        const auto estimate = value.toObject();
        const auto direction = estimate.value(QStringLiteral("direction")).toString();
        if ((direction == QStringLiteral("Bottom") || direction == QStringLiteral("Top")) != betweenRows)
            continue;
        sum += estimate.value(QStringLiteral("percent")).toDouble();
        ++count;
    }
    if (count == 0)
        return {};
    return formatted(sum / count) +
           (betweenRows ? QStringLiteral(" % entre lignes") : QStringLiteral(" % entre colonnes"));
}

QString overlapText(const QJsonObject &report) {
    const auto estimates = report.value(QStringLiteral("overlapEstimates")).toArray();
    QStringList texts{meanOverlapText(estimates, false), meanOverlapText(estimates, true)};
    texts.removeAll(QString());
    return texts.isEmpty() ? unavailable() : QStringLiteral("En moyenne ") + texts.join(QStringLiteral(", "));
}

QString matchingText(const QJsonObject &result) {
    const auto pairs = result.value(QStringLiteral("pairs"));
    if (!pairs.isDouble())
        return unavailable();
    const qsizetype matched = pairs.toInt();
    const qsizetype failed = result.value(QStringLiteral("failures")).toArray().size();
    return counted(matched, QStringLiteral("paire alignée"), QStringLiteral("paires alignées")) +
           QStringLiteral(" sur ") + formatted(static_cast<double>(matched + failed));
}

QString correctionText(const QJsonObject &result, const TileNames &names) {
    TilePairs corrected;
    insertPairs(corrected, result, QStringLiteral("correctedPairs"));
    if (corrected.empty())
        return QStringLiteral("Aucune");
    return counted(static_cast<qsizetype>(corrected.size()), QStringLiteral("paire"), QStringLiteral("paires")) +
           QStringLiteral(" : ") + pairList(names, corrected);
}

QString intensityText(const QJsonObject &result) {
    const auto method = result.value(QStringLiteral("method")).toString();
    if (method == QStringLiteral("gain"))
        return QStringLiteral("Un gain par tuile");
    if (method == QStringLiteral("gain-and-field"))
        return QStringLiteral("Un gain par tuile et une correction d’éclairage commune");
    return method.isEmpty() ? unavailable() : method;
}

QSize mosaicSize(const QJsonObject &report) {
    const auto mosaic = report.value(QStringLiteral("mosaic")).toObject();
    return {mosaic.value(QStringLiteral("width")).toInt(), mosaic.value(QStringLiteral("height")).toInt()};
}

QString outcomeText(const ReportStep &step, const QJsonObject &report, const TileNames &names) {
    if (step.name == QStringLiteral("import"))
        return importText(report);
    if (step.name == QStringLiteral("overlap-estimation"))
        return overlapText(report);
    if (step.name == QStringLiteral("phase-correlation") || step.name == QStringLiteral("sift") ||
        step.name == QStringLiteral("lightglue"))
        return matchingText(step.result);
    if (step.name == QStringLiteral("vote-2d"))
        return counted(step.result.value(QStringLiteral("removed")).toInt(), QStringLiteral("paire écartée"),
                       QStringLiteral("paires écartées"));
    if (step.name == QStringLiteral("manual-matches"))
        return correctionText(step.result, names);
    if (step.name == QStringLiteral("intensity-correction"))
        return intensityText(step.result);
    if (step.name == QStringLiteral("fusion"))
        return QStringLiteral("Mosaïque de ") + sizeText(mosaicSize(report));
    return QStringLiteral("Effectué");
}

// L'export et la vérification finale ont chacun leur section.
QString stepsHtml(const ReportSteps &steps, const QJsonObject &report, const TileNames &names) {
    QString rows;
    for (const auto &step : steps)
        if (step.name != QStringLiteral("export") && step.name != QStringLiteral("final-verification"))
            rows += tableRow(FrontendUtils::stepDisplayName(step.name.toStdString()), outcomeText(step, report, names));
    return rows.isEmpty() ? QString() : section(QStringLiteral("Traitements appliqués"), rows);
}

QString tilesHtml(const QJsonObject &report) {
    const auto tiles = report.value(QStringLiteral("tiles")).toArray();
    if (tiles.isEmpty())
        return {};
    QString html = QStringLiteral("<details><summary>Liste des tuiles (%1)</summary><table><thead><tr><th>Ligne</th>"
                                  "<th>Colonne</th><th>Fichier</th></tr></thead><tbody>")
                       .arg(tiles.size());
    for (const auto &value : tiles) {
        const auto tile = value.toObject();
        html += QStringLiteral("<tr><td>%1</td><td>%2</td><td>")
                    .arg(tile.value(QStringLiteral("row")).toInt() + 1)
                    .arg(tile.value(QStringLiteral("column")).toInt() + 1) +
                escaped(QFileInfo(tile.value(QStringLiteral("source")).toString()).fileName()) +
                QStringLiteral("</td></tr>");
    }
    return html + QStringLiteral("</tbody></table></details>");
}

// --- Image exportée ---

QString tiffColorText(const QJsonObject &metadata) {
    const int photometric = metadata.value(QStringLiteral("photometric")).toInt(-1);
    const QString bits = QStringLiteral("%1 bits").arg(metadata.value(QStringLiteral("bitsPerSample")).toInt());
    if (photometric == PHOTOMETRIC_RGB)
        return QStringLiteral("RVB, ") + bits + QStringLiteral(" par canal");
    if (photometric == PHOTOMETRIC_MINISBLACK || photometric == PHOTOMETRIC_MINISWHITE)
        return QStringLiteral("Niveaux de gris, ") + bits;
    return bits + QStringLiteral(" par canal");
}

QString tiffRows(const QJsonObject &metadata) {
    if (metadata.isEmpty())
        return {};
    if (metadata.contains(QStringLiteral("error")))
        return tableRow(QStringLiteral("Caractéristiques du TIFF"), QStringLiteral("Lecture impossible"));
    const bool hasProfile = metadata.value(QStringLiteral("iccPresent")).toBool();
    return tableRow(QStringLiteral("Couleurs"), tiffColorText(metadata)) +
           tableRow(QStringLiteral("Profil ICC"), hasProfile ? QStringLiteral("Présent") : QStringLiteral("Absent"));
}

// Taille du fichier écrit : celle annoncée par l'export (JPEG réduit), sinon lue dans le TIFF, sinon déduite.
QSize exportedSize(const FrontendNs::AssemblyReportExport &exportInfo, const QJsonObject &report) {
    if (!exportInfo.writtenSize.isEmpty())
        return exportInfo.writtenSize;
    const QSize tiffSize(exportInfo.tiffMetadata.value(QStringLiteral("width")).toInt(),
                         exportInfo.tiffMetadata.value(QStringLiteral("height")).toInt());
    if (!tiffSize.isEmpty())
        return tiffSize;
    return exportInfo.crop.isValid() ? exportInfo.crop.size() : mosaicSize(report);
}

QString exportHtml(const FrontendNs::AssemblyReportExport &exportInfo, const QJsonObject &report) {
    const QRect &crop = exportInfo.crop;
    QString cropText = QStringLiteral("Aucun");
    if (crop.isValid())
        cropText = QStringLiteral("%1, à partir de X = %2 et Y = %3 dans la mosaïque")
                       .arg(sizeText(crop.size()), formatted(crop.x()), formatted(crop.y()));
    return section(QStringLiteral("Image exportée"),
                   tableRow(QStringLiteral("Fichier"), QFileInfo(exportInfo.imageFile).fileName()) +
                       tableRow(QStringLiteral("Format"), exportInfo.format) +
                       tableRow(QStringLiteral("Dimensions"), sizeText(exportedSize(exportInfo, report))) +
                       tableRow(QStringLiteral("Recadrage"), cropText) + tiffRows(exportInfo.tiffMetadata));
}

// --- Document ---

QString documentStartHtml() {
    return QStringLiteral("<!doctype html><html lang=\"fr\"><head>"
                          "<meta charset=\"utf-8\">"
                          "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                          "<title>Rapport d’assemblage Polyptik</title>"
                          "<style>"
                          "body{font-family:Segoe UI,Arial,sans-serif;color:#24313b;"
                          "background:#f3f5f7;margin:0;padding:32px;line-height:1.55}"
                          "main{max-width:820px;margin:auto;background:white;padding:32px;"
                          "border:1px solid #dce2e7;border-radius:8px}"
                          "h1{margin:0;color:#174966}h2{margin:32px 0 8px;color:#174966;font-size:19px}"
                          ".muted{color:#5c6b76;margin:4px 0 24px}"
                          "table{border-collapse:collapse;width:100%;font-size:14px}"
                          "th,td{border-bottom:1px solid #dce2e7;padding:8px;text-align:left;"
                          "vertical-align:top;overflow-wrap:anywhere}"
                          "tbody th{width:36%;font-weight:600}"
                          "details{margin-top:32px}summary{cursor:pointer;color:#285d7b}"
                          "li+li{margin-top:8px}"
                          ".notice{margin:0;padding:12px;background:#fff3d9;border-left:4px solid #c38a20}"
                          "ul.notice{padding-left:32px}"
                          ".success{margin:0;padding:12px;background:#e8f4ec;border-left:4px solid #3d8b5a}"
                          "@media print{body{background:white;padding:0}"
                          "main{border:0;padding:0;max-width:none}tr{break-inside:avoid}}"
                          "</style></head><body><main><h1>Rapport d’assemblage</h1>");
}

QString capturedReportHtml(const QJsonObject &report, const FrontendNs::AssemblyReportExport &exportInfo) {
    const ReportSteps steps = readSteps(report);
    const TileNames names = readTileNames(report);
    return issuesHtml(collectIssues(report, steps, names)) + exportHtml(exportInfo, report) + qualityHtml(steps) +
           stepsHtml(steps, report, names) + tilesHtml(report);
}

// --- Métadonnées du TIFF ---

QJsonObject readTiffTags(TIFF *tiff) {
    QJsonObject metadata;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint16_t bits = 0;
    std::uint16_t photometric = 0;
    std::uint32_t profileSize = 0;
    void *profileData = nullptr;

    if (TIFFGetField(tiff, TIFFTAG_IMAGEWIDTH, &width))
        metadata.insert(QStringLiteral("width"), static_cast<double>(width));
    if (TIFFGetField(tiff, TIFFTAG_IMAGELENGTH, &height))
        metadata.insert(QStringLiteral("height"), static_cast<double>(height));
    if (TIFFGetFieldDefaulted(tiff, TIFFTAG_BITSPERSAMPLE, &bits))
        metadata.insert(QStringLiteral("bitsPerSample"), bits);
    if (TIFFGetField(tiff, TIFFTAG_PHOTOMETRIC, &photometric))
        metadata.insert(QStringLiteral("photometric"), photometric);
    const bool hasProfile = TIFFGetField(tiff, TIFFTAG_ICCPROFILE, &profileSize, &profileData) != 0;
    metadata.insert(QStringLiteral("iccPresent"), hasProfile && profileSize > 0);
    return metadata;
}

} // namespace

namespace FrontendNs {

QJsonObject readReportTiffMetadata(const QString &imagePath) {
    const QString suffix = QFileInfo(imagePath).suffix();
    if (suffix.compare(QStringLiteral("tif"), Qt::CaseInsensitive) != 0 &&
        suffix.compare(QStringLiteral("tiff"), Qt::CaseInsensitive) != 0)
        return {};
    const auto path = IONs::pathFromUtf8(imagePath.toStdString());
    const std::unique_ptr<TIFF, decltype(&TIFFClose)> tiff(IONs::openTiff(path, "r"), &TIFFClose);
    if (!tiff)
        return {{QStringLiteral("error"), QStringLiteral("Lecture du TIFF impossible.")}};
    return readTiffTags(tiff.get());
}

QString buildAssemblyReportHtml(const QString &snapshotJson, const AssemblyReportExport &exportInfo) {
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(snapshotJson.toUtf8(), &error);
    const QJsonObject report = document.object();
    const bool available = error.error == QJsonParseError::NoError && document.isObject() &&
                           report.value(QStringLiteral("schemaVersion")).toInt() == 1;

    QString html = documentStartHtml() + QStringLiteral("<p class=\"muted\">Projet : ") +
                   escaped(exportInfo.projectName);
    if (available)
        html += QStringLiteral("<br>Assemblage calculé le ") +
                escaped(readableDate(report.value(QStringLiteral("capturedAtUtc")).toString()));
    html += QStringLiteral("<br>Rapport généré le ") +
            escaped(readableDate(QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs))) + QStringLiteral("</p>");

    html += available ? capturedReportHtml(report, exportInfo)
                      : QStringLiteral("<p class=\"notice\">Données de traitement non disponibles : "
                                       "seule l’image exportée est décrite.</p>") +
                            exportHtml(exportInfo, {});
    return html + QStringLiteral("</main></body></html>");
}

} // namespace FrontendNs
