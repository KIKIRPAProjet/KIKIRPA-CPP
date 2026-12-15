// src/frontend/export_mode.cpp
/*
 * .cpp : le POURQUOI
 * - choix de conception : centraliser les options d'export dans une boîte de dialogue ;
 * - cas limite : le backend d'export peut ne pas être connecté dans le prototype ;
 * - unité ou repère : les formats et profils sont ceux du projet courant ;
 * - raison non évidente : le rapport est proposé séparément pour permettre un export sans rapport.
 */
/*
 * Header : le QUOI
 * Gère l'export du projet et la création du rapport d'assemblage.
 * - ce que ça fait : affiche les options d'export et prépare la génération du fichier de sortie ;
 * - ce que ça renvoie : aucune valeur directement, les résultats sont transmis à l'interface ;
 * - quand ça lève une exception : si la boîte de dialogue ou l'enregistrement du fichier échoue.
 */
//  gere l'export du projet et la creation du rapport
// Code historique de la fenêtre d'export non encore découpé selon les seuils clang-tidy (CONVENTIONS.md §9).
// NOLINTBEGIN
#include "assembly_report.h"
#include "export_cache_utils.h"
#include "mainwindow.h"
#include "pipeline_runner.h"
#include "artworkcanvas.h"
#include "frontendutils.h"
#include "projectgrid.h"
#include "workspace_ui.h"

#include "core/io/file_replacement.h"
#include "core/io/psd_writer.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tiled_tiff_writer.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"
#include "steps/export_step.h"
#include "steps/fusion_step.h"

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>


#include <QByteArrayView>
#include <QCheckBox>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QEvent>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QIODevice>
#include <QKeyEvent>
#include <QMessageBox>
#include <QDir>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QScopeGuard>
#include <QRect>
#include <QTimer>
#include <QtConcurrentRun>
#include <QVBoxLayout>

#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <system_error>
#include <utility>
#include <vector>
#include <atomic>
#include <exception>

namespace {

    // Ordre de la liste des formats de la fenêtre d'export.
    enum ExportFormatIndex { Tiff16Index = 0, Tiff8Index = 1, JpegIndex = 2, PsdIndex = 3, PsbIndex = 4 };

    bool isPhotoshopIndex(int index) { return index == PsdIndex || index == PsbIndex; }

    QString extensionForIndex(int index) {
        switch (index) {
            case JpegIndex: return QStringLiteral(".jpg");
            case PsdIndex: return QStringLiteral(".psd");
            case PsbIndex: return QStringLiteral(".psb");
            default: return QStringLiteral(".tif");
        }
    }

    // Un filtre par format, pour que le sélecteur propose l'extension du format choisi.
    QString filterForIndex(int index) {
        switch (index) {
            case JpegIndex: return QObject::tr("Image JPEG (*.jpg *.jpeg);;Tous les fichiers (*.*)");
            case PsdIndex: return QObject::tr("Document Photoshop (*.psd);;Tous les fichiers (*.*)");
            case PsbIndex: return QObject::tr("Document Photoshop grand format (*.psb);;Tous les fichiers (*.*)");
            default: return QObject::tr("Image TIFF (*.tif *.tiff);;Tous les fichiers (*.*)");
        }
    }

    // Format désigné par l'extension d'un fichier choisi dans le sélecteur ; -1 si elle n'en désigne aucun. Un TIFF
    // garde la profondeur déjà choisie (16 ou 8 bits).
    int indexForSuffix(const QString &suffix, int currentIndex) {
        const QString lower = suffix.toLower();
        if (lower == QStringLiteral("jpg") || lower == QStringLiteral("jpeg")) return JpegIndex;
        if (lower == QStringLiteral("psd")) return PsdIndex;
        if (lower == QStringLiteral("psb")) return PsbIndex;
        if (lower == QStringLiteral("tif") || lower == QStringLiteral("tiff"))
            return currentIndex == Tiff8Index ? Tiff8Index : Tiff16Index;
        return -1;
    }

    bool suffixMatchesIndex(const QString &suffix, int index) {
        const int suffixIndex = indexForSuffix(suffix, index);
        return suffixIndex == index;
    }

    constexpr int EXPORT_PROGRESS_INTERVAL_MS = 100;
    constexpr int INDETERMINATE_PROGRESS = -1;

    enum class ExportDisplayPhase {
        Preparing,
        Image,
        Pyramid,
        Preview
    };

    // Partagé entre le thread d'export et celui de l'interface.
    // Aucun widget Qt n'est manipulé par le thread de travail.
    struct ExportProgressState {
        std::atomic<int> percentage{ INDETERMINATE_PROGRESS };
        std::atomic<ExportDisplayPhase> phase{
            ExportDisplayPhase::Preparing
        };
    };

    // Tout ce dont le fil d'export a besoin, copié avant son départ : il ne touche à aucun widget.
    struct ExportJob {
        int formatIndex = Tiff16Index;
        std::filesystem::path sourcePath;
        std::filesystem::path cachedPyramidalTiffPath;
        std::string expectedAssemblyId;
        std::string cachedAssemblyId;
        std::filesystem::path destinationPath;
        cv::Rect region;   // vide : image entière
        IONs::PhotoshopExportRequest photoshop;
        IONs::TiledTiffOptions tiffOptions;
        std::filesystem::path maskPath;
        std::filesystem::path previewPath;
        bool includeAlpha = false;
        bool includePyramid = true;
        std::shared_ptr<ExportProgressState> progress =
            std::make_shared<ExportProgressState>();
    };

    struct ExportJobResult {
        QString error;
        StepsNs::JpegExportGeometry jpegGeometry;
    };

    bool canReuseCachedPyramidalTiff(const ExportJob &job) {
        return FrontendUtils::canReuseCachedPyramidalTiff({
            job.sourcePath,
            job.cachedPyramidalTiffPath,
            job.region,
            job.tiffOptions.compression,
            job.includeAlpha,
            job.includePyramid,
            job.expectedAssemblyId,
            job.cachedAssemblyId
        });
    }

