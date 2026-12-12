// src/frontend/export_mode.cpp
/*
 * .cpp : le POURQUOI
 * - choix de conception : centraliser les options d'export dans une boîte de
 * dialogue ;
 * - cas limite : le backend d'export peut ne pas être connecté dans le
 * prototype ;
 * - unité ou repère : les formats et profils sont ceux du projet courant ;
 * - raison non évidente : le rapport est proposé séparément pour permettre un
 * export sans rapport.
 */
/*
 * Header : le QUOI
 * Gère l'export du projet et la création du rapport d'assemblage.
 * - ce que ça fait : affiche les options d'export et prépare la génération du
 * fichier de sortie ;
 * - ce que ça renvoie : aucune valeur directement, les résultats sont transmis
 * à l'interface ;
 * - quand ça lève une exception : si la boîte de dialogue ou l'enregistrement
 * du fichier échoue.
 */
//  gere l'export du projet et la creation du rapport
#include "artworkcanvas.h"
#include "frontendutils.h"
#include "mainwindow.h"
#include "projectgrid.h"
#include "workspace_ui.h"

#include "core/io/psd_writer.h"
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
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QIODevice>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSaveFile>
#include <QVBoxLayout>

#include <utility>
#include <vector>

#include <filesystem>

void MainWindow::showExportDialog()
{
    if (mosaicFilePath.isEmpty() || !QFileInfo(mosaicFilePath).isFile()) {
        QMessageBox::information(this, tr("Image non disponible"),
                                 tr("L'image finale n'est pas encore prête. Lancez le calcul complet "
                                    "avant de pouvoir l'exporter."));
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
    const QString defaultImageName =
        projectName.isEmpty() ? QStringLiteral("mosaic.tif") : (projectName + QStringLiteral(".tif"));
    // Le dernier dossier choisi pour ce projet, sinon <travail>/<projet>/ (créé à
    // l'export s'il n'existe pas).
    const QString defaultImagePath = QDir(defaultExportDirectory()).filePath(defaultImageName);
    imagePathEdit->setText(defaultImagePath);
    auto *browseButton = new QPushButton(tr("Parcourir…"), &dialog);
    imagePathLayout->addWidget(imagePathEdit);
    imagePathLayout->addWidget(browseButton);
    layout.addLayout(imagePathLayout);

    auto *format = new QComboBox(&dialog);
    format->addItems({tr("TIFF 16 bits"), tr("TIFF 8 bits, perte de précision"), tr("PSB 16 bits — calques par tuile"),
                      tr("JPEG, perte de précision"), tr("PSD 16 bits — calques par tuile")});
    constexpr int PSB_FORMAT_INDEX = 2;
    constexpr int JPEG_FORMAT_INDEX = 3;
    constexpr int PSD_FORMAT_INDEX = 4;

    connect(browseButton, &QPushButton::clicked, &dialog, [this, &dialog, imagePathEdit, format]() {
        const int index = format->currentIndex();
        const QString filter = index == JPEG_FORMAT_INDEX ? tr("Image JPEG (*.jpg *.jpeg);;Tous les fichiers (*.*)")
                               : (index == PSB_FORMAT_INDEX || index == PSD_FORMAT_INDEX)
                                   ? tr("Images Photoshop (*.psd *.psb);;Tous les fichiers (*.*)")
                                   : tr("Image TIFF (*.tif *.tiff);;Tous les fichiers (*.*)");
        const QString path = QFileDialog::getSaveFileName(&dialog, tr("Choisir l'emplacement de l'image finale"),
                                                          imagePathEdit->text(), filter);
        if (!path.isEmpty()) {
            imagePathEdit->setText(path);
        }
    });

    connect(format, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), &dialog,
            [imagePathEdit](int index) {
                QString path = imagePathEdit->text().trimmed();
                if (path.isEmpty())
                    return;
                const QString targetExt = index == JPEG_FORMAT_INDEX  ? QStringLiteral(".jpg")
                                          : index == PSB_FORMAT_INDEX ? QStringLiteral(".psb")
                                          : index == PSD_FORMAT_INDEX ? QStringLiteral(".psd")
                                                                      : QStringLiteral(".tif");
                const QFileInfo info(path);
                if (!info.suffix().isEmpty())
                    path.chop(info.suffix().size() + 1);
                imagePathEdit->setText(path + targetExt);
            });
    auto *splitLayers = new QCheckBox(tr("Créer un calque par tuile"), &dialog);
    splitLayers->setChecked(true);
    splitLayers->setEnabled(format->currentIndex() == PSB_FORMAT_INDEX || format->currentIndex() == PSD_FORMAT_INDEX);
    connect(
        format, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), &dialog,
        [splitLayers](int index) { splitLayers->setEnabled(index == PSB_FORMAT_INDEX || index == PSD_FORMAT_INDEX); });
    auto *report = new QCheckBox(tr("Générer le rapport d'assemblage (HTML)"), &dialog);
    report->setChecked(true);
    layout.addWidget(new QLabel(tr("Format de sortie"), &dialog));
    layout.addWidget(format);
    layout.addWidget(splitLayers);
    layout.addWidget(new QLabel(tr("Profil ICC conservé. Les calques PSD/PSB "
                                   "suivent les coutures de la mosaïque."),
                                &dialog));
    layout.addWidget(report);
    layout.addWidget(FrontendUtils::mutedLabel(tr("L'export de la mosaïque en pleine "
                                                  "résolution sera généré par le backend."),
                                               &dialog));

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &dialog);
    auto *exportButton = buttons->addButton(tr("Exporter…"), QDialogButtonBox::AcceptRole);
    layout.addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    connect(exportButton, &QPushButton::clicked, this, [this, &dialog, format, splitLayers, report, imagePathEdit]() {
        const int formatIndex = format->currentIndex();
        const bool exportJpeg = formatIndex == JPEG_FORMAT_INDEX;
        const bool exportPsb = formatIndex == PSB_FORMAT_INDEX;
        const bool exportPsd = formatIndex == PSD_FORMAT_INDEX;
        const bool exportPhotoshop = exportPsb || exportPsd;
        if (formatIndex != 0 && !exportJpeg && !exportPhotoshop) {
            QMessageBox::information(&dialog, tr("Format non disponible"),
                                     tr("Le TIFF 8 bits n'est pas encore pris en charge."));
            return;
        }
        const QString chosenPath = imagePathEdit->text().trimmed();
        if (chosenPath.isEmpty()) {
            QMessageBox::warning(&dialog, tr("Champ requis"),
                                 tr("Veuillez renseigner le nom ou le chemin du fichier image."));
            return;
        }

        if (mosaicFilePath.isEmpty() || !QFileInfo(mosaicFilePath).isFile()) {
            QMessageBox::warning(&dialog, tr("Export impossible"),
                                 tr("Aucun TIFF final disponible. Lancez un "
                                    "calcul complet avant l'export."));
            return;
        }

        QString destination = chosenPath;
        const QString expectedExtension = exportJpeg  ? QStringLiteral(".jpg")
                                          : exportPsb ? QStringLiteral(".psb")
                                          : exportPsd ? QStringLiteral(".psd")
                                                      : QStringLiteral(".tif");
        if (QFileInfo(destination).suffix().isEmpty()) {
            destination += expectedExtension;
        } else if (exportPhotoshop &&
                   QFileInfo(destination).suffix().compare(expectedExtension.mid(1), Qt::CaseInsensitive) != 0) {
            const QFileInfo chosenFile(destination);
            destination = chosenFile.dir().filePath(chosenFile.completeBaseName() + expectedExtension);
        }

        const QFileInfo requestedFile(destination);
        const QString extension = requestedFile.suffix();

        const bool isTiffExtension = extension.compare(QStringLiteral("tif"), Qt::CaseInsensitive) == 0 ||
                                     extension.compare(QStringLiteral("tiff"), Qt::CaseInsensitive) == 0;
        const bool isJpegExtension = extension.compare(QStringLiteral("jpg"), Qt::CaseInsensitive) == 0 ||
                                     extension.compare(QStringLiteral("jpeg"), Qt::CaseInsensitive) == 0;
        const bool isPsdExtension = extension.compare(QStringLiteral("psd"), Qt::CaseInsensitive) == 0;
        const bool isPsbExtension = extension.compare(QStringLiteral("psb"), Qt::CaseInsensitive) == 0;
        if ((exportJpeg && !isJpegExtension) || (exportPsd && !isPsdExtension) || (exportPsb && !isPsbExtension) ||
            (formatIndex == 0 && !isTiffExtension)) {
            QMessageBox::warning(&dialog, tr("Format non pris en charge"),
                                 exportJpeg  ? tr("Cet export produit un JPEG. Choisissez une "
                                                  "extension .jpg ou .jpeg.")
                                 : exportPsd ? tr("Cet export produit un PSD. Choisissez une "
                                                  "extension .psd.")
                                 : exportPsb ? tr("Cet export produit un PSB. Choisissez une "
                                                  "extension .psb.")
                                             : tr("Cet export produit un TIFF. Choisissez une "
                                                  "extension .tif ou .tiff."));
            return;
        }

        QDir destinationDirectory(requestedFile.absolutePath());
        if (!destinationDirectory.exists() && !QDir().mkpath(destinationDirectory.absolutePath())) {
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

        int counter = 1;
        while (QFileInfo::exists(destination)) {
            const QString numberedName =
                requestedFile.completeBaseName() + QStringLiteral(" (%1).").arg(counter) + extension;
            destination = destinationDirectory.filePath(numberedName);
            ++counter;
        }

        auto *canvas = dynamic_cast<ArtworkCanvas *>(workspaceUI ? workspaceUI->canvas() : nullptr);
        const bool isCropped = canvas && canvas->isCropped();
        cv::Rect exportRegion;

        if (isCropped || exportPhotoshop || exportJpeg) {
            const QRectF normalizedCropRect = isCropped ? canvas->cropNormalizedRect() : QRectF();
            IONs::PyramidalTiffReaderClass reader(IONs::pathFromUtf8(mosaicFilePath.toStdString()));
            int fullWidth = 0;
            int fullHeight = 0;
            std::string readError;
            if (!reader.getLevelDimensions(0, fullWidth, fullHeight, readError)) {
                QMessageBox::warning(&dialog, tr("Export impossible"),
                                     tr("Impossible de lire les dimensions de la "
                                        "mosaïque source : %1")
                                         .arg(QString::fromStdString(readError)));
                return;
            }

            exportRegion = cv::Rect(0, 0, fullWidth, fullHeight);
            if (isCropped) {
                const int cropX = qBound(0, static_cast<int>(normalizedCropRect.x() * fullWidth), fullWidth - 1);
                const int cropY = qBound(0, static_cast<int>(normalizedCropRect.y() * fullHeight), fullHeight - 1);
                const int cropWidth =
                    qBound(1, static_cast<int>(normalizedCropRect.width() * fullWidth), fullWidth - cropX);
                const int cropHeight =
                    qBound(1, static_cast<int>(normalizedCropRect.height() * fullHeight), fullHeight - cropY);
                exportRegion = cv::Rect(cropX, cropY, cropWidth, cropHeight);
            }
        }

        const std::filesystem::path sourcePath = IONs::pathFromUtf8(mosaicFilePath.toStdString());
        const std::filesystem::path destinationPath = IONs::pathFromUtf8(destination.toStdString());
        std::string writeError;
        if (exportPhotoshop) {
            IONs::PhotoshopExportRequest request;
            request.sourceTiffPath = sourcePath;
            request.region = exportRegion;
            request.destinationPath = destinationPath;
            request.isLargeDocument = exportPsb;
            request.splitLayers = splitLayers->isChecked();
            if (request.splitLayers) {
                std::vector<IONs::PhotoshopLayer> layers;
                if (projectGrid) {
                    const auto &grid = projectGrid->state();
                    for (int index = 0; index < grid.gridRows * grid.gridColumns && index < grid.gridTiles.size();
                         ++index) {
                        const GridTile &tile = grid.gridTiles.at(index);
                        if (tile.path.isEmpty() || tile.empty)
                            continue;
                        layers.push_back(
                            {static_cast<int>(layers.size()), QFileInfo(tile.path).fileName().toUtf8().toStdString()});
                    }
                }
                request.provenanceTiffPath = sourcePath.parent_path() / "mosaic_provenance.tif";
                request.maskTiffPath = sourcePath.parent_path() / "mosaic_mask.tif";
                request.layers = std::move(layers);
            }
            const bool exported = IONs::writePhotoshopDocument(request, writeError);
            if (!exported) {
                QMessageBox::warning(&dialog, tr("Export impossible"),
                                     tr("Impossible d'enregistrer le %1 : %2")
                                         .arg(exportPsb ? QStringLiteral("PSB") : QStringLiteral("PSD"),
                                              QString::fromStdString(writeError)));
                return;
            }
        } else if (exportJpeg) {
            const cv::Rect jpegRegion = isCropped ? exportRegion : cv::Rect();
            if (!StepsNs::exportTiffRegionToBaselineJpeg(sourcePath, jpegRegion, destinationPath, writeError)) {
                QMessageBox::warning(
                    &dialog, tr("Export impossible"),
                    tr("Impossible d'enregistrer le JPEG : %1").arg(QString::fromStdString(writeError)));
                return;
            }
        } else if (isCropped) {
            // Copie bloc par bloc pour éviter de charger une grande région en
            // mémoire.
            if (!IONs::copyRegionToTiledTiff(sourcePath, exportRegion, destinationPath, writeError)) {
                QMessageBox::warning(
                    &dialog, tr("Export impossible"),
                    tr("Impossible d'enregistrer le TIFF recadré : %1").arg(QString::fromStdString(writeError)));
                return;
            }
        } else {
            QFile sourceFile(mosaicFilePath);
            if (!sourceFile.copy(destination)) {
                QMessageBox::warning(&dialog, tr("Export impossible"),
                                     tr("Impossible de copier le TIFF : %1").arg(sourceFile.errorString()));
                return;
            }
        }

        // Retenu pour le prochain export de ce projet ; le cache et le calcul
        // n'en dépendent pas.
        const QFileInfo fileInfo(destination);
        lastExportDirectory = fileInfo.absolutePath();
        markProjectModified();

        if (report->isChecked()) {
            const QString reportName = projectName + QStringLiteral("_rapport.html");
            const QString defaultPath = QDir(lastExportDirectory).filePath(reportName);
            const QString path = QFileDialog::getSaveFileName(&dialog, tr("Enregistrer le rapport"), defaultPath,
                                                              tr("Rapport HTML (*.html)"));
            if (!path.isEmpty()) {
                QSaveFile file(path);
                const QString html =
                    QStringLiteral("<!doctype html><meta charset=\"utf-8\"><title>Rapport "
                                   "KIK-IRPA</title>"
                                   "<h1>Rapport d'assemblage : %1</h1><p>Généré le "
                                   "%2.</p><p>Format demandé : %3</p>"
                                   "<p>Fichier image : %4</p><p>Tuiles référencées : "
                                   "%5</p><p>Les mesures présentées sont celles de la "
                                   "maquette.</p>")
                        .arg(projectName.toHtmlEscaped(),
                             QDateTime::currentDateTime().toString(Qt::ISODate).toHtmlEscaped(),
                             format->currentText().toHtmlEscaped(), fileInfo.fileName().toHtmlEscaped())
                        .arg(projectGrid ? projectGrid->state().tilePaths.size() : 0);
                if (!file.open(QIODevice::WriteOnly) || file.write(html.toUtf8()) < 0 || !file.commit()) {
                    QMessageBox::warning(&dialog, tr("Export impossible"),
                                         tr("Le rapport n'a pas pu être enregistré."));
                    return;
                }
            }
        }

        updateStatus(tr("%1 exporté : %2").arg(format->currentText()).arg(fileInfo.absoluteFilePath()));
        dialog.accept();
    });
    dialog.exec();
}