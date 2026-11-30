#include "masks_tab.h"
#include "mainwindow.h"
#include "artworkcanvas.h"

#include <QVBoxLayout>
#include <QLabel>
#include <QCheckBox>
#include <QSignalBlocker>

MasksTab::MasksTab(MainWindow *mainWindow, ArtworkCanvas *canvas, QWidget *parent)
    : QWidget(parent), m_mainWindow(mainWindow), m_canvas(canvas)
{
    auto *layersLayout = new QVBoxLayout(this);
    layersLayout->addWidget(new QLabel(tr("Calques")));
    const QStringList layerNames = {tr("Lignes de couture"), tr("Erreur d'alignement"),
                                    tr("Tuiles"), tr("Mosaïque"), tr("Masques")};
    for (const QString &name : layerNames) {
        auto *check = new QCheckBox(name);
        check->setChecked(true);
        if (name == tr("Lignes de couture"))
            m_seamCheck = check;
        else if (name == tr("Erreur d'alignement"))
            m_alignmentErrorCheck = check;
        else if (name == tr("Masques"))
            m_maskCheck = check;
        if (name == tr("Tuiles") || name == tr("Mosaïque")) {
            check->setEnabled(false);
            check->setToolTip(tr("Contrôle de visibilité bientôt disponible"));
        }
        layersLayout->addWidget(check);
        connect(check, &QCheckBox::toggled, this, [this, name](bool checked) {
            const bool seam = (name == tr("Lignes de couture")) ? checked : m_canvas->isSeamVisible();
            const bool alignError = (name == tr("Erreur d'alignement")) ? checked : m_canvas->isAlignmentErrorVisible();
            const bool mask = (name == tr("Masques")) ? checked : m_canvas->isMaskVisible();
            const QString actionLabel = checked
                ? tr("Afficher le calque « %1 »").arg(name)
                : tr("Masquer le calque « %1 »").arg(name);
            m_mainWindow->applyLayerVisibilityChange(actionLabel, seam, alignError, mask);
        });
    }
    layersLayout->addStretch();
}

void MasksTab::setLayerVisibility(bool seamVisible, bool alignmentErrorVisible, bool maskVisible)
{
    if (m_seamCheck) {
        const QSignalBlocker blocker(m_seamCheck);
        m_seamCheck->setChecked(seamVisible);
    }
    if (m_alignmentErrorCheck) {
        const QSignalBlocker blocker(m_alignmentErrorCheck);
        m_alignmentErrorCheck->setChecked(alignmentErrorVisible);
    }
    if (m_maskCheck) {
        const QSignalBlocker blocker(m_maskCheck);
        m_maskCheck->setChecked(maskVisible);
    }
}