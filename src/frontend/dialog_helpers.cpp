#include "dialog_helpers.h"

#include "frontendutils.h"
#include "pipeline_option_combos.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLinearGradient>
#include <QListWidget>
#include <QMessageBox>
#include <QPainter>
#include <QPolygonF>
#include <QPushButton>
#include <QPixmap>
#include <QStringList>
#include <QStyle>
#include <QTimer>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTextCursor>
#include <QTextFormat>
#include <QUrl>
#include <QTextDocument>
#include <QTransform>
#include <QVBoxLayout>
#include <QWidget>

#include <random>
#include <utility>
#include <vector>

namespace
{
QString translate(const char *text)
{
    return QCoreApplication::translate("DialogHelpers", text);
}

// Le lecteur Markdown de Qt ne crée pas les ancres GitHub des titres du guide.
void addGuideAnchors(QTextDocument &document)
{
    for (QTextBlock block = document.begin(); block.isValid(); block = block.next()) {
        if (block.blockFormat().headingLevel() != 2 || block.text().isEmpty())
            continue;
        QString id;
        for (const QChar ch : block.text().toLower()) {
            if (ch.isLetterOrNumber() || ch == QLatin1Char('-'))
                id += ch;
            else if (ch.isSpace())
                id += QLatin1Char('-');
        }
        QTextCursor cursor(block);
        cursor.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor);
        QTextCharFormat anchor;
        anchor.setAnchor(true);
        anchor.setAnchorNames({id});
        cursor.mergeCharFormat(anchor);
    }
}

void displayGuide(QTextBrowser *browser, const QString &markdown)
{
    browser->setOpenLinks(false);
    browser->document()->setMarkdown(markdown,
                                     QTextDocument::MarkdownDialectGitHub);
    addGuideAnchors(*browser->document());
    QObject::connect(browser, &QTextBrowser::anchorClicked, browser, [browser](const QUrl &url) {
        if (url.isRelative() && url.path().isEmpty() && url.hasFragment())
            browser->scrollToAnchor(url.fragment(QUrl::FullyDecoded));
    });
}

constexpr int ERROR_ICON_SIZE_PX = 32;
constexpr int ERROR_DIALOG_MIN_WIDTH_PX = 540;
constexpr int ERROR_DIALOG_CONTINUE_MIN_WIDTH_PX = 680;
constexpr int INVALIDATION_DIALOG_MIN_WIDTH_PX = 540;
constexpr int RESTART_DIALOG_MIN_WIDTH_PX = 420;
constexpr int DIALOG_BUTTON_SPACING_PX = 8;

QString formatPipelineErrorHeading(int stepNumber, const QString &stepDisplayName)
{
    if (stepNumber > 0 && !stepDisplayName.isEmpty())
        return translate("Échec à l'étape %1 : %2").arg(stepNumber).arg(stepDisplayName);
    return translate("Échec lors de l'exécution du pipeline"); // Erreur générique
}

QWidget *buildPipelineErrorBody(QWidget *parent, const DialogHelpers::PipelineErrorInfo &info)
{
    // QWidget structuré en 2 colonnes, à gauche icône d'erreur, à droite titre, explication en fr et note
    auto *body = new QWidget(parent);
    auto *row = new QHBoxLayout(body);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(14);

    auto *iconLabel = new QLabel(body);
    iconLabel->setPixmap(body->style()->standardIcon(QStyle::SP_MessageBoxCritical)
                             .pixmap(ERROR_ICON_SIZE_PX, ERROR_ICON_SIZE_PX));
    iconLabel->setAlignment(Qt::AlignTop);
    row->addWidget(iconLabel); // Ajouté en premier donc colonne de gauche

    auto *textColumn = new QVBoxLayout;
    textColumn->setSpacing(8);
    auto *heading = new QLabel(formatPipelineErrorHeading(info.stepNumber, info.stepDisplayName), body);
    QFont headingFont = heading->font();
    headingFont.setBold(true);
    heading->setFont(headingFont);
    heading->setWordWrap(true);

    auto *explanation = new QLabel(info.explanation, body);
    explanation->setWordWrap(true);

    QLabel *warningLabel = nullptr;
    if (!info.continueWarning.isEmpty()) {
        warningLabel = new QLabel(info.continueWarning, body);
        warningLabel->setWordWrap(true);
        const bool isRiskWarning = info.continueWarning.startsWith(QStringLiteral("Avertissement"));
        warningLabel->setStyleSheet(isRiskWarning
            ? QStringLiteral("QLabel { background:#2e2418; border:1px solid #8a6432; border-radius:4px;"
                             " color:#f2cf94; padding:8px 10px; }")
            : QStringLiteral("QLabel { background:#23272e; border:1px solid #3f4754; border-radius:4px;"
                             " color:#d7dee8; padding:8px 10px; }"));
    }

    auto *journalHint = FrontendUtils::mutedLabel(
        translate("Consultez le panneau Journal pour obtenir les détails techniques complets."), body);
    journalHint->setWordWrap(true);

    textColumn->addWidget(heading);
    textColumn->addWidget(explanation);
    if (warningLabel)
        textColumn->addWidget(warningLabel);
    textColumn->addWidget(journalHint);
    row->addLayout(textColumn, 1); // Ajouté en deuxième, donc à droite. 1 = stretchfactor (s'étire pour prendre tout l'espace)
    return body;
}

