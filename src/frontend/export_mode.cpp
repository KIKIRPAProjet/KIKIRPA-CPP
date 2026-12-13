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
#include "mainwindow.h"
#include "artworkcanvas.h"
#include "frontendutils.h"
#include "projectgrid.h"
#include "workspace_ui.h"

#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tiled_tiff_writer.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"
#include "steps/export_step.h"

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>


#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QIODevice>
#include <QMessageBox>
#include <QDir>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QtConcurrentRun>
#include <QVBoxLayout>
#include <QFile>

#include <filesystem>
#include <limits>

void MainWindow::showExportDialog()
{
    if (mosaicFilePath.isEmpty() || !QFileInfo(mosaicFilePath).isFile()) {
        QMessageBox::information(this, tr("Image non disponible"),
            tr("L'image finale n'est pas encore prête. Lancez le calcul complet avant de pouvoir l'exporter."));
        return;
    }

    auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr);
    if (canvas && !canvas->isCropped() && canvas->hasActiveCropSelection()) {
        canvas->applyCrop();
    }

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Exporter le projet"));
    QVBoxLayout layout(&dialog);

    layout.addWidget(new QLabel(tr("Fichier de destination de la mosaïque :"), &dialog));
    auto *imagePathLayout = new QHBoxLayout();
    auto *imagePathEdit = new QLineEdit(&dialog);
    const QString defaultImageName = projectName.isEmpty() ? QStringLiteral("mosaic.tif")
                                                           : (projectName + QStringLiteral(".tif"));
    // Le dernier dossier choisi pour ce projet, sinon <travail>/<projet>/ (créé à l'export s'il n'existe pas).
    const QString defaultImagePath = QDir(defaultExportDirectory()).filePath(defaultImageName);
    imagePathEdit->setText(defaultImagePath);
    auto *browseButton = new QPushButton(tr("Parcourir…"), &dialog);
    imagePathLayout->addWidget(imagePathEdit);
    imagePathLayout->addWidget(browseButton);
    layout.addLayout(imagePathLayout);

    auto *format = new QComboBox(&dialog);
    format->addItems({tr("TIFF 16 bits"), tr("TIFF 8 bits"), tr("JPEG, perte de précision")});
    constexpr int TIFF_8_BIT_FORMAT_INDEX = 1;
    constexpr int JPEG_FORMAT_INDEX = 2;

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
        const QString filter = format->currentIndex() == JPEG_FORMAT_INDEX
            ? tr("Image JPEG (*.jpg *.jpeg);;Tous les fichiers (*.*)")
            : tr("Image TIFF (*.tif *.tiff);;Tous les fichiers (*.*)");
        const QString path = QFileDialog::getSaveFileName(
            &dialog,
            tr("Choisir l'emplacement de l'image finale"),
            imagePathEdit->text(),
            filter);
        if (!path.isEmpty()) {
            imagePathEdit->setText(path);
        }
    });

    connect(format, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), &dialog,
            [imagePathEdit](int index) {
        QString path = imagePathEdit->text().trimmed();
        if (path.isEmpty()) return;
        const QString targetExt = (index == JPEG_FORMAT_INDEX) ? QStringLiteral(".jpg") : QStringLiteral(".tif");
        const QFileInfo info(path);
        if (!info.suffix().isEmpty()) {
            path.chop(info.suffix().size() + 1);
        }
        imagePathEdit->setText(path + targetExt);
    });
    connect(format, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), &dialog,
            [pyramidCheck, alphaCheck, previewCheck, compression](int index) {
        const bool tiff = index != JPEG_FORMAT_INDEX && index != TIFF_8_BIT_FORMAT_INDEX;
        pyramidCheck->setEnabled(tiff);
        alphaCheck->setEnabled(tiff);
        previewCheck->setEnabled(tiff);
        compression->setEnabled(tiff);
    });

    auto *report = new QCheckBox(tr("Générer le rapport d'assemblage (HTML)"), &dialog);
    report->setChecked(true);
    layout.addWidget(new QLabel(tr("Format de sortie"), &dialog));
    layout.addWidget(format);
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

    connect(exportButton, &QPushButton::clicked, &dialog,
            [this, &dialog, format, report, imagePathEdit, pyramidCheck, alphaCheck, previewCheck, compression]() {
        const bool isEightBitTiff = format->currentIndex() == TIFF_8_BIT_FORMAT_INDEX;
        const bool isJpeg = format->currentIndex() == JPEG_FORMAT_INDEX;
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

        QString destination = chosenPath;
        if (QFileInfo(destination).suffix().isEmpty()) {
            destination += isJpeg ? QStringLiteral(".jpg") : QStringLiteral(".tif");
        }

        const QFileInfo requestedFile(destination);
        const QString extension = requestedFile.suffix();
        const bool validExtension = isJpeg
            ? (extension.compare(QStringLiteral("jpg"), Qt::CaseInsensitive) == 0 ||
               extension.compare(QStringLiteral("jpeg"), Qt::CaseInsensitive) == 0)
            : (extension.compare(QStringLiteral("tif"), Qt::CaseInsensitive) == 0 ||
               extension.compare(QStringLiteral("tiff"), Qt::CaseInsensitive) == 0);

        if (!validExtension) {
            QMessageBox::warning(&dialog, tr("Format non pris en charge"),
                isJpeg
                    ? tr("Cet export produit un JPEG. Choisissez une extension .jpg ou .jpeg.")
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

        destination = requestedFile.absoluteFilePath();

        const bool includePreview = !isJpeg && !isEightBitTiff && previewCheck->isChecked();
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

        if (isJpeg || isEightBitTiff) {
            const auto sourcePath = IONs::pathFromUtf8(mosaicFilePath.toStdString());
            const auto destinationPath = IONs::pathFromUtf8(destination.toStdString());
            dialog.setEnabled(false);
            QFutureWatcher<QString> watcher;
            QEventLoop loop(&dialog);
            connect(&watcher, &QFutureWatcher<QString>::finished, &loop, &QEventLoop::quit);
            connect(&dialog, &QDialog::finished, &loop, &QEventLoop::quit);
            watcher.setFuture(QtConcurrent::run([sourcePath, cropRegion, destinationPath, isJpeg]() {
                std::string writeError;
                const bool exported = isJpeg
                    ? StepsNs::exportTiffRegionToBaselineJpeg(sourcePath, cropRegion, destinationPath, writeError)
                    : StepsNs::exportTiffRegionToEightBitTiff(sourcePath, cropRegion, destinationPath, writeError);
                if (exported)
                    return QString();
                return writeError.empty() ? QStringLiteral("erreur inconnue")
                                          : QString::fromStdString(writeError);
            }));
            loop.exec();
            if (!watcher.isFinished()) {
                watcher.waitForFinished();
                return;
            }
            dialog.setEnabled(true);
            const QString errorText = watcher.result();
            if (!errorText.isEmpty()) {
                QMessageBox::warning(&dialog, tr("Export impossible"),
                    tr("Impossible d'enregistrer l'image : %1").arg(errorText));
                return;
            }
        } else {
            IONs::TiledTiffOptions writerOptions;
            const QString compressionName = compression->currentData().toString();
            if (compressionName == QStringLiteral("none")) writerOptions.compression = IONs::TiffCompression::None;
            else if (compressionName == QStringLiteral("lzw")) writerOptions.compression = IONs::TiffCompression::Lzw;
            else if (compressionName == QStringLiteral("zstd")) writerOptions.compression = IONs::TiffCompression::Zstd;
            const auto sourcePath = IONs::pathFromUtf8(mosaicFilePath.toStdString());
            const auto destinationPath = IONs::pathFromUtf8(destination.toStdString());
            const auto maskPath = IONs::pathFromUtf8(
                QFileInfo(mosaicFilePath).dir().filePath(QStringLiteral("mosaic_mask.tif")).toStdString());
            const bool includeAlpha = alphaCheck->isChecked();
            const bool includePyramid = pyramidCheck->isChecked();
            const QString previewPath = includePreview ? previewPathFor(destination) : QString();
            struct TiffExportResult {
                QString error;
                bool removeTiff = false;
            };
            dialog.setEnabled(false);
            QFutureWatcher<TiffExportResult> watcher;
            QEventLoop loop(&dialog);
            connect(&watcher, &QFutureWatcher<TiffExportResult>::finished, &loop, &QEventLoop::quit);
            connect(&dialog, &QDialog::finished, &loop, &QEventLoop::quit);
            watcher.setFuture(QtConcurrent::run([sourcePath, maskPath, destinationPath, previewPath, cropRegion,
                                                  writerOptions, includeAlpha, includePyramid, includePreview]() {
                std::string writeError;
                if (!IONs::createPyramidalTiledTiffFromTiff(sourcePath, maskPath, destinationPath,
                        includeAlpha, includePyramid, writerOptions, writeError, cropRegion)) {
                    return TiffExportResult{QStringLiteral("Impossible de créer le TIFF : %1")
                                                .arg(QString::fromStdString(writeError)), false};
                }
                if (includePreview && !StepsNs::exportTiffRegionToBaselineJpeg(
                        destinationPath, cv::Rect(), IONs::pathFromUtf8(previewPath.toStdString()), writeError, 4000)) {
                    return TiffExportResult{QStringLiteral("Impossible de créer l'aperçu JPEG : %1")
                                                .arg(QString::fromStdString(writeError)), true};
                }
                return TiffExportResult{};
            }));
            loop.exec();
            if (!watcher.isFinished()) {
                watcher.waitForFinished();
                return;
            }
            dialog.setEnabled(true);
            const TiffExportResult exportResult = watcher.result();
            if (!exportResult.error.isEmpty()) {
                if (exportResult.removeTiff) QFile::remove(destination);
                QMessageBox::warning(&dialog, tr("Export impossible"), exportResult.error);
                return;
            }
        }

        // Retenu pour le prochain export de ce projet ; le cache et le calcul n'en dépendent pas.
        const QFileInfo fileInfo(destination);
        lastExportDirectory = fileInfo.absolutePath();
        markProjectModified();

        if (report->isChecked()) {
            const QString reportName = projectName + QStringLiteral("_rapport.html");
            const QString defaultPath = QDir(lastExportDirectory).filePath(reportName);
            const QString path = QFileDialog::getSaveFileName(&dialog, tr("Enregistrer le rapport"),
                defaultPath, tr("Rapport HTML (*.html)"));
            if (!path.isEmpty()) {
                QSaveFile file(path);
                const QString html = QStringLiteral(
                    "<!doctype html><meta charset=\"utf-8\"><title>Rapport KIK-IRPA</title>"
                    "<h1>Rapport d'assemblage : %1</h1><p>Généré le %2.</p><p>Format demandé : %3</p>"
                    "<p>Fichier image : %4</p><p>Tuiles référencées : %5</p><p>Les mesures présentées sont celles de la maquette.</p>")
                    .arg(projectName.toHtmlEscaped(),
                         QDateTime::currentDateTime().toString(Qt::ISODate).toHtmlEscaped(),
                         format->currentText().toHtmlEscaped(),
                         fileInfo.fileName().toHtmlEscaped())
                    .arg(projectGrid ? projectGrid->state().tilePaths.size() : 0);
                if (!file.open(QIODevice::WriteOnly) || file.write(html.toUtf8()) < 0 || !file.commit()) {
                    QMessageBox::warning(&dialog, tr("Export impossible"),
                        tr("Le rapport n'a pas pu être enregistré."));
                    return;
                }
            }
        }

        updateStatus((isJpeg ? tr("JPEG exporté : %1") : tr("TIFF exporté : %1"))
                         .arg(fileInfo.absoluteFilePath()));
        dialog.accept();
    });
    dialog.exec();
}
// NOLINTEND