    ExportJobResult runExportJob(const ExportJob &job) {
        ExportJobResult result;
        std::string error;
        bool exported = false;
        job.progress->phase.store(ExportDisplayPhase::Image);
        switch (job.formatIndex) {
            case JpegIndex:
                exported = StepsNs::exportTiffRegionToBaselineJpeg(job.sourcePath, job.region, job.destinationPath, error,
                    StepsNs::JPEG_BASELINE_MAXIMUM_SIDE, true, &result.jpegGeometry);
                break;
            case Tiff8Index:
                exported = StepsNs::exportTiffRegionToEightBitTiff(job.sourcePath, job.region, job.destinationPath, error);
                break;
            case PsdIndex:
            case PsbIndex:
                exported = IONs::writePhotoshopDocument(job.photoshop, error);
                break;
            default: {
                job.progress->percentage.store(0);
                const bool reusedCache = canReuseCachedPyramidalTiff(job);
                if (reusedCache) {
                    exported = IONs::copyFileWithoutReplacing(job.cachedPyramidalTiffPath, job.destinationPath, error);
                } else {
                    IONs::TiledTiffOptions options = job.tiffOptions;
                    options.progress = [progress = job.progress](
                        int percentage,
                        IONs::TiffExportPhase phase) {
                            progress->percentage.store(percentage);
                            progress->phase.store(
                                phase == IONs::TiffExportPhase::Pyramid
                                ? ExportDisplayPhase::Pyramid
                                : ExportDisplayPhase::Image);
                        };
                    exported = IONs::createPyramidalTiledTiffFromTiff(
                        job.sourcePath, job.maskPath, job.destinationPath, job.includeAlpha, job.includePyramid,
                        options, error, job.region);
                }
                if (exported && !job.previewPath.empty()) {
                    job.progress->phase.store(ExportDisplayPhase::Preview);
                    bool previewReady = false;
                    if (reusedCache) {
                        const std::filesystem::path cachedPreview =
                            job.cachedPyramidalTiffPath.parent_path() /
                            IONs::pathFromUtf8(IONs::pathToUtf8(job.cachedPyramidalTiffPath.stem()) + "_preview.jpg");
                        std::error_code ec;
                        if (std::filesystem::is_regular_file(cachedPreview, ec)) {
                            const auto previewTime = std::filesystem::last_write_time(cachedPreview, ec);
                            const auto tiffTime = std::filesystem::last_write_time(job.cachedPyramidalTiffPath, ec);
                            if (!ec && previewTime >= tiffTime) {
                                std::string copyError;
                                previewReady = IONs::copyFileWithoutReplacing(cachedPreview, job.previewPath, copyError);
                            }
                        }
                    }
                    if (!previewReady && !StepsNs::exportTiffRegionToBaselineJpeg(
                            job.destinationPath, cv::Rect(), job.previewPath, error, StepsNs::TIFF_PREVIEW_MAXIMUM_SIDE, false)) {
                        std::error_code ignored;
                        std::filesystem::remove(job.destinationPath, ignored);
                        exported = false;
                    }
                }
                break;
            }
        }
        if (!exported) result.error = error.empty() ? QObject::tr("erreur inconnue") : QString::fromStdString(error);
        return result;
    }

}

