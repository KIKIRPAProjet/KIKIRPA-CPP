// include/frontend/logpanel.h
/**
 * @class LogPanel
 * @brief Panneau de journalisation pour afficher les messages du backend
 */
#pragma once

#include <QString>
#include <QTabWidget>
#include <QVector>

#include <cstdint>

class MainWindow;
class QCheckBox;
class QPushButton;
class QTextBrowser;
class QUrl;

/**
 * Panneau affichant le journal d'exécution avec filtrage par gravité et compteurs.
 */
class LogPanel : public QTabWidget
{
    Q_OBJECT

public:
    explicit LogPanel(MainWindow *mainWindow, QWidget *parent = nullptr);

public slots:
    // Ajoute une entrée horodatée au journal selon sa gravité ("info", "success", "warning", "error").
    void appendLog(const QString &message, const QString &level);
    // Vide les entrées affichées et réinitialise les compteurs (ex. lors d'un changement de projet).
    void clearLog();

signals:
    // Demande uniquement de masquer le panneau ; les messages et le calcul sont conservés.
    void minimizeRequested();

private:
    enum class LogSeverity : std::uint8_t
    {
        Info,
        Success,
        Warning,
        Error
    };

    struct LogEntry
    {
        QString message;
        // JSON indenté prêt à l'affichage ; vide si l'entrée ne contient pas de JSON valide.
        QString formattedJson;
        int jsonByteSize = 0;
        bool isJsonExpanded = false;
        LogSeverity severity = LogSeverity::Info;
        QString time;
    };

    struct SeverityCounts
    {
        int info = 0;
        int success = 0;
        int warning = 0;
        int error = 0;
    };

    static LogSeverity parseSeverity(const QString &level);
    void incrementSeverityCount(LogSeverity severity);
    bool isEntryVisible(const LogEntry &entry) const;
    // Formate une entrée en HTML ; l'index identifie les liens de dépliage et de copie du JSON.
    QString formatEntry(const LogEntry &entry, int entryIndex) const;
    // Gère le clic sur les liens internes ("toggle:<index>" ou "copy:<index>").
    void handleAnchorClicked(const QUrl &link);
    void updateFilterLabels();
    void refreshLog();
    void confirmClearLog();

    QCheckBox *infoCheckBox = nullptr;
    QCheckBox *successCheckBox = nullptr;
    QCheckBox *warningCheckBox = nullptr;
    QCheckBox *errorCheckBox = nullptr;
    QPushButton *clearButton = nullptr;
    QTextBrowser *textBrowser = nullptr;
    QVector<LogEntry> entries;
    SeverityCounts severityCounts;
    QString monoFontFamily;
    MainWindow *m_mainWindow = nullptr;
};