// Widget d'animation des crédits avec perspective fuyante façon générique d'ouverture Star Wars.
class CreditsCrawlWidget final : public QWidget
{
public:
    explicit CreditsCrawlWidget(QWidget *parent = nullptr) : QWidget(parent)
    {
        setMinimumSize(640, 440);
        auto *timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this]() {
            scrollY -= 1;
            if (scrollY + textLogicalHeight < -40.0)
                scrollY = static_cast<double>(height());
            update();
        });
        timer->start(30);
    }

protected:
        void showEvent(QShowEvent *event) override
    {
        QWidget::showEvent(event);
        scrollInitialized = false;
        rebuildTextBuffer();
    }

    void resizeEvent(QResizeEvent *event) override
    {
        QWidget::resizeEvent(event);
        rebuildTextBuffer();
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);

        const int w = width();
        const int h = height();
        if (!scrollInitialized) {
            scrollY = static_cast<double>(h);
            scrollInitialized = true;
        }
        painter.fillRect(rect(), Qt::black);

        // Champ d'étoiles déterministe en arrière-plan.
        painter.setPen(Qt::NoPen);
        std::mt19937 random(0x5EEDu);
        std::uniform_int_distribution<int> starXDistribution(0, qMax(0, w - 1));
        std::uniform_int_distribution<int> starYDistribution(0, qMax(0, h - 1));
        std::uniform_int_distribution<int> sizeDistribution(0, 6);
        std::uniform_int_distribution<int> brightnessDistribution(130, 254);
        for (int i = 0; i < 110; ++i) {
            const int starX = starXDistribution(random);
            const int starY = starYDistribution(random);
            const int size = sizeDistribution(random) == 0 ? 2 : 1;
            const int brightness = brightnessDistribution(random);
            painter.setBrush(QColor(brightness, brightness, brightness));
            painter.drawRect(starX, starY, size, size);
        }

        if (textBuffer.isNull())
            rebuildTextBuffer();

        // Projection en trapèze vers le haut pour reproduire la perspective inclinée.
        const QPolygonF sourceQuad({
            QPointF(0.0, 0.0),
            QPointF(static_cast<double>(w), 0.0),
            QPointF(static_cast<double>(w), static_cast<double>(h)),
            QPointF(0.0, static_cast<double>(h))
        });
        const QPolygonF targetQuad({
            QPointF(w * 0.34, h * 0.06),
            QPointF(w * 0.66, h * 0.06),
            QPointF(w * 1.15, h * 1.05),
            QPointF(-w * 0.15, h * 1.05)
        });

        QTransform perspective;
        if (QTransform::quadToQuad(sourceQuad, targetQuad, perspective)) {
            painter.save();
            painter.setTransform(perspective);
            const QRectF destination(0.0, scrollY, static_cast<double>(w), textLogicalHeight);
            painter.drawImage(destination, textBuffer);
            painter.restore();
        }

        // Fondu progressif au noir en haut pour effacer le texte dans le lointain.
        QLinearGradient fade(0.0, 0.0, 0.0, h * 0.42);
        fade.setColorAt(0.0, QColor(0, 0, 0, 255));
        fade.setColorAt(0.45, QColor(0, 0, 0, 220));
        fade.setColorAt(1.0, QColor(0, 0, 0, 0));
        painter.fillRect(QRect(0, 0, w, static_cast<int>(h * 0.42)), fade);
    }

