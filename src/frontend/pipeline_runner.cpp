/*
 * .cpp : le POURQUOI
 * - choix de conception : un PipelineWorkerClass s'exécute dans un QThread dédié pour piloter
 *   le moteur C++ (PipelineNs::PipelineClass) sans bloquer la boucle d'événements de l'UI (GUI thread) ;
 * - cas limite : un second lancement est refusé tant que le run est actif ; la pause s'effectue
 *   proprement entre deux étapes ; le destructeur attend l'arrêt complet du thread pour éviter un crash (RAII) ;
 * - unité ou repère : progression de 0 à 100 % ; étapes numérotées de 1 à N ;
 * - raison non évidente : cette classe sert de façade stable conservant l'API historique des signaux
 *   afin de découpler l'interface Qt des mécanismes internes de multithreading du backend.
 */
/*
 * Header : le QUOI
 * Façade de pilotage et de suivi asynchrone du pipeline de calcul.
 * - ce que ça fait : démarre, met en pause, reprend ou annule l'exécution du pipeline et relaie ses flux ;
 * - ce que ça renvoie : signaux Qt (progression globale, étape active, messages du journal, mosaïque finale) ;
 * - quand ça lève une exception : ne lève pas d'exception ; les erreurs d'exécution backend sont capturées
 *   et transmises sous forme de signaux et de messages d'état vers l'interface.
 */

// src/frontend/pipeline_runner.cpp
#include "pipeline_runner.h"

#include "pipeline_worker.h"

#include <QImage>
#include <QThread>

PipelineRunnerClass::PipelineRunnerClass(QObject* parent)
    : QObject(parent) {
    // Les résultats traversent la frontière entre le thread du worker et celui de l'interface (connexion en file).
    qRegisterMetaType<PipelineResults>();
}

PipelineRunnerClass::~PipelineRunnerClass() {
    // Interruption et attente de terminaison du thread avant destruction complète (principe RAII).
    cancelRun();
    cleanUpThread();
}

void PipelineRunnerClass::cleanUpThread() {
    // Quitte la boucle d'événements du QThread et attend son arrêt effectif.
    if (workerThread) {
        workerThread->quit();
        workerThread->wait();
        delete workerThread;
        workerThread = nullptr;
    }
    if (worker) {
        delete worker;
        worker = nullptr;
    }
}

// Branche les signaux de calcul continu émis par le worker (avancement en %, étape courante, logs horodatés) pour les relayer en direct à la barre de progression et au journal de bord de l'interface.
void PipelineRunnerClass::setupProgressConnections() {
    // Relais des notifications de début de calcul et d'avancement vers l'interface.
    connect(worker, &PipelineWorkerClass::started, this, [this]() {
        emit runStarted();
        emit statusChanged(tr("Exécution asynchrone du pipeline backend..."));
    });

    // Mise à jour de l'étape active dans la chaîne de traitement (AssemblyTab) et la barre de statut.
    connect(worker, &PipelineWorkerClass::stepStarted, this, [this](int stepIdx, int total, const QString& name) {
        const QString title = name.isEmpty() ? tr("Étape %1/%2").arg(stepIdx).arg(total) : name;
        emit stepChanged(stepIdx, title);
    });

    connect(worker, &PipelineWorkerClass::stepCompleted, this, [this](int stepIdx, int total, const QString& name) {
        const QString title = name.isEmpty() ? tr("Étape %1/%2 OK").arg(stepIdx).arg(total) : name;
        emit stepChanged(stepIdx, title);
    });

    // Avancement interne d'une étape (ex. création des TIFF pyramidaux à l'étape import).
    connect(worker, &PipelineWorkerClass::stepProgressChanged, this,
            [this](int stepIdx, const QString& label, int percentage) {
                progress = percentage;
                emit stepChanged(stepIdx, label);
                emit progressAdvanced(percentage);
            });

    // Progression globale transmise à la barre d'avancement de WorkspaceUI.
    connect(worker, &PipelineWorkerClass::progressChanged, this, [this](int percentage) {
        progress = percentage;
        emit progressAdvanced(percentage);
    });

    // Transmission des messages du Logger backend vers BottomTabs et LogPanel.
    connect(worker, &PipelineWorkerClass::logMessageReceived, this, [this](const QString& msg, const QString& sev) {
        emit logMessage(msg);
        emit logMessageWithSeverity(msg, sev);
    });
}

