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
                                                   QUndoCommand *parent)
    : QUndoCommand(text, parent),
      m_undoAction(std::move(undoAction)),
      m_redoAction(std::move(redoAction)),
      m_skipFirstRedo(skipFirstRedo)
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

} // namespace FrontendNs
