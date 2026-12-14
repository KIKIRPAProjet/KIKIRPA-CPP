#pragma once

#include <QSize>
#include <QWidget>

class ArtworkCanvas;
class QLabel;
class QListWidget;
struct PipelineResults;

// Onglet Vérification (mode Image finale) : verdicts du contrôle qualité (step final-verification), vignette
// annotée et liste des zones à regarder. Un clic sur une zone centre la mosaïque dessus.
class VerificationTab : public QWidget
{
    Q_OBJECT
public:
    explicit VerificationTab(ArtworkCanvas *canvas, QWidget *parent = nullptr);
    void setResults(const PipelineResults &results);

    // Pour les tests : texte du verdict global et nombre de zones listées.
    QString summaryText() const;
    int issueCount() const;

private:
    void showPlaceholder(const QString &text, bool isFailure);
    void showThumbnail(const PipelineResults &results);
    void fillIssues(const PipelineResults &results);

    ArtworkCanvas *m_canvas;
    QLabel *m_summaryLabel = nullptr;
    QLabel *m_coverageLabel = nullptr;
    QLabel *m_positioningLabel = nullptr;
    QLabel *m_seamsLabel = nullptr;
    QLabel *m_saturationLabel = nullptr;
    QLabel *m_thumbnailLabel = nullptr;
    QLabel *m_issuesTitle = nullptr;
    QListWidget *m_issuesList = nullptr;
    QSize m_mosaicFullSize;
};
