// src/frontend/logpanel.cpp
/*
 * .cpp : le POURQUOI
 * - choix de conception : une table de styles unique par gravité évite de dupliquer les couleurs et badges ;
 * - cas limite : plusieurs filtres peuvent être décochés et les messages peuvent contenir du JSON brut en suffixe ;
 * - unité ou repère : chaque entrée est horodatée en heure locale (HH:mm:ss) et présentée en HTML dans QTextBrowser ;
 * - raison non évidente : les espaces insécables alignent verticalement les badges sans recourir à un tableau HTML.
 */

#include "logpanel.h"

#include <QCheckBox>
#include <QDateTime>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QPushButton>
#include <QSizePolicy>
#include <QTextBrowser>
#include <QVBoxLayout>
#include <QWidget>

namespace {

// Couleurs alignées sur le thème sombre de MainWindow et les états de AlignmentTab.
constexpr auto LOG_BACKGROUND_COLOR = "#242424";
constexpr auto LOG_BORDER_COLOR = "#3e3e3e";
constexpr auto TIME_COLOR = "#8e949e";
constexpr auto BODY_TEXT_COLOR = "#e2e6ea";
constexpr auto JSON_SUFFIX_COLOR = "#858b94";
constexpr auto ERROR_ROW_BACKGROUND = "#352022";
constexpr auto CHECKBOX_BASE_STYLE = "QCheckBox { spacing: 4px; }";
constexpr int FILTER_LAYOUT_SPACING_PX = 26;

struct SeverityStyle
{
    QString badgeHtml;
    QString badgeColor;
    QString rowBackground;
};

// Centralise l'apparence de chaque gravité ; le corps reste neutre pour limiter les couleurs.
SeverityStyle styleForSeverity(const QString &infoBadge,
                               const QString &successBadge,
                               const QString &warningBadge,
                               const QString &errorBadge,
                               int severityIndex)
{
    switch (severityIndex) {
    case 1: // Success
        return {successBadge, QStringLiteral("#4ec978"), QString()};
    case 2: // Warning
        return {warningBadge, QStringLiteral("#f0a03c"), QString()};
    case 3: // Error
        return {errorBadge, QStringLiteral("#ef5149"),
                QString::fromLatin1(ERROR_ROW_BACKGROUND)};
    default: // Info
        return {infoBadge, QStringLiteral("#5fb3e8"), QString()};
    }
}

// Atténue le JSON brut ajouté en fin de ligne par le moteur pour laisser ressortir le texte principal.
QString formatMessageBody(const QString &message)
{
    const QString textColor = QString::fromLatin1(BODY_TEXT_COLOR);
    const int jsonStart = message.indexOf(QStringLiteral(" {"));
    if (jsonStart <= 0 || !message.endsWith(QStringLiteral("}"))) {
        return QStringLiteral("<span style=\"color:%1;\">%2</span>")
            .arg(textColor, message.toHtmlEscaped());
    }

    const QString mainPart = message.left(jsonStart).toHtmlEscaped();
    const QString jsonPart = message.mid(jsonStart).toHtmlEscaped();
    return QStringLiteral("<span style=\"color:%1;\">%2</span><span style=\"color:%3;\">%4</span>")
        .arg(textColor, mainPart, QString::fromLatin1(JSON_SUFFIX_COLOR), jsonPart);
}

} // namespace

LogPanel::LogPanel(MainWindow *mainWindow, QWidget *parent)
    : QTabWidget(parent),
      // Résout la vraie police fixe du système pour éviter le fallback et le warning qt.qpa.fonts.
      monoFontFamily(QFontDatabase::systemFont(QFontDatabase::FixedFont).family().toHtmlEscaped()),
      m_mainWindow(mainWindow)
{
    auto *content = new QWidget(this);
    content->setStyleSheet(QString::fromLatin1(CHECKBOX_BASE_STYLE));
    auto *layout = new QVBoxLayout(content);
    auto *filtersLayout = new QHBoxLayout;
    filtersLayout->setContentsMargins(0, 2, 0, 2);
    filtersLayout->setSpacing(FILTER_LAYOUT_SPACING_PX);

    infoCheckBox = new QCheckBox(content);
    successCheckBox = new QCheckBox(content);
    warningCheckBox = new QCheckBox(content);
    errorCheckBox = new QCheckBox(content);
    infoCheckBox->setChecked(true);
    successCheckBox->setChecked(true);
    warningCheckBox->setChecked(true);
    errorCheckBox->setChecked(true);

    clearButton = new QPushButton(tr("Effacer"), content);
    clearButton->setEnabled(false);

    filtersLayout->addWidget(infoCheckBox);
    filtersLayout->addWidget(successCheckBox);
    filtersLayout->addWidget(warningCheckBox);
    filtersLayout->addWidget(errorCheckBox);
    filtersLayout->addStretch();
    filtersLayout->addWidget(clearButton);
    layout->addLayout(filtersLayout);

    textBrowser = new QTextBrowser(content);
    textBrowser->setReadOnly(true);
    textBrowser->setStyleSheet(
        QStringLiteral("QTextBrowser { background-color:%1; color:#d5d5d5; border:1px solid %2; padding:6px; }")
            .arg(QString::fromLatin1(LOG_BACKGROUND_COLOR), QString::fromLatin1(LOG_BORDER_COLOR)));
    layout->addWidget(textBrowser);
    addTab(content, tr("Journal"));
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

    updateFilterLabels();

    connect(infoCheckBox, &QCheckBox::toggled, this, &LogPanel::refreshLog);
    connect(successCheckBox, &QCheckBox::toggled, this, &LogPanel::refreshLog);
    connect(warningCheckBox, &QCheckBox::toggled, this, &LogPanel::refreshLog);
    connect(errorCheckBox, &QCheckBox::toggled, this, &LogPanel::refreshLog);
    connect(clearButton, &QPushButton::clicked, this, &LogPanel::clearLog);
}