private:
    void rebuildTextBuffer()
    {
        const int logicalWidth = qMax(320, width());
        const double scale= qMax(1.0, devicePixelRatioF());
        const int margin = logicalWidth / 8;
        const int textWidth = logicalWidth - 2 * margin;

        const QString episodeTitle = translate("POLYPTIK");
        //Je désaprouve ce nom
        //Dikri Adam
        const QString subtitle = translate("CRÉDITS DU PROJET");
        const QString body = translate(
            "Projet d'assemblage d'images haute résolution\n"
            "par les étudiants de la faculté polytechnique de Mons\n"
            "Master 1 IG 2026\n\n"
            "Équipe du projet\n\n")
        + QStringLiteral(
            "Abdellah Boumaiza\n"
            "Abdelouahed Sabbar\n"
            "Abderrahim Mghimimi\n"
            "Adam Dikri\n"
            "Adrien Poncelet\n"
            "Amory Devillez\n"
            "Anthony Debucquoy\n"
            "Christian Claus\n"
            "Eva Bovijn\n"
            "Hugo Honorez\n"
            "Jonas Spruyt\n"
            "Kevin Nya\n"
            "Ludovic Deleau\n"
            "Mathias Bartolas\n"
            "Matthias Giangreco\n"
            "Nathan Debilloez\n"
            "Nicolas Arnould\n"
            "Valérie Georis\n"
            "Zakaria Rezzouk\n\n\n"
            "Logo : Eldralin\n\n"
            );

        QFont titleFont = font();
        titleFont.setPointSize(22);
        titleFont.setWeight(QFont::Bold);

        QFont subtitleFont = font();
        subtitleFont.setPointSize(28);
        subtitleFont.setWeight(QFont::Black);

        QFont bodyFont = font();
        bodyFont.setPointSize(17);
        bodyFont.setWeight(QFont::DemiBold);

        const QRect titleBounds = QFontMetrics(titleFont).boundingRect(
            QRect(0, 0, textWidth, 1000), Qt::AlignHCenter | Qt::TextWordWrap, episodeTitle);
        const QRect subtitleBounds = QFontMetrics(subtitleFont).boundingRect(
            QRect(0, 0, textWidth, 1000), Qt::AlignHCenter | Qt::TextWordWrap, subtitle);
        const QRect bodyBounds = QFontMetrics(bodyFont).boundingRect(
            QRect(0, 0, textWidth, 4000), Qt::AlignHCenter | Qt::TextWordWrap, body);

        textLogicalHeight = static_cast<double>(
            titleBounds.height() + 18 + subtitleBounds.height() + 36 + bodyBounds.height() + 40);

        textBuffer = QImage(qRound(logicalWidth * scale), qRound(textLogicalHeight * scale),
                    QImage::Format_ARGB32_Premultiplied);
        textBuffer.fill(Qt::transparent);

        QPainter bufferPainter(&textBuffer);
        bufferPainter.setRenderHint(QPainter::TextAntialiasing);
        bufferPainter.scale(scale, scale);
        bufferPainter.setPen(QColor(QStringLiteral("#FFE81F")));

        int y = 0;
        bufferPainter.setFont(titleFont);
        bufferPainter.drawText(QRect(margin, y, textWidth, titleBounds.height() + 8),
                               Qt::AlignHCenter | Qt::TextWordWrap, episodeTitle);
        y += titleBounds.height() + 18;

        bufferPainter.setFont(subtitleFont);
        bufferPainter.drawText(QRect(margin, y, textWidth, subtitleBounds.height() + 8),
                               Qt::AlignHCenter | Qt::TextWordWrap, subtitle);
        y += subtitleBounds.height() + 36;

        bufferPainter.setFont(bodyFont);
        bufferPainter.drawText(QRect(margin, y, textWidth, bodyBounds.height() + 16),
                               Qt::AlignHCenter | Qt::TextWordWrap, body);
    }

    QImage textBuffer;
    double textLogicalHeight = 400.0;
    double scrollY = 440.0;
    bool scrollInitialized = false;
};
}

