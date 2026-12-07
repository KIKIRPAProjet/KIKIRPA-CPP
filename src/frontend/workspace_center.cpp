// src/frontend/workspace_center.cpp
#include "workspace_center.h"
#include "mainwindow.h"
#include "frontendutils.h"
#include "artworkcanvas.h"

#include <algorithm>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QMessageBox>
#include <QDir>
#include <QFileInfo>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QSignalBlocker>

namespace {
constexpr double kMaxScale = 1000000.0;
constexpr int kScaleDecimals = 6;
constexpr double kScaleStep = 0.01;
}

WorkspaceCenter::WorkspaceCenter(MainWindow *mainWindow, QWidget *parent)
    :QWidget(parent), m_mainWindow(mainWindow)
{
    auto *centerLayout = new QVBoxLayout(this);
    centerLayout->setContentsMargins(0,0,0,0);

    createProjectMode();
    centerLayout->addWidget(m_projectInfoPanel,1);

    createCanvasAndControls();

    m_projectInfoPanel->setVisible(false);
}

void WorkspaceCenter::createProjectMode()
{
    m_projectInfoPanel = new QWidget(this);
    auto *projectInfoLayout = new QVBoxLayout(m_projectInfoPanel);
    projectInfoLayout->setContentsMargins(32, 32, 32, 32);
    projectInfoLayout->setSpacing(14);

    auto *projectInfoTitle = new QLabel(tr("Informations du projet"), m_projectInfoPanel);
    projectInfoTitle->setStyleSheet(QStringLiteral("font-size:18px;font-weight:600;"));
    projectInfoLayout->addWidget(projectInfoTitle);

    auto *projectNameForm = new QFormLayout;
    m_projectNameEdit = new QLineEdit(m_projectInfoPanel);
    m_projectNameEdit->setObjectName(QStringLiteral("projectNameEdit"));

    auto *renameProject = FrontendUtils::makeButton(tr("Renommer"), m_projectInfoPanel);
    renameProject->setEnabled(false);
    auto *projectNameRow = new QHBoxLayout;
    projectNameRow->addWidget(m_projectNameEdit, 1);
    projectNameRow->addWidget(renameProject);
    projectNameForm->addRow(tr("Nom du projet"), projectNameRow);

    auto performRename = [this, renameProject]() {
        const QString newName = m_projectNameEdit->text().trimmed();
        if (newName.isEmpty()) {
            QMessageBox::warning(m_mainWindow, tr("Nom invalide"),
                tr("Le nom du projet ne peut pas être vide."));
            return;
        }
        if (newName == m_mainWindow->projectName)
            return;
        m_mainWindow->renameProject(newName);
        renameProject->setEnabled(false);
    };

    connect(m_projectNameEdit, &QLineEdit::textChanged, this, [this, renameProject](const QString &text) {
        const QString trimmed = text.trimmed();
        renameProject->setEnabled(!trimmed.isEmpty() && trimmed != m_mainWindow->projectName);
    });
    connect(m_projectNameEdit, &QLineEdit::returnPressed, this, performRename);
    connect(renameProject, &QPushButton::clicked, this, performRename);

    projectInfoLayout->addLayout(projectNameForm);

    m_projectFolderLabel = FrontendUtils::mutedLabel(QString(), m_projectInfoPanel);
    m_projectFolderLabel->setWordWrap(true);
    projectInfoLayout->addWidget(m_projectFolderLabel);

    m_projectFormatLabel = new QLabel(m_projectInfoPanel);
    m_projectFormatLabel->setWordWrap(true);
    projectInfoLayout->addWidget(m_projectFormatLabel);

    auto *artworkForm = new QFormLayout;
    artworkForm->setFieldGrowthPolicy(QFormLayout::FieldsStayAtSizeHint);

    m_modalityCombo = new QComboBox(m_projectInfoPanel);
    m_modalityCombo->addItems({tr("Lumière visible"), tr("Lumière rasante"), tr("Infrarouge"),
                               tr("Ultraviolet"), tr("Radiographie")});
    artworkForm->addRow(tr("Modalité"), m_modalityCombo);

    m_scaleSpin = new QDoubleSpinBox(m_projectInfoPanel);
    m_scaleSpin->setRange(0.0, kMaxScale);
    m_scaleSpin->setDecimals(kScaleDecimals);
    m_scaleSpin->setSingleStep(kScaleStep);
    m_scaleSpin->setSpecialValueText(tr("À renseigner"));
    m_scaleSpin->setSuffix(tr(" µm/pixel"));
    artworkForm->addRow(tr("Échelle"), m_scaleSpin);

    projectInfoLayout->addLayout(artworkForm);

    connect(m_modalityCombo, &QComboBox::currentTextChanged, this, [this](const QString &value) {
        if (m_mainWindow->projectGrid)
            m_mainWindow->projectGrid->setModality(value);
    });
    connect(m_scaleSpin, static_cast<void (QDoubleSpinBox::*)(double)>(&QDoubleSpinBox::valueChanged),
            this, [this](double value) {
        if (m_mainWindow->projectGrid)
            m_mainWindow->projectGrid->setScaleMmPerPixel(value);
    });

    projectInfoLayout->addStretch();
}

