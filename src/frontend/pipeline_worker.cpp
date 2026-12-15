// src/frontend/pipeline_worker.cpp
#include "pipeline_worker.h"
#include "assembly_report.h"

#include "core/data/algorithm_types.h"
#include "core/data/exported_image.h"
#include "core/data/tile.h"
#include "core/data/verification_report.h"
#include "core/pipeline/pipeline.h"
#include "core/pipeline/pipeline_builder.h"
#include "core/pipeline/run_state.h"
#include "core/step/data_store.h"
#include "core/io/file_fingerprint.h"
#include "core/io/unicode_path.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tile_pixel_reader.h"
#include "steps/export_step.h"
#include "frontendutils.h"
#include "image_layer_loader.h"

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

#include <QPainter>
#include <QRegularExpression>

#include <algorithm>
#include <exception>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {

    // Expression régulière pour décoder les messages backend : "Step X/Y OK", "Step X/Y failed" ou "Step X/Y warning".
    const QRegularExpression& stepProgressRegex() {
        static const QRegularExpression expression(QStringLiteral(R"(^Step\s+(\d+)/(\d+)\s+([A-Za-z]+)\b)"));
        return expression;
    }

    // Largeur cible de la vignette d'aperçu pour préserver les performances de l'UI tout en offrant une grande netteté.
    constexpr int PREVIEW_TARGET_WIDTH = 1200;
    constexpr int COMPLETE_PERCENTAGE = 100;

    // Catégorise le message backend afin de router correctement les filtres dans le LogPanel.
    QString extractSeverity(const QString& message) {
        if (message.startsWith(QStringLiteral("cannot restore checkpoint:"), Qt::CaseInsensitive)) {
            return QStringLiteral("error");
        }
        // Priorité au statut explicite d'étape : un JSON de résultat réussi (ex. SIFT) peut contenir "failed".
        const QRegularExpressionMatch stepMatch = stepProgressRegex().match(message);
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
    // Bande de lignes de la mosaïque fusionnée, réduite à `reducedSize`, en RVB 8 bits. Vide si illisible.
    cv::Mat readFusedBand(IONs::PyramidalTiffSessionClass& session, int level, const cv::Rect& band, cv::Size reducedSize) {
        cv::Mat pixels;
        std::string error;
        if (!session.readRegion(level, band, pixels, error) || pixels.channels() != 3) return {};
        cv::Mat reduced;
        cv::resize(pixels, reduced, reducedSize, 0, 0, cv::INTER_AREA);
        if (reduced.depth() == CV_16U) reduced.convertTo(reduced, CV_8U, 1.0 / 256.0);
        return reduced.depth() == CV_8U ? reduced : cv::Mat();
    }

    QImage renderExcludedMaskOverlay(const DataNs::Mosaic& mosaic, const QSize& previewSize) {
        if (previewSize.isEmpty() || mosaic.canvasSize.width <= 0 || mosaic.canvasSize.height <= 0)
            return {};
        if (mosaic.maskPath.empty() || !std::filesystem::exists(mosaic.maskPath))
            throw std::runtime_error("fusion mask TIFF is missing");

        // La hauteur de l'aperçu est déjà arrondie : elle ne doit pas créer une autre échelle de bandes.
        const double scale = static_cast<double>(previewSize.width()) / mosaic.canvasSize.width;
        QImage overlay(previewSize, QImage::Format_ARGB32_Premultiplied);
        overlay.fill(Qt::transparent);
        const QRgb excludedTint = qPremultiply(qRgba(255, 48, 48, 112));
        IONs::PyramidalTiffSessionClass session(mosaic.maskPath);
        std::string openError;
        if (!session.open(openError))
            throw std::runtime_error("cannot read fusion mask TIFF: " + openError);
        for (int top = 0; top < mosaic.canvasSize.height; top += DataNs::BLOCK_SIZE) {
            const cv::Rect band(0, top, mosaic.canvasSize.width,
                                std::min(DataNs::BLOCK_SIZE, mosaic.canvasSize.height - top));
            const int previewTop = std::min(previewSize.height(), cvRound(top * scale));
            const int previewBottom = std::min(previewSize.height(), cvRound(band.br().y * scale));
            if (previewBottom <= previewTop)
                continue;

            cv::Mat mask;
            std::string error;
            if (!session.readRegion(0, band, mask, error) || mask.type() != CV_8UC1)
                throw std::runtime_error("cannot read fusion mask TIFF: " + error);
            cv::Mat reduced;
            cv::resize(mask, reduced, cv::Size(previewSize.width(), previewBottom - previewTop),
                       0.0, 0.0, cv::INTER_NEAREST);
            for (int row = 0; row < reduced.rows; ++row) {
                const std::uint8_t* source = reduced.ptr<std::uint8_t>(row);
                auto* destination = reinterpret_cast<QRgb*>(overlay.scanLine(previewTop + row));
                for (int column = 0; column < reduced.cols; ++column) {
                    if (source[column] == 0)
                        destination[column] = excludedTint;
                }
            }
        }
        return overlay;
    }

    // Aperçu de la mosaïque : privilégie un TIFF pyramidal si disponible (lit le niveau réduit adéquat en une seule
    // ouverture de session) et produit directement un QImage::Format_RGB32 (chemin SIMD de Qt).
    QImage renderFusedMosaicPreview(const DataNs::Mosaic& mosaic,
                                    const std::filesystem::path& preferredPyramidalPath = {}) {
        const cv::Size size = mosaic.canvasSize;
        const std::filesystem::path& sourcePath =
            (!preferredPyramidalPath.empty() && std::filesystem::is_regular_file(preferredPyramidalPath))
                ? preferredPyramidalPath
                : mosaic.imagePath;
        if (size.width <= 0 || size.height <= 0 || !std::filesystem::exists(sourcePath)) return {};
        const double scale = std::min(1.0, static_cast<double>(PREVIEW_TARGET_WIDTH) / size.width);
        const cv::Size previewSize(std::max(1, cvRound(size.width * scale)), std::max(1, cvRound(size.height * scale)));

        IONs::PyramidalTiffSessionClass session(sourcePath);
        std::string error;
        std::vector<cv::Size> dimensions;
        if (!session.readPyramidDimensions(dimensions, error) || dimensions.empty()) return {};

        int selectedLevel = 0;
        cv::Size levelSize = dimensions.front();
        for (std::size_t level = dimensions.size() - 1; level > 0; --level) {
            if (dimensions[level].width >= previewSize.width && dimensions[level].height >= previewSize.height) {
                selectedLevel = static_cast<int>(level);
                levelSize = dimensions[level];
                break;
            }
        }

        const double levelScaleY = static_cast<double>(previewSize.height) / levelSize.height;
        QImage image(previewSize.width, previewSize.height, QImage::Format_RGB32);
        image.fill(Qt::black);
        for (int top = 0; top < levelSize.height; top += DataNs::BLOCK_SIZE) {
            const cv::Rect band(0, top, levelSize.width, std::min(DataNs::BLOCK_SIZE, levelSize.height - top));
            const int previewTop = std::min(previewSize.height, cvRound(top * levelScaleY));
            const int previewBottom = std::min(previewSize.height, cvRound(band.br().y * levelScaleY));
            if (previewBottom <= previewTop) continue;
            const cv::Mat reduced = readFusedBand(session, selectedLevel, band,
                                                  cv::Size(previewSize.width, previewBottom - previewTop));
            if (reduced.empty()) return {};
            for (int row = 0; row < reduced.rows; ++row) {
                const auto* src = reduced.ptr<std::uint8_t>(row);
                auto* dst = reinterpret_cast<QRgb*>(image.scanLine(previewTop + row));
                for (int col = 0; col < reduced.cols; ++col) {
                    const int base = col * 3;
                    dst[col] = qRgb(src[base], src[base + 1], src[base + 2]);
                }
            }
        }
        return image;
    }

    std::filesystem::path exportedTiffPathIfValid(const StepNs::DataStoreClass& dataStore) {
        if (!dataStore.has(StepsNs::EXPORTED_IMAGE_KEY) || !dataStore.has("mosaic")) return {};
        const auto& exported = dataStore.get<DataNs::ExportedImage>(StepsNs::EXPORTED_IMAGE_KEY);
        const auto& mosaic = dataStore.get<DataNs::Mosaic>("mosaic");
        if (exported.format != "tiff" || exported.path.empty() || exported.sourceFingerprint.empty()) return {};
        std::error_code errorCode;
        if (!std::filesystem::is_regular_file(exported.path, errorCode)) return {};
        try {
            if (IONs::computeFileFingerprint(mosaic.imagePath).dump() != exported.sourceFingerprint) return {};
        } catch (const std::exception&) {
            return {};
        }
        return exported.path;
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

    // Avertissements d'un step réussi, une ligne par tuile concernée. Seuls les objets { file, reason } sont lus (import).
    QStringList extractStepWarnings(const StepNs::StepClass& step) {
        QStringList messages;
        const auto result = step.getResult();
        if (!result.is_object() || !result.contains("warnings") || !result.at("warnings").is_array()) {
            return messages;
        }
        for (const auto& warning : result.at("warnings")) {
            if (!warning.is_object() || !warning.contains("file") || !warning.contains("reason")) {
                continue;
            }
            QString message = QObject::tr("Avertissement %1 : %2")
                .arg(QString::fromStdString(warning.value("file", std::string())),
                     QString::fromStdString(warning.value("reason", std::string())));
            if (warning.contains("found") && warning.contains("expected")) {
                message += QObject::tr(" (trouvé : %1, attendu : %2)")
                    .arg(QString::fromStdString(warning.value("found", std::string())),
                         QString::fromStdString(warning.value("expected", std::string())));
            }
            messages.append(message);
        }
        return messages;
    }

    // Traduit une cause technique backend en explication compréhensible sans exposer le JSON ni la trace brute.
    QString translateFailureReason(const QString& stepTechnicalName, const QString& rawError) {
        if (rawError.contains(QLatin1String("cannot restore checkpoint"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("startFromStep"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("cannot start at"), Qt::CaseInsensitive)) {
            return QObject::tr("Impossible de reprendre le calcul à partir des sauvegardes existantes. Relancez depuis la première étape.");
        }
        // overlap-estimation : le message backend est déjà rédigé pour l'utilisateur (paires en cause, recouvrement à
        // augmenter) ; il est affiché tel quel, sans le préfixe technique.
        const QString overlapPrefix = QStringLiteral("overlap-estimation : ");
        if (stepTechnicalName == QLatin1String("overlap-estimation") &&
            rawError.contains(QStringLiteral("le recouvrement n'a pas été trouvé"))) {
            QString message = rawError.startsWith(overlapPrefix) ? rawError.mid(overlapPrefix.size()) : rawError;
            if (!message.isEmpty()) message[0] = message[0].toUpper();
            return message;
        }
        if (rawError.contains(QLatin1String("no pair could be measured"), Qt::CaseInsensitive) ||
            rawError.contains(QLatin1String("no pair could be estimated"), Qt::CaseInsensitive)) {
            return QObject::tr("Aucune correspondance fiable n'a pu être trouvée entre les tuiles voisines (points communs insuffisants ou recouvrement imprécis).");
        }
        if (rawError.contains(QLatin1String("no neighboring tile pairs"), Qt::CaseInsensitive)) {
            return QObject::tr("Aucune paire de tuiles voisines n'a été détectée dans la configuration de la grille.");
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

void PipelineWorkerClass::resetRunCaches() {
    cachedFusedPreview = QImage();
    fusedPreviewCacheValid = false;
    cachedExcludedMaskOverlay = QImage();
    cachedExcludedMaskSize = QSize();
    excludedMaskCacheValid = false;
    cachedSeamLines = SeamLines();
    cachedSeamPreviewSize = QSize();
    seamsCacheValid = false;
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
    const QRegularExpressionMatch match = stepProgressRegex().match(message);
    if (!match.hasMatch()) {
        return;
    }

    const int stepIndex = match.captured(1).toInt();
    const int stepCount = match.captured(2).toInt();
    const QString status = match.captured(3);

    emit progressChanged((stepIndex * 100) / qMax(1, stepCount));
    if (status.compare(QLatin1String("OK"), Qt::CaseInsensitive) == 0) {
        const auto& steps = pipeline->getSteps();
        QString completedStepName;
        if (stepIndex >= 1 && static_cast<std::size_t>(stepIndex) <= steps.size()) {
            const auto& completedStep = *steps[static_cast<std::size_t>(stepIndex - 1)];
            completedStepName = extractStepTechnicalName(completedStep);
            for (const QString& warning : extractStepWarnings(completedStep)) {
                emit logMessageReceived(warning, QStringLiteral("warning"));
            }
        }
        if (completedStepName == QLatin1String("graphcut") ||
            completedStepName == QLatin1String("dynamic-programming-dijkstra")) {
            seamsCacheValid = false;
        } else if (completedStepName == QLatin1String("fusion")) {
            fusedPreviewCacheValid = false;
            excludedMaskCacheValid = false;
        }
        // export ne modifie ni les territoires ni mosaic_image/mask : inutile de tout relire/reconstruire.
        const bool skipIntermediateRebuild = completedStepName == QLatin1String("export");
        if (!skipIntermediateRebuild) {
            const auto& dataStore = pipeline->getDataStore();
            const bool hasPreviewSource = dataStore.has("territories") || dataStore.has("mosaic");
            const QImage preview = hasPreviewSource ? generatePreviewImage() : QImage();
            if (!preview.isNull() && completedStepName != QLatin1String("final-verification")) {
                emit intermediatePreviewReady(preview);
            }
            emit resultsReady(collectResults(preview.size()));
        }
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
    const std::size_t failedIndex = pipeline->getFailedStepIndex();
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

        PipelineResults results = collectResults(preview.size());
        results.assemblyReportJson = collectAssemblyReport();
        if (cancelRequested.load()) {
            emit pipelineCancelled();
            return;
        }

        const auto& dataStore = pipeline->getDataStore();

        if (dataStore.has("mosaic")) {
            const auto& mosaic = dataStore.get<DataNs::Mosaic>("mosaic");

            if (!mosaic.imagePath.empty()) {
                emit mosaicFileReady(
                    QString::fromStdString(IONs::pathToUtf8(mosaic.imagePath)));
            }
        }
        const std::filesystem::path exportedTiff = exportedTiffPathIfValid(dataStore);
        if (!exportedTiff.empty()) {
            emit exportedMosaicFileReady(QString::fromStdString(IONs::pathToUtf8(exportedTiff)));
        }
        emit progressChanged(COMPLETE_PERCENTAGE);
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
    resetRunCaches();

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
        std::size_t restorableStepCount = std::numeric_limits<std::size_t>::max();
        if (isResume) {
            // Vérification seule : l'aperçu et les calques ont été publiés au chargement, run() les republiera.
            // Un fichier supprimé après le dernier run doit faire recalculer son step, pas bloquer la reprise.
            restorableStepCount = pipeline->restoreCompletedCheckpoints(logger);
        }
        success = pipeline->run(logger, stepProgress, restorableStepCount);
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
    const std::filesystem::path exportedTiff = exportedTiffPathIfValid(dataStore);
    if (!exportedTiff.empty())
        emit exportedMosaicFileReady(QString::fromStdString(IONs::pathToUtf8(exportedTiff)));
    emit resultsReady(collectResults(preview.size()));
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
    resetRunCaches();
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
        const DataNs::IntensityCorrection* correction =
            dataStore.has("intensityCorrection")
                ? &dataStore.get<DataNs::IntensityCorrection>("intensityCorrection")
                : nullptr;
        auto layers = buildImageLayers(tiles, positions, 3, &bounds,
                                       [this]() { return cancelRequested.load(); }, correction);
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

    // Priorité à l'image fusionnée (en réutilisant le cache du run courant et, si disponible, le TIFF pyramidal).
    if (dataStore.has("mosaic")) {
        if (fusedPreviewCacheValid && !cachedFusedPreview.isNull())
            return cachedFusedPreview;
        try {
            const auto& mosaic = dataStore.get<DataNs::Mosaic>("mosaic");
            const std::filesystem::path exportedPath = exportedTiffPathIfValid(dataStore);
            QImage fused;
            if (!exportedPath.empty()) {
                fused = renderFusedMosaicPreview(mosaic, exportedPath);
            }
            if (fused.isNull() && (exportedPath.empty() || exportedPath != mosaic.imagePath)) {
                fused = renderFusedMosaicPreview(mosaic);
            }
            if (!fused.isNull()) {
                cachedFusedPreview = fused;
                fusedPreviewCacheValid = true;
                return fused;
            }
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

// Rapport de vérification et taille du canevas : lus à part, ils ne dépendent d'aucun fichier de la mosaïque, qui
// peut avoir été supprimée par l'export (removeMosaicCache).
void PipelineWorkerClass::attachVerification(PipelineResults& results, const StepNs::DataStoreClass& dataStore) {
    if (dataStore.has("mosaic")) {
        const auto& mosaic = dataStore.get<DataNs::Mosaic>("mosaic");
        results.mosaicCanvasSize = QSize(mosaic.canvasSize.width, mosaic.canvasSize.height);
    }
    if (dataStore.has("verificationReport")) {
        results.hasVerification = true;
        results.verificationQuality = dataStore.get<DataNs::VerificationReport>("verificationReport").quality;
    }
}

// Le masque d'exclusion se lit dans mask.tif : son absence n'empêche pas d'afficher le reste des résultats.
void PipelineWorkerClass::attachExcludedMaskOverlay(PipelineResults& results, const StepNs::DataStoreClass& dataStore,
                                                    const QSize& previewSize) {
    if (excludedMaskCacheValid && cachedExcludedMaskSize == previewSize) {
        results.excludedMaskOverlay = cachedExcludedMaskOverlay;
        return;
    }
    try {
        results.excludedMaskOverlay = renderExcludedMaskOverlay(dataStore.get<DataNs::Mosaic>("mosaic"), previewSize);
        cachedExcludedMaskOverlay = results.excludedMaskOverlay;
        cachedExcludedMaskSize = previewSize;
        excludedMaskCacheValid = true;
    } catch (const std::exception& exception) {
        emit logMessageReceived(tr("Avertissement masque d'exclusion : %1").arg(exception.what()), QStringLiteral("warning"));
    }
}

PipelineResults PipelineWorkerClass::collectResults(const QSize& previewSize) {
    PipelineResults results;
    if (!pipeline) return results;
    const auto& dataStore = pipeline->getDataStore();
    attachVerification(results, dataStore);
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
                if (seamsCacheValid && cachedSeamPreviewSize == previewSize) {
                    results.seams = cachedSeamLines;
                } else {
                    results.seams = FrontendNs::buildSeamLines(territories, previewSize, previewScale);
                    cachedSeamLines = results.seams;
                    cachedSeamPreviewSize = previewSize;
                    seamsCacheValid = true;
                }
            }
            if (dataStore.has("mosaic")) attachExcludedMaskOverlay(results, dataStore, previewSize);
        }
    } catch (const std::exception& exception) {
        emit logMessageReceived(tr("Avertissement lecture des résultats : %1").arg(exception.what()), QStringLiteral("warning"));
    }
    return results;
}

QString PipelineWorkerClass::collectAssemblyReport()
{
    if (!pipeline) return {};
    try {
        return FrontendNs::captureAssemblyReport(*pipeline);
    } catch (const std::exception& exception) {
        emit logMessageReceived(
            tr("Données du rapport d’assemblage indisponibles : %1")
                .arg(QString::fromUtf8(exception.what())), QStringLiteral("warning"));
        return {};
    }
}