void MainWindow::showExportDialog()
{
    if (mosaicFilePath.isEmpty() || !QFileInfo(mosaicFilePath).isFile()) {
        QMessageBox::information(this, tr("Image non disponible"),
            tr("L'image finale n'est pas encore prête. Lancez le calcul complet avant de pouvoir l'exporter."));
        return;
    }

    auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr);
    if (canvas && canvas->canApplyCrop()) {
        canvas->applyCrop();
    }

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Exporter le projet"));
    QVBoxLayout layout(&dialog);

    layout.addWidget(new QLabel(tr("Fichier de destination de la mosaïque :"), &dialog));
    auto *imagePathLayout = new QHBoxLayout();
    auto *imagePathEdit = new QLineEdit(&dialog);
    const QString defaultImageName = projectName.isEmpty() ? QStringLiteral("mosaic.tif")
                                                           : (projectFileStem() + QStringLiteral(".tif"));
    // Le dernier dossier choisi pour ce projet, sinon <travail>/<projet>/ (créé à l'export s'il n'existe pas).
    const QString defaultImagePath = QDir(defaultExportDirectory()).filePath(defaultImageName);
    imagePathEdit->setText(defaultImagePath);
    auto *browseButton = new QPushButton(tr("Parcourir…"), &dialog);
    imagePathLayout->addWidget(imagePathEdit);
    imagePathLayout->addWidget(browseButton);
    layout.addLayout(imagePathLayout);

    auto *format = new QComboBox(&dialog);
    format->addItems({tr("TIFF 16 bits"), tr("TIFF 8 bits"), tr("JPEG, perte de précision"), tr("PSD 16 bits (Photoshop)"),
                      tr("PSB 16 bits (Photoshop, grand format)")});

    auto *pyramidCheck = new QCheckBox(tr("Créer une pyramide TIFF"), &dialog);
    pyramidCheck->setChecked(true);
    auto *alphaCheck = new QCheckBox(tr("Ajouter le masque comme canal alpha"), &dialog);
    auto *previewCheck = new QCheckBox(tr("Créer un aperçu JPEG (max. 4 000 px)"), &dialog);
    previewCheck->setChecked(true);
    auto *compression = new QComboBox(&dialog);
    compression->addItem(tr("Deflate"), QStringLiteral("deflate"));
    compression->addItem(tr("LZW"), QStringLiteral("lzw"));
    compression->addItem(tr("Aucune"), QStringLiteral("none"));
    compression->addItem(tr("ZSTD"), QStringLiteral("zstd"));
    layout.addWidget(pyramidCheck);
    layout.addWidget(alphaCheck);
    layout.addWidget(previewCheck);
    layout.addWidget(new QLabel(tr("Compression TIFF"), &dialog));
    layout.addWidget(compression);

    connect(browseButton, &QPushButton::clicked, &dialog, [this, &dialog, imagePathEdit, format]() {
        const QString path = QFileDialog::getSaveFileName(
            &dialog,
            tr("Choisir l'emplacement de l'image finale"),
            imagePathEdit->text(),
            filterForIndex(format->currentIndex()));
        if (path.isEmpty()) return;
        imagePathEdit->setText(path);
        // Une extension d'un autre format choisie dans le sélecteur change le format : chemin et format restent d'accord.
        const int chosenIndex = indexForSuffix(QFileInfo(path).suffix(), format->currentIndex());
        if (chosenIndex >= 0) format->setCurrentIndex(chosenIndex);
    });

    connect(format, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), &dialog,
            [imagePathEdit](int index) {
        QString path = imagePathEdit->text().trimmed();
        if (path.isEmpty()) return;
        const QFileInfo info(path);
        if (suffixMatchesIndex(info.suffix(), index)) return;   // .tiff, .jpeg : déjà juste
        if (!info.suffix().isEmpty()) {
            path.chop(info.suffix().size() + 1);
        }
        imagePathEdit->setText(path + extensionForIndex(index));
    });
    connect(format, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), &dialog,
            [pyramidCheck, alphaCheck, previewCheck, compression](int index) {
        const bool tiff = index == Tiff16Index;
        pyramidCheck->setEnabled(tiff);
        alphaCheck->setEnabled(tiff);
        previewCheck->setEnabled(tiff);
        compression->setEnabled(tiff);
    });

    auto *splitLayers = new QCheckBox(tr("Un calque par tuile (suivant les lignes de couture)"), &dialog);
    splitLayers->setChecked(true);
    splitLayers->setEnabled(false);
    connect(format, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), &dialog,
            [splitLayers](int index) { splitLayers->setEnabled(isPhotoshopIndex(index)); });

    // Au-delà de 4 Go (issue 297), PSB est présélectionné : c'est le format attendu pour les très grandes mosaïques.
    QString sizeHint;
    {
        IONs::PyramidalTiffReaderClass reader(IONs::pathFromUtf8(mosaicFilePath.toStdString()));
        int mosaicWidth = 0;
        int mosaicHeight = 0;
        std::string readError;
        if (reader.getLevelDimensions(0, mosaicWidth, mosaicHeight, readError) &&
            StepsNs::shouldExportAsPsb(cv::Size(mosaicWidth, mosaicHeight))) {
            format->setCurrentIndex(PsbIndex);
            sizeHint = tr("La mosaïque dépasse 4 Go : le format PSB est recommandé.");
        }
    }

    auto *report = new QCheckBox(tr("Générer le rapport d'assemblage (HTML)"), &dialog);
    report->setChecked(true);
    layout.addWidget(new QLabel(tr("Format de sortie"), &dialog));
    layout.addWidget(format);
    if (!sizeHint.isEmpty()) layout.addWidget(FrontendUtils::mutedLabel(sizeHint, &dialog));
    layout.addWidget(splitLayers);
    layout.addWidget(new QLabel(tr("Profil ICC des tuiles conservé"), &dialog));
    layout.addWidget(report);
    layout.addWidget(FrontendUtils::mutedLabel(
        tr("L'export de la mosaïque en pleine résolution sera généré par le backend."),
        &dialog));

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &dialog);
    auto *exportButton = buttons->addButton(tr("Exporter…"),
                                            QDialogButtonBox::AcceptRole);
    layout.addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    connect(exportButton, &QPushButton::clicked, &dialog, [this, &dialog, format, splitLayers, report, imagePathEdit,
             pyramidCheck, alphaCheck, previewCheck, compression]() {
        const int formatIndex = format->currentIndex();
        const QString chosenPath = imagePathEdit->text().trimmed();
        if (chosenPath.isEmpty()) {
            QMessageBox::warning(&dialog, tr("Champ requis"),
                tr("Veuillez renseigner le nom ou le chemin du fichier image."));
            return;
        }

        if (mosaicFilePath.isEmpty() || !QFileInfo(mosaicFilePath).isFile()) {
            QMessageBox::warning(&dialog, tr("Export impossible"),
                tr("Aucun TIFF final disponible. Lancez un calcul complet avant l'export."));
            return;
        }

        if (m_exportInProgress || (pipelineRunner->isRunning() && !pipelineRunner->isWaitingForPyramids())) {
            QMessageBox::information(&dialog, tr("Export indisponible"),
                tr("Attendez la fin du calcul ou de l’export en cours."));
            return;
        }

        QString destination = chosenPath;
        if (QFileInfo(destination).suffix().isEmpty()) {
            destination += extensionForIndex(formatIndex);
        }

        const QFileInfo requestedFile(destination);
        const QString extension = requestedFile.suffix();
        if (!suffixMatchesIndex(extension, formatIndex)) {
            QMessageBox::warning(&dialog, tr("Format non pris en charge"),
                formatIndex == JpegIndex
                    ? tr("Cet export produit un JPEG. Choisissez une extension .jpg ou .jpeg.")
                    : formatIndex == PsdIndex ? tr("Cet export produit un PSD. Choisissez une extension .psd.")
                    : formatIndex == PsbIndex ? tr("Cet export produit un PSB. Choisissez une extension .psb.")
                    : tr("Cet export produit un TIFF. Choisissez une extension .tif ou .tiff."));
            return;
        }

        QDir destinationDirectory(requestedFile.absolutePath());
        if (!destinationDirectory.exists() &&
            !QDir().mkpath(destinationDirectory.absolutePath())) {
            QMessageBox::warning(&dialog, tr("Export impossible"),
                tr("Impossible de créer le dossier de destination."));
            return;
        }

        // Le cache d'un projet est vidé par « Libérer l'espace » et à la suppression du projet : une image exportée
        // là disparaîtrait avec lui.
        const QString canonicalDirectory = QFileInfo(destinationDirectory.absolutePath()).canonicalFilePath();
        for (std::filesystem::path folder = IONs::pathFromUtf8(canonicalDirectory.toStdString());
             folder.has_relative_path(); folder = folder.parent_path()) {
            if (IONs::isProjectCacheDirectory(folder)) {
                QMessageBox::warning(&dialog, tr("Export impossible"),
                    tr("Ce dossier fait partie du cache de calcul, qui peut être vidé à tout moment. "
                       "Choisissez un autre dossier."));
                return;
            }
        }

        const bool includePreview = formatIndex == Tiff16Index && previewCheck->isChecked();
        const auto previewPathFor = [&destinationDirectory](const QString& imagePath) {
            const QFileInfo imageFile(imagePath);
            return destinationDirectory.filePath(imageFile.completeBaseName() + QStringLiteral("_preview.jpg"));
        };
        const auto destinationIsOccupied = [&includePreview](const QString& imagePath) {
            return StepsNs::isExportPathOccupied(IONs::pathFromUtf8(imagePath.toStdString()), includePreview);
        };
        int counter = 0;
        const QString baseDestination = requestedFile.absoluteFilePath();
        destination = baseDestination;
        while (destinationIsOccupied(destination)) {
            if (counter == std::numeric_limits<int>::max()) {
                QMessageBox::warning(&dialog, tr("Export impossible"),
                    tr("Aucun nom de fichier libre n'est disponible."));
                return;
            }
            ++counter;
            destination = destinationDirectory.filePath(
                requestedFile.completeBaseName() + QStringLiteral(" (%1).").arg(counter) + extension);
        }

        auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr);
        const bool isCropped = canvas && canvas->isCropped();
        cv::Rect cropRegion;

        if (isCropped) {
            const QRectF normalizedCropRect = canvas->cropNormalizedRect();
            IONs::PyramidalTiffReaderClass reader(IONs::pathFromUtf8(mosaicFilePath.toStdString()));
            int fullWidth = 0;
            int fullHeight = 0;
            std::string readError;
            if (!reader.getLevelDimensions(0, fullWidth, fullHeight, readError)) {
                QMessageBox::warning(&dialog, tr("Export impossible"),
                    tr("Impossible de lire les dimensions de la mosaïque source : %1")
                        .arg(QString::fromStdString(readError)));
                return;
            }

            const int cropX = qBound(0, static_cast<int>(normalizedCropRect.x() * fullWidth), fullWidth - 1);
            const int cropY = qBound(0, static_cast<int>(normalizedCropRect.y() * fullHeight), fullHeight - 1);
            const int cropWidth = qBound(1, static_cast<int>(normalizedCropRect.width() * fullWidth), fullWidth - cropX);
            const int cropHeight = qBound(1, static_cast<int>(normalizedCropRect.height() * fullHeight), fullHeight - cropY);
            cropRegion = cv::Rect(cropX, cropY, cropWidth, cropHeight);
        }

        ExportJob job;
        job.formatIndex = formatIndex;
        job.sourcePath = IONs::pathFromUtf8(mosaicFilePath.toStdString());
        if (!exportedMosaicFilePath.isEmpty() && !m_exportedMosaicAssemblyId.isEmpty()) {
            job.cachedPyramidalTiffPath = IONs::pathFromUtf8(exportedMosaicFilePath.toStdString());
            job.cachedAssemblyId = m_exportedMosaicAssemblyId.toStdString();
            const std::string configJson =
                resultsConfiguration.script.is_object() ? resultsConfiguration.script.dump() : std::string();
            job.expectedAssemblyId = FrontendUtils::computeAssemblyCacheId(job.sourcePath, configJson);
        }
        job.destinationPath = IONs::pathFromUtf8(destination.toStdString());
        job.region = cropRegion;
        const QString assemblyReportJson =
            FrontendNs::matchAssemblyReport(m_assemblyReportJson, mosaicFilePath) == FrontendNs::AssemblyReportMatch::Match
                ? m_assemblyReportJson : QString();
        if (isPhotoshopIndex(formatIndex)) {
            IONs::PhotoshopExportRequest &request = job.photoshop;
            request.sourceTiffPath = job.sourcePath;
            request.destinationPath = job.destinationPath;
            request.isLargeDocument = formatIndex == PsbIndex;
            request.splitLayers = splitLayers->isChecked();
            request.replaceExisting = false;   // le nom vient d'être choisi libre : ne rien écraser d'apparu entre-temps
            if (cropRegion.empty()) {
                int fullWidth = 0;
                int fullHeight = 0;
                std::string readError;
                if (!IONs::PyramidalTiffReaderClass(job.sourcePath).getLevelDimensions(0, fullWidth, fullHeight, readError)) {
                    QMessageBox::warning(&dialog, tr("Export impossible"),
                        tr("Impossible de lire les dimensions de la mosaïque source : %1")
                            .arg(QString::fromStdString(readError)));
                    return;
                }
                request.region = cv::Rect(0, 0, fullWidth, fullHeight);
            } else {
                request.region = cropRegion;
            }
            if (request.splitLayers) {
                // Les identifiants sont ceux des tuiles du calcul (TileClass::getId()), ceux que `fusion` a écrits
                // dans la carte de provenance ; le nom est celui du fichier source, comme dans le step d'export.
                const QVector<ResultTile> tiles = canvas ? canvas->resultTiles() : QVector<ResultTile>();
                if (tiles.isEmpty()) {
                    QMessageBox::warning(&dialog, tr("Export impossible"),
                        tr("Les tuiles du dernier calcul ne sont pas disponibles. Relancez le calcul, ou décochez "
                           "« Un calque par tuile »."));
                    return;
                }
                for (const ResultTile &tile : tiles) {
                    request.layers.push_back(
                        {tile.id, IONs::pathToUtf8(IONs::pathFromUtf8(tile.imagePath.toStdString()).filename())});
                }
                const DataNs::Mosaic cachePaths = StepsNs::mosaicCachePaths(job.sourcePath.parent_path());
                request.provenanceTiffPath = cachePaths.provenancePath;
                request.maskTiffPath = cachePaths.maskPath;
            }
        } else if (formatIndex == Tiff16Index) {
            const QString compressionName = compression->currentData().toString();
            if (compressionName == QStringLiteral("none")) job.tiffOptions.compression = IONs::TiffCompression::None;
            else if (compressionName == QStringLiteral("lzw")) job.tiffOptions.compression = IONs::TiffCompression::Lzw;
            else if (compressionName == QStringLiteral("zstd")) job.tiffOptions.compression = IONs::TiffCompression::Zstd;
            job.tiffOptions.replaceExisting = false;
            job.maskPath = StepsNs::mosaicCachePaths(job.sourcePath.parent_path()).maskPath;
            job.includeAlpha = alphaCheck->isChecked();
            job.includePyramid = pyramidCheck->isChecked();
            if (includePreview) job.previewPath = IONs::pathFromUtf8(previewPathFor(destination).toStdString());
        }

        // Tous les formats sont écrits hors du fil de l'interface : un PSB ou un JPEG de plusieurs Go prend des
        // minutes, pendant lesquelles la fenêtre doit continuer à se redessiner. La boîte reste désactivée et
        // protégée contre une fermeture prématurée (croix / Échap) jusqu'à la fin.
        struct BlockCloseDuringExportFilter final : QObject
        {
            const bool &active;
            explicit BlockCloseDuringExportFilter(const bool &flag, QObject *parent = nullptr)
                : QObject(parent), active(flag) {}
            bool eventFilter(QObject *, QEvent *event) override
            {
                if (!active)
                    return false;
                if (event->type() == QEvent::Close) {
                    event->ignore();
                    return true;
                }
                if (event->type() == QEvent::KeyPress) {
                    if (static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape)
                        return true;
                }
                return false;
            }
        };
        dialog.setEnabled(false);

        const ExportJobResult exportResult =
            [this, &job, &dialog, isCropped, format]() {
            setExportInProgress(true);
            BlockCloseDuringExportFilter closeGuard(m_exportInProgress);
            dialog.installEventFilter(&closeGuard);
            const auto releaseExport = qScopeGuard([this, &dialog, &closeGuard]() {
                dialog.removeEventFilter(&closeGuard);
                setExportInProgress(false);
            });

            const auto progress = job.progress;
            const QString formatName = format->currentText();

            updateProgress(
                tr("Préparation de l’export…"),
                INDETERMINATE_PROGRESS);
            QFutureWatcher<ExportJobResult> watcher;
            QEventLoop loop(&dialog);
            QTimer progressTimer;

            progressTimer.setInterval(EXPORT_PROGRESS_INTERVAL_MS);

            connect(
                &progressTimer,
                &QTimer::timeout,
                &dialog,
                [this, progress, isCropped, formatName]() {
                    const ExportDisplayPhase phase =
                        progress->phase.load();

                    const int percentage =
                        progress->percentage.load();

                    switch (phase) {
                    case ExportDisplayPhase::Preparing:
                        updateProgress(
                            tr("Préparation de l’export…"),
                            INDETERMINATE_PROGRESS);
                        break;

                    case ExportDisplayPhase::Image:
                        updateProgress(
                            isCropped
                            ? tr("Recadrage et export %1…").arg(formatName)
                            : tr("Export %1…").arg(formatName),
                            percentage);
                        break;

                    case ExportDisplayPhase::Pyramid:
                        updateProgress(
                            tr("Génération de la pyramide TIFF…"),
                            percentage);
                        break;

                    case ExportDisplayPhase::Preview:
                        updateProgress(
                            tr("Création de l’aperçu JPEG…"),
                            INDETERMINATE_PROGRESS);
                        break;
                    }
                });

            connect(
                &watcher,
                &QFutureWatcher<ExportJobResult>::finished,
                &loop,
                &QEventLoop::quit);

            progressTimer.start();

            ExportJobResult result;

            try {
                watcher.setFuture(QtConcurrent::run(
                    [job = std::move(job)]() {
                        try {
                            return runExportJob(job);
                        }
                        catch (const std::exception& exception) {
                            ExportJobResult failure;
                            failure.error = QString::fromUtf8(exception.what());

                            if (failure.error.isEmpty())
                                failure.error = QObject::tr(
                                    "Erreur pendant l'export.");

                            return failure;
                        }
                        catch (...) {
                            ExportJobResult failure;
                            failure.error = QObject::tr(
                                "Erreur inattendue pendant l'export.");

                            return failure;
                        }
                    }));

                if (!watcher.isFinished())
                    loop.exec();

                result = watcher.result();
            }
            catch (const std::exception& exception) {
                result.error = QString::fromUtf8(exception.what());
            }
            catch (...) {
                result.error = tr("Erreur inattendue pendant l’export.");
            }

            progressTimer.stop();

            if (result.error.isEmpty())
                updateProgress(tr("Export terminé"), 100);
            else
                updateProgress(tr("Échec de l’export"), 0);

            return result;
            }();

        dialog.setEnabled(true);
        if (!exportResult.error.isEmpty()) {
            QMessageBox::warning(&dialog, tr("Export impossible"),
                tr("Impossible d'enregistrer l'image : %1").arg(exportResult.error));
            return;
        }

        // Retenu pour le prochain export de ce projet ; le cache et le calcul n'en dépendent pas.
        const QFileInfo fileInfo(destination);
        lastExportDirectory = fileInfo.absolutePath();
        markProjectModified();

        if (report->isChecked()) {
            const QString reportName = projectFileStem() + QStringLiteral("_rapport.html");
            const QString defaultPath = QDir(lastExportDirectory).filePath(reportName);
            const QString path = QFileDialog::getSaveFileName(&dialog, tr("Enregistrer le rapport"),
                defaultPath, tr("Rapport HTML (*.html)"));
            if (!path.isEmpty()) {
                QSaveFile file(path);
                FrontendNs::AssemblyReportExport reportExport;
                reportExport.projectName = projectName;
                reportExport.imageFile = fileInfo.absoluteFilePath();
                reportExport.format = format->currentText();
                reportExport.crop = QRect(cropRegion.x, cropRegion.y, cropRegion.width, cropRegion.height);
                if (!exportResult.jpegGeometry.writtenSize.empty()) {
                    reportExport.writtenSize = QSize(exportResult.jpegGeometry.writtenSize.width,
                                                      exportResult.jpegGeometry.writtenSize.height);
                    reportExport.exportScale = exportResult.jpegGeometry.scale;
                }
                reportExport.tiffMetadata =
                    FrontendNs::readReportTiffMetadata(fileInfo.absoluteFilePath());

                const QString html = FrontendNs::buildAssemblyReportHtml(
                    assemblyReportJson, reportExport);

                const QByteArray reportBytes = html.toUtf8();

                if (!file.open(QIODevice::WriteOnly) ||
                    file.write(reportBytes) != reportBytes.size() ||
                    !file.commit()) {
                    QMessageBox::warning(&dialog, tr("Export impossible"),
                        tr("Le rapport n'a pas pu être enregistré."));
                    return;
                }
            }
        }

        updateStatus(tr("%1 exporté : %2").arg(format->currentText(), fileInfo.absoluteFilePath()));
        dialog.accept();
    });
    dialog.exec();
}

