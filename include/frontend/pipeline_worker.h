// include/frontend/pipeline_worker.h
#pragma once

#include "image_layer.h"
#include "pipeline_results.h"

#include <QImage>
#include <QObject>
#include <QString>
#include <QMutex>
#include <QVector>

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>

namespace PipelineNs {
    class PipelineClass;
    struct StepProgress;
}

namespace StepNs {
    class DataStoreClass;
}

// Exécuteur asynchrone du pipeline backend, destiné à vivre dans un QThread dédié.
class PipelineWorkerClass : public QObject {
    Q_OBJECT

    public:
        explicit PipelineWorkerClass(QObject* parent = nullptr);
        ~PipelineWorkerClass() override;

        bool isPaused() const { return pauseRequested.load(); }
        bool isCancelled() const { return cancelRequested.load(); }
        // Catégorise un message backend ("info", "success", "warning", "error") pour le Journal.
        static QString classifyLogSeverity(const QString& message);

    public slots:
        // Construit et lance le pipeline à partir du script JSON fourni.
        void runPipeline(const QString& scriptJsonText, const QString& startFromStep = QString(), bool skipCompletedSteps = true, bool isResume = false);
        // Lecture seule des checkpoints, sans lancement du pipeline ni réécriture de run.json.
        void loadSavedResults(const QString& scriptJsonText);
        void requestPause();
        // Demande l'arrêt du pipeline à la fin de l'étape courante.
        void requestCancel();

    signals:
        void started();
        void stepStarted(int stepIndex, int totalSteps, const QString& stepName);
        void stepCompleted(int stepIndex, int totalSteps, const QString& stepName);
        // Progression interne d'un step (ex. préparation des TIFF pyramidaux tuile par tuile).
        void stepProgressChanged(int stepIndex, const QString& label, int percentage);
        void progressChanged(int percentage);
        void logMessageReceived(const QString& message, const QString& severity);
        void pipelinePaused(int lastCompletedStepIndex, const QString& lastCompletedStepName, bool restartPending);
        void pipelineFinished(bool success, const QString& errorMessage, const QImage& previewImage);
        // Émis lorsqu'une étape ou l'initialisation échoue (hors pause et annulation).
        void pipelineFailed(int stepNumber, const QString& stepTechnicalName, const QString& explanation);
        void intermediatePreviewReady(const QImage& previewImage);
        void imageLayersReady(const QVector<ImageLayer>& layers, const QRectF& bounds);
        void pipelineCancelled();
        void mosaicFileReady(const QString& imagePath);
        void exportedMosaicFileReady(const QString& imagePath);
        // Paires et lignes de couture calculées, émis avant pipelineFinished ou pipelinePaused.
        void resultsReady(const PipelineResults& results);
        void savedPreviewReady(const QImage& image);
        // restoredSteps : longueur du préfixe de checkpoints relu sans erreur.
        void savedResultsLoaded(bool success, bool complete, const QString& errorMessage, int restoredSteps);

    private:
        // Parse et valide la configuration avant exécution.
        bool initializePipeline(const QString& scriptJsonText, const QString& startFromStep, bool skipCompletedSteps, bool isResume);
        // Traite chaque ligne émise par le Logger backend et émet les signaux de progression.
        void handleLogMessage(const QString& message, int totalSteps);
        // Traduit l'avancement interne d'un step backend en libellé et pourcentage global pour l'UI.
        void handleStepProgress(const PipelineNs::StepProgress& progress);
        // Analyse l'état de sortie de run() et émet le signal approprié.
        void processExecutionResult(bool success, const std::string& executionError);
        // Identifie l'étape en échec et émet pipelineFailed avec une explication lisible.
        void emitPipelineFailure(const std::string& executionError);
        QVector<ImageLayer> collectImageLayers(QRectF& bounds);
        // Construit l'image d'aperçu à partir des données du DataStore.
        QImage generatePreviewImage();
        // Paires et lignes de couture du DataStore ; previewSize vide : pas de calque de couture.
        PipelineResults collectResults(const QSize& previewSize);
        // Rapport de vérification et taille du canevas, indépendants des fichiers de la mosaïque.
        static void attachVerification(PipelineResults& results, const StepNs::DataStoreClass& dataStore);
        // Calque du masque d'exclusion ; un échec n'empêche pas d'afficher le reste.
        void attachExcludedMaskOverlay(PipelineResults& results, const StepNs::DataStoreClass& dataStore,
                                       const QSize& previewSize);
        std::size_t restoreResults();
        void publishRestoredResults();
        // Capture les paramètres et transformations du calcul terminé.
        QString collectAssemblyReport();

        void resetRunCaches();

        std::unique_ptr<PipelineNs::PipelineClass> pipeline;
        mutable QMutex pipelineMutex;
        std::atomic<bool> pauseRequested{false};
        std::atomic<bool> cancelRequested{false};
        QString lastErrorLog;

        // Caches internes au run courant : évitent de relire 3× mosaic_image.tif / mosaic_mask.tif
        // et de reconstruire 4× les lignes de couture entre seam -> fusion -> export -> fin.
        QImage cachedFusedPreview;
        bool fusedPreviewCacheValid = false;
        QImage cachedExcludedMaskOverlay;
        QSize cachedExcludedMaskSize;
        bool excludedMaskCacheValid = false;
        SeamLines cachedSeamLines;
        QSize cachedSeamPreviewSize;
        bool seamsCacheValid = false;
};
