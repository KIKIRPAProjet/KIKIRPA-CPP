// src/frontend/left_toolbar.cpp
#include "left_toolbar.h"

#include <QButtonGroup>
#include <QIcon>
#include <QKeySequence>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QVBoxLayout>
#include <QToolButton>
#include <QStringList>

namespace {
constexpr int kToolbarWidth = 42;
constexpr int kToolButtonSize = 32;
constexpr int kIconSize = 20;

QIcon makeToolIcon(int index)
{
    QPixmap pm(kIconSize, kIconSize);
    pm.fill(Qt::transparent);

    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    QPen pen(QColor(QStringLiteral("#e2e2e2")), 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);

    switch (index) {
    case LeftToolbar::kPanToolIndex: { // Main (pan)
        p.drawLine(QPointF(6.5, 9.5), QPointF(6.5, 4.8));
        p.drawLine(QPointF(9.2, 9.0), QPointF(9.2, 3.6));
        p.drawLine(QPointF(11.9, 9.0), QPointF(11.9, 4.2));
        p.drawLine(QPointF(14.5, 10.0), QPointF(14.5, 6.2));
        QPainterPath palm;
        palm.moveTo(6.5, 9.5);
        palm.lineTo(4.6, 11.2);
        palm.quadTo(6.2, 16.2, 10.5, 16.4);
        palm.quadTo(14.8, 16.4, 15.0, 10.2);
        p.drawPath(palm);
        break;
    }
    case LeftToolbar::kCropToolIndex: { // Recadrer (deux coins de cadre)
        p.drawLine(QPointF(6.0, 3.5), QPointF(6.0, 14.0));
        p.drawLine(QPointF(6.0, 14.0), QPointF(16.5, 14.0));
        p.drawLine(QPointF(3.5, 6.0), QPointF(14.0, 6.0));
        p.drawLine(QPointF(14.0, 6.0), QPointF(14.0, 16.5));
        break;
    }
    default:
        break;
    }

    return QIcon(pm);
}
}

LeftToolbar::LeftToolbar(QWidget *parent)
    : QWidget(parent)
{
    setFixedWidth(kToolbarWidth);
    auto *toolLayout = new QVBoxLayout(this);
    toolLayout->setContentsMargins(4, 5, 4, 5);

    // Les outils Zoom, Sélection, Point et Mesure ont été retirés : aucun code ne réagissait à leur choix.
    m_toolNames = {tr("Main (H)"), tr("Recadrer (C)")};

    const QList<Qt::Key> shortcuts = {Qt::Key_H, Qt::Key_C};

    auto *toolGroup = new QButtonGroup(this);
    toolGroup->setExclusive(true);

    for (int i = 0; i < m_toolNames.size(); ++i) {
        auto *tool = new QToolButton(this);
        tool->setIcon(makeToolIcon(i));
        tool->setIconSize(QSize(18, 18));
        tool->setToolTip(m_toolNames.at(i));
        tool->setShortcut(QKeySequence(shortcuts.at(i)));
        tool->setFixedSize(kToolButtonSize, kToolButtonSize);
        tool->setCheckable(true);
        if (i == kPanToolIndex)
            tool->setChecked(true);
        toolGroup->addButton(tool, i);
        if (i == kCropToolIndex) {
            tool->setVisible(false); // L'outil de recadrage est masqué par défaut hors du mode Image finale
        }
        toolLayout->addWidget(tool);
        m_toolButtons.append(tool);

        connect(tool, &QToolButton::clicked, this, [this, i]() {
            emit toolSelected(i, m_toolNames.at(i));
        });
    }

    toolLayout->addStretch();
}

void LeftToolbar::selectTool(int index)
{
    if (index >= 0 && index < m_toolButtons.size()) {
        m_toolButtons.at(index)->animateClick();
    }
}

void LeftToolbar::setToolVisible(int index, bool visible)
{
    if (index >= 0 && index < m_toolButtons.size()) {
        m_toolButtons.at(index)->setVisible(visible);
    }
}
