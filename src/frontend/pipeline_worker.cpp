// src/frontend/pipeline_worker.cpp
#include "pipeline_worker.h"

#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/pipeline/pipeline.h"
#include "core/pipeline/pipeline_builder.h"
#include "core/pipeline/run_state.h"
#include "core/step/data_store.h"
#include "core/io/unicode_path.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tile_pixel_reader.h"
#include "frontendutils.h"
#include "image_layer_loader.h"

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

#include <QPainter>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

namespace {

    // Expression régulière pour décoder les messages backend : "Step X/Y OK", "Step X/Y failed" ou "Step X/Y warning".
    const QRegularExpression STEP_PROGRESS_REGEX(QStringLiteral(R"(^Step\s+(\d+)/(\d+)\s+([A-Za-z]+)\b)"));

    // Largeur cible de la vignette d'aperçu pour préserver les performances de l'UI tout en offrant une grande netteté.
    constexpr int PREVIEW_TARGET_WIDTH = 1200;
    constexpr int COMPLETE_PERCENTAGE = 100;

    // Catégorise le message backend afin de router correctement les filtres dans le LogPanel.
    QString extractSeverity(const QString& message) {
        if (message.startsWith(QStringLiteral("cannot restore checkpoint:"), Qt::CaseInsensitive)) {
            return QStringLiteral("error");
        }
        // Priorité au statut explicite d'étape : un JSON de résultat réussi (ex. SIFT) peut contenir "failed".
        const QRegularExpressionMatch stepMatch = STEP_PROGRESS_REGEX.match(message);
        if (stepMatch.hasMatch()) {
            const QString status = stepMatch.captured(3);
            if (status.compare(QLatin1String("OK"), Qt::CaseInsensitive) == 0) {
                return QStringLiteral("success");
            }
            if (status.compare(QLatin1String("warning"), Qt::CaseInsensitive) == 0) {
                return QStringLiteral("warning");
            }
            if (status.compare(QLatin1String("failed"), Qt::CaseInsensitive) == 0) {
                return QStringLiteral("error");
            }
            return QStringLiteral("info");
        }
        if (message.contains(QStringLiteral("warning"), Qt::CaseInsensitive) ||
            message.contains(QStringLiteral("avertissement"), Qt::CaseInsensitive)) {
            return QStringLiteral("warning");
        }
        if (message.contains(QStringLiteral("failed"), Qt::CaseInsensitive) ||
            message.startsWith(QStringLiteral("error"), Qt::CaseInsensitive) ||
            message.startsWith(QStringLiteral("erreur"), Qt::CaseInsensitive) ||
            message.startsWith(QStringLiteral("Pipeline error"), Qt::CaseInsensitive) ||
            message.startsWith(QStringLiteral("cannot "), Qt::CaseInsensitive)) {
            return QStringLiteral("error");
        }
        return QStringLiteral("info");
    }
    
    // Boîte englobante de l'ensemble des tuiles repositionnées dans le repère absolu.
    struct BoundingBox {
        double minX = std::numeric_limits<double>::max();
        double minY = std::numeric_limits<double>::max();
        double maxX = std::numeric_limits<double>::lowest();
        double maxY = std::numeric_limits<double>::lowest();
        double width() const { return maxX - minX; }
        double height() const { return maxY - minY; }
        bool isValid() const { return width() > 0.0 && height() > 0.0; }
    };

    // Détermine l'étendue totale de la mosaïque à partir des coordonnées calculées par absolute-pos.
    BoundingBox computeBoundingBox(const std::vector<DataNs::TilePositionData>& positions,
                                   const DataNs::TileList& tiles) {
        BoundingBox box;
        // Un checkpoint incohérent peut avoir plus de positions que de tuiles : ne jamais lire au-delà des tuiles.
        for (std::size_t i = 0; i < std::min(positions.size(), tiles.size()); ++i) {
            const auto& pos = positions[i].position;
            const int width = tiles[i]->getLevel(0).width;
            const int height = tiles[i]->getLevel(0).height;
            box.minX = std::min(box.minX, pos.x);
            box.minY = std::min(box.minY, pos.y);
            box.maxX = std::max(box.maxX, pos.x + width);
            box.maxY = std::max(box.maxY, pos.y + height);
        }
        return box;
    }