void DialogHelpers::showReferenceComparisonDialog(QWidget *parent,
                                                   const QString &referencePath,
                                                   const QString &tilePath,
                                                   const QImage &referenceImage,
                                                   const QImage &tileImage)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(translate("Comparer avec l'image de référence"));
    dialog.resize(980, 620);
    auto *layout = new QVBoxLayout(&dialog);
    auto *imagesLayout = new QHBoxLayout;
    const auto addImageColumn = [&imagesLayout](const QString &title, const QString &path,
                                                const QImage &image) {
        auto *column = new QWidget;
        auto *columnLayout = new QVBoxLayout(column);
        auto *name = new QLabel(title + QStringLiteral("\n") + QFileInfo(path).fileName(),
                                column);
        name->setWordWrap(true);
        auto *preview = new QLabel(column);
        preview->setAlignment(Qt::AlignCenter);
        preview->setMinimumSize(400, 440);
        preview->setStyleSheet(QStringLiteral("background:#202020;"));
        preview->setPixmap(QPixmap::fromImage(image));
        columnLayout->addWidget(name);
        columnLayout->addWidget(preview, 1);
        imagesLayout->addWidget(column, 1);
    };
    addImageColumn(translate("Image de référence"), referencePath, referenceImage);
    addImageColumn(translate("Tuile sélectionnée"), tilePath, tileImage);
    layout->addLayout(imagesLayout, 1);
    layout->addWidget(FrontendUtils::mutedLabel(
        translate("Comparaison visuelle côte à côte ; aucune similarité automatique n'est calculée."),
        &dialog));
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    dialog.exec();
}

std::optional<FrontendNs::PipelineChoices> DialogHelpers::confirmRunRestart(
    QWidget *parent, int firstStep, const FrontendNs::PipelineChoices &currentChoices)
{
    using FrontendNs::PipelineOption;
    const auto currentSteps = FrontendUtils::pipelineSteps(currentChoices);
    if (firstStep < 1 || firstStep > static_cast<int>(currentSteps.size()))
        return std::nullopt;

    QDialog confirmation(parent);
    confirmation.setMinimumWidth(RESTART_DIALOG_MIN_WIDTH_PX);
    auto *layout = new QVBoxLayout(&confirmation);
    layout->addWidget(new QLabel(
        translate("Les étapes précédentes seront réutilisées sans recalcul."),
        &confirmation));
    // Les étapes réutilisées ne dépendent que des options figées : leur liste ne change pas.
    auto *reused = new QListWidget(&confirmation);
    for (int step = 1; step < firstStep; ++step)
        reused->addItem(translate("%1 : résultat conservé")
                            .arg(currentSteps.at(static_cast<std::size_t>(step - 1)).displayName));
    layout->addWidget(reused);

    // Options des étapes recalculées, étape de départ comprise ; celles des étapes réutilisées restent figées.
    auto *optionsTitle = new QLabel(translate("Options des étapes recalculées"), &confirmation);
    QFont titleFont = optionsTitle->font();
    titleFont.setBold(true);
    optionsTitle->setFont(titleFont);
    layout->addWidget(optionsTitle);
    auto *optionsForm = FrontendUtils::makePanelFormLayout();
    layout->addLayout(optionsForm);
    std::vector<std::pair<PipelineOption, QComboBox *>> optionCombos;
    QDoubleSpinBox *confidenceSpin = nullptr;
    for (const PipelineOption option : FrontendNs::ALL_PIPELINE_OPTIONS) {
        if (!FrontendNs::isPipelineOptionEditable(currentChoices, option, firstStep))
            continue;
        QComboBox *combo = PipelineOptionCombos::create(option, &confirmation);
        PipelineOptionCombos::select(combo, option, currentChoices);
        optionsForm->addRow(PipelineOptionCombos::title(option), combo);
        optionCombos.emplace_back(option, combo);
        if (option == PipelineOption::Matching) {
            confidenceSpin = PipelineOptionCombos::createLightGlueConfidenceSpin(&confirmation);
            confidenceSpin->setValue(currentChoices.lightGlueMinConfidence);
            optionsForm->addRow(translate("Seuil LightGlue"), confidenceSpin);
        }
    }

    auto *recalculated = new QListWidget(&confirmation);
    layout->addWidget(recalculated);
    layout->addWidget(FrontendUtils::mutedLabel(
        translate("Les résultats actuels seront conservés dans l'historique."),
        &confirmation));
    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::Cancel | QDialogButtonBox::Ok, &confirmation);
    QPushButton *launch = buttons->button(QDialogButtonBox::Ok);
    launch->setText(translate("Lancer"));
    layout->addWidget(buttons);

    const auto requestedChoices = [&]() {
        FrontendNs::PipelineChoices requested = currentChoices;
        for (const auto &[option, combo] : optionCombos)
            PipelineOptionCombos::apply(combo, option, requested);
        if (confidenceSpin)
            requested.lightGlueMinConfidence = confidenceSpin->value();
        return FrontendNs::restartChoices(currentChoices, requested, firstStep);
    };
    // Le titre et les étapes recalculées suivent les options : une méthode changée remplace son step, une étape
    // ajoutée ou retirée (recouvrement mesuré, vérification) décale les suivantes.
    const auto refresh = [&]() {
        const FrontendNs::PipelineChoices choices = requestedChoices();
        const auto steps = FrontendUtils::pipelineSteps(choices);
        const bool hasStepToRun = firstStep <= static_cast<int>(steps.size());
        confirmation.setWindowTitle(
            translate("Relancer à partir de « %1 »")
                .arg(hasStepToRun ? steps.at(static_cast<std::size_t>(firstStep - 1)).displayName
                                  : currentSteps.at(static_cast<std::size_t>(firstStep - 1)).displayName));
        recalculated->clear();
        for (int step = firstStep; step <= static_cast<int>(steps.size()); ++step)
            recalculated->addItem(translate("%1 : résultat recalculé")
                                      .arg(steps.at(static_cast<std::size_t>(step - 1)).displayName));
        if (!hasStepToRun)
            recalculated->addItem(translate("Aucune étape à recalculer avec ces options."));
        if (confidenceSpin)
            optionsForm->setRowVisible(confidenceSpin, choices.matchingStep == "lightglue");
        launch->setEnabled(hasStepToRun);
    };
    for (const auto &entry : optionCombos)
        QObject::connect(entry.second, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
                         &confirmation, refresh);
    if (confidenceSpin)
        QObject::connect(confidenceSpin, static_cast<void (QDoubleSpinBox::*)(double)>(&QDoubleSpinBox::valueChanged),
                         &confirmation, refresh);
    refresh();

    QObject::connect(buttons, &QDialogButtonBox::accepted,
                     &confirmation, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected,
                     &confirmation, &QDialog::reject);
    if (confirmation.exec() != QDialog::Accepted)
        return std::nullopt;
    return requestedChoices();
}