namespace FrontendUtils {

    namespace {

        template <typename T>
        void appendPod(QCryptographicHash &hasher, const T &value) {
            hasher.addData(QByteArrayView(reinterpret_cast<const char *>(&value), sizeof(value)));
        }

        void appendBytes(QCryptographicHash &hasher, const void *data, std::size_t size) {
            const std::uint64_t count = size;
            appendPod(hasher, count);
            if (size > 0 && data != nullptr) {
                hasher.addData(QByteArrayView(static_cast<const char *>(data), static_cast<qsizetype>(size)));
            }
        }

        bool readIccProfileTag(TIFF *tiff, std::vector<std::uint8_t> &profile) {
            profile.clear();
            if (!tiff) return false;
            std::uint32_t length = 0;
            void *raw = nullptr;
            if (!TIFFGetField(tiff, TIFFTAG_ICCPROFILE, &length, &raw) || raw == nullptr || length == 0)
                return false;
            const auto *bytes = static_cast<const std::uint8_t *>(raw);
            profile.assign(bytes, bytes + length);
            return true;
        }

        bool resolutionsMatch(const IONs::TiffResolution &lhs, const IONs::TiffResolution &rhs) {
            constexpr double EPSILON = 1e-3;
            return lhs.unit == rhs.unit &&
                   std::abs(lhs.horizontal - rhs.horizontal) <= EPSILON &&
                   std::abs(lhs.vertical - rhs.vertical) <= EPSILON;
        }

