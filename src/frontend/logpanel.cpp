// src/frontend/logpanel.cpp
/*
 * .cpp : le POURQUOI
 * - choix de conception : une table de styles unique par gravité évite de dupliquer les couleurs et badges ;
 * - cas limite : plusieurs filtres peuvent être décochés et les messages peuvent contenir du JSON brut en suffixe ;
 * - unité ou repère : chaque entrée est horodatée en heure locale (HH:mm:ss) et présentée en HTML dans QTextBrowser ;
 * - raison non évidente : les espaces insécables alignent verticalement les badges sans recourir à un tableau HTML.
 */

#include "logpanel.h"

#include "frontendutils.h"

#include <QCheckBox>
#include <QClipboard>
#include <QDateTime>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollBar>
#include <QSizePolicy>
#include <QTextBrowser>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

namespace {

// Couleurs alignées sur le thème sombre de MainWindow et les états de AlignmentTab.
constexpr auto LOG_BACKGROUND_COLOR = "#242424";
constexpr auto LOG_BORDER_COLOR = "#3e3e3e";
constexpr auto TIME_COLOR = "#8e949e";
constexpr auto BODY_TEXT_COLOR = "#e2e6ea";
constexpr auto JSON_SUFFIX_COLOR = "#858b94";
constexpr auto JSON_LINK_COLOR = "#6cb6ff";
constexpr auto JSON_BLOCK_BACKGROUND = "#1c1e22";
constexpr auto JSON_KEY_COLOR = "#79c0ff";
constexpr auto JSON_STRING_COLOR = "#98c379";
constexpr auto JSON_NUMBER_COLOR = "#e5c07b";
constexpr auto JSON_LITERAL_COLOR = "#c678dd";
constexpr auto ERROR_ROW_BACKGROUND = "#352022";
constexpr auto CHECKBOX_BASE_STYLE = "QCheckBox { spacing: 4px; }";
constexpr auto TOGGLE_LINK_SCHEME = "toggle";
constexpr auto COPY_LINK_SCHEME = "copy";
constexpr int FILTER_LAYOUT_SPACING_PX = 26;
constexpr int BYTES_PER_KILOBYTE = 1024;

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

struct ParsedLogMessage
{
    QString mainText;
    QString formattedJson;
    int jsonByteSize = 0;
};

// Détermine le préfixe JSON attendu en fin de message selon le délimiteur fermant ('}' ou ']').
QString expectedJsonPrefix(const QString &message)
{
    if (message.endsWith(QLatin1Char('}'))) {
        return QStringLiteral(" {");
    }
    if (message.endsWith(QLatin1Char(']'))) {
        return QStringLiteral(" [");
    }
    return QString();
}

// Valide un éventuel suffixe JSON (objet ou tableau) en fin de message en ignorant les accolades/crochets de texte.
ParsedLogMessage parseLogMessage(const QString &message)
{
    const QString jsonPrefix = expectedJsonPrefix(message);
    if (jsonPrefix.isEmpty()) {
        return {message, QString(), 0};
    }

    int searchFrom = 1;
    while (searchFrom < message.size()) {
        const int jsonStart = message.indexOf(jsonPrefix, searchFrom);
        if (jsonStart <= 0) {
            break;
        }

        const QByteArray rawJson = message.mid(jsonStart + 1).toUtf8();
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(rawJson, &parseError);
        if (parseError.error == QJsonParseError::NoError && !document.isNull()) {
            return {
                message.left(jsonStart),
                QString::fromUtf8(document.toJson(QJsonDocument::Indented)).trimmed(),
                static_cast<int>(rawJson.size())
            };
        }
        searchFrom = jsonStart + 1;
    }

    return {message, QString(), 0};
}

// Formate une taille en octets ou kilooctets pour l'aperçu du JSON rétracté.
QString formatByteSize(int byteCount)
{
    if (byteCount < BYTES_PER_KILOBYTE) {
        return QStringLiteral("%1 o").arg(byteCount);
    }

    const double kilobytes = static_cast<double>(byteCount) / BYTES_PER_KILOBYTE;
    return QStringLiteral("%1 Ko").arg(kilobytes, 0, 'f', 1);
}

// Retourne l'index juste après le guillemet fermant d'une chaîne JSON en tenant compte des échappements.
int findStringEnd(const QString &json, int startIndex)
{
    int index = startIndex + 1;
    while (index < json.size()) {
        if (json.at(index) == QLatin1Char('\\')) {
            index += 2;
            continue;
        }
        if (json.at(index) == QLatin1Char('"')) {
            return index + 1;
        }
        ++index;
    }
    return json.size();
}

// Distingue une clé JSON d'une valeur chaîne grâce au ':' qui suit après les espaces.
bool isKeyToken(const QString &json, int afterQuoteIndex)
{
    int index = afterQuoteIndex;
    while (index < json.size() && json.at(index).isSpace()) {
        ++index;
    }
    return index < json.size() && json.at(index) == QLatin1Char(':');
}

// Repère la fin d'un nombre JSON en incluant exposants et signes (ex. 1.5e-3).
int findNumberEnd(const QString &json, int startIndex)
{
    int end = startIndex + 1;
    while (end < json.size()) {
        const QChar character = json.at(end);
        const bool isNumberPart = character.isDigit() || character == QLatin1Char('.') ||
                                  character == QLatin1Char('e') || character == QLatin1Char('E') ||
                                  character == QLatin1Char('+') || character == QLatin1Char('-');
        if (!isNumberPart) {
            break;
        }
        ++end;
    }
    return end;
}

// Repère la fin d'un mot-clé JSON (true, false, null) ; la validité est déjà assurée par QJsonDocument.
int findLiteralEnd(const QString &json, int startIndex)
{
    int end = startIndex + 1;
    while (end < json.size() && json.at(end).isLetter()) {
        ++end;
    }
    return end;
}

// Échappe le texte avant coloration pour empêcher toute interprétation HTML dans QTextBrowser.
QString colorSpan(const QString &text, const char *color)
{
    return QStringLiteral("<span style=\"color:%1;\">%2</span>")
        .arg(QString::fromLatin1(color), text.toHtmlEscaped());
}

// Consomme le prochain jeton JSON depuis index afin de préserver les espaces et retours à la ligne autour.
QString readNextJsonToken(const QString &json, int &index)
{
    const QChar current = json.at(index);
    if (current == QLatin1Char('"')) {
        const int end = findStringEnd(json, index);
        const char *color = isKeyToken(json, end) ? JSON_KEY_COLOR : JSON_STRING_COLOR;
        const QString token = colorSpan(json.mid(index, end - index), color);
        index = end;
        return token;
    }
    if (current.isDigit() || current == QLatin1Char('-')) {
        const int end = findNumberEnd(json, index);
        const QString token = colorSpan(json.mid(index, end - index), JSON_NUMBER_COLOR);
        index = end;
        return token;
    }
    if (current.isLetter()) {
        const int end = findLiteralEnd(json, index);
        const QString token = colorSpan(json.mid(index, end - index), JSON_LITERAL_COLOR);
        index = end;
        return token;
    }
    ++index;
    return QString(current).toHtmlEscaped();
}

// Colore syntaxiquement un JSON déjà indenté pour l'affichage dans QTextBrowser.
QString highlightJsonHtml(const QString &formattedJson)
{
    QString html;
    html.reserve(formattedJson.size() * 2);
    for (int index = 0; index < formattedJson.size();) {
        html += readNextJsonToken(formattedJson, index);
    }
    return html;
}

// Génère le lien compact affiché lorsque le JSON est rétracté par défaut.
QString formatCollapsedJsonLink(int entryIndex, int jsonByteSize, bool isArray)
{
    const QString sizeLabel = formatByteSize(jsonByteSize);
    const QString previewGlyph = isArray ? QStringLiteral("[&#8230;]") : QStringLiteral("{&#8230;}");
    return QStringLiteral(
        " <a href=\"%1:%2\" style=\"color:%3; text-decoration:none;\">&#9654; %4</a>"
        " <span style=\"color:%5;\">(%6)</span>")
        .arg(QString::fromLatin1(TOGGLE_LINK_SCHEME))
        .arg(entryIndex)
        .arg(QString::fromLatin1(JSON_LINK_COLOR),
             previewGlyph,
             QString::fromLatin1(JSON_SUFFIX_COLOR),
             sizeLabel);
}

// Génère les liens de contrôle au-dessus d'un bloc JSON déplié.
QString formatExpandedJsonHeader(int entryIndex,
                                 const QString &hideLabel,
                                 const QString &copyLabel)
{
    return QStringLiteral(
        " <a href=\"%1:%2\" style=\"color:%3; text-decoration:none;\">&#9660; %4</a>"
        " <a href=\"%5:%2\" style=\"color:%6; text-decoration:none;\">[%7]</a>")
        .arg(QString::fromLatin1(TOGGLE_LINK_SCHEME))
        .arg(entryIndex)
        .arg(QString::fromLatin1(JSON_LINK_COLOR),
             hideLabel,
             QString::fromLatin1(COPY_LINK_SCHEME),
             QString::fromLatin1(JSON_SUFFIX_COLOR),
             copyLabel);
}

// Encapsule le JSON dans un tableau HTML car QTextBrowser gère mieux fond et bordure sur <table> que sur <pre>.
QString formatJsonCodeTable(const QString &formattedJson, const QString &monoFontFamily)
{
    const QString highlightedJson = highlightJsonHtml(formattedJson);
    return QStringLiteral(
        "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"6\" "
        "style=\"margin-top:4px; background-color:%1; border:1px solid %2;\">"
        "<tr><td><pre style=\"margin:0; white-space:pre-wrap; font-family:'%3'; color:%4;\">%5</pre></td></tr>"
        "</table>")
        .arg(QString::fromLatin1(JSON_BLOCK_BACKGROUND),
             QString::fromLatin1(LOG_BORDER_COLOR),
             monoFontFamily,
             QString::fromLatin1(BODY_TEXT_COLOR),
             highlightedJson);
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
    // Désactive la navigation automatique pour traiter nos liens internes ("toggle:" / "copy:").
    textBrowser->setOpenLinks(false);
    textBrowser->setStyleSheet(
        QStringLiteral(
            "QTextBrowser { background-color:%1; color:#d5d5d5; border:1px solid %2; padding:6px; }"
            "QScrollBar:vertical, QScrollBar:horizontal { background:%1; }")
            .arg(QString::fromLatin1(LOG_BACKGROUND_COLOR), QString::fromLatin1(LOG_BORDER_COLOR)));
    FrontendUtils::installAutoHideScrollBars(textBrowser);
    layout->addWidget(textBrowser);
    addTab(content, tr("Journal"));
    auto *minimizeButton = new QToolButton(this);
    minimizeButton->setObjectName(QStringLiteral("minimizeLogButton"));
    minimizeButton->setText(QStringLiteral("−"));
    minimizeButton->setAccessibleName(tr("Réduire le journal"));
    minimizeButton->setToolTip(tr("Masquer le journal sans interrompre le calcul"));
    minimizeButton->setAutoRaise(true);
    setCornerWidget(minimizeButton, Qt::TopRightCorner);
    connect(minimizeButton, &QToolButton::clicked, this, &LogPanel::minimizeRequested);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

    updateFilterLabels();

    connect(infoCheckBox, &QCheckBox::toggled, this, &LogPanel::refreshLog);
    connect(successCheckBox, &QCheckBox::toggled, this, &LogPanel::refreshLog);
    connect(warningCheckBox, &QCheckBox::toggled, this, &LogPanel::refreshLog);
    connect(errorCheckBox, &QCheckBox::toggled, this, &LogPanel::refreshLog);
    connect(clearButton, &QPushButton::clicked, this, &LogPanel::confirmClearLog);
    connect(textBrowser, &QTextBrowser::anchorClicked, this, &LogPanel::handleAnchorClicked);
}

void LogPanel::appendLog(const QString &message, const QString &level)
{
    const ParsedLogMessage parsed = parseLogMessage(message);
    const LogEntry entry{
        parsed.mainText,
        parsed.formattedJson,
        parsed.jsonByteSize,
        false,
        parseSeverity(level),
        QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"))
    };
    entries.append(entry);
    incrementSeverityCount(entry.severity);
    updateFilterLabels();
    if (isEntryVisible(entry)) {
        const int entryIndex = static_cast<int>(entries.size()) - 1;
        textBrowser->append(formatEntry(entry, entryIndex));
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

QString LogPanel::formatEntry(const LogEntry &entry, int entryIndex) const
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

    QString bodyHtml = QStringLiteral("<span style=\"color:%1;\">%2</span>")
        .arg(QString::fromLatin1(BODY_TEXT_COLOR), entry.message.toHtmlEscaped());
    if (!entry.formattedJson.isEmpty()) {
        bodyHtml += entry.isJsonExpanded
            ? formatExpandedJsonHeader(entryIndex, tr("Masquer JSON"), tr("Copier")) +
                  formatJsonCodeTable(entry.formattedJson, monoFontFamily)
            : formatCollapsedJsonLink(
                  entryIndex, entry.jsonByteSize, entry.formattedJson.startsWith(QLatin1Char('[')));
    }

    return QStringLiteral("<div style=\"margin-bottom:3px;%1\">%2 %3</div>")
        .arg(rowBackground, headerHtml, bodyHtml);
}

void LogPanel::handleAnchorClicked(const QUrl &link)
{
    bool isValidIndex = false;
    const int entryIndex = link.path().toInt(&isValidIndex);
    if (!isValidIndex || entryIndex < 0 || entryIndex >= entries.size()) {
        return;
    }

    if (link.scheme() == QLatin1String(TOGGLE_LINK_SCHEME)) {
        entries[entryIndex].isJsonExpanded = !entries.at(entryIndex).isJsonExpanded;
        refreshLog();
        return;
    }

    if (link.scheme() == QLatin1String(COPY_LINK_SCHEME)) {
        if (QClipboard *clipboard = QGuiApplication::clipboard()) {
            clipboard->setText(entries.at(entryIndex).formattedJson);
        }
    }
}

void LogPanel::incrementSeverityCount(LogSeverity severity)
{
    switch (severity) {
    case LogSeverity::Info:
        ++severityCounts.info;
        break;
    case LogSeverity::Success:
        ++severityCounts.success;
        break;
    case LogSeverity::Warning:
        ++severityCounts.warning;
        break;
    case LogSeverity::Error:
        ++severityCounts.error;
        break;
    }
}

void LogPanel::updateFilterLabels()
{
    infoCheckBox->setText(tr("Info (%1)").arg(severityCounts.info));
    successCheckBox->setText(tr("Succès (%1)").arg(severityCounts.success));
    warningCheckBox->setText(tr("Avertissement (%1)").arg(severityCounts.warning));
    errorCheckBox->setText(tr("Erreur (%1)").arg(severityCounts.error));

    warningCheckBox->setStyleSheet(severityCounts.warning > 0
        ? QStringLiteral("QCheckBox { spacing: 4px; color:#f0a03c; font-weight:600; }")
        : QString());
    errorCheckBox->setStyleSheet(severityCounts.error > 0
        ? QStringLiteral("QCheckBox { spacing: 4px; color:#ef5149; font-weight:600; }")
        : QString());

    clearButton->setEnabled(!entries.isEmpty());
}

void LogPanel::refreshLog()
{
    // Conserve la position de défilement afin d'éviter un saut de vue lors du dépliage d'un JSON.
    QScrollBar *scrollBar = textBrowser->verticalScrollBar();
    const int previousScrollValue = scrollBar != nullptr ? scrollBar->value() : 0;

    textBrowser->clear();
    const int entryCount = static_cast<int>(entries.size());
    for (int entryIndex = 0; entryIndex < entryCount; ++entryIndex) {
        const LogEntry &entry = entries.at(entryIndex);
        if (isEntryVisible(entry)) {
            textBrowser->append(formatEntry(entry, entryIndex));
        }
    }

    if (scrollBar != nullptr) {
        scrollBar->setValue(previousScrollValue);
    }
}

void LogPanel::clearLog()
{
    entries.clear();
    severityCounts = {};
    textBrowser->clear();
    updateFilterLabels();
}

void LogPanel::confirmClearLog()
{
    const auto answer = QMessageBox::question(
        this,
        tr("Effacer le journal"),
        tr("Toutes les entrées du journal seront définitivement effacées. Voulez-vous continuer ?"),
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);
    if (answer == QMessageBox::Yes) {
        clearLog();
    }
}
