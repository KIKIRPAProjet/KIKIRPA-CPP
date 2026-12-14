#pragma once

#include <QTabWidget>
#include <QVector>
#include "projectgrid.h"
#include "image_layer.h"

class MainWindow;
class WorkspaceCenter;
class GridTab;
class AlignmentTab;
class MasksTab;
class AssemblyTab;
class VerificationTab;
class QWidget;
class QPushButton;
struct PipelineResults;

class RightPanel : public QTabWidget
{
    Q_OBJECT
public:
    // Plafond de largeur du panneau (issue #339 : il mangeait l'espace de travail). Il borne aussi la largeur
    // minimale déduite du contenu, sinon un libellé insécable — un nom de fichier — le ferait sauter.
    static constexpr int kMaximumPanelWidthPx = 480;

    explicit RightPanel(MainWindow *mainWindow, ProjectGrid *projectGrid,
                        WorkspaceCenter *centerArea, QWidget *parent = nullptr);

    GridTab *gridTab() const { return m_gridTab; }
    AlignmentTab *alignmentTab() const { return m_alignmentTab; }
    MasksTab *masksTab() const { return m_masksTab; }
    void showGridTab();
    void showPairTab();
    int canvasControlsTabIndex() const { return m_canvasControlsTabIndex; }
    void setCanvasControlsMode(int mode);

    void updateGridState(const ProjectGrid::State &gridState);
    void setImageLayers(const QVector<ImageLayer> &layers, const QRectF &bounds = {});
    void setActiveStep(int stepNumber);
    VerificationTab *verificationTab() const { return m_verificationTab; }
    void updateVerificationReport(const PipelineResults &results);
    // Ajuste la largeur minimale au contenu réel des onglets (après application du QSS) pour éviter tout rognage.
    void updateMinimumWidthFromContent();

private:
    // Largeur réellement peinte de la barre de défilement verticale (QSS), avec repli sur la métrique du style.
    int verticalScrollBarWidth() const;

    MainWindow *m_mainWindow;
    ProjectGrid *m_projectGrid;
    WorkspaceCenter *m_centerArea;

    GridTab *m_gridTab = nullptr;
    AlignmentTab *m_alignmentTab = nullptr;
    MasksTab *m_masksTab = nullptr;
    AssemblyTab *m_assemblyTab = nullptr;
    VerificationTab *m_verificationTab = nullptr;
    QWidget *m_canvasControlsPage = nullptr;
    QPushButton *m_overviewButton = nullptr;
    QPushButton *m_provenanceButton = nullptr;
    QPushButton *m_seamLineButton = nullptr;
    int m_canvasControlsTabIndex = -1;
    int m_alignmentTabIndex = -1;   // index de l'onglet Paire (sa page est une zone de défilement)
};