        bool patchesAreByteEqual(IONs::PyramidalTiffSessionClass &sourceSession,
                                 IONs::PyramidalTiffSessionClass &cachedSession,
                                 const cv::Rect &region) {
            cv::Mat sourcePatch;
            cv::Mat cachedPatch;
            std::string error;
            if (!sourceSession.readRegion(0, region, sourcePatch, error) ||
                !cachedSession.readRegion(0, region, cachedPatch, error)) {
                return false;
            }
            if (sourcePatch.type() != CV_16UC3 || cachedPatch.type() != CV_16UC3 ||
                sourcePatch.size() != region.size() || cachedPatch.size() != region.size()) {
                return false;
            }
            const std::size_t rowBytes = static_cast<std::size_t>(region.width) * sourcePatch.elemSize();
            for (int row = 0; row < region.height; ++row) {
                if (std::memcmp(sourcePatch.ptr(row), cachedPatch.ptr(row), rowBytes) != 0)
                    return false;
            }
            return true;
        }

        bool spotCheckLevelZeroPixels(const std::filesystem::path &sourcePath,
                                      const std::filesystem::path &cachedPath,
                                      int width, int height) {
            if (width <= 0 || height <= 0) return false;
            IONs::PyramidalTiffSessionClass sourceSession(sourcePath);
            IONs::PyramidalTiffSessionClass cachedSession(cachedPath);
            std::string error;
            if (!sourceSession.open(error) || !cachedSession.open(error))
                return false;

            constexpr int PATCH_SIDE = 64;
            const int patchW = std::min(PATCH_SIDE, width);
            const int patchH = std::min(PATCH_SIDE, height);
            const int maxX = std::max(0, width - patchW);
            const int maxY = std::max(0, height - patchH);
            const std::array<cv::Rect, 5> patches = {
                cv::Rect(0, 0, patchW, patchH),
                cv::Rect(maxX, 0, patchW, patchH),
                cv::Rect(0, maxY, patchW, patchH),
                cv::Rect(maxX, maxY, patchW, patchH),
                cv::Rect(maxX / 2, maxY / 2, patchW, patchH)
            };
            for (const cv::Rect &patch : patches) {
                if (!patchesAreByteEqual(sourceSession, cachedSession, patch))
                    return false;
            }
            return true;
        }

    } // namespace

