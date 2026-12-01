#pragma once

#include "projectgrid.h"

#include <QWidget>

class QLabel;
class QProgressBar;
class QPushButton;
class QStackedWidget;
class QVariantAnimation;
class TileMosaicPreviewWidget;
class StageGuideCard;

/**
 * Panneau d'accueil interactif affiché sur la page « 1 Projet » pendant la préparation des pyramides.
 * Combine :
 *  - une mini-mosaïque vivante des vignettes qui arrivent tuile par tuile et un bouton vers « 2 Tuiles »,
 *  - des cartes explicatives synchronisées et animées vers les réglages de l'onglet « Chaîne » à droite,
 *  - un carrousel visuel en 3 diapositives présentant les modes et boutons de l'application.
 */
class ProjectOnboardingPanel : public QWidget
{
    Q_OBJECT

public:
    explicit ProjectOnboardingPanel(QWidget *parent = nullptr);
    ~ProjectOnboardingPanel() override;

    void updateProjectState(const ProjectGrid::State &gridState, bool generatingPyramids);
    void setPyramidProgress(const QString &message, int percentage);

signals:
    void openGridRequested();
    void stageGuideHovered(int stageIndex);
    void stageGuideClicked(int stageIndex);

private:
    void createProgressSection(QWidget *parent);
    void createChainGuideSection(QWidget *parent);
    void createCarouselSection(QWidget *parent);

    void refreshMethodSummaries(const FrontendNs::PipelineChoices &choices);
    void updateCtaVisualState();
    void setCarouselIndex(int index);

    QLabel *m_statusBadge = nullptr;
    QLabel *m_progressDetailLabel = nullptr;
    QProgressBar *m_progressBar = nullptr;
    QLabel *m_progressHintLabel = nullptr;
    TileMosaicPreviewWidget *m_mosaicPreview = nullptr;
    QPushButton *m_openGridButton = nullptr;
    QVariantAnimation *m_ctaPulseAnim = nullptr;

    QLabel *m_rightPointerLabel = nullptr;
    QLabel *m_chainHintLabel = nullptr;
    QVariantAnimation *m_pointerPulseAnim = nullptr;
    QVector<StageGuideCard *> m_stageCards;

    QStackedWidget *m_carouselStack = nullptr;
    QLabel *m_carouselCounterLabel = nullptr;
    QPushButton *m_prevSlideButton = nullptr;
    QPushButton *m_nextSlideButton = nullptr;
    QVector<QPushButton *> m_dotButtons;

    int m_tileCount = 0;
    int m_percentage = 0;
    bool m_generatingPyramids = false;
    bool m_isReady = false;
    QString m_lastProgressMessage;
};