bool DialogHelpers::confirmPipelineInvalidation(QWidget *parent, const QString &actionDescription)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(translate("Annulation des résultats du pipeline"));
    dialog.setMinimumWidth(INVALIDATION_DIALOG_MIN_WIDTH_PX);

    auto *layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(18, 18, 18, 16);
    layout->setSpacing(16);

    auto *bodyRow = new QHBoxLayout;
    bodyRow->setSpacing(14);

    auto *iconLabel = new QLabel(&dialog);
    iconLabel->setPixmap(dialog.style()->standardIcon(QStyle::SP_MessageBoxWarning)
                             .pixmap(ERROR_ICON_SIZE_PX, ERROR_ICON_SIZE_PX));
    iconLabel->setAlignment(Qt::AlignTop);
    bodyRow->addWidget(iconLabel);

    auto *textColumn = new QVBoxLayout;
    textColumn->setSpacing(10);

    const QString headlineText = actionDescription.isEmpty()
        ? translate("Êtes-vous sûr de vouloir appliquer cette modification ?")
        : translate("Êtes-vous sûr de vouloir effectuer l'action suivante : « %1 » ?")
              .arg(actionDescription);
    auto *headline = new QLabel(headlineText, &dialog);
    QFont headlineFont = headline->font();
    headlineFont.setBold(true);
    headline->setFont(headlineFont);
    headline->setWordWrap(true);

    auto *details = new QLabel(
        translate("Attention : cette modification annulera la validation de la grille ainsi que "
                  "tous les résultats du pipeline (alignement, lignes de couture et mosaïque finale).\n\n"
                  "La navigation vers les étapes suivantes sera verrouillée jusqu'à ce que vous "
                  "relanciez le pipeline."),
        &dialog);
    details->setWordWrap(true);

    textColumn->addWidget(headline);
    textColumn->addWidget(details);
    bodyRow->addLayout(textColumn, 1);
    layout->addLayout(bodyRow);

    // Boutons groupés à droite sans espace superflu : « Annuler » à gauche de « Appliquer et invalider ».
    auto *buttonsRow = new QHBoxLayout;
    buttonsRow->setSpacing(DIALOG_BUTTON_SPACING_PX);
    buttonsRow->addStretch(1);

    auto *cancelButton = new QPushButton(translate("Annuler"), &dialog);
    // Annuler par défaut évite une perte de résultats sur un appui involontaire sur Entrée.
    cancelButton->setDefault(true);
    cancelButton->setCursor(Qt::PointingHandCursor);
    cancelButton->setStyleSheet(QStringLiteral(
        "QPushButton { background:transparent; border:1px solid #484848; color:#9e9e9e;"
        " padding:5px 14px; border-radius:4px; }"
        "QPushButton:hover { background:#333333; color:#d5d5d5; border-color:#5a5a5a; }"));

    auto *confirmButton = new QPushButton(translate("Appliquer et invalider"), &dialog);
    confirmButton->setCursor(Qt::PointingHandCursor);
    confirmButton->setStyleSheet(QStringLiteral(
        "QPushButton { background:#a83838; border:1px solid #c94c4c; color:#ffffff;"
        " padding:5px 14px; border-radius:4px; }"
        "QPushButton:hover { background:#bf4242; }"
        "QPushButton:pressed { background:#8f2e2e; }"));

    buttonsRow->addWidget(cancelButton);
    buttonsRow->addWidget(confirmButton);
    layout->addLayout(buttonsRow);

    QObject::connect(cancelButton, &QPushButton::clicked, &dialog, &QDialog::reject);
    QObject::connect(confirmButton, &QPushButton::clicked, &dialog, &QDialog::accept);

    return dialog.exec() == QDialog::Accepted;
}