    // Dessine une tuile redimensionnée à sa position absolue relative sur le canvas de prévisualisation.
    void drawTileOnCanvas(QPainter& painter, const DataNs::TileClass& tile,
                          const cv::Point2d& position, const BoundingBox& box, double scale) {
        QImage tileImage;
        const auto& tiffPath = tile.getTiff();
        if (!tiffPath.empty() && std::filesystem::exists(tiffPath)) {
            // Utilise le TIFF pyramidal : le plus petit niveau encore au moins aussi large que la tuile dessinée.
            // Par le lecteur de tuile : les niveaux sont ceux de TileClass, que le cache porte le niveau 0 ou non.
            const IONs::TilePixelReaderClass reader(tile.getSource(), tiffPath);
            const double drawnWidth = tile.getLevel(0).width * scale;
            int chosenLevel = 0;
            for (int level = DataNs::LEVEL_COUNT - 1; level > 0; --level) {
                if (tile.getLevel(level).width >= drawnWidth) {
                    chosenLevel = level;
                    break;
                }
            }
            cv::Mat levelMat;
            std::string err;
            if (reader.readLevel(chosenLevel, levelMat, err)) {
                tileImage = FrontendUtils::matToQImage(levelMat);
            }
        }

        // Repli sur l'image source si le TIFF pyramidal n'a pas pu être lu
        if (tileImage.isNull()) {
            const QString sourcePath = QString::fromStdString(IONs::pathToUtf8(tile.getSource()));
            const int previewW = qMax(1, static_cast<int>(tile.getLevel(0).width * scale));
            const int previewH = qMax(1, static_cast<int>(tile.getLevel(0).height * scale));
            tileImage = readPreviewImage(sourcePath, QSize(previewW, previewH));
            if (tileImage.isNull()) return;
        }

        const int destX = static_cast<int>((position.x - box.minX) * scale);
        const int destY = static_cast<int>((position.y - box.minY) * scale);
        const int destWidth = static_cast<int>(tile.getLevel(0).width * scale);
        const int destHeight = static_cast<int>(tile.getLevel(0).height * scale);
        painter.drawImage(QRect(destX, destY, destWidth, destHeight), tileImage);
    }

    // Assemble une mosaïque composite basse résolution pour l'émission vers ArtworkCanvas (mode Export).
    QImage renderPositionsMosaic(const std::vector<DataNs::TilePositionData>& positions,
                                 const DataNs::TileList& tiles) {
        if (positions.empty() || positions.size() != tiles.size()) return QImage();

        const BoundingBox box = computeBoundingBox(positions, tiles);
        if (!box.isValid()) return QImage();

        const double scale = static_cast<double>(PREVIEW_TARGET_WIDTH) / box.width();
        const int targetHeight = qMax(100, static_cast<int>(box.height() * scale));

        QImage canvas(PREVIEW_TARGET_WIDTH, targetHeight, QImage::Format_ARGB32_Premultiplied);
        canvas.fill(Qt::black);

        QPainter painter(&canvas);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        for (std::size_t i = 0; i < positions.size(); ++i) {
            drawTileOnCanvas(painter, *tiles[i], positions[i].position, box, scale);
        }
        painter.end();
        return canvas;
    }

    // Solution de repli si le pipeline s'arrête avant le calcul des positions (affiche la première tuile).
    // Bloc de la mosaïque fusionnée (pleine résolution), réduit à `reducedSize`, en RVB 8 bits. Vide si illisible ;
    // `error` dit pourquoi. Un bloc a une taille bornée : la mémoire ne dépend pas de la largeur de la mosaïque.
    cv::Mat readFusedBlock(const IONs::PyramidalTiffReaderClass& reader, const cv::Rect& block, cv::Size reducedSize,
                           std::string& error) {
        cv::Mat pixels;
        if (!reader.readRegion(0, block, pixels, error)) {
            if (error.empty()) error = "lecture du bloc impossible";
            return {};
        }
        if (pixels.channels() != 3) {
            error = "le fichier final n'est pas en RVB";
            return {};
        }
        cv::Mat reduced;
        cv::resize(pixels, reduced, reducedSize, 0, 0, cv::INTER_AREA);
        if (reduced.depth() == CV_16U) reduced.convertTo(reduced, CV_8U, 1.0 / 256.0);
        return reduced.depth() == CV_8U ? reduced : cv::Mat();
    }

    // Aperçu du fichier produit par fusion : territoires découpés par les coutures, intensités corrigées, donc la même
    // image que le TIFF final. Lu par bandes de DataNs::BLOCK_SIZE lignes : la pleine résolution n'est jamais chargée
    // en entier. Image vide si le fichier manque ou est illisible.
    // Aperçu lu depuis un niveau réduit de la pyramide : le plus petit niveau encore au moins aussi large que l'aperçu.
    // Sur une très grande mosaïque, c'est de loin le chemin le plus léger : la pleine résolution n'est pas relue.
    // Matrice vide si le fichier n'a pas de niveau réduit exploitable ; l'appelant retombe alors sur la lecture par bandes.
    cv::Mat readFusedPreviewFromPyramid(const IONs::PyramidalTiffReaderClass& reader, cv::Size previewSize) {
        std::vector<cv::Size> levels;
        std::string error;
        if (!reader.readPyramidDimensions(levels, error) || levels.size() < 2) return {};
        int chosenLevel = 0;
        for (int level = static_cast<int>(levels.size()) - 1; level > 0; --level) {
            if (levels[static_cast<std::size_t>(level)].width >= previewSize.width) {
                chosenLevel = level;
                break;
            }
        }
        if (chosenLevel == 0) return {};
        cv::Mat pixels;
        if (!reader.readLevel(chosenLevel, pixels, error) || pixels.channels() != 3) return {};
        cv::Mat reduced;
        cv::resize(pixels, reduced, previewSize, 0, 0, cv::INTER_AREA);
        if (reduced.depth() == CV_16U) reduced.convertTo(reduced, CV_8U, 1.0 / 256.0);
        return reduced.depth() == CV_8U ? reduced : cv::Mat();
    }

