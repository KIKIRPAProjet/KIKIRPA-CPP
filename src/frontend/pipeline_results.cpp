// src/frontend/pipeline_results.cpp
#include "pipeline_results.h"

#include "core/data/mosaic_corners.h"
#include "core/io/unicode_path.h"

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <QFileInfo>
#include <QCoreApplication>
#include <QObject>
#include <QPointF>
#include <QRectF>
#include <QSizeF>
#include <QStringList>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace FrontendNs {

    namespace {

        using PairKey = std::pair<int, int>;
        using FrontendUtils::PairAlignmentInfo;
        using FrontendUtils::PairStatus;

        // Tolérance de simplification des coutures, en pixels de l'aperçu : efface les marches d'escalier du tracé
        // au pixel sans déplacer la ligne de façon visible.
        constexpr double SEAM_SIMPLIFICATION_PX = 0.75;

        // Verdict de l'appariement pour une paire, lu dans le résultat d'un step.
        struct PairVerdict {
            std::string state;   // "fiable", "ambigu", "non_verifie" ou "rejete" (phase-correlation)
            double ncc = -1.0;   // -1 : non mesuré
        };

        struct StepFindings {
            std::map<PairKey, PairVerdict> verdicts;
            std::map<PairKey, std::string> failureReasons;
            std::set<PairKey> correctedPairs;   // corrigées à la main (manual-matches)
            std::map<PairKey, double> rejectedResiduals;   // écartées par absolute-pos : résidu en px
            std::map<PairKey, double> manualConflictResiduals;   // corrections manuelles contredites (absolute-pos) : résidu en px
            std::set<int> isolatedTiles;   // posées sur la grille nominale par absolute-pos, faute de paire fiable
        };

        PairKey pairKey(const nlohmann::json &entry) { return {entry.at("idA").get<int>(), entry.at("idB").get<int>()}; }

        bool hasPairIds(const nlohmann::json &entry) {
            return entry.is_object() && entry.contains("idA") && entry.contains("idB") &&
                   entry.at("idA").is_number_integer() && entry.at("idB").is_number_integer();
        }

        void readVerdicts(const nlohmann::json &result, StepFindings &findings) {
            if (!result.contains("confidence") || !result.at("confidence").is_array()) return;
            for (const nlohmann::json &entry : result.at("confidence")) {
                if (!hasPairIds(entry) || !entry.value("etat", nlohmann::json()).is_string()) continue;
                PairVerdict verdict{entry.at("etat").get<std::string>()};
                if (entry.value("ncc", nlohmann::json()).is_number()) verdict.ncc = entry.at("ncc").get<double>();
                findings.verdicts[pairKey(entry)] = verdict;
            }
        }

        // Première raison d'échec rencontrée pour chaque paire, dans l'ordre des steps.
        void readFailures(const nlohmann::json &result, StepFindings &findings) {
            if (!result.contains("failures") || !result.at("failures").is_array()) return;
            for (const nlohmann::json &entry : result.at("failures")) {
                if (!hasPairIds(entry)) continue;
                const std::string reason = entry.value("reason", std::string());
                findings.failureReasons.emplace(pairKey(entry), reason);
            }
        }

        void readCorrectedPairs(const nlohmann::json &result, StepFindings &findings) {
            if (!result.contains("correctedPairs") || !result.at("correctedPairs").is_array()) return;
            for (const nlohmann::json &entry : result.at("correctedPairs"))
                if (hasPairIds(entry)) findings.correctedPairs.insert(pairKey(entry));
        }

        // Paires d'absolute-pos avec leur résidu : retirées (rejectedPairs, leur mesure contredit les autres, elle n'a
        // pas servi) ou corrections manuelles contredites (manualPairsInConflict, gardées).
        void readPairResiduals(const nlohmann::json &result, const char *key, std::map<PairKey, double> &residuals) {
            if (!result.contains(key) || !result.at(key).is_array()) return;
            for (const nlohmann::json &entry : result.at(key))
                if (hasPairIds(entry) && entry.value("residual", nlohmann::json()).is_number())
                    residuals[pairKey(entry)] = entry.at("residual").get<double>();
        }

        void readIsolatedTiles(const nlohmann::json &result, StepFindings &findings) {
            if (!result.contains("isolatedTiles") || !result.at("isolatedTiles").is_array()) return;
            for (const nlohmann::json &tileId : result.at("isolatedTiles"))
                if (tileId.is_number_integer()) findings.isolatedTiles.insert(tileId.get<int>());
        }

        // Rempli en place plutôt que renvoyé : déplacer des std::map peut lever selon la bibliothèque standard (MSVC),
        // ce que bugprone-exception-escape signale.
        void readStepFindings(const std::vector<nlohmann::json> &stepResults, StepFindings &findings) {
            for (const nlohmann::json &result : stepResults) {
                if (!result.is_object()) continue;
                readVerdicts(result, findings);
                readFailures(result, findings);
                readCorrectedPairs(result, findings);
                readPairResiduals(result, "rejectedPairs", findings.rejectedResiduals);
                readPairResiduals(result, "manualPairsInConflict", findings.manualConflictResiduals);
                readIsolatedTiles(result, findings);
            }
        }

        const DataNs::TileClass *findTile(const DataNs::TileList &tiles, int tileId) {
            for (const auto &tile : tiles)
                if (tile && tile->getId() == tileId) return tile.get();
            return nullptr;
        }

        QString tileName(const DataNs::TileClass *tile, int tileId) {
            if (!tile) return QObject::tr("tuile %1").arg(tileId);
            return QFileInfo(QString::fromStdString(IONs::pathToUtf8(tile->getSource()))).completeBaseName();
        }

        // Images et tailles pleine résolution des deux tuiles, pour dessiner la paire et ses points.
        void attachTiles(PairAlignmentInfo &info, const DataNs::TileClass *tileA, const DataNs::TileClass *tileB) {
            if (tileA) {
                info.imagePathA = QString::fromStdString(IONs::pathToUtf8(tileA->getSource()));
                info.tileSizeA = QSize(tileA->getLevel(0).width, tileA->getLevel(0).height);
            }
            if (tileB) {
                info.imagePathB = QString::fromStdString(IONs::pathToUtf8(tileB->getSource()));
                info.tileSizeB = QSize(tileB->getLevel(0).width, tileB->getLevel(0).height);
            }
        }

        void applyVerdict(PairAlignmentInfo &info, const PairVerdict &verdict) {
            if (verdict.state == "fiable") {
                info.status = PairStatus::Reliable;
                info.statusReason = QObject::tr("corrélation fiable");
            } else if (verdict.state == "rejete") {
                info.status = PairStatus::Failed;
                info.statusReason = QObject::tr("appariement rejeté");
            } else {
                info.status = PairStatus::Dubious;
                info.statusReason = verdict.state == "ambigu" ? QObject::tr("pic de corrélation ambigu")
                                                              : QObject::tr("contrôle de confiance impossible");
            }
        }

        // Sans verdict (SIFT, LightGlue, ou step repris depuis un checkpoint) : une paire présente dans `matches` a servi
        // au positionnement. Peu de points la rend douteuse, pas en échec.
        void softenWithoutVerdict(PairAlignmentInfo &info) {
            if (info.status != PairStatus::Failed || info.totalMatches == 0) return;
            info.status = PairStatus::Dubious;
            info.statusReason = QObject::tr("peu de points (%1) : à vérifier").arg(info.totalMatches);
        }

        QString formatPixels(double value) { return QString::number(value, 'f', 1).replace('.', ','); }

        // Une des deux tuiles a été posée sur la grille nominale (isolatedTiles) : la paire est à vérifier, ou reste en
        // échec, et sa raison le dit. C'est en reliant cette paire à la main que l'opérateur replace la tuile.
        void markIsolation(PairAlignmentInfo &info, const StepFindings &findings) {
            for (const int tileId : {info.tileIndexA, info.tileIndexB}) {
                if (findings.isolatedTiles.count(tileId) == 0) continue;
                if (info.status != PairStatus::Failed) info.status = PairStatus::Dubious;
                const QString isolation = QObject::tr("%1 placée à sa position nominale : aucune paire fiable ne la relie aux autres")
                                              .arg(tileId == info.tileIndexA ? info.tileA : info.tileB);
                info.statusReason = info.statusReason.isEmpty() ? isolation : info.statusReason + QStringLiteral(" ; ") + isolation;
                return;
            }
        }

        // Ce que le positionnement global (absolute-pos) dit de la paire : retirée, correction manuelle contredite par
        // une autre, ou tuile posée sur la grille nominale.
        void applyPositioningFindings(PairAlignmentInfo &info, const StepFindings &findings) {
            const PairKey key{info.tileIndexA, info.tileIndexB};
            // Retirée, correction comprise : la tuile a été placée sans cette mesure.
            const auto rejected = findings.rejectedResiduals.find(key);
            if (rejected != findings.rejectedResiduals.end()) {
                info.status = PairStatus::Dubious;
                info.statusReason = QObject::tr("écartée par le positionnement global : écart de %1 px avec les autres paires")
                                        .arg(formatPixels(rejected->second));
            }
            const auto conflict = findings.manualConflictResiduals.find(key);
            if (conflict != findings.manualConflictResiduals.end()) {
                info.status = PairStatus::Dubious;
                info.statusReason = QObject::tr("correction manuelle en conflit : écart de %1 px avec une autre correction manuelle")
                                        .arg(formatPixels(conflict->second));
            }
            markIsolation(info, findings);
        }

        // NCC ou écart absents (SIFT, LightGlue, reprise) : laissés vides, affichés « non disponible ».
        PairAlignmentInfo matchedPair(int index, const DataNs::PairMatches &pairMatches, const DataNs::TileList &tiles,
                                      const StepFindings &findings, std::optional<double> residualNorm) {
            const DataNs::TileClass *tileA = findTile(tiles, pairMatches.tileIdA);
            const DataNs::TileClass *tileB = findTile(tiles, pairMatches.tileIdB);
            const auto verdict = findings.verdicts.find({pairMatches.tileIdA, pairMatches.tileIdB});
            std::optional<double> ncc;
            if (verdict != findings.verdicts.end() && verdict->second.ncc >= 0.0) ncc = verdict->second.ncc;
            PairAlignmentInfo info = FrontendUtils::pairInfoFromBackend(
                index, tileName(tileA, pairMatches.tileIdA), tileName(tileB, pairMatches.tileIdB), pairMatches, nullptr,
                ncc, residualNorm);
            info.tileIndexA = pairMatches.tileIdA;
            info.tileIndexB = pairMatches.tileIdB;
            attachTiles(info, tileA, tileB);
            if (verdict != findings.verdicts.end()) applyVerdict(info, verdict->second);
            else softenWithoutVerdict(info);
            // Le verdict de l'appariement porte sur les points remplacés : la correction de l'opérateur prime.
            if (findings.correctedPairs.count({pairMatches.tileIdA, pairMatches.tileIdB}) != 0) {
                info.status = PairStatus::Validated;
                info.statusReason = QObject::tr("corrigée à la main");
                info.intervention = QObject::tr("manuelle (%1 point(s))").arg(info.totalMatches);
            }
            applyPositioningFindings(info, findings);
            return info;
        }

        QString directionBetween(const DataNs::TileClass *tileA, const DataNs::TileClass *tileB) {
            if (tileA && tileB && tileA->getBottom() == tileB) return QObject::tr("vertical");
            return QObject::tr("horizontal");
        }

        PairAlignmentInfo failedPair(int index, const PairKey &key, const std::string &reason, const DataNs::TileList &tiles) {
            const DataNs::TileClass *tileA = findTile(tiles, key.first);
            const DataNs::TileClass *tileB = findTile(tiles, key.second);
            PairAlignmentInfo info;
            info.pairIndex = index;
            info.tileIndexA = key.first;
            info.tileIndexB = key.second;
            info.tileA = tileName(tileA, key.first);
            info.tileB = tileName(tileB, key.second);
            info.direction = directionBetween(tileA, tileB);
            info.status = PairStatus::Failed;
            info.statusReason = reason.empty() ? QObject::tr("appariement impossible") : QString::fromStdString(reason);
            info.intervention = QObject::tr("aucune");
            attachTiles(info, tileA, tileB);
            return info;
        }

        bool isListed(const QVector<PairAlignmentInfo> &pairs, const PairKey &key) {
            return std::any_of(pairs.begin(), pairs.end(), [&key](const PairAlignmentInfo &pair) {
                return pair.tileIndexA == key.first && pair.tileIndexB == key.second;
            });
        }

        // Paires d'une tuile avec ses voisines de grille, dans le sens de matches (A à gauche ou au-dessus de B).
        std::vector<PairKey> gridPairsOf(const DataNs::TileClass &tile) {
            std::vector<PairKey> keys;
            if (tile.getLeft() != nullptr) keys.emplace_back(tile.getLeft()->getId(), tile.getId());
            if (tile.getTop() != nullptr) keys.emplace_back(tile.getTop()->getId(), tile.getId());
            if (tile.getRight() != nullptr) keys.emplace_back(tile.getId(), tile.getRight()->getId());
            if (tile.getBottom() != nullptr) keys.emplace_back(tile.getId(), tile.getBottom()->getId());
            return keys;
        }

        // Une tuile isolée dont une paire de grille n'apparaît nulle part (écartée sans raison enregistrée, par vote-2d
        // par exemple) : la paire est ajoutée en échec, pour que l'opérateur puisse la corriger et relier la tuile.
        void appendIsolatedTilePairs(QVector<PairAlignmentInfo> &pairs, const DataNs::TileList &tiles, const StepFindings &findings) {
            for (const int tileId : findings.isolatedTiles) {
                const DataNs::TileClass *tile = findTile(tiles, tileId);
                if (tile == nullptr) continue;
                for (const PairKey &key : gridPairsOf(*tile)) {
                    if (isListed(pairs, key)) continue;
                    PairAlignmentInfo info = failedPair(static_cast<int>(pairs.size()), key, std::string(), tiles);
                    info.statusReason.clear();
                    markIsolation(info, findings);
                    pairs.append(info);
                }
            }
        }

        std::map<PairKey, double> residualNorms(const std::vector<DataNs::PairResidual> &residuals) {
            std::map<PairKey, double> norms;
            for (const DataNs::PairResidual &residual : residuals) norms[{residual.tileIdA, residual.tileIdB}] = residual.residualNorm;
            return norms;
        }

        struct SeamEdge {
            int first = 0;
            int second = 0;
            bool used = false;
        };

        struct SeamGraph {
            int stride = 0;
            std::vector<SeamEdge> edges;
            std::map<int, std::vector<std::size_t>> incident;

            void addEdge(int first, int second) {
                const std::size_t index = edges.size();
                edges.push_back({first, second, false});
                incident[first].push_back(index);
                incident[second].push_back(index);
            }
        };

        // Arêtes entre deux pixels voisins appartenant à des tuiles différentes (sommets de la grille).
        SeamGraph buildSeamGraph(const cv::Mat &labels) {
            SeamGraph graph{labels.cols + 1, {}, {}};
            for (int row = 0; row < labels.rows; ++row) {
                for (int column = 0; column < labels.cols; ++column) {
                    const int label = labels.at<int>(row, column);
                    if (label < 0) continue;
                    const int bottomRight = (row + 1) * graph.stride + (column + 1);
                    if (column + 1 < labels.cols && labels.at<int>(row, column + 1) >= 0 &&
                        labels.at<int>(row, column + 1) != label)
                        graph.addEdge(row * graph.stride + (column + 1), bottomRight);
                    if (row + 1 < labels.rows && labels.at<int>(row + 1, column) >= 0 &&
                        labels.at<int>(row + 1, column) != label)
                        graph.addEdge((row + 1) * graph.stride + column, bottomRight);
                }
            }
            return graph;
        }

        // Contour extérieur et trous ensemble : fillPoly remplit en pair-impair, les trous restent vides.
        std::vector<std::vector<cv::Point>> scaledContours(const DataNs::TileTerritory &territory, std::size_t polygonIndex,
                                                           double scale) {
            std::vector<std::vector<cv::Point>> contours{territory.polygons[polygonIndex]};
            if (polygonIndex < territory.holes.size())
                contours.insert(contours.end(), territory.holes[polygonIndex].begin(), territory.holes[polygonIndex].end());
            for (auto &contour : contours)
                for (cv::Point &point : contour) point = cv::Point(cvRound(point.x * scale), cvRound(point.y * scale));
            return contours;
        }

        std::vector<cv::Point> traceSeamChain(SeamGraph &graph, int startVertex, std::size_t firstEdge) {
            std::vector<cv::Point> chain{{startVertex % graph.stride, startVertex / graph.stride}};
            int current = startVertex;
            std::size_t edgeIndex = firstEdge;
            while (true) {
                SeamEdge &edge = graph.edges[edgeIndex];
                edge.used = true;
                current = (edge.first == current) ? edge.second : edge.first;
                chain.emplace_back(current % graph.stride, current / graph.stride);
                const auto &neighbours = graph.incident[current];
                if (neighbours.size() != 2) break;
                const std::size_t nextEdge = (neighbours[0] == edgeIndex) ? neighbours[1] : neighbours[0];
                if (graph.edges[nextEdge].used) break;
                edgeIndex = nextEdge;
            }
            return chain;
        }

        void appendSeamLine(const std::vector<cv::Point> &chain, QVector<QPolygonF> &lines) {
            if (chain.size() < 2) return;
            std::vector<cv::Point> simplified;
            cv::approxPolyDP(chain, simplified, SEAM_SIMPLIFICATION_PX, false);
            QPolygonF line;
            for (const cv::Point &point : simplified) line << QPointF(point.x, point.y);
            lines.append(line);
        }

        void addScaledPolygon(QPainterPath &path, const std::vector<cv::Point> &contour, double scale) {
            if (contour.size() < 2) return;
            QPolygonF polygon;
            for (const cv::Point &point : contour) polygon << QPointF(point.x * scale, point.y * scale);
            if (polygon.front() != polygon.back()) polygon << polygon.front();
            path.addPolygon(polygon);
        }

    }

    QVector<ResultTile> buildResultTiles(const DataNs::TileList &tiles) {
        QVector<ResultTile> results;
        for (const auto &tile : tiles) {
            if (!tile) continue;
            results.append({tile->getId(), tileName(tile.get(), tile->getId()),
                            QString::fromStdString(IONs::pathToUtf8(tile->getSource())),
                            QSize(tile->getLevel(0).width, tile->getLevel(0).height), tile->getGridRow(),
                            tile->getGridColumn()});
        }
        return results;
    }

    QVector<FrontendUtils::PairAlignmentInfo> buildPairInfos(const DataNs::TileList &tiles,
                                                             const std::vector<DataNs::PairMatches> &matches,
                                                             const std::vector<nlohmann::json> &stepResults,
                                                             const std::vector<DataNs::PairResidual> &residuals) {
        StepFindings findings;
        readStepFindings(stepResults, findings);
        const std::map<PairKey, double> norms = residualNorms(residuals);
        QVector<PairAlignmentInfo> pairs;
        for (const DataNs::PairMatches &pairMatches : matches) {
            const auto norm = norms.find({pairMatches.tileIdA, pairMatches.tileIdB});
            pairs.append(matchedPair(static_cast<int>(pairs.size()), pairMatches, tiles, findings,
                                     norm != norms.end() ? std::optional<double>(norm->second) : std::nullopt));
        }
        for (const auto &[key, reason] : findings.failureReasons) {
            if (isListed(pairs, key)) continue;
            pairs.append(failedPair(static_cast<int>(pairs.size()), key, reason, tiles));
            markIsolation(pairs.back(), findings);
        }
        appendIsolatedTilePairs(pairs, tiles, findings);
        return pairs;
    }

    void attachOverlapEstimates(QVector<PairAlignmentInfo> &pairs, const DataNs::OverlapEstimates &estimates) {
        const auto toQRect = [](const cv::Rect &area) { return QRect(area.x, area.y, area.width, area.height); };
        for (PairAlignmentInfo &pair : pairs) {
            for (const DataNs::PairOverlapEstimate &estimate : estimates) {
                if (estimate.tileIdA != pair.tileIndexA || estimate.tileIdB != pair.tileIndexB) continue;
                pair.overlapInA = toQRect(estimate.commonAreaInA);
                pair.overlapInB = toQRect(estimate.commonAreaInB);
                if (pair.totalMatches == 0) {
                    pair.dx = estimate.estimate.translationBInA.x;
                    pair.dy = estimate.estimate.translationBInA.y;
                }
            }
        }
    }

    namespace {

        // Raisons connues, reconnues par un mot-clé de leur texte (anglais du backend ou français de l'interface). La
        // première qui correspond l'emporte : les plus précises d'abord.
        struct ReasonText {
            const char *keyword;
            const char *sentence;
        };
        constexpr std::array<ReasonText, 18> REASON_TEXTS = {{
            {"position nominale", QT_TRANSLATE_NOOP("PairOperatorText", "Une des deux tuiles est placée à sa position nominale : aucune paire fiable ne la relie aux autres. Ajoutez des correspondances manuelles pour la replacer.")},
            {"correction manuelle en conflit", QT_TRANSLATE_NOOP("PairOperatorText", "Cette correction manuelle contredit une autre correction manuelle : la position retenue est un compromis entre les deux.")},
            {"positionnement global", QT_TRANSLATE_NOOP("PairOperatorText", "Ce décalage contredit celui des autres paires : il a été écarté du placement des tuiles.")},
            {"different sizes", QT_TRANSLATE_NOOP("PairOperatorText", "Les deux tuiles n'ont pas la même taille : elles ne peuvent pas être comparées.")},
            {"cannot read", QT_TRANSLATE_NOOP("PairOperatorText", "Une des deux images n'a pas pu être lue.")},
            {"not enough common content", QT_TRANSLATE_NOOP("PairOperatorText", "La zone commune contient trop peu de détails (fond noir, reflets, zone uniforme) ou elle est trop petite.")},
            {"outside the rail margin", QT_TRANSLATE_NOOP("PairOperatorText", "Le décalage trouvé est trop loin du recouvrement prévu par la grille.")},
            {"touches the border", QT_TRANSLATE_NOOP("PairOperatorText", "Le décalage trouvé est trop loin du recouvrement prévu par la grille.")},
            {"ambiguous correlation peak", QT_TRANSLATE_NOOP("PairOperatorText", "Aucun décalage net : la zone commune est peu texturée ou répétitive.")},
            {"motif répété", QT_TRANSLATE_NOOP("PairOperatorText", "Le décalage est incertain : la zone commune contient un motif répété.")},
            {"pic de corrélation ambigu", QT_TRANSLATE_NOOP("PairOperatorText", "Le décalage est incertain : plusieurs positions conviennent presque aussi bien.")},
            {"aucun point local fiable", QT_TRANSLATE_NOOP("PairOperatorText", "Aucun point de contrôle fiable dans la zone commune (zone sans texture ou bruitée).")},
            {"patchs locaux peu ressemblants", QT_TRANSLATE_NOOP("PairOperatorText", "Les deux tuiles se ressemblent peu une fois superposées (fond sombre ou bruit).")},
            {"contrôle NCC faible", QT_TRANSLATE_NOOP("PairOperatorText", "Les deux tuiles se ressemblent peu une fois superposées.")},
            {"points locaux en désaccord", QT_TRANSLATE_NOOP("PairOperatorText", "Les points de contrôle ne sont pas d'accord avec le décalage mesuré.")},
            {"score de confiance faible", QT_TRANSLATE_NOOP("PairOperatorText", "Les points trouvés sont peu sûrs.")},
            {"peu de points", QT_TRANSLATE_NOOP("PairOperatorText", "Peu de points communs ont été trouvés.")},
            {"nombre de points insuffisant", QT_TRANSLATE_NOOP("PairOperatorText", "Trop peu de points communs ont été trouvés.")},
        }};

        QString translatedReason(const char *sentence) { return QCoreApplication::translate("PairOperatorText", sentence); }

        // Phrase de la raison connue, sinon celle par défaut de l'état.
        QString reasonSentence(const PairAlignmentInfo &pair) {
            for (const ReasonText &reason : REASON_TEXTS)
                if (pair.statusReason.contains(QString::fromUtf8(reason.keyword), Qt::CaseInsensitive))
                    return translatedReason(reason.sentence);
            if (pair.status == PairStatus::Failed) return QObject::tr("Ces deux tuiles n'ont pas pu être reliées.");
            if (pair.status == PairStatus::Dubious) return QObject::tr("La mesure de cette paire est incertaine.");
            return {};
        }

        QString technicalDetails(const PairAlignmentInfo &pair) {
            QStringList lines;
            if (!pair.statusReason.isEmpty()) lines << QObject::tr("Raison donnée par le calcul : %1").arg(pair.statusReason);
            if (pair.totalMatches > 0)
                lines << QObject::tr("Confiance moyenne des points (0 à 1) : %1")
                             .arg(QString::number(pair.meanConfidence, 'f', 2).replace('.', ','));
            lines << QObject::tr("NCC, ressemblance de la zone commune (-1 à 1) : %1").arg(FrontendUtils::formatMeasure(pair.nccScore, 2));
            return lines.join(QLatin1Char('\n'));
        }

    }

    PairOperatorText describePairForOperator(const PairAlignmentInfo &pair) {
        PairOperatorText text{QString(), QString(), technicalDetails(pair)};
        switch (pair.status) {
        case PairStatus::Failed:
            text.state = QObject::tr("Échec");
            text.explanation = reasonSentence(pair) + QObject::tr(" Saisissez le décalage avec « Corriger… ».");
            break;
        case PairStatus::Dubious:
            text.state = QObject::tr("À vérifier");
            text.explanation = reasonSentence(pair) + QObject::tr(" Vérifiez la superposition, puis validez ou corrigez.");
            break;
        case PairStatus::Validated:
            text.state = QObject::tr("Validée");
            text.explanation = pair.statusReason.contains(QStringLiteral("main"))
                                   ? QObject::tr("Corrigée à la main : le calcul utilise le décalage saisi.")
                                   : QObject::tr("Validée par l'opérateur.");
            break;
        case PairStatus::Reliable:
            text.state = QObject::tr("Fiable");
            text.explanation = QObject::tr("Les deux tuiles se superposent correctement.");
            break;
        }
        return text;
    }

    ManualCorrection manualCorrectionFor(const PairAlignmentInfo &pair, double dx, double dy) {
        const QPointF offset(dx, dy);
        const QRectF common = QRectF(QPointF(0, 0), QSizeF(pair.tileSizeA)) & QRectF(offset, QSizeF(pair.tileSizeB));
        const QPointF pointInA = common.isEmpty() ? offset : common.center();
        const QPointF pointInB = pointInA - offset;
        return {pair.tileIndexA, pair.tileIndexB, {{pointInA.x(), pointInA.y()}}, {{pointInB.x(), pointInB.y()}}};
    }

    namespace {

        bool isSamePair(const ManualCorrection &existing, int tileIdA, int tileIdB) {
            return (existing.tileIdA == tileIdA && existing.tileIdB == tileIdB) ||
                   (existing.tileIdA == tileIdB && existing.tileIdB == tileIdA);
        }

    }

    std::vector<ManualCorrection> withoutCorrection(std::vector<ManualCorrection> corrections, int tileIdA, int tileIdB) {
        corrections.erase(
            std::remove_if(corrections.begin(), corrections.end(), [tileIdA, tileIdB](const ManualCorrection &existing) {
                return isSamePair(existing, tileIdA, tileIdB);
            }),
            corrections.end());
        return corrections;
    }

    std::vector<ManualCorrection> withCorrection(std::vector<ManualCorrection> corrections, const ManualCorrection &correction) {
        corrections = withoutCorrection(std::move(corrections), correction.tileIdA, correction.tileIdB);
        corrections.push_back(correction);
        return corrections;
    }

    // Chaque arête entre deux tuiles différentes est parcourue une seule fois, de jonction en jonction (sans aller-retour).
    SeamLines buildSeamLines(const std::vector<DataNs::TileTerritory> &territories, const QSize &previewSize,
                             double previewScale) {
        if (territories.empty() || previewSize.isEmpty() || !(previewScale > 0.0)) return {};
        cv::Mat labels(previewSize.height(), previewSize.width(), CV_32SC1, cv::Scalar(-1));
        for (const DataNs::TileTerritory &territory : territories)
            for (std::size_t polygonIndex = 0; polygonIndex < territory.polygons.size(); ++polygonIndex)
                cv::fillPoly(labels, scaledContours(territory, polygonIndex, previewScale), cv::Scalar(territory.tileIndex));
        SeamGraph graph = buildSeamGraph(labels);
        SeamLines seams{previewSize, {}};
        for (const auto &[vertex, edges] : graph.incident) {
            if (edges.size() == 2) continue;
            for (std::size_t edgeIndex : edges)
                if (!graph.edges[edgeIndex].used) appendSeamLine(traceSeamChain(graph, vertex, edgeIndex), seams.lines);
        }
        for (std::size_t edgeIndex = 0; edgeIndex < graph.edges.size(); ++edgeIndex)
            if (!graph.edges[edgeIndex].used)
                appendSeamLine(traceSeamChain(graph, graph.edges[edgeIndex].first, edgeIndex), seams.lines);
        return seams;
    }

    void attachMosaicPositions(QVector<ResultTile> &tiles, const std::vector<DataNs::TilePositionData> &positions,
                               double previewScale) {
        if (tiles.isEmpty() || positions.empty() || !(previewScale > 0.0)) return;
        std::map<int, cv::Point2d> positionById;
        for (const DataNs::TilePositionData &entry : positions) positionById[entry.tileId] = entry.position;
        std::vector<cv::Point2d> rawPositions;
        std::vector<int> tileIndices;
        for (int i = 0; i < tiles.size(); ++i) {
            const auto found = positionById.find(tiles[i].id);
            if (found == positionById.end()) continue;
            rawPositions.push_back(found->second);
            tileIndices.push_back(i);
        }
        if (rawPositions.empty()) return;
        const std::vector<cv::Point> corners = DataNs::computeMosaicCorners(rawPositions);
        for (std::size_t k = 0; k < tileIndices.size(); ++k) {
            ResultTile &tile = tiles[tileIndices[k]];
            tile.mosaicRect = QRectF(corners[k].x * previewScale, corners[k].y * previewScale,
                                     tile.size.width() * previewScale, tile.size.height() * previewScale);
        }
    }

    void attachTileTerritories(QVector<ResultTile> &tiles, const std::vector<DataNs::TileTerritory> &territories,
                               double previewScale) {
        if (tiles.isEmpty() || territories.empty() || !(previewScale > 0.0)) return;
        for (ResultTile &tile : tiles) {
            tile.hasTerritory = true;
            tile.territoryClip = QPainterPath();
        }
        for (const DataNs::TileTerritory &territory : territories) {
            if (territory.tileIndex < 0 || territory.tileIndex >= tiles.size()) continue;
            QPainterPath clip;
            clip.setFillRule(Qt::OddEvenFill);
            for (const auto &polygon : territory.polygons) addScaledPolygon(clip, polygon, previewScale);
            for (const auto &polygonHoles : territory.holes)
                for (const auto &hole : polygonHoles) addScaledPolygon(clip, hole, previewScale);
            tiles[territory.tileIndex].territoryClip = std::move(clip);
        }
    }

}