    std::string computeAssemblyCacheId(const std::filesystem::path &sourcePath,
                                       const std::string &pipelineConfigJson) {
        if (sourcePath.empty()) return {};
        std::error_code ec;
        if (!std::filesystem::is_regular_file(sourcePath, ec)) return {};
        const std::uint64_t fileSize = std::filesystem::file_size(sourcePath, ec);
        if (ec) return {};
        const auto modifiedTime = std::filesystem::last_write_time(sourcePath, ec);
        if (ec) return {};
        const std::int64_t modifiedTicks = static_cast<std::int64_t>(modifiedTime.time_since_epoch().count());

        const std::unique_ptr<TIFF, decltype(&TIFFClose)> tiff(IONs::openTiff(sourcePath, "r"), &TIFFClose);
        if (!tiff || !TIFFSetDirectory(tiff.get(), 0)) return {};

        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint16_t samples = 1;
        std::uint16_t bits = 1;
        std::uint16_t compression = COMPRESSION_NONE;
        if (!TIFFGetField(tiff.get(), TIFFTAG_IMAGEWIDTH, &width) ||
            !TIFFGetField(tiff.get(), TIFFTAG_IMAGELENGTH, &height)) {
            return {};
        }
        TIFFGetFieldDefaulted(tiff.get(), TIFFTAG_SAMPLESPERPIXEL, &samples);
        TIFFGetFieldDefaulted(tiff.get(), TIFFTAG_BITSPERSAMPLE, &bits);
        TIFFGetFieldDefaulted(tiff.get(), TIFFTAG_COMPRESSION, &compression);
        std::uint16_t predictor = PREDICTOR_NONE;
        std::uint16_t fillOrder = FILLORDER_MSB2LSB;
        TIFFGetFieldDefaulted(tiff.get(), TIFFTAG_PREDICTOR, &predictor);
        TIFFGetFieldDefaulted(tiff.get(), TIFFTAG_FILLORDER, &fillOrder);

        QCryptographicHash hasher(QCryptographicHash::Sha256);
        constexpr char VERSION_TAG[] = "kikirpa-assembly-cache-v1";
        appendBytes(hasher, VERSION_TAG, sizeof(VERSION_TAG) - 1);
        appendBytes(hasher, pipelineConfigJson.data(), pipelineConfigJson.size());
        appendPod(hasher, fileSize);
        appendPod(hasher, modifiedTicks);
        appendPod(hasher, width);
        appendPod(hasher, height);
        appendPod(hasher, samples);
        appendPod(hasher, bits);
        appendPod(hasher, compression);
        appendPod(hasher, predictor);
        appendPod(hasher, fillOrder);

        std::vector<std::uint8_t> iccProfile;
        readIccProfileTag(tiff.get(), iccProfile);
        appendBytes(hasher, iccProfile.data(), iccProfile.size());

        const IONs::TiffResolution resolution = IONs::readTiffResolution(sourcePath);
        appendPod(hasher, resolution.horizontal);
        appendPod(hasher, resolution.vertical);
        appendPod(hasher, resolution.unit);
        appendPod(hasher, resolution.orientation);

        const bool tiled = TIFFIsTiled(tiff.get()) != 0;
        appendPod(hasher, tiled);
        constexpr std::uint32_t MAX_SAMPLED_UNITS = 16;
        if (tiled) {
            std::uint32_t tileWidth = 0;
            std::uint32_t tileHeight = 0;
            TIFFGetFieldDefaulted(tiff.get(), TIFFTAG_TILEWIDTH, &tileWidth);
            TIFFGetFieldDefaulted(tiff.get(), TIFFTAG_TILELENGTH, &tileHeight);
            appendPod(hasher, tileWidth);
            appendPod(hasher, tileHeight);

            const ttile_t tileCount = TIFFNumberOfTiles(tiff.get());
            toff_t *tileByteCounts = nullptr;
            if (tileCount == 0 || !TIFFGetField(tiff.get(), TIFFTAG_TILEBYTECOUNTS, &tileByteCounts) ||
                tileByteCounts == nullptr) {
                return {};
            }
            appendPod(hasher, tileCount);
            for (ttile_t idx = 0; idx < tileCount; ++idx) {
                const std::uint64_t count = tileByteCounts[idx];
                appendPod(hasher, count);
            }
            const std::uint32_t sampleCount = std::min<std::uint32_t>(tileCount, MAX_SAMPLED_UNITS);
            std::vector<std::uint8_t> rawBuffer;
            for (std::uint32_t s = 0; s < sampleCount; ++s) {
                const ttile_t idx = (sampleCount <= 1 || tileCount <= MAX_SAMPLED_UNITS)
                    ? static_cast<ttile_t>(s)
                    : static_cast<ttile_t>((static_cast<std::uint64_t>(s) * (tileCount - 1)) / (sampleCount - 1));
                const toff_t rawSize = tileByteCounts[idx];
                appendPod(hasher, idx);
                if (rawSize == 0) {
                    appendBytes(hasher, nullptr, 0);
                    continue;
                }
                rawBuffer.resize(static_cast<std::size_t>(rawSize));
                if (TIFFReadRawTile(tiff.get(), idx, rawBuffer.data(), static_cast<tmsize_t>(rawSize)) !=
                    static_cast<tmsize_t>(rawSize)) {
                    return {};
                }
                appendBytes(hasher, rawBuffer.data(), rawBuffer.size());
            }
        } else {
            std::uint32_t rowsPerStrip = 0;
            TIFFGetFieldDefaulted(tiff.get(), TIFFTAG_ROWSPERSTRIP, &rowsPerStrip);
            appendPod(hasher, rowsPerStrip);

            const tstrip_t stripCount = TIFFNumberOfStrips(tiff.get());
            toff_t *stripByteCounts = nullptr;
            if (stripCount == 0 || !TIFFGetField(tiff.get(), TIFFTAG_STRIPBYTECOUNTS, &stripByteCounts) ||
                stripByteCounts == nullptr) {
                return {};
            }
            appendPod(hasher, stripCount);
            for (tstrip_t idx = 0; idx < stripCount; ++idx) {
                const std::uint64_t count = stripByteCounts[idx];
                appendPod(hasher, count);
            }
            const std::uint32_t sampleCount = std::min<std::uint32_t>(stripCount, MAX_SAMPLED_UNITS);
            std::vector<std::uint8_t> rawBuffer;
            for (std::uint32_t s = 0; s < sampleCount; ++s) {
                const tstrip_t idx = (sampleCount <= 1 || stripCount <= MAX_SAMPLED_UNITS)
                    ? static_cast<tstrip_t>(s)
                    : static_cast<tstrip_t>((static_cast<std::uint64_t>(s) * (stripCount - 1)) / (sampleCount - 1));
                const toff_t rawSize = stripByteCounts[idx];
                appendPod(hasher, idx);
                if (rawSize == 0) {
                    appendBytes(hasher, nullptr, 0);
                    continue;
                }
                rawBuffer.resize(static_cast<std::size_t>(rawSize));
                if (TIFFReadRawStrip(tiff.get(), idx, rawBuffer.data(), static_cast<tmsize_t>(rawSize)) !=
                    static_cast<tmsize_t>(rawSize)) {
                    return {};
                }
                appendBytes(hasher, rawBuffer.data(), rawBuffer.size());
            }
        }
        return hasher.result().toHex().toStdString();
    }