void LogPanel::appendLog(const QString &message, const QString &level)
{
    const LogEntry entry{
        message,
        parseSeverity(level),
        QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"))
    };
    entries.append(entry);
    updateFilterLabels();
    if (isEntryVisible(entry)) {
        textBrowser->append(formatEntry(entry));
    }
}

LogPanel::LogSeverity LogPanel::parseSeverity(const QString &level)
{
    const QString normalizedLevel = level.trimmed().toLower();
    if (normalizedLevel == QStringLiteral("succès") ||
        normalizedLevel == QStringLiteral("succes") ||
        normalizedLevel == QStringLiteral("success")) {
        return LogSeverity::Success;
    }
    if (normalizedLevel == QStringLiteral("avertissement") ||
        normalizedLevel == QStringLiteral("warning")) {
        return LogSeverity::Warning;
    }
    if (normalizedLevel == QStringLiteral("erreur") ||
        normalizedLevel == QStringLiteral("error")) {
        return LogSeverity::Error;
    }
    return LogSeverity::Info;
}

bool LogPanel::isEntryVisible(const LogEntry &entry) const
{
    switch (entry.severity) {
    case LogSeverity::Success:
        return successCheckBox->isChecked();
    case LogSeverity::Warning:
        return warningCheckBox->isChecked();
    case LogSeverity::Error:
        return errorCheckBox->isChecked();
    case LogSeverity::Info:
        return infoCheckBox->isChecked();
    }
    return true;
}

QString LogPanel::formatEntry(const LogEntry &entry) const
{
    const SeverityStyle style = styleForSeverity(
        QStringLiteral("[INFO]&nbsp;&nbsp;"),
        QStringLiteral("[SUCCÈS]"),
        QStringLiteral("[AVERT.]"),
        QStringLiteral("[ERREUR]"),
        static_cast<int>(entry.severity));

    const QString rowBackground = style.rowBackground.isEmpty()
        ? QString()
        : QStringLiteral(" background-color:%1; padding:2px 4px;").arg(style.rowBackground);

    // L'intro en chasse fixe et gras aligne les colonnes d'heure/badge et détache le début de chaque entrée.
    const QString headerHtml = QStringLiteral(
        "<span style=\"font-family:'%1';\">"
        "<span style=\"color:%2; font-weight:bold;\">%3</span> "
        "<span style=\"color:%4; font-weight:bold;\">%5</span>"
        "</span>")
        .arg(monoFontFamily, QString::fromLatin1(TIME_COLOR), entry.time, style.badgeColor, style.badgeHtml);

    const QString bodyHtml = formatMessageBody(entry.message);
    return QStringLiteral("<div style=\"margin-bottom:3px;%1\">%2 %3</div>")
        .arg(rowBackground, headerHtml, bodyHtml);
}

void LogPanel::updateFilterLabels()
{
    int infoCount = 0;
    int successCount = 0;
    int warningCount = 0;
    int errorCount = 0;

    for (const LogEntry &entry : entries) {
        switch (entry.severity) {
        case LogSeverity::Info:
            ++infoCount;
            break;
        case LogSeverity::Success:
            ++successCount;
            break;
        case LogSeverity::Warning:
            ++warningCount;
            break;
        case LogSeverity::Error:
            ++errorCount;
            break;
        }
    }

    infoCheckBox->setText(tr("Info (%1)").arg(infoCount));
    successCheckBox->setText(tr("Succès (%1)").arg(successCount));
    warningCheckBox->setText(tr("Avertissement (%1)").arg(warningCount));
    errorCheckBox->setText(tr("Erreur (%1)").arg(errorCount));

    warningCheckBox->setStyleSheet(warningCount > 0
        ? QStringLiteral("QCheckBox { spacing: 4px; color:#f0a03c; font-weight:600; }")
        : QString());
    errorCheckBox->setStyleSheet(errorCount > 0
        ? QStringLiteral("QCheckBox { spacing: 4px; color:#ef5149; font-weight:600; }")
        : QString());

    clearButton->setEnabled(!entries.isEmpty());
}

void LogPanel::refreshLog()
{
    textBrowser->clear();
    for (const LogEntry &entry : entries) {
        if (isEntryVisible(entry)) {
            textBrowser->append(formatEntry(entry));
        }
    }
}

void LogPanel::clearLog()
{
    entries.clear();
    textBrowser->clear();
    updateFilterLabels();
}