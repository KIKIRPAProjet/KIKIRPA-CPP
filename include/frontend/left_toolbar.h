#pragma once

#include <QStringList>
#include <QVector>
#include <QWidget>

class QToolButton;

class LeftToolbar : public QWidget
{
    Q_OBJECT
public:
    // Deux outils, utilisés en mode Image finale : Main (0, déplacement de la vue, outil par défaut) et Recadrer.
    // Choisir Main quitte le recadrage : un clic gauche sur la mosaïque déplace alors la vue au lieu de tracer un cadre.
    static constexpr int kPanToolIndex = 0;
    static constexpr int kCropToolIndex = 1;

    explicit LeftToolbar(QWidget *parent = nullptr);

    // Sélectionne programmatiquement un outil par son index dans la liste.
    void selectTool(int index);

    // Affiche ou masque un outil de la barre par son index.
    void setToolVisible(int index, bool visible);

signals:
    // Émis quand l'utilisateur clique sur un outil (index dans la liste, nom affichable).
    void toolSelected(int index, const QString &name);

private:
    QVector<QToolButton *> m_toolButtons;
    QStringList m_toolNames;
};