    bool canReuseCachedPyramidalTiff(const CachedPyramidalTiffCheck &check) {
        if (!check.region.empty() || check.includeAlpha || !check.includePyramid ||
            check.compression != IONs::TiffCompression::Deflate ||
            check.cachedPath.empty() || check.sourcePath.empty() ||
            check.expectedAssemblyId.empty() || check.cachedAssemblyId.empty() ||
            check.expectedAssemblyId != check.cachedAssemblyId) {
            return false;
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(check.cachedPath, ec) ||
            !std::filesystem::is_regular_file(check.sourcePath, ec)) {
            return false;
        }
        const auto cachedTime = std::filesystem::last_write_time(check.cachedPath, ec);
        if (ec) return false;
        const auto sourceTime = std::filesystem::last_write_time(check.sourcePath, ec);
        if (ec || cachedTime < sourceTime) return false;

        int sourceWidth = 0;
        int sourceHeight = 0;
        {
            std::string ignored;
            if (!IONs::PyramidalTiffReaderClass(check.sourcePath).getLevelDimensions(0, sourceWidth, sourceHeight, ignored))
                return false;

            const std::unique_ptr<TIFF, decltype(&TIFFClose)> sourceTiff(
                IONs::openTiff(check.sourcePath, "r"), &TIFFClose);
            const std::unique_ptr<TIFF, decltype(&TIFFClose)> cachedTiff(
                IONs::openTiff(check.cachedPath, "r"), &TIFFClose);
            if (!sourceTiff || !cachedTiff || !TIFFIsTiled(cachedTiff.get())) return false;

            std::uint32_t cachedWidth = 0;
            std::uint32_t cachedHeight = 0;
            std::uint16_t samplesPerPixel = 0;
            std::uint16_t bitsPerSample = 0;
            std::uint16_t compression = COMPRESSION_NONE;
            std::uint16_t predictor = PREDICTOR_NONE;
            std::uint16_t fillOrder = FILLORDER_MSB2LSB;
            if (!TIFFGetField(cachedTiff.get(), TIFFTAG_IMAGEWIDTH, &cachedWidth) ||
                !TIFFGetField(cachedTiff.get(), TIFFTAG_IMAGELENGTH, &cachedHeight)) {
                return false;
            }
            TIFFGetFieldDefaulted(cachedTiff.get(), TIFFTAG_SAMPLESPERPIXEL, &samplesPerPixel);
            TIFFGetFieldDefaulted(cachedTiff.get(), TIFFTAG_BITSPERSAMPLE, &bitsPerSample);
            TIFFGetFieldDefaulted(cachedTiff.get(), TIFFTAG_COMPRESSION, &compression);
            TIFFGetFieldDefaulted(cachedTiff.get(), TIFFTAG_PREDICTOR, &predictor);
            TIFFGetFieldDefaulted(cachedTiff.get(), TIFFTAG_FILLORDER, &fillOrder);
            if (static_cast<int>(cachedWidth) != sourceWidth || static_cast<int>(cachedHeight) != sourceHeight ||
                samplesPerPixel != 3 || bitsPerSample != 16 || compression != COMPRESSION_ADOBE_DEFLATE ||
                predictor != PREDICTOR_HORIZONTAL || fillOrder != FILLORDER_MSB2LSB) {
                return false;
            }
            constexpr int MAXIMUM_OVERVIEW_SIDE = 1024;
            if (std::max(sourceWidth, sourceHeight) > MAXIMUM_OVERVIEW_SIDE) {
                std::uint16_t subIfdCount = 0;
                toff_t *subIfdOffsets = nullptr;
                if (!TIFFGetField(cachedTiff.get(), TIFFTAG_SUBIFD, &subIfdCount, &subIfdOffsets) || subIfdCount == 0)
                    return false;
            }
            std::vector<std::uint8_t> sourceIcc;
            std::vector<std::uint8_t> cachedIcc;
            const bool hasSourceIcc = readIccProfileTag(sourceTiff.get(), sourceIcc);
            const bool hasCachedIcc = readIccProfileTag(cachedTiff.get(), cachedIcc);
            if (hasSourceIcc != hasCachedIcc || sourceIcc != cachedIcc)
                return false;
        }

        if (!resolutionsMatch(IONs::readTiffResolution(check.sourcePath),
                              IONs::readTiffResolution(check.cachedPath))) {
            return false;
        }
        return spotCheckLevelZeroPixels(check.sourcePath, check.cachedPath, sourceWidth, sourceHeight);
    }

} // namespace FrontendUtils
// NOLINTEND