// Branche les signaux de fin ou d'interruption du worker (mise en pause, annulation, succès final avec la mosaïque ou erreur) pour actualiser l'état global et libérer le thread.
void PipelineRunnerClass::setupStateConnections() {
    connect(worker, &PipelineWorkerClass::mosaicFileReady, this, &PipelineRunnerClass::mosaicFileReady);
    connect(worker, &PipelineWorkerClass::exportedMosaicFileReady, this, &PipelineRunnerClass::exportedMosaicFileReady);
    connect(worker, &PipelineWorkerClass::intermediatePreviewReady,
            this, &PipelineRunnerClass::intermediatePreviewReady);
    connect(worker, &PipelineWorkerClass::imageLayersReady, this,
            [this](const QVector<ImageLayer>& layers, const QRectF& bounds) {
                if (!imageLayersInvalidated)
                    emit imageLayersReady(layers, bounds);
            }, Qt::QueuedConnection);
    connect(worker, &PipelineWorkerClass::resultsReady, this, &PipelineRunnerClass::resultsReady);
    connect(worker, &PipelineWorkerClass::savedPreviewReady, this, &PipelineRunnerClass::savedPreviewReady);
    // Prise en compte de la mise en pause : libère le thread AVANT d'émettre les signaux (un slot peut relancer).
    connect(worker, &PipelineWorkerClass::pipelinePaused, this, [this](int atStep, const QString& name, bool restartPending) {
        running = false;
        paused = true;
        resumingFromPause = false;
        if (!restartPending)
            startFromStepName.clear();
        cleanUpThread();
        emit pausedStateChanged(true);
        emit statusChanged(tr("Pipeline en pause après l'étape %1 (%2).").arg(atStep).arg(name));
    });

    // Prise en compte de l'annulation manuelle demandée par l'opérateur.
    connect(worker, &PipelineWorkerClass::pipelineCancelled, this, [this]() {
        running = false;
        paused = false;
        resumingFromPause = false;
        cleanUpThread();
        emit pausedStateChanged(false);
        emit stepChanged(0, tr("Annulée"));
        emit statusChanged(tr("Exécution annulée."));
        emit runCancelled();
    });

    // Mémorise l'échec pour n'émettre runFailed qu'après nettoyage du thread dans handleWorkerFinished.
    connect(worker, &PipelineWorkerClass::pipelineFailed, this, [this](int stepNumber, const QString& stepTechnicalName, const QString& explanation) {
        pendingFailure = {true, stepNumber, stepTechnicalName, explanation};
    });

    // Réception du résultat final ou de l'erreur à la fin du pipeline.
    connect(worker, &PipelineWorkerClass::pipelineFinished, this,
            &PipelineRunnerClass::handleWorkerFinished);
}

void PipelineRunnerClass::handleWorkerFinished(bool success, const QString& errorText, const QImage& previewImage) {
    running = false;
    paused = false;
    resumingFromPause = false;
    const PendingFailure failure = pendingFailure;
    pendingFailure = {};
    // Libérer le thread avant d'émettre les signaux terminaux : si un slot relance un calcul, le nouveau thread
    // ne sera pas détruit par cleanUpThread().
    cleanUpThread();
    emit pausedStateChanged(false);

    if (success) {
        emit stepChanged(0, tr("Terminé"));
        emit statusChanged(tr("Calcul du pipeline terminé avec succès."));
        // Émission de l'image finale pour basculer automatiquement en mode Export sur le canevas.
        if (!previewImage.isNull()) emit mosaicReady(previewImage);
        emit runSucceeded();
        emit runFinished();
    } else {
        emit imageLayersReady({}, {});
        emit stepChanged(0, tr("Erreur"));
        emit statusChanged(tr("Erreur lors de l'exécution : %1").arg(errorText));
        emit runFinished();
        if (failure.hasError) {
            emit runFailed(failure.stepNumber, failure.stepTechnicalName, failure.explanation);
        }
    }
}

void PipelineRunnerClass::invalidateImageLayers() {
    imageLayersInvalidated = true;
    emit imageLayersReady({}, {});
}