    // Côté (en pixels pleine résolution) des blocs lus pour l'aperçu quand la pyramide ne suffit pas : ~25 Mo en RVB 16 bits.
    constexpr int PREVIEW_READ_BLOCK = 2048;

    // Taille de l'aperçu de la mosaïque fusionnée ; vide si la taille de la fusion est inconnue. Même réduction que
    // renderFusedMosaicPreview : les coutures restent à l'échelle de l'image affichée même sans aperçu.
    cv::Size fusedPreviewSize(const cv::Size& canvasSize) {
        if (canvasSize.width <= 0 || canvasSize.height <= 0) return {};
        const double scale = std::min(1.0, static_cast<double>(PREVIEW_TARGET_WIDTH) / canvasSize.width);
        return {std::max(1, cvRound(canvasSize.width * scale)), std::max(1, cvRound(canvasSize.height * scale))};
    }

    // `failure` reçoit la raison quand l'image retournée est vide.
    QImage renderFusedMosaicPreview(const DataNs::Mosaic& mosaic, std::string& failure) {
        const cv::Size size = mosaic.canvasSize;
        if (size.width <= 0 || size.height <= 0) {
            failure = "dimensions de la mosaïque inconnues";
            return {};
        }
        if (!std::filesystem::exists(mosaic.imagePath)) {
            failure = "fichier final introuvable : " + IONs::pathToUtf8(mosaic.imagePath);
            return {};
        }
        const double scale = std::min(1.0, static_cast<double>(PREVIEW_TARGET_WIDTH) / size.width);
        const cv::Size previewSize(std::max(1, cvRound(size.width * scale)), std::max(1, cvRound(size.height * scale)));
        const IONs::PyramidalTiffReaderClass reader(mosaic.imagePath);
        try {
            const cv::Mat fromPyramid = readFusedPreviewFromPyramid(reader, previewSize);
            if (!fromPyramid.empty())
                return QImage(fromPyramid.data, fromPyramid.cols, fromPyramid.rows, static_cast<int>(fromPyramid.step),
                              QImage::Format_RGB888).copy();
        } catch (const std::exception&) {
            // Mémoire insuffisante ou lecture impossible : on essaie la lecture par blocs ci-dessous.
        }
        try {
            // Lecture par blocs de PREVIEW_READ_BLOCK px : jamais une bande pleine largeur, qui dépasse la mémoire
            // sur une très grande mosaïque. Les bords de blocs sont arrondis de la même façon des deux côtés : pas de trou.
            cv::Mat preview(previewSize, CV_8UC3, cv::Scalar::all(0));
            for (int top = 0; top < size.height; top += PREVIEW_READ_BLOCK) {
                const int bottom = std::min(size.height, top + PREVIEW_READ_BLOCK);
                const int previewTop = std::min(previewSize.height, cvRound(top * scale));
                const int previewBottom = std::min(previewSize.height, cvRound(bottom * scale));
                if (previewBottom <= previewTop) continue;
                for (int left = 0; left < size.width; left += PREVIEW_READ_BLOCK) {
                    const int right = std::min(size.width, left + PREVIEW_READ_BLOCK);
                    const int previewLeft = std::min(previewSize.width, cvRound(left * scale));
                    const int previewRight = std::min(previewSize.width, cvRound(right * scale));
                    if (previewRight <= previewLeft) continue;
                    std::string error;
                    const cv::Mat reduced = readFusedBlock(reader, cv::Rect(left, top, right - left, bottom - top),
                                                           cv::Size(previewRight - previewLeft, previewBottom - previewTop), error);
                    if (reduced.empty()) {
                        failure = error.empty() ? "lecture du fichier final impossible" : error;
                        return {};
                    }
                    reduced.copyTo(preview(cv::Rect(previewLeft, previewTop, previewRight - previewLeft, previewBottom - previewTop)));
                }
            }
            // Le fichier est en RVB (TiledTiffWriterClass), sans conversion à la lecture.
            return QImage(preview.data, preview.cols, preview.rows, static_cast<int>(preview.step), QImage::Format_RGB888).copy();
        } catch (const std::exception& exception) {
            failure = std::string("mémoire insuffisante ou lecture impossible : ") + exception.what();
            return {};
        }
    }