void DialogHelpers::showCreditsDialog(QWidget *parent)
{


    QDialog dialog(parent, Qt::Window | Qt::WindowTitleHint | Qt::WindowSystemMenuHint |
                           Qt::WindowMaximizeButtonHint | Qt::WindowCloseButtonHint);
    dialog.setWindowTitle(translate("Crédits"));
    dialog.setStyleSheet(QStringLiteral("QDialog { background:#000000; }"));

    auto *layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0, 0, 0, 8);
    layout->setSpacing(6);
    layout->addWidget(new CreditsCrawlWidget(&dialog), 1);

    auto *logoBadge = new QWidget(&dialog);
    logoBadge->setStyleSheet(QStringLiteral(
        "QWidget { background:#121212; border:1px solid #2a2a2a; border-radius:6px; }"
        "QLabel { background:transparent; border:none; color:#d5d5d5; font-size:11px; }"));
    auto *logoLayout = new QHBoxLayout(logoBadge);
    logoLayout->setContentsMargins(20, 10, 20, 10);
    logoLayout->setSpacing(16);
    const QStringList logoResources = {
        QStringLiteral(":/credits/umons.png"),
        QStringLiteral(":/credits/polytech.png"),
        QStringLiteral(":/credits/faculte_sciences.png")
    };
    const QStringList logoCaptions = {
        translate("Université de Mons"),
        translate("Faculté Polytechnique"),
        translate("Faculté des Sciences")
    };
    logoLayout->addStretch(1);
    for (int i = 0; i < logoResources.size(); ++i) {
        const QPixmap pixmap(logoResources.at(i));
        if (pixmap.isNull())
            continue;
        auto *logoLabel = new QLabel(logoBadge);
        logoLabel->setAlignment(Qt::AlignCenter);
        logoLabel->setPixmap(pixmap.scaledToHeight(42, Qt::SmoothTransformation));
        logoLabel->setToolTip(logoCaptions.at(i));
        logoLayout->addWidget(logoLabel);
        logoLayout->addStretch(1);
    }

    auto *logoRow = new QHBoxLayout;
    logoRow->setContentsMargins(12, 0, 12, 0);
    logoRow->addWidget(logoBadge, 1);
    layout->addLayout(logoRow);

    dialog.showMaximized();
    dialog.exec();
}