void PipelineRunnerClass::startRun(int firstStep, bool isResume) {
    if (isBusy()) {
        emit statusChanged(tr("Une exécution du pipeline est déjà en cours."));
        return;
    }

    firstStepNumber = firstStep;
    progress = 0;
    running = true;
    paused = false;
    imageLayersInvalidated = false;

    pendingFailure = {};

    cleanUpThread();

    // Création du QThread et déplacement du worker vers ce thread dédié.
    workerThread = new QThread(this);
    worker = new PipelineWorkerClass();
    worker->moveToThread(workerThread);

    setupProgressConnections();
    setupStateConnections();

    // Déclenchement de runPipeline dès que la boucle d'événements du QThread démarre.
    // Capture le pointeur local (pas this->worker) pour éviter toute lecture inter-thread non synchronisée.
    const QString script = scriptJson;
    const QString startStep = startFromStepName;
    PipelineWorkerClass* activeWorker = worker;
    connect(workerThread, &QThread::started, activeWorker, [activeWorker, script, startStep, isResume]() {
        activeWorker->runPipeline(script, startStep, true, isResume);
    });

    emit runScheduled();
    if (!waitingForPyramids) dispatchRun();
}

void PipelineRunnerClass::deferScheduledRun() {
    if (!running || !workerThread || workerThread->isRunning()) return;
    waitingForPyramids = true;
    emit runDeferred();
    emit statusChanged(tr("Attente de la fin de la préparation des pyramides…"));
}

void PipelineRunnerClass::startDeferredRun() {
    if (!waitingForPyramids) return;
    waitingForPyramids = false;
    dispatchRun();
}

void PipelineRunnerClass::dispatchRun() {
    if (!workerThread || workerThread->isRunning()) return;
    emit runDispatched();
    resumingFromPause = false;
    if (workerThread) workerThread->start();
}

void PipelineRunnerClass::loadSavedResults(const QString& scriptJsonText) {
    if (isBusy()) return;
    cleanUpThread();
    scriptJson = scriptJsonText;
    startFromStepName.clear();
    loadingSavedResults = true;
    imageLayersInvalidated = false;
    paused = false;
    emit pausedStateChanged(false);
    workerThread = new QThread(this);
    worker = new PipelineWorkerClass();
    worker->moveToThread(workerThread);
    setupProgressConnections();
    setupStateConnections();
    connect(worker, &PipelineWorkerClass::savedResultsLoaded, this,
            [this](bool success, bool complete, const QString& error, int restoredSteps) {
        loadingSavedResults = false;
        cleanUpThread();
        emit savedResultsLoaded(success, complete, error, restoredSteps);
    });
    PipelineWorkerClass* activeWorker = worker;
    connect(workerThread, &QThread::started, activeWorker, [activeWorker, scriptJsonText]() {
        activeWorker->loadSavedResults(scriptJsonText);
    });
    emit statusChanged(tr("Chargement des résultats enregistrés sans recalcul…"));
    workerThread->start();
}

void PipelineRunnerClass::pauseRun() {
    // Demande au moteur backend d'interrompre le calcul dès la fin de l'étape courante.
    if (worker && running) {
        emit statusChanged(tr("Demande de mise en pause en cours..."));
        worker->requestPause();
    }
}

void PipelineRunnerClass::resumeRun() {
    if (!paused) return;
    // Une relance en pause avant le nettoyage reprend avec son script et son étape de départ d'origine.
    resumingFromPause = true;
    startRun(firstStepNumber, startFromStepName.isEmpty());
}

void PipelineRunnerClass::cancelRun() {
    // Demande l'arrêt après l'étape courante, ou annule un pipeline déjà en pause.
    if (!running && !paused && !loadingSavedResults) return;
    if (paused || waitingForPyramids) {
        waitingForPyramids = false;
        running = false;
        paused = false;
        cleanUpThread();
        emit pausedStateChanged(false);
        emit stepChanged(0, tr("Annulée"));
        emit statusChanged(tr("Exécution annulée."));
        emit runCancelled();
    } else if (worker && (running || loadingSavedResults)) {
        emit statusChanged(tr("Arrêt après l'étape en cours…"));
        worker->requestCancel();
    }
}

void PipelineRunnerClass::showComparison() {
    emit comparisonRequested();
}

void PipelineRunnerClass::toggleComparison() {
    comparisonVisible = !comparisonVisible;
    emit comparisonVisibilityChanged(comparisonVisible);
    emit statusChanged(comparisonVisible
        ? tr("Comparaison affichée : curseur de séparation actif.")
        : tr("Comparaison côte à côte affichée."));
}

void PipelineRunnerClass::keepComparisonA() {
    emit statusChanged(tr("Résultat A conservé ; les étapes suivantes sont à refaire."));
}

void PipelineRunnerClass::keepComparisonB() {
    emit statusChanged(tr("Résultat B conservé ; les étapes suivantes sont à refaire."));
}