    // Largeur pleine résolution de la mosaïque montrée par l'aperçu : celle de la fusion, sinon la boîte des tuiles
    // positionnées (renderPositionsMosaic). Les territoires sont dans ce repère (DataNs::computeMosaicCorners). 0 si
    // aucune des deux n'est connue.
    double previewReferenceWidth(const StepNs::DataStoreClass& dataStore) {
        if (dataStore.has("mosaic")) return dataStore.get<DataNs::Mosaic>("mosaic").canvasSize.width;
        if (!dataStore.has("positions") || !dataStore.has("tiles")) return 0.0;
        const BoundingBox box = computeBoundingBox(dataStore.get<std::vector<DataNs::TilePositionData>>("positions"),
                                                   dataStore.get<DataNs::TileList>("tiles"));
        return box.isValid() ? box.width() : 0.0;
    }

    // Taille de référence pour les coutures et les positions : celle de l'aperçu, ou à défaut celle qu'il aurait eue. Un
    // aperçu absent (image trop lourde) ne doit pas faire disparaître les coutures : le canevas lit le TIFF final.
    QSize previewSizeOrExpected(const QImage& preview, const StepNs::DataStoreClass& dataStore) {
        if (!preview.isNull()) return preview.size();
        if (!dataStore.has("mosaic")) return {};
        const cv::Size expected = fusedPreviewSize(dataStore.get<DataNs::Mosaic>("mosaic").canvasSize);
        return QSize(expected.width, expected.height);
    }

    QImage renderFallbackPreview(const DataNs::TileList& tiles) {
        if (tiles.empty()) return QImage();
        const auto& firstTile = tiles.front();
        if (!firstTile->getTiff().empty() && std::filesystem::exists(firstTile->getTiff())) {
            const IONs::TilePixelReaderClass reader(firstTile->getSource(), firstTile->getTiff());
            cv::Mat levelMat;
            std::string err;
            const int level = qMin(2, DataNs::LEVEL_COUNT - 1);
            if (reader.readLevel(level, levelMat, err)) {
                const QImage img = FrontendUtils::matToQImage(levelMat);
                if (!img.isNull()) return img;
            }
        }
        const QString firstPath = QString::fromStdString(IONs::pathToUtf8(firstTile->getSource()));
        return readPreviewImage(firstPath, QSize(PREVIEW_TARGET_WIDTH, PREVIEW_TARGET_WIDTH));
    }

    QString extractStepTechnicalName(const StepNs::StepClass& step) {
        const auto& config = step.getConfigJson();
        if (!config.is_object() || !config.contains("name") || !config.at("name").is_string()) {
            return {};
        }
        return QString::fromStdString(config.at("name").get<std::string>());
    }

    QString extractStepErrorText(const StepNs::StepClass& step) {
        const auto result = step.getResult();
        if (!result.is_object() || !result.contains("error") || !result.at("error").is_string()) {
            return {};
        }
        return QString::fromStdString(result.at("error").get<std::string>());
    }

