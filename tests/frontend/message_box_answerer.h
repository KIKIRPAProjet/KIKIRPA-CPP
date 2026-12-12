// tests/frontend/message_box_answerer.h
#pragma once

#include <QAbstractButton>
#include <QApplication>
#include <QList>
#include <QMessageBox>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <QWidget>

#include <utility>

// Répond, dans l'ordre, aux QMessageBox modales qu'ouvre le code testé : un bouton par boîte attendue.
// Un QTimer::singleShot(0) peut partir avant que la boîte soit affichée ; elle bloque alors le test jusqu'au délai
// de la CI. Ici la boucle d'événements est interrogée tant que l'objet existe, et toute fenêtre modale est fermée :
// avec le bouton attendu, sinon refusée (boîte en trop, ou sans ce bouton). Le test échoue sur ses EXPECT, il ne
// bloque jamais.
class MessageBoxAnswererClass {

    public:
        explicit MessageBoxAnswererClass(QList<QMessageBox::StandardButton> buttons = {})
            : expectedButtons(std::move(buttons)) {
            QObject::connect(&poll, &QTimer::timeout, [this]() { answerOpenBox(); });
            poll.start(10);
        }

        // Boîtes auxquelles le bouton attendu a répondu.
        int answeredCount() const { return answered; }
        bool allAnswered() const { return answered == expectedButtons.size(); }
        // Fenêtres modales refusées : en trop, ou sans le bouton attendu.
        int unexpectedCount() const { return unexpected; }
        // Texte de chaque boîte vue, dans l'ordre.
        const QStringList& texts() const { return seenTexts; }

    private:
        void answerOpenBox() {
            QWidget* modal = QApplication::activeModalWidget();
            if (modal == nullptr || !modal->isVisible()) return;
            auto* box = qobject_cast<QMessageBox*>(modal);
            if (box != nullptr) seenTexts.append(box->text());
            QAbstractButton* button = (box != nullptr && answered < expectedButtons.size())
                                          ? box->button(expectedButtons.at(answered))
                                          : nullptr;
            if (button == nullptr) {
                ++unexpected;
                // reject() et non close() : une boîte sans bouton d'échappement ignore la fermeture.
                if (box != nullptr) box->reject();
                else modal->close();
                return;
            }
            ++answered;
            button->click();
        }

        QList<QMessageBox::StandardButton> expectedButtons;
        QTimer poll;
        int answered = 0;
        int unexpected = 0;
        QStringList seenTexts;

};