void WorkspaceCenter::createCanvasAndControls()
{
    m_canvas = new ArtworkCanvas(this);
    static_cast<QVBoxLayout *>(layout())->addWidget(m_canvas,1);

    auto *canvasControls = new QWidget;
    canvasControls->setObjectName(QStringLiteral("canvasControls"));
    auto *canvasControlsLayout = new QHBoxLayout(canvasControls);
    canvasControlsLayout->setContentsMargins(8, 3, 8, 3);
    
    auto *minus = FrontendUtils::makeButton(QStringLiteral("−"), canvasControls);
    minus->setToolTip(tr("Zoom arrière (Ctrl+-)"));
    auto *plus = FrontendUtils::makeButton(QStringLiteral("+"), canvasControls);
    plus->setToolTip(tr("Zoom avant (Ctrl++)"));
    
    m_zoomLabel = new QLabel(QStringLiteral("100 %"));
    m_zoomLabel->setMinimumWidth(48);

    auto *fit = FrontendUtils::makeButton(tr("Ajuster"), canvasControls);
    fit->setToolTip(tr("Ajuster à la fenêtre (Ctrl+0)"));
    auto *oneToOne = FrontendUtils::makeButton(QStringLiteral("100 %"), canvasControls);
    oneToOne->setToolTip(tr("Réinitialiser le zoom à 100 %"));
    auto *overviewBtn = FrontendUtils::makeButton(tr("Vue d'ensemble"), canvasControls);
    overviewBtn->setToolTip(tr("Revenir à la vue de toutes les tuiles (Échap)"));
    overviewBtn->setObjectName(QStringLiteral("pairOverviewButton"));
    overviewBtn->setVisible(false);
    overviewBtn->setEnabled(false);
    auto *overlayDiff = FrontendUtils::makeButton(tr("Superposer (différence)"), canvasControls);
    overlayDiff->setCheckable(true);
    overlayDiff->setObjectName(QStringLiteral("pairOverlayButton"));
    overlayDiff->setVisible(false);

    auto *provenanceBtn = FrontendUtils::makeButton(tr("Provenance des tuiles"), canvasControls);
    provenanceBtn->setCheckable(true);
    provenanceBtn->setToolTip(tr("Colorer chaque zone selon la tuile d'origine des pixels"));
    provenanceBtn->setObjectName(QStringLiteral("tileProvenanceButton"));
    provenanceBtn->setVisible(false);

    canvasControlsLayout->addWidget(minus);
    canvasControlsLayout->addWidget(plus);
    canvasControlsLayout->addWidget(m_zoomLabel);
    canvasControlsLayout->addWidget(fit);
    canvasControlsLayout->addWidget(oneToOne);
    canvasControlsLayout->addWidget(overviewBtn);
    canvasControlsLayout->addWidget(overlayDiff);
    canvasControlsLayout->addWidget(provenanceBtn);
    canvasControlsLayout->addStretch();

    auto *applyCropButton = FrontendUtils::makeButton(tr("Valider le recadrage"), canvasControls);
    applyCropButton->setObjectName(QStringLiteral("applyCropButton"));
    applyCropButton->setVisible(false); // Visible uniquement en mode Image finale
    canvasControlsLayout->addWidget(applyCropButton);

    auto *resetCropButton = FrontendUtils::makeButton(tr("Annuler le recadrage"), canvasControls);
    resetCropButton->setObjectName(QStringLiteral("resetCropButton"));
    resetCropButton->setVisible(false); // Visible uniquement en mode Image finale
    canvasControlsLayout->addWidget(resetCropButton);

    auto *exportButton = FrontendUtils::makeButton(tr("Exporter l'image…"), canvasControls, true);
    exportButton->setObjectName(QStringLiteral("exportImageButton"));
    exportButton->setVisible(false); // Visible uniquement en mode Image finale
    canvasControlsLayout->addWidget(exportButton);

    static_cast<QVBoxLayout *>(layout())->addWidget(canvasControls);

    connect(minus, &QPushButton::clicked, this, [this]() {
        m_canvas->setZoom(FrontendUtils::nextZoomOut(m_canvas->zoom()));
    });
    connect(plus, &QPushButton::clicked, this, [this]() {
        m_canvas->setZoom(FrontendUtils::nextZoomIn(m_canvas->zoom()));
    });
    connect(fit, &QPushButton::clicked, m_canvas, &ArtworkCanvas::fitToWindow);
    connect(oneToOne, &QPushButton::clicked, this, [this]() { m_canvas->setZoom(100); });
    // Le zoom est celui du canevas : boutons, menu, molette et « Ajuster » passent tous par ce signal.
    connect(m_canvas, &ArtworkCanvas::zoomChanged, this, [this](qreal zoom) {
        m_zoomLabel->setText(FrontendUtils::formatZoomPercent(zoom) + QStringLiteral(" %"));
    });
    connect(overviewBtn, &QPushButton::clicked, this, [this]() {
        if (m_canvas->isPickingPoints()) {
            emit m_canvas->pointPickingCancelled();
        }
        m_canvas->setPairOverlayMode(false);
        m_canvas->setPairIsolated(false);
        m_mainWindow->updateStatus(tr("Vue Alignement : toutes les tuiles et leurs paires."));
    });
    connect(m_canvas, &ArtworkCanvas::pairViewModeChanged, this, [this, overviewBtn, overlayDiff]() {
        const QSignalBlocker blocker(overlayDiff);
        overlayDiff->setChecked(m_canvas->isPairOverlayMode());
        overviewBtn->setEnabled(m_canvas->isPairIsolated() || m_canvas->isPairOverlayMode());
    });
    connect(overlayDiff, &QPushButton::toggled, this, [this](bool checked) {
        m_canvas->setPairOverlayMode(checked);
        m_mainWindow->updateStatus(checked
            ? tr("Vue Paire : superposition (différence) activée.")
            : tr("Vue Paire : examen des 2 tuiles côte à côte."));
    });
    connect(provenanceBtn, &QPushButton::toggled, this, [this](bool checked) {
        m_canvas->setTileProvenanceVisible(checked);
        m_mainWindow->updateStatus(checked
            ? tr("Provenance des tuiles affichée (une couleur par tuile).")
            : tr("Provenance des tuiles masquée."));
    });
    connect(applyCropButton, &QPushButton::clicked, this, [this]() {
        if (m_canvas->hasActiveCropSelection()) {
            m_canvas->applyCrop();
            m_mainWindow->updateStatus(tr("Recadrage validé et appliqué à l'image."));
        } else {
            m_mainWindow->updateStatus(tr("Tracez d'abord une zone sur l'image avec l'outil Recadrer."));
        }
    });
    connect(resetCropButton, &QPushButton::clicked, this, [this]() {
        m_canvas->resetCrop();
        m_mainWindow->updateStatus(tr("Recadrage réinitialisé : image complète restaurée."));
    });
    connect(exportButton, &QPushButton::clicked, this, [this]() {
        m_mainWindow->showExportDialog();
    });
}

