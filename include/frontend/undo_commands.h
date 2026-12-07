// include/frontend/undo_commands.h
#pragma once

#include <QObject>
#include <QString>
#include <QUndoCommand>

#include <functional>

class QAbstractSpinBox;
class QEvent;

namespace FrontendNs {

// Commande d'annulation générique basée sur des rappels undo/redo, évitant de dupliquer la plomberie QUndoCommand.
class CallbackUndoCommandClass final : public QUndoCommand
{
public:
    CallbackUndoCommandClass(const QString &text,
                             std::function<void()> undoAction,
                             std::function<void()> redoAction,
                             bool skipFirstRedo = true,
                             QUndoCommand *parent = nullptr);

    void undo() override;
    void redo() override;

private:
    std::function<void()> m_undoAction;
    std::function<void()> m_redoAction;
    bool m_skipFirstRedo = true;
};

// Empêche le QLineEdit interne d'un QSpinBox / QDoubleSpinBox d'intercepter Ctrl+Z / Ctrl+Y,
// afin que le raccourci déclenche toujours la pile d'annulation globale après un clic sur +/-.
class SpinBoxUndoShortcutFilterClass final : public QObject
{
    Q_OBJECT

public:
    explicit SpinBoxUndoShortcutFilterClass(QObject *parent = nullptr);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
};

// Installe le filtre Ctrl+Z / Ctrl+Y sur une spinbox et son champ texte interne.
void installSpinBoxUndoForwarder(QAbstractSpinBox *spinBox);

} // namespace FrontendNs
