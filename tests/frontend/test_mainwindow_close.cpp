// tests/frontend/test_mainwindow_close.cpp
// Fermeture de la fenêtre principale (issue #426) : Fichier → Quitter passe par les mêmes protections que la croix, et
// un calcul qui se termine pendant la confirmation ne fige pas l'application.

#include "mainwindow.h"
#include "menubar_manager.h"
#include "pipeline_runner.h"

#include <gtest/gtest.h>

#include <QAbstractButton>
#include <QApplication>
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QMessageBox>
#include <QMetaObject>
#include <QString>
#include <QStringView>
#include <QTimer>
#include <QWidget>

#include <functional>

namespace {

    constexpr int MODAL_POLL_INTERVAL_MS = 20;
    constexpr int CLOSE_TIMEOUT_MS = 5000;

    constexpr char16_t PROJECT_MODIFIED_TITLE[] = u"Projet modifié";
    constexpr char16_t RUNNING_PIPELINE_TITLE[] = u"Calcul en cours";

    // Traite les événements jusqu'à ce que `condition` soit vraie, ou jusqu'à l'échéance.
    bool waitUntil(const std::function<bool()> &condition, int timeoutMs)
    {
        const QDeadlineTimer deadline(timeoutMs);
        while (!condition() && !deadline.hasExpired())
            QCoreApplication::processEvents(QEventLoop::AllEvents, MODAL_POLL_INTERVAL_MS);
        return condition();
    }

    // Bouton de `box` qui a le rôle `role`, ou nullptr.
    QAbstractButton *buttonWithRole(const QMessageBox &box, QMessageBox::ButtonRole role)
    {
        for (QAbstractButton *button : box.buttons())
            if (box.buttonRole(button) == role)
                return button;
        return nullptr;
    }

}

class MainWindowCloseTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        // Les boîtes modales tournent dans leur propre boucle d'événements : un minuteur y répond à la place
        // de l'opérateur, avec la réponse choisie par le test.
        QObject::connect(&modalTimer, &QTimer::timeout, [this]() {
            if (QWidget *modal = QApplication::activeModalWidget(); modal && answerModal)
                answerModal(modal);
        });
        modalTimer.start(MODAL_POLL_INTERVAL_MS);
    }

    void TearDown() override { modalTimer.stop(); }

    static MenuBarManager *menuBar(MainWindow &window) { return window.menuBarManager; }
    static PipelineRunnerClass *runner(MainWindow &window) { return window.pipelineRunner; }
    static void markModified(MainWindow &window) { window.markProjectModified(); }

    // Lance un pipeline dont l'unique step est inconnu : il échoue dès que le worker le lit.
    static bool startFailingPipeline(MainWindow &window)
    {
        return QMetaObject::invokeMethod(
            &window, "resumeLoadedProject", Qt::DirectConnection,
            Q_ARG(QString, QStringLiteral("{\"pipeline\":{\"steps\":[{\"name\":\"unknown-test-step\"}]}}")),
            Q_ARG(bool, true));
    }

    QTimer modalTimer;
    std::function<void(QWidget *)> answerModal;
};

// Fichier → Quitter sur un projet modifié : la demande d'enregistrement apparaît, et « Annuler » garde la fenêtre ouverte.
TEST_F(MainWindowCloseTest, QuitAsksToSaveAModifiedProject)
{
    MainWindow window;
    window.show();
    markModified(window);

    bool isSaveQuestionShown = false;
    answerModal = [&isSaveQuestionShown](QWidget *modal) {
        auto *box = qobject_cast<QMessageBox *>(modal);
        if (box == nullptr || box->windowTitle() != QStringView(PROJECT_MODIFIED_TITLE))
            return;
        isSaveQuestionShown = true;
        if (QAbstractButton *cancel = buttonWithRole(*box, QMessageBox::RejectRole))
            cancel->click();
    };

    emit menuBar(window)->quitRequested();
    QCoreApplication::processEvents(QEventLoop::AllEvents);

    EXPECT_TRUE(isSaveQuestionShown);
    EXPECT_TRUE(window.isVisible());
}

// Fichier → Quitter sans modification ni calcul : la fenêtre se ferme, comme avec la croix.
TEST_F(MainWindowCloseTest, QuitClosesAnUnmodifiedWindow)
{
    MainWindow window;
    window.show();

    emit menuBar(window)->quitRequested();

    EXPECT_TRUE(waitUntil([&window]() { return !window.isVisible(); }, CLOSE_TIMEOUT_MS));
}

// Le calcul se termine pendant la question « Calcul en cours » : répondre Oui doit fermer la fenêtre, au lieu
// d'attendre pour toujours un arrêt qui n'arrivera pas.
TEST_F(MainWindowCloseTest, ClosesWhenThePipelineEndsDuringTheConfirmation)
{
    MainWindow window;
    window.show();
    PipelineRunnerClass *pipeline = runner(window);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_TRUE(startFailingPipeline(window));
    ASSERT_TRUE(pipeline->isRunning());

    bool isRunningQuestionShown = false;
    answerModal = [&isRunningQuestionShown, pipeline](QWidget *modal) {
        auto *box = qobject_cast<QMessageBox *>(modal);
        if (box != nullptr && box->windowTitle() == QStringView(RUNNING_PIPELINE_TITLE)) {
            isRunningQuestionShown = true;
            // On ne répond qu'une fois le calcul terminé, pour reproduire le cas de l'issue.
            if (!pipeline->isRunning())
                box->button(QMessageBox::Yes)->click();
        } else if (box != nullptr && box->windowTitle() == QStringView(PROJECT_MODIFIED_TITLE)) {
            if (QAbstractButton *discard = buttonWithRole(*box, QMessageBox::DestructiveRole))
                discard->click();
        } else {
            modal->close();   // alerte d'échec du pipeline (#306), ouverte pendant la question
        }
    };

    window.close();

    EXPECT_TRUE(isRunningQuestionShown);
    EXPECT_TRUE(waitUntil([&window]() { return !window.isVisible(); }, CLOSE_TIMEOUT_MS));
    EXPECT_FALSE(pipeline->isRunning());
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
