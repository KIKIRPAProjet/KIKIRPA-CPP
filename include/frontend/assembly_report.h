// include/frontend/assembly_report.h
#pragma once

#include <QRect>
#include <QSize>
#include <QString>
#include <QJsonObject>

#include <cstdint>

namespace PipelineNs { class PipelineClass; }

namespace FrontendNs {

    struct AssemblyReportExport {
        QString projectName;
        QString imageFile;
        QString format;
        // Rectangle réellement exporté, en pixels dans la mosaïque source.
        // Vide si aucun recadrage n'a été appliqué.
        QRect crop;
        QSize writtenSize;
        QJsonObject tiffMetadata;
    };

    // Capture uniquement les données du calcul terminé ; ne consulte pas les réglages UI.
    QString captureAssemblyReport(const PipelineNs::PipelineClass& pipeline);

    enum class AssemblyReportMatch : std::uint8_t { Unverified, Match, Mismatch };

    AssemblyReportMatch matchAssemblyReport(const QString& snapshotJson, const QString& mosaicPath,
                                            const QString& scriptJson = {});

    // Lit les caractéristiques du fichier exporté sans charger ses pixels.
    QJsonObject readReportTiffMetadata(const QString& imagePath);

    // Produit un résumé lisible d'une page ou deux, autonome et sans dépendance réseau. Sa longueur ne suit pas la
    // taille de l'œuvre : les mesures détaillées restent dans l'historique du projet (snapshotJson).
    // Toutes les données variables sont échappées avant insertion dans le HTML.
    QString buildAssemblyReportHtml(
        const QString& snapshotJson,
        const AssemblyReportExport& exportInfo);

}