void WorkspaceCenter::setProjectNameText(const QString &projectName)
{
    m_lastSyncedProjectName = projectName;
    if (!m_projectNameEdit)
        return;
    const QSignalBlocker blocker(m_projectNameEdit);
    m_projectNameEdit->setText(projectName);
}

void WorkspaceCenter::updateProjectInfo(const QString &projectName, const ProjectGrid::State &gridState)
{
    if (m_lastSyncedProjectName != projectName) {
        setProjectNameText(projectName);
    }

    m_projectFolderLabel->setText(gridState.tileDirectory.isEmpty()
            ? tr("Dossier sélectionné : aucun dossier")
            : tr("Dossier sélectionné :\n%1").arg(gridState.tileDirectory));
    
    const QFileInfoList folderFiles = gridState.tileDirectory.isEmpty()
            ? QFileInfoList()
            : QDir(gridState.tileDirectory).entryInfoList(
                  QDir::Files | QDir::NoDotAndDotDot, QDir::Name | QDir::IgnoreCase);
        
    int validFiles = 0;
    for (const QFileInfo &file : folderFiles) {
        const QString suffix = file.suffix().toLower();
            if (suffix == QStringLiteral("tif") || suffix == QStringLiteral("tiff"))
                ++validFiles;
        }   
    const bool allFilesValid = !folderFiles.isEmpty() && validFiles == folderFiles.size();
    // Un projet se crée maintenant sans tuiles : rien à juger tant qu'aucune n'est importée.
    if (gridState.tilePaths.isEmpty()) {
        m_projectFormatLabel->setText(tr("Format : aucune tuile importée pour le moment."));
        m_projectFormatLabel->setStyleSheet(QStringLiteral("color:#8a8a8a;"));
        return;
    }

    m_projectFormatLabel->setText(allFilesValid
            ? tr("Format : tous les éléments sont au format TIFF compatible (%1 fichier(s)).")
                  .arg(validFiles)
            : tr("Format : %1 fichier(s) TIFF compatible(s) sur %2 ; certains éléments "
                "ne sont pas au bon format.")
                  .arg(validFiles).arg(folderFiles.size()));

    m_projectFormatLabel->setStyleSheet(allFilesValid
            ? QStringLiteral("color:#66c98a;")
            : QStringLiteral("color:#e0a45f;"));

    if (m_scaleSpin) {
        const QSignalBlocker blocker(m_scaleSpin);
        m_scaleSpin->setValue(gridState.scaleMmPerPixel);
    }
    if (m_modalityCombo) {
        const QSignalBlocker blocker(m_modalityCombo);
        const int index = m_modalityCombo->findText(gridState.modality);
        m_modalityCombo->setCurrentIndex(index >= 0 ? index : 0);
        if (index < 0 && m_mainWindow->projectGrid)
            m_mainWindow->projectGrid->setModality(m_modalityCombo->currentText());
    }
}