    // Traduit une cause technique backend en explication compréhensible sans exposer le JSON ni la trace brute.
    QString translateFailureReason(const QString& stepTechnicalName, const QString& rawError) {
        if (rawError.contains(QLatin1String("cannot restore checkpoint"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("startFromStep"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("cannot start at"), Qt::CaseInsensitive)) {
            return QObject::tr("Impossible de reprendre le calcul à partir des sauvegardes existantes. Relancez depuis la première étape.");
        }
        if (rawError.contains(QLatin1String("no pair could be measured"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("no pair could be estimated"), Qt::CaseInsensitive)) {
            return QObject::tr("Aucune correspondance fiable n'a pu être trouvée entre les tuiles voisines (points communs insuffisants ou recouvrement imprécis).");
        }
        if (rawError.contains(QLatin1String("no neighboring tile pairs"), Qt::CaseInsensitive)) {
            return QObject::tr("Aucune paire de tuiles voisines n'a été détectée dans la configuration de la grille.");
        }
        if (rawError.contains(QLatin1String("disconnected from the reference"), Qt::CaseInsensitive)) {
            return QObject::tr("Impossible de positionner toutes les tuiles ensemble : au moins une tuile ou un groupe de tuiles n'est relié à la tuile de référence par aucune chaîne d'appariements valides.");
        }
        if (stepTechnicalName == QLatin1String("lightglue") &&
            (rawError.contains(QLatin1String("model"), Qt::CaseInsensitive) ||
             rawError.contains(QLatin1String("onnx"), Qt::CaseInsensitive))) {
            return QObject::tr("Le modèle requis pour l'appariement LightGlue est introuvable ou invalide.");
        }
        if (stepTechnicalName == QLatin1String("manual-matches")) {
            return QObject::tr("Les corrections manuelles d'appariement sont invalides ou désignent des tuiles incompatibles.");
        }
        if (rawError.contains(QLatin1String("cannot open"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("cannot read"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("cannot write"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("cannot create"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("unsupported"), Qt::CaseInsensitive)) {
            return QObject::tr("Un fichier ou une image requis par cette étape est introuvable, illisible ou dans un format non pris en charge.");
        }
        if (rawError.contains(QLatin1String("invalid option"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("invalid parameter"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("DataStore"), Qt::CaseInsensitive)) {
            return QObject::tr("Les paramètres ou les données d'entrée de cette étape sont incomplets ou invalides.");
        }
        return QObject::tr("L'étape n'a pas pu aboutir avec les images ou les réglages actuels.");
    }

}

PipelineWorkerClass::PipelineWorkerClass(QObject* parent)
    : QObject(parent) {
}

PipelineWorkerClass::~PipelineWorkerClass() {
    requestCancel();
}

QString PipelineWorkerClass::classifyLogSeverity(const QString& message) {
    return extractSeverity(message);
}

void PipelineWorkerClass::requestPause() {
    pauseRequested.store(true);
    QMutexLocker locker(&pipelineMutex);
    if (pipeline) pipeline->requestPause();
}

void PipelineWorkerClass::requestCancel() {
    cancelRequested.store(true);
    QMutexLocker locker(&pipelineMutex);
    if (pipeline) pipeline->requestPause();
}

bool PipelineWorkerClass::initializePipeline(const QString& scriptJsonText, const QString& startFromStep, bool skipCompletedSteps, bool isResume) {
    nlohmann::json scriptJson;
    try {
        scriptJson = nlohmann::json::parse(scriptJsonText.toStdString());
        auto builtPipeline = std::make_unique<PipelineNs::PipelineClass>(PipelineNs::buildPipeline(scriptJson));
        {
            QMutexLocker locker(&pipelineMutex);
            pipeline = std::move(builtPipeline);
            if (pauseRequested.load() || cancelRequested.load())
                pipeline->requestPause();
        }
    } catch (const std::exception& exception) {
        emit pipelineFailed(0, QString(), tr("La configuration du pipeline est invalide ou incomplète."));
        emit pipelineFinished(false, tr("Erreur pipeline : %1").arg(exception.what()), QImage());
        return false;
    }

    // Applique les consignes de reprise sur checkpoints (skipCompletedSteps) et de redémarrage ciblé.
    PipelineNs::RunState runState = pipeline->getRunState();
    runState.skipCompletedSteps = skipCompletedSteps;
    if (!startFromStep.isEmpty()) runState.startFromStep = startFromStep.toStdString();

    if (!runState.checkpointDirectory.empty()) {
        namespace fs = std::filesystem;
        const fs::path checkpointDir = fs::absolute(IONs::pathFromUtf8(runState.checkpointDirectory));
        const fs::path statePath = checkpointDir / "run.json";

        // Définit le fichier où le pipeline réécrira le script et l'état après chaque étape
        pipeline->setScriptPath(statePath);

        // En cas de reprise, relit les étapes déjà achevées depuis run.json
        if (isResume && fs::exists(statePath)) {
            std::ifstream input(statePath, std::ios::binary);
            if (input) {
                try {
                    const nlohmann::json stateJson = nlohmann::json::parse(input);
                    if (stateJson.contains("run")) {
                        runState.completedSteps = PipelineNs::RunState::fromJson(stateJson.at("run")).completedSteps;
                    }
                } catch (const std::exception& exception) {
                    emit logMessageReceived(
                        tr("Avertissement lecture run.json : %1").arg(exception.what()),
                        QStringLiteral("warning"));
                }
            }
        }
    }

    pipeline->setRunState(runState);
    return true;
}

void PipelineWorkerClass::handleStepProgress(const PipelineNs::StepProgress& progress) {
    if (progress.totalCount <= 0 || progress.stepCount <= 0 || progress.stepIndex <= 0) {
        return;
    }

    const int stepStartPercent = ((progress.stepIndex - 1) * COMPLETE_PERCENTAGE) / progress.stepCount;
    const int stepEndPercent = (progress.stepIndex * COMPLETE_PERCENTAGE) / progress.stepCount;
    const int stepSpan = stepEndPercent - stepStartPercent;
    const int percentage = qBound(
        0,
        stepStartPercent + (progress.completedCount * stepSpan) / progress.totalCount,
        COMPLETE_PERCENTAGE);

    const QString label = progress.phase == "pyramids"
        ? tr("Préparation des TIFF pyramidaux : %1/%2")
              .arg(progress.completedCount)
              .arg(progress.totalCount)
        : tr("Étape %1/%2 (%3/%4)")
              .arg(progress.stepIndex)
              .arg(progress.stepCount)
              .arg(progress.completedCount)
              .arg(progress.totalCount);

    emit stepProgressChanged(progress.stepIndex, label, percentage);
}

void PipelineWorkerClass::handleLogMessage(const QString& message, int totalSteps) {
    const QString severity = extractSeverity(message);
    if (severity == QLatin1String("error")) {
        lastErrorLog = message;
    }

    emit logMessageReceived(message, severity);

    // Décode le format standard des messages backend : "Step X/Y OK" ou "Step X/Y failed"
    // La progression n'est pas temporisée : elle reflète l'achèvement effectif de chaque algorithme.
    const QRegularExpressionMatch match = STEP_PROGRESS_REGEX.match(message);
    if (!match.hasMatch()) {
        return;
    }

    const int stepIndex = match.captured(1).toInt();
    const int stepCount = match.captured(2).toInt();
    const QString status = match.captured(3);

    emit progressChanged((stepIndex * 100) / qMax(1, stepCount));
    if (status.compare(QLatin1String("OK"), Qt::CaseInsensitive) == 0) {
        const auto& dataStore = pipeline->getDataStore();
        const bool hasPreviewSource = dataStore.has("territories") || dataStore.has("mosaic");
        const QImage preview = hasPreviewSource ? generatePreviewImage() : QImage();
        if (!preview.isNull()) {
            emit intermediatePreviewReady(preview);
        }
        emit resultsReady(collectResults(previewSizeOrExpected(preview, dataStore)));
        emit stepCompleted(stepIndex, stepCount, QString());
        if (stepIndex < stepCount) {
            emit stepStarted(stepIndex + 1, stepCount, QString());
        }
    }
}

void PipelineWorkerClass::emitPipelineFailure(const std::string& executionError) {
    if (!executionError.empty()) {
        const QString rawError = QString::fromStdString(executionError);
        emit pipelineFailed(0, QString(), translateFailureReason(QString(), rawError));
        return;
    }

    // Une erreur de restauration de checkpoint survient avant la boucle des étapes : aucune étape n'a échoué.
    if (lastErrorLog.startsWith(QLatin1String("cannot restore checkpoint:"), Qt::CaseInsensitive)) {
        emit pipelineFailed(0, QString(), translateFailureReason(QString(), lastErrorLog));
        return;
    }

    const auto& steps = pipeline->getSteps();
    const std::size_t failedIndex = pipeline->getRunState().completedSteps.size();
    if (failedIndex >= steps.size()) {
        emit pipelineFailed(0, QString(), translateFailureReason(QString(), lastErrorLog));
        return;
    }

    const auto& failedStep = *steps[failedIndex];
    const QString technicalName = extractStepTechnicalName(failedStep);
    QString rawError = extractStepErrorText(failedStep);
    if (rawError.isEmpty()) {
        rawError = lastErrorLog;
    }
    emit pipelineFailed(static_cast<int>(failedIndex + 1), technicalName,
                        translateFailureReason(technicalName, rawError));
}

void PipelineWorkerClass::processExecutionResult(bool success, const std::string& executionError) {
    if (cancelRequested.load()) {
        emit pipelineCancelled();
        return;
    }

    // Si une pause a été demandée, le pipeline s'arrête proprement avec le statut Paused.
    if (pipeline->getRunState().status == PipelineNs::RunStatus::Paused) {
        const auto& runState = pipeline->getRunState();
        const auto& completed = runState.completedSteps;
        const int count = static_cast<int>(completed.size());
        const QString name = count > 0 ? QString::fromStdString(completed.back()) : QString();
        emit resultsReady(collectResults(QSize()));   // les paires déjà mesurées restent consultables pendant la pause
        emit pipelinePaused(count, name, !runState.startFromStep.empty());
        return;
    }

    if (success) {
        const QImage preview = generatePreviewImage();
        QRectF layerBounds;
        const QVector<ImageLayer> layers = collectImageLayers(layerBounds);
        if (cancelRequested.load()) {
            emit pipelineCancelled();
            return;
        }

        const auto& dataStore = pipeline->getDataStore();
        // Taille attendue si l'aperçu est vide : les coutures restent affichées (issue 330).
        const PipelineResults results = collectResults(previewSizeOrExpected(preview, dataStore));
        if (cancelRequested.load()) {
            emit pipelineCancelled();
            return;
        }

        if (dataStore.has("mosaic")) {
            const auto& mosaic = dataStore.get<DataNs::Mosaic>("mosaic");

            if (!mosaic.imagePath.empty()) {
                emit mosaicFileReady(
                    QString::fromStdString(IONs::pathToUtf8(mosaic.imagePath)));
            }
        }
        emit progressChanged(100);
        emit resultsReady(results);
        emit imageLayersReady(layers, layerBounds);
        emit pipelineFinished(true, QString(), preview);
        return;
    }

    const QString errorText = executionError.empty()
        ? tr("Échec de l'exécution d'une étape du pipeline.")
        : QString::fromStdString(executionError);
    // Après un échec (une tuile non reliée, par exemple), les paires et leurs raisons d'échec aident à comprendre.
    emit resultsReady(collectResults(QSize()));
    emitPipelineFailure(executionError);
    emit pipelineFinished(false, errorText, QImage());
}

void PipelineWorkerClass::runPipeline(const QString& scriptJsonText, const QString& startFromStep, bool skipCompletedSteps, bool isResume) {
    lastErrorLog.clear();

    if (!initializePipeline(scriptJsonText, startFromStep, skipCompletedSteps, isResume)) return;

    const int totalSteps = static_cast<int>(pipeline->getSteps().size());
    emit started();
    emit progressChanged(0);
    if (totalSteps > 0) emit stepStarted(1, totalSteps, QString());

    // Le callback capture les lignes de sortie et les transmet à l'UI sans bloquer le calcul.
    auto logger = [this, totalSteps](const std::string& raw) {
        handleLogMessage(QString::fromStdString(raw), totalSteps);
    };
    // Relaye l'avancement interne d'un step (ex. préparation des pyramides) sans polluer le journal.
    auto stepProgress = [this](const PipelineNs::StepProgress& progress) {
        handleStepProgress(progress);
    };

    bool success = false;
    std::string executionError;
    try {
        if (isResume) {
            // Vérification seule : l'aperçu et les calques ont été publiés au chargement, run() les republiera.
            const std::size_t restoredCount = pipeline->restoreCompletedCheckpoints(logger);
            auto state = pipeline->getRunState();
            // Un fichier supprimé après le dernier run doit faire recalculer son step, pas bloquer la reprise.
            state.completedSteps.resize(restoredCount);
            pipeline->setRunState(state);
        }
        success = pipeline->run(logger, stepProgress);
    } catch (const std::exception& exception) {
        executionError = exception.what();
    }

    processExecutionResult(success, executionError);
}

void PipelineWorkerClass::publishRestoredResults() {
    const QImage preview = generatePreviewImage();
    QRectF layerBounds;
    const auto layers = collectImageLayers(layerBounds);
    const auto& dataStore = pipeline->getDataStore();
    if (dataStore.has("mosaic")) {
        const auto& mosaic = dataStore.get<DataNs::Mosaic>("mosaic");
        if (std::filesystem::is_regular_file(mosaic.imagePath))
            emit mosaicFileReady(QString::fromStdString(IONs::pathToUtf8(mosaic.imagePath)));
    }
    emit resultsReady(collectResults(previewSizeOrExpected(preview, dataStore)));
    emit imageLayersReady(layers, layerBounds);
    emit savedPreviewReady(preview);
}

std::size_t PipelineWorkerClass::restoreResults() {
    const std::size_t count = pipeline->restoreCompletedCheckpoints([this](const std::string& message) {
        const QString text = QString::fromStdString(message);
        emit logMessageReceived(text, extractSeverity(text));
    });
    // Fermeture pendant le chargement : l'aperçu et les calques, les plus longs à construire, ne servent plus.
    if (!cancelRequested.load()) publishRestoredResults();
    const auto total = static_cast<int>(pipeline->getSteps().size());
    emit progressChanged(static_cast<int>(count) * 100 / qMax(1, total));
    return count;
}

void PipelineWorkerClass::loadSavedResults(const QString& scriptJsonText) {
    try {
        auto restored = std::make_unique<PipelineNs::PipelineClass>(
            PipelineNs::buildPipeline(nlohmann::json::parse(scriptJsonText.toStdString())));
        {
            QMutexLocker locker(&pipelineMutex);
            pipeline = std::move(restored);
        }
        const std::size_t count = restoreResults();
        emit savedResultsLoaded(true, count > 0 && count == pipeline->getSteps().size(), QString(),
                                static_cast<int>(count));
    } catch (const std::exception& exception) {
        emit savedResultsLoaded(false, false, QString::fromUtf8(exception.what()), 0);
    }
}

QVector<ImageLayer> PipelineWorkerClass::collectImageLayers(QRectF& bounds)
{
    const auto& dataStore = pipeline->getDataStore();
    if (!dataStore.has("positions") || !dataStore.has("tiles"))
        return {};
    try {
        const auto& tiles = dataStore.get<DataNs::TileList>("tiles");
        const auto& positions = dataStore.get<std::vector<DataNs::TilePositionData>>("positions");
        if (positions.empty())
            return {};
        // L'annulation est vérifiée entre deux tuiles ; processExecutionResult émet ensuite pipelineCancelled.
        auto layers = buildImageLayers(tiles, positions, 3, &bounds, [this]() { return cancelRequested.load(); });
        if (cancelRequested.load())
            return {};
        // Une superposition incomplète montrerait une œuvre trouée sans le dire : Image finale affiche alors la
        // mosaïque fusionnée, qui contient toutes les tuiles.
        if (layers.size() != static_cast<qsizetype>(tiles.size())) {
            emit logMessageReceived(tr("Superposition des tuiles indisponible (tuile en rotation) : "
                                       "la mosaïque fusionnée est affichée."),
                                    QStringLiteral("warning"));
            bounds = QRectF();
            return {};
        }
        return layers;
    } catch (const std::exception& exception) {
        emit logMessageReceived(tr("Impossible de charger les calques TIFF : %1").arg(exception.what()),
                                QStringLiteral("warning"));
    }
    return {};
}

QImage PipelineWorkerClass::generatePreviewImage() {
    if (!pipeline) return QImage();
    const auto& dataStore = pipeline->getDataStore();

    // Priorité à l'image fusionnée : c'est elle que l'export publie.
    if (dataStore.has("mosaic")) {
        try {
            std::string failure;
            const QImage fused = renderFusedMosaicPreview(dataStore.get<DataNs::Mosaic>("mosaic"), failure);
            if (!fused.isNull()) return fused;
            emit logMessageReceived(tr("Avertissement : l'aperçu de la mosaïque finale n'a pas pu être généré (%1). "
                                       "Le fichier final reste disponible.").arg(QString::fromStdString(failure)),
                                    QStringLiteral("warning"));
        } catch (const std::exception& exception) {
            emit logMessageReceived(tr("Avertissement lecture de la mosaïque : %1").arg(exception.what()), QStringLiteral("warning"));
        }
    }

    // Repli : les tuiles entières superposées à leurs positions finales (sans coutures ni correction d'intensité).
    if (dataStore.has("positions") && dataStore.has("tiles")) {
        try {
            const auto& positions = dataStore.get<std::vector<DataNs::TilePositionData>>("positions");
            const auto& tiles = dataStore.get<DataNs::TileList>("tiles");
            const QImage mosaic = renderPositionsMosaic(positions, tiles);
            if (!mosaic.isNull()) return mosaic;
        } catch (const std::exception& exception) {
            emit logMessageReceived(tr("Avertissement rendu mosaïque : %1").arg(exception.what()), QStringLiteral("warning"));
        }
    }

    // Repli : première tuile si seules les tuiles sont présentes sans positionnement.
    if (dataStore.has("tiles")) {
        try {
            return renderFallbackPreview(dataStore.get<DataNs::TileList>("tiles"));
        } catch (const std::exception& exception) {
            emit logMessageReceived(tr("Avertissement rendu de repli : %1").arg(exception.what()), QStringLiteral("warning"));
        }
    }
    return QImage();
}

PipelineResults PipelineWorkerClass::collectResults(const QSize& previewSize) {
    PipelineResults results;
    if (!pipeline) return results;
    const auto& dataStore = pipeline->getDataStore();
    try {
        if (dataStore.has("tiles")) results.tiles = FrontendNs::buildResultTiles(dataStore.get<DataNs::TileList>("tiles"));
        // Sans "matches" (toutes les paires ont échoué), les raisons d'échec des steps donnent quand même les paires.
        if (dataStore.has("tiles")) {
            std::vector<nlohmann::json> stepResults;
            for (const auto& step : pipeline->getSteps()) stepResults.push_back(step->getResult());
            const std::vector<DataNs::PairMatches> noMatches;
            const std::vector<DataNs::PairResidual> noResiduals;
            results.pairs = FrontendNs::buildPairInfos(
                dataStore.get<DataNs::TileList>("tiles"),
                dataStore.has("matches") ? dataStore.get<std::vector<DataNs::PairMatches>>("matches") : noMatches,
                stepResults, dataStore.has("pairResiduals")
                    ? dataStore.get<std::vector<DataNs::PairResidual>>("pairResiduals") : noResiduals);
            if (dataStore.has("overlapEstimates"))
                FrontendNs::attachOverlapEstimates(results.pairs, dataStore.get<DataNs::OverlapEstimates>("overlapEstimates"));
        }
        // Même réduction que l'aperçu : les coutures et les tuiles tombent sur l'image affichée.
        const double mosaicWidth = previewReferenceWidth(dataStore);
        if (!previewSize.isEmpty() && mosaicWidth > 0.0) {
            const double previewScale = static_cast<double>(previewSize.width()) / mosaicWidth;
            if (dataStore.has("positions"))
                FrontendNs::attachMosaicPositions(
                    results.tiles, dataStore.get<std::vector<DataNs::TilePositionData>>("positions"), previewScale);
            if (dataStore.has("territories")) {
                const auto& territories = dataStore.get<std::vector<DataNs::TileTerritory>>("territories");
                FrontendNs::attachTileTerritories(results.tiles, territories, previewScale);
                results.seams = FrontendNs::buildSeamLines(territories, previewSize, previewScale);
            }
        }
    } catch (const std::exception& exception) {
        emit logMessageReceived(tr("Avertissement lecture des résultats : %1").arg(exception.what()), QStringLiteral("warning"));
    }
    return results;
}