void DialogHelpers::showUserGuideDialog(QWidget *parent)
{
    QFile guideFile(QStringLiteral(":/docs/GUIDE_UTILISATEUR.md"));
    if (!guideFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QMessageBox::warning(parent, translate("Guide indisponible"),
                             translate("Le guide utilisateur n'est pas disponible dans cette installation."));
        return;
    }

    QDialog dialog(parent);
    dialog.setObjectName(QStringLiteral("userGuideDialog"));
    dialog.setWindowTitle(translate("Guide utilisateur"));
    dialog.setMinimumSize(720, 520);
    dialog.resize(1000, 760);

    auto *layout = new QVBoxLayout(&dialog);
    auto *browser = new QTextBrowser(&dialog);
    browser->setObjectName(QStringLiteral("userGuideBrowser"));
    displayGuide(browser, QString::fromUtf8(guideFile.readAll()));
    layout->addWidget(browser, 1);

    auto *buttons = new QDialogButtonBox(&dialog);
    buttons->addButton(translate("Fermer"), QDialogButtonBox::RejectRole);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    dialog.exec();
}

// Garde DialogHelpers découplé de MainWindow en retournant l'action choisie (Close par défaut si annulé/fermé).
// Affiche une fenêtre d'alerte modale quand la pipeline échoue et retourne à l'appelant l'action choisie
DialogHelpers::PipelineErrorAction DialogHelpers::showPipelineErrorDialog(
    QWidget *parent, const PipelineErrorInfo &info)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(translate("Échec du pipeline"));
    dialog.setMinimumWidth(info.canContinueWithNominalOverlap
        ? ERROR_DIALOG_CONTINUE_MIN_WIDTH_PX
        : ERROR_DIALOG_MIN_WIDTH_PX);

    auto *layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(18, 18, 18, 16);
    layout->setSpacing(16);
    layout->addWidget(buildPipelineErrorBody(&dialog, info));

    // Disposition explicite : action destructive ou outils à gauche, action principale / poursuite à droite.
    auto *buttonsRow = new QHBoxLayout;
    buttonsRow->setSpacing(DIALOG_BUTTON_SPACING_PX);

    auto *logButton = FrontendUtils::makeButton(translate("Afficher le journal"), &dialog);
    QPushButton *alignmentButton = info.canOpenAlignment
        ? FrontendUtils::makeButton(translate("Voir l'alignement"), &dialog)
        : nullptr;

    PipelineErrorAction chosenAction = PipelineErrorAction::Close;
    QObject::connect(logButton, &QPushButton::clicked, &dialog, [&dialog, &chosenAction]() {
        chosenAction = PipelineErrorAction::OpenLog;
        dialog.accept();
    });
    if (alignmentButton) {
        QObject::connect(alignmentButton, &QPushButton::clicked, &dialog, [&dialog, &chosenAction]() {
            chosenAction = PipelineErrorAction::OpenAlignment;
            dialog.accept();
        });
    }

    if (info.canContinueWithNominalOverlap) {
        auto *stopButton = new QPushButton(translate("Arrêter l'assemblage"), &dialog);
        stopButton->setCursor(Qt::PointingHandCursor);
        stopButton->setStyleSheet(QStringLiteral(
            "QPushButton { background:transparent; border:1px solid #a83838; color:#e68a8a;"
            " padding:5px 14px; border-radius:4px; }"
            "QPushButton:hover { background:#a83838; border-color:#c94c4c; color:#ffffff; }"
            "QPushButton:pressed { background:#8f2e2e; }"));
        auto *continueButton = FrontendUtils::makeButton(translate("Continuer quand même"), &dialog, true);
        continueButton->setDefault(true);
        QObject::connect(stopButton, &QPushButton::clicked, &dialog, &QDialog::reject);
        QObject::connect(continueButton, &QPushButton::clicked, &dialog, [&dialog, &chosenAction]() {
            chosenAction = PipelineErrorAction::ContinueWithNominalOverlap;
            dialog.accept();
        });

        buttonsRow->addWidget(stopButton);
        buttonsRow->addStretch(1);
        buttonsRow->addWidget(logButton);
        if (alignmentButton)
            buttonsRow->addWidget(alignmentButton);
        buttonsRow->addWidget(continueButton);
    } else {
        auto *closeButton = FrontendUtils::makeButton(translate("Fermer"), &dialog);
        closeButton->setDefault(true);
        QObject::connect(closeButton, &QPushButton::clicked, &dialog, &QDialog::reject);

        buttonsRow->addWidget(logButton);
        if (alignmentButton)
            buttonsRow->addWidget(alignmentButton);
        buttonsRow->addStretch(1);
        buttonsRow->addWidget(closeButton);
    }

    layout->addLayout(buttonsRow);
    dialog.exec();
    return chosenAction;
}
