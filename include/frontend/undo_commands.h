// include/frontend/undo_commands.h
#pragma once

#include <QObject>
#include <QString>
#include <QUndoCommand>

#include <functional>

class QAbstractSpinBox;
class QEvent;
class QLineEdit;

namespace FrontendNs {

// Commande d'annulation générique basée sur des rappels undo/redo, évitant de dupliquer la plomberie QUndoCommand.
// Lorsque `mergeId >= 0`, des commandes consécutives de même identifiant (ex. clics répétés sur une spinbox)
// fusionnent en une seule entrée d'historique en conservant l'état initial et le dernier état final.
class CallbackUndoCommandClass final : public QUndoCommand
{
public:
    CallbackUndoCommandClass(const QString &text,
                             std::function<void()> undoAction,
                             std::function<void()> redoAction,
                             bool skipFirstRedo = true,
                             QUndoCommand *parent = nullptr,
                             int mergeId = -1);

    void undo() override;
    void redo() override;
    int id() const override { return m_mergeId; }
    bool mergeWith(const QUndoCommand *other) override;

private:
    std::function<void()> m_undoAction;
    std::function<void()> m_redoAction;
    bool m_skipFirstRedo = true;
    int m_mergeId = -1;
};

// Empêche le QLineEdit d'un champ texte ou d'une spinbox d'avaler Ctrl+Z / Ctrl+Y lorsqu'aucune édition texte
// locale n'est en cours, afin que le raccourci déclenche la pile d'annulation globale. Si l'utilisateur est en
// train de taper du texte, Ctrl+Z / Ctrl+Y annule d'abord la frappe locale.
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
// Installe le même filtre sur un QLineEdit autonome (ex. renommage du projet).
void installLineEditUndoForwarder(QLineEdit *lineEdit);

} // namespace FrontendNs
