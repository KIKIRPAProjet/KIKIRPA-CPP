// src/frontend/undo_commands.cpp
#include "undo_commands.h"

#include <QAbstractSpinBox>
#include <QEvent>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLineEdit>

#include <utility>

namespace FrontendNs {

CallbackUndoCommandClass::CallbackUndoCommandClass(const QString &text,
                                                   std::function<void()> undoAction,
                                                   std::function<void()> redoAction,
                                                   bool skipFirstRedo,
                                                   QUndoCommand *parent,
                                                   int mergeId)
    : QUndoCommand(text, parent),
      m_undoAction(std::move(undoAction)),
      m_redoAction(std::move(redoAction)),
      m_skipFirstRedo(skipFirstRedo),
      m_mergeId(mergeId)
{
}

void CallbackUndoCommandClass::undo()
{
    if (m_undoAction) {
        m_undoAction();
    }
}

void CallbackUndoCommandClass::redo()
{
    if (m_skipFirstRedo) {
        m_skipFirstRedo = false;
        return;
    }
    if (m_redoAction) {
        m_redoAction();
    }
}

bool CallbackUndoCommandClass::mergeWith(const QUndoCommand *other)
{
    if (m_mergeId < 0 || other == nullptr || other->id() != m_mergeId) {
        return false;
    }
    const auto *otherCallback = dynamic_cast<const CallbackUndoCommandClass *>(other);
    if (!otherCallback) {
        return false;
    }
    m_redoAction = otherCallback->m_redoAction;
    setText(otherCallback->text());
    return true;
}

SpinBoxUndoShortcutFilterClass::SpinBoxUndoShortcutFilterClass(QObject *parent)
    : QObject(parent)
{
}

bool SpinBoxUndoShortcutFilterClass::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::ShortcutOverride) {
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        const bool isUndo = keyEvent->matches(QKeySequence::Undo);
        const bool isRedo = keyEvent->matches(QKeySequence::Redo)
            || (keyEvent->modifiers() == (Qt::ControlModifier | Qt::ShiftModifier)
                && keyEvent->key() == Qt::Key_Z);
        if (isUndo || isRedo) {
            // Si l'utilisateur est en train d'éditer le texte du champ, laisser QLineEdit annuler/rétablir sa saisie.
            QLineEdit *lineEdit = qobject_cast<QLineEdit *>(watched);
            if (!lineEdit) {
                if (auto *spinBox = qobject_cast<QAbstractSpinBox *>(watched)) {
                    lineEdit = spinBox->findChild<QLineEdit *>();
                }
            }
            if (lineEdit && lineEdit->isModified()) {
                const bool localAvailable = isUndo ? lineEdit->isUndoAvailable() : lineEdit->isRedoAvailable();
                if (localAvailable) {
                    return QObject::eventFilter(watched, event);
                }
            }
            event->ignore();
            return true;
        }
    }
    return QObject::eventFilter(watched, event);
}

void installSpinBoxUndoForwarder(QAbstractSpinBox *spinBox)
{
    if (!spinBox) {
        return;
    }
    auto *filter = new SpinBoxUndoShortcutFilterClass(spinBox);
    spinBox->installEventFilter(filter);
    if (auto *lineEdit = spinBox->findChild<QLineEdit *>()) {
        lineEdit->installEventFilter(filter);
    }
}

void installLineEditUndoForwarder(QLineEdit *lineEdit)
{
    if (!lineEdit) {
        return;
    }
    auto *filter = new SpinBoxUndoShortcutFilterClass(lineEdit);
    lineEdit->installEventFilter(filter);
}

} // namespace FrontendNs
