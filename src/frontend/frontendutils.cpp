// src/frontend/frontendutils.cpp
/*
 * .cpp : le POURQUOI
 * - choix de conception : regrouper les composants graphiques communs évite de dupliquer leur style ;
 * - cas limite : le bouton peut être primaire ou secondaire selon le contexte de l'interface ;
 * - unité ou repère : les dimensions et propriétés suivent les règles visuelles du frontend ;
 * - raison non évidente : les propriétés Qt permettent au style global de personnaliser les widgets.
 */
/*
 * Header : le QUOI
 * Fournit les outils communs de l'interface frontend.
 * - ce que ça fait : crée les boutons, les libellés et les éléments graphiques réutilisables ;
 * - ce que ça renvoie : les widgets Qt configurés pour être utilisés par l'interface ;
 * - quand ça lève une exception : si la création ou la configuration d'un widget échoue.
 */
// fournit les outils communs de linterface frontend
#include "frontendutils.h"

#include "core/io/pyramid_cache.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"

#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <system_error>
#include <vector>

#include <QAbstractSpinBox>
#include <QCoreApplication>
#include <QEvent>
#include <QFileInfo>
#include <QFormLayout>
#include <QGuiApplication>
#include <QImageReader>
#include <QLabel>
#include <QLineEdit>
#include <QObject>
#include <QPixmap>
#include <QPushButton>
#include <QScrollBar>
#include <QStyle>
#include <QWidget>
#include <QtMath>

namespace {
// Dossier de cache du projet ouvert (setProjectCacheDirectory). Écrit par le fil de l'interface, lu aussi par les fils
// de calcul (aperçus) : protégé par un verrou.
std::mutex projectCacheMutex;
std::filesystem::path currentProjectCacheDirectory;

void setScrollBarHoverState(QWidget *container, bool hovered)
{
    for (QScrollBar *scrollBar : container->findChildren<QScrollBar *>()) {
        const bool wasAutoHide = scrollBar->property("autoHide").toBool();
        const bool wasHovered = scrollBar->property("hostHovered").toBool();
        if (wasAutoHide && wasHovered == hovered)
            continue;
        scrollBar->setProperty("autoHide", true);
        scrollBar->setProperty("hostHovered", hovered);
        scrollBar->style()->unpolish(scrollBar);
        scrollBar->style()->polish(scrollBar);
        scrollBar->update();
    }
}

// Filtre d'événements lié au conteneur : Qt ne rafraîchit pas de manière fiable `:hover` d'un parent sur ses QScrollBar enfants.
class AutoHideScrollBarFilterClass : public QObject
{
    public:
        explicit AutoHideScrollBarFilterClass(QWidget *container)
            : QObject(container), m_container(container) {}

    protected:
        bool eventFilter(QObject *watched, QEvent *event) override
        {
            if (watched == m_container) {
                if (event->type() == QEvent::Enter) {
                    setScrollBarHoverState(m_container, true);
                } else if (event->type() == QEvent::Leave) {
                    setScrollBarHoverState(m_container, false);
                }
            }
            return QObject::eventFilter(watched, event);
        }

    private:
        QWidget *m_container = nullptr;
};
}

namespace FrontendUtils {

const QStringList MODE_NAMES = {
    QObject::tr("Projet"), QObject::tr("Tuiles"), QObject::tr("Alignement"),
    QObject::tr("Ligne de couture"), QObject::tr("Image finale")
};

// Libellé affiché de chaque step du registre que l'interface peut mettre dans le script.
QString stepDisplayName(const std::string &technicalName)
{
    if (technicalName == "import") return QObject::tr("Importation des tuiles");
    if (technicalName == "overlap-estimation") return QObject::tr("Recouvrement réel (première passe)");
    if (technicalName == "phase-correlation") return QObject::tr("Appariement (corrélation de phase)");
    if (technicalName == "sift") return QObject::tr("Appariement (SIFT)");
    if (technicalName == "lightglue") return QObject::tr("Appariement (LightGlue)");
    if (technicalName == "vote-2d") return QObject::tr("Rejet des aberrants (Vote 2D)");
    if (technicalName == "manual-matches") return QObject::tr("Corrections manuelles");
    if (technicalName == "absolute-pos") return QObject::tr("Positionnement global");
    if (technicalName == "intensity-correction") return QObject::tr("Égalisation de luminosité");
    if (technicalName == "graphcut") return QObject::tr("Ligne de couture (GraphCut)");
    if (technicalName == "dynamic-programming-dijkstra") return QObject::tr("Ligne de couture (programmation dynamique)");
    if (technicalName == "fusion") return QObject::tr("Fusion des tuiles");
    if (technicalName == "export") return QObject::tr("Export de la mosaïque");
    return QString::fromStdString(technicalName);
}

std::vector<PipelineStepInfo> pipelineSteps(const FrontendNs::PipelineChoices &choices) {
    std::vector<PipelineStepInfo> steps;
    for (const std::string &technicalName : FrontendNs::pipelineStepNames(choices)) {
        const QString number = QString::number(static_cast<int>(steps.size()) + 1);
        steps.push_back({technicalName, number + QStringLiteral("  ") + stepDisplayName(technicalName)});
    }
    return steps;
}

// Le dossier de l'exécutable, et non le dossier courant : stitching et models/ sont tous deux dans le dossier de build,
// d'où que l'application soit lancée.
std::filesystem::path lightGlueModelPath()
{
    const std::filesystem::path applicationDirectory =
        IONs::pathFromUtf8(QCoreApplication::applicationDirPath().toStdString());
    return (applicationDirectory / FrontendNs::LIGHTGLUE_MODEL_PATH).lexically_normal();
}

QPushButton *makeButton(const QString &text, QWidget *parent, bool primary)
{
    auto *button = new QPushButton(text, parent);
    button->setProperty("primary", primary);
    button->setCursor(Qt::PointingHandCursor);
    return button;
}

QLabel *mutedLabel(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text, parent);
    label->setProperty("muted", true);
    return label;
}

QFormLayout *makePanelFormLayout(QWidget *parent)
{
    auto *form = new QFormLayout(parent);
    // Sous macOS, QMacStyle centre les QFormLayout et ferre les labels à droite par défaut.
    form->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    return form;
}

void installAutoHideScrollBars(QWidget *container)
{
    if (!container)
        return;
    setScrollBarHoverState(container, container->underMouse());
    container->installEventFilter(new AutoHideScrollBarFilterClass(container));
}

void applySpinBoxTextMargins(QAbstractSpinBox *spinBox)
{
    if (!spinBox)
        return;
    constexpr int kSpinBoxLeftTextMarginPx = 6;
    constexpr int kSpinBoxRightTextMarginPx = 4;
    if (auto *edit = spinBox->findChild<QLineEdit *>())
        edit->setTextMargins(kSpinBoxLeftTextMarginPx, 0, kSpinBoxRightTextMarginPx, 0);
}

int boundedPanelWidth(int contentWidth, int minimumWidth, int maximumWidth)
{
    // Le plancher est appliqué en dernier : si la police rend le minimum plus large que le plafond, c'est le
    // minimum qui gagne, sinon le panneau deviendrait illisible sur un écran à forte mise à l'échelle.
    return qMax(minimumWidth, qMin(contentWidth, maximumWidth));
}

QString elideMiddle(const QString &text, int maximumCharacters)
{
    const QString ellipsis = QStringLiteral("…");
    if (maximumCharacters <= ellipsis.size() || text.size() <= maximumCharacters)
        return text;
    const int keptCharacters = maximumCharacters - ellipsis.size();
    // Le début porte le caractère en trop d'une longueur impaire : il situe le fichier, la fin le distingue.
    const int headCharacters = (keptCharacters + 1) / 2;
    const int tailCharacters = keptCharacters - headCharacters;
    return text.left(headCharacters) + ellipsis + text.right(tailCharacters);
}

QLabel *logoLabel(int sideInPixels, QWidget *parent, const QString &resourcePath)
{
    auto *label = new QLabel(parent);
    const QPixmap source(resourcePath);
    if (source.isNull()) {
        label->hide();
        return label;
    }
    // Le PNG est plus grand que l'affichage : on le réduit à la densité de l'écran pour éviter un logo flou sur un écran 150 % ou 200 %.
    const qreal pixelRatio = qGuiApp != nullptr ? qGuiApp->devicePixelRatio() : 1.0;
    const int physicalSide = qRound(sideInPixels * pixelRatio);
    QPixmap scaled = source.scaled(physicalSide, physicalSide, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    scaled.setDevicePixelRatio(pixelRatio);
    label->setPixmap(scaled);
    label->setFixedSize(sideInPixels, sideInPixels);
    return label;
}

// Convertit DataNs::PairMatches en PairAlignmentInfo
PairAlignmentInfo pairInfoFromBackend(int pairIndex,
                                      const QString &tileAName,
                                      const QString &tileBName,
                                      const DataNs::PairMatches &pairMatches,
                                      const DataNs::Alignment *alignment,
                                      std::optional<double> nccScore,
                                      std::optional<double> optimizationErrorPx)
{
    PairAlignmentInfo info;
    info.pairIndex = pairIndex;
    info.tileA = tileAName;
    info.tileB = tileBName;
    info.direction = (pairMatches.direction == DataNs::Direction::Bottom ||
                      pairMatches.direction == DataNs::Direction::Top)
                         ? QObject::tr("vertical")
                         : QObject::tr("horizontal");

    const auto &matches = pairMatches.featureMatches;
    info.dx = matches.translationX;
    info.dy = matches.translationY;
    info.totalMatches = static_cast<int>(matches.pointsInA.size());
    info.nccScore = nccScore;
    info.optimizationErrorPx = optimizationErrorPx;
    info.intervention = QObject::tr("aucune");

    double sumConfidence = 0.0;
    int inliers = 0;

    for (std::size_t i = 0; i < matches.pointsInA.size(); ++i) {
        const bool inlier = (alignment == nullptr ||
                             i >= alignment->inlierMask.size() ||
                             alignment->inlierMask[i] != 0);
        info.pointsInA.append(QPointF(matches.pointsInA[i].x, matches.pointsInA[i].y));
        info.pointsInB.append(QPointF(matches.pointsInB[i].x, matches.pointsInB[i].y));
        info.isInlier.append(inlier);

        if (inlier) {
            if (i < matches.confidenceScores.size())
                sumConfidence += matches.confidenceScores[i];
            ++inliers;
        }
    }

    info.inlierCount = inliers;
    info.shownInliers = inliers;
    info.shownOutliers = info.totalMatches - inliers;
    info.meanConfidence = inliers > 0 ? (sumConfidence / inliers) : 0.0;

    // Détection automatique de paire douteuse à partir des scores de confiance et du NCC
    if (info.totalMatches == 0 || info.inlierCount < 4) {
        info.status = PairStatus::Failed;
        info.statusReason = QObject::tr("nombre de points insuffisant (%1)").arg(info.inlierCount);
    } else if (info.nccScore && *info.nccScore < 0.50) {
        info.status = PairStatus::Dubious;
        info.statusReason = QObject::tr("contrôle NCC faible (%1)").arg(formatMeasure(info.nccScore, 2));
    } else if (info.meanConfidence < 0.75) {
        info.status = PairStatus::Dubious;
        info.statusReason = QObject::tr("score de confiance faible (%1)")
                                .arg(QString::number(info.meanConfidence, 'f', 2).replace('.', ','));
    } else {
        info.status = PairStatus::Reliable;
        // Sans NCC, seule la confiance des points a été contrôlée : ne pas annoncer une corrélation vérifiée.
        info.statusReason = info.nccScore ? QObject::tr("corrélation et géométrie cohérentes")
                                          : QObject::tr("points cohérents (NCC non mesuré)");
    }
    return info;
}

QString formatMeasure(const std::optional<double> &value, int decimals, const QString &suffix)
{
    if (!value) return QObject::tr("non disponible");
    return QString::number(*value, 'f', decimals).replace('.', ',') + suffix;
}

QString formatZoomPercent(double zoomPercent)
{
    QString formatted = QString::number(zoomPercent, 'f', 1);
    if (formatted.endsWith(QStringLiteral(".0")))
        formatted.chop(2);
    return formatted.replace('.', ',');
}

QImage matToQImage(const cv::Mat &mat)
{
    if (mat.empty())
        return {};

    cv::Mat mat8;
    if (mat.depth() == CV_16U) {
        mat.convertTo(mat8, CV_8U, 1.0 / 256.0);
    } else if (mat.depth() == CV_8U) {
        mat8 = mat;
    } else {
        return {};
    }

    if (mat8.channels() == 1) {
        return QImage(mat8.data, mat8.cols, mat8.rows, static_cast<int>(mat8.step),
                      QImage::Format_Grayscale8).copy();
    }
    // Les trois appelants lisent un niveau d'un TIFF pyramidal, qui contient ce qu'il déclare : du RGB à 3 canaux,
    // du RGBA à 4 (core/io/pyramid_cache.h). Les formats Qt sont donc ceux de l'ordre des octets R, G, B, A, et non
    // Format_BGR888 / Format_ARGB32, qui attendent l'ordre BGR(A) d'OpenCV.
    if (mat8.channels() == 3) {
        return QImage(mat8.data, mat8.cols, mat8.rows, static_cast<int>(mat8.step),
                      QImage::Format_RGB888).copy();
    }
    if (mat8.channels() == 4) {
        return QImage(mat8.data, mat8.cols, mat8.rows, static_cast<int>(mat8.step),
                      QImage::Format_RGBA8888).copy();
    }
    return {};
}

void setProjectCacheDirectory(const std::filesystem::path &cacheDirectory)
{
    const std::lock_guard<std::mutex> lock(projectCacheMutex);
    currentProjectCacheDirectory = cacheDirectory;
}

std::filesystem::path projectCacheDirectory()
{
    {
        const std::lock_guard<std::mutex> lock(projectCacheMutex);
        if (!currentProjectCacheDirectory.empty())
            return currentProjectCacheDirectory;
    }
    return IONs::defaultCacheDirectory();
}

// Pyramide de `sourcePath` dans le cache partagé avec le backend (core/io/pyramid_cache.h), sous le cache du projet.
// Chemin vide si elle n'existe pas encore ou si elle a été produite à partir d'une autre version de l'image : l'aperçu
// relit alors la source.
QString findPyramidPathForSource(const QString &sourcePath)
{
    if (sourcePath.isEmpty())
        return {};

    // Le chemin passé est déjà un TIFF pyramidal
    if (sourcePath.endsWith(QStringLiteral("_pyramid.tif"), Qt::CaseInsensitive) ||
        sourcePath.endsWith(QStringLiteral("_pyramid.tiff"), Qt::CaseInsensitive)) {
        return QFileInfo::exists(sourcePath) ? sourcePath : QString();
    }

    const std::filesystem::path source = IONs::pathFromUtf8(sourcePath.toStdString());
    const std::filesystem::path pyramid =
        IONs::pyramidCachePath(IONs::pyramidCacheDirectory(projectCacheDirectory()), source);
    if (!IONs::isPyramidCacheValid(source, pyramid))
        return {};
    return QString::fromStdString(IONs::pathToUtf8(pyramid));
}

std::uintmax_t cacheDirectorySize(const std::filesystem::path &cacheDirectory, std::error_code &errorCode)
{
    errorCode.clear();
    std::error_code existsError;
    if (!std::filesystem::exists(cacheDirectory, existsError)) {
        errorCode = existsError;   // posé seulement si l'existence n'a pas pu être établie
        return 0;
    }
    std::uintmax_t total = 0;
    std::error_code entryError;
    auto entry = std::filesystem::recursive_directory_iterator(cacheDirectory, errorCode);
    for (const auto end = std::filesystem::recursive_directory_iterator(); !errorCode && entry != end;
         entry.increment(errorCode)) {
        // file_size rend (uintmax_t)-1 en cas d'erreur : sans ce test, un fichier illisible ferait un total absurde,
        // annoncé à l'utilisateur dans la question.
        if (!entry->is_regular_file(entryError) || entryError) continue;
        const std::uintmax_t size = entry->file_size(entryError);
        if (!entryError) total += size;
    }
    return total;
}

std::size_t clearProjectCache(const std::filesystem::path &cacheDirectory, bool *failed)
{
    // Les pyramides d'abord, par la fonction du cache, qui retire chaque pyramide avec sa provenance.
    const std::filesystem::path pyramids = IONs::pyramidCacheDirectory(cacheDirectory);
    bool anyFailure = false;
    std::size_t removed = IONs::removeAllPyramids(pyramids, &anyFailure);

    // Puis tout le reste : mosaïque intermédiaire, mosaic.tif, checkpoints, script. Les entrées sont d'abord listées :
    // supprimer pendant le parcours invaliderait l'itérateur.
    std::vector<std::filesystem::path> entries;
    std::error_code existsError;
    if (std::filesystem::exists(cacheDirectory, existsError)) {
        std::error_code walkError;
        for (auto entry = std::filesystem::directory_iterator(cacheDirectory, walkError);
             !walkError && entry != std::filesystem::directory_iterator(); entry.increment(walkError))
            entries.push_back(entry->path());
        anyFailure = anyFailure || static_cast<bool>(walkError);
    } else {
        anyFailure = anyFailure || static_cast<bool>(existsError);
    }
    for (const std::filesystem::path &entry : entries) {
        // pyramids/ compris : removeAllPyramids n'emporte que les pyramides et leur provenance, et ne signale pas un
        // fichier verrouillé. Ce qui reste (fichier verrouillé, temporaire abandonné) part ici, ou l'échec est
        // signalé : un vidage incomplet ne doit pas être annoncé comme terminé.
        std::error_code removeError;
        const std::uintmax_t count = std::filesystem::remove_all(entry, removeError);
        if (removeError)
            anyFailure = true;
        else
            removed += static_cast<std::size_t>(count);
    }
    if (failed != nullptr)
        *failed = anyFailure;
    return removed;
}

QImage readPyramidalPreview(const QString &sourcePath, const QString &pyramidPath, const QSize &maximumSize)
{
    if (pyramidPath.isEmpty())
        return {};

    // Par le lecteur de tuile : les niveaux sont ceux de la pyramide, que le cache contienne le niveau 0 ou non.
    const IONs::TilePixelReaderClass reader(IONs::pathFromUtf8(sourcePath.toStdString()),
                                            IONs::pathFromUtf8(pyramidPath.toStdString()));
    const int levelCount = reader.getLevelCount();
    if (levelCount <= 0)
        return {};

    // Taille de l'image une fois ajustée dans maximumSize (ratio conservé) : c'est elle que le niveau doit couvrir.
    // Comparer à maximumSize lui-même ferait lire la pleine résolution dès que la boîte est carrée.
    int fullWidth = 0;
    int fullHeight = 0;
    std::string err;
    if (!reader.getLevelDimensions(0, fullWidth, fullHeight, err))
        return {};
    const QSize fitted = QSize(fullWidth, fullHeight).scaled(maximumSize, Qt::KeepAspectRatio);

    // Le plus petit niveau qui couvre cette taille ; aucun (tuile plus petite que la boîte) : la pleine résolution.
    int chosenLevel = 0;
    for (int level = levelCount - 1; level > 0; --level) {
        int width = 0;
        int height = 0;
        if (reader.getLevelDimensions(level, width, height, err) &&
            width >= fitted.width() && height >= fitted.height()) {
            chosenLevel = level;
            break;
        }
    }

    cv::Mat levelMat;
    std::string errorMessage;
    if (!reader.readLevel(chosenLevel, levelMat, errorMessage))
        return {};

    QImage image = matToQImage(levelMat);
    if (!image.isNull() && (image.width() > maximumSize.width() || image.height() > maximumSize.height())) {
        image = image.scaled(maximumSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    return image;
}

PyramidalViewport readPyramidalViewport(
    const QString &path,
    const QPointF &originInFullResolution,
    const QSize &viewportScreenSize,
    double zoomPercent)
{
    IONs::PyramidViewportRegion output;
    std::string errorMessage;
    const IONs::PyramidalTiffReaderClass reader(IONs::pathFromUtf8(path.toStdString()));
    if (path.isEmpty() ||
        !reader.readViewport(cv::Point2d(originInFullResolution.x(), originInFullResolution.y()),
                             cv::Size(viewportScreenSize.width(), viewportScreenSize.height()),
                             zoomPercent, output, errorMessage))
        return {};

    PyramidalViewport result;
    result.image = matToQImage(output.pixels);
    result.level = output.level;
    return result;
}

namespace {
// NOLINTNEXTLINE(readability-magic-numbers)
constexpr std::array<int, 26> ZOOM_STEPS{1, 2, 5, 10, 15, 20, 25, 33, 50, 67, 75, 100, 125,
                                         150, 175, 200, 250, 300, 400, 500, 600, 800, 1000, 1200, 1400, 1600};
}

int nextZoomIn(double currentZoom)
{
    const auto next = std::upper_bound(ZOOM_STEPS.begin(), ZOOM_STEPS.end(), currentZoom);
    return next == ZOOM_STEPS.end() ? ZOOM_STEPS.back() : *next;
}

int nextZoomOut(double currentZoom)
{
    const auto next = std::lower_bound(ZOOM_STEPS.begin(), ZOOM_STEPS.end(), currentZoom);
    return next == ZOOM_STEPS.begin() ? ZOOM_STEPS.front() : *std::prev(next);
}

}

QVector<int> captureOrderCells(int rows, int columns, int order)
{
    QVector<int> cells;
    cells.reserve(rows * columns);
    switch (order) {
    case 1:
        for (int column = 0; column < columns; ++column) {
            const bool bottomUp = (column % 2 == 0);
            for (int offset = 0; offset < rows; ++offset) {
                const int row = bottomUp ? rows - 1 - offset : offset;
                cells.append(row * columns + column);
            }
        }
        break;
    case 2:
        for (int offset = 0; offset < columns; ++offset) {
            const int column = columns - 1 - offset;
            const bool topDown = (offset % 2 == 0);
            for (int rowOffset = 0; rowOffset < rows; ++rowOffset) {
                const int row = topDown ? rowOffset : rows - 1 - rowOffset;
                cells.append(row * columns + column);
            }
        }
        break;
    case 3:
        for (int row = 0; row < rows; ++row) {
            for (int offset = 0; offset < columns; ++offset) {
                const int column = row % 2 == 0 ? offset : columns - 1 - offset;
                cells.append(row * columns + column);
            }
        }
        break;
    case 4:
        for (int row = 0; row < rows; ++row)
            for (int column = 0; column < columns; ++column)
                cells.append(row * columns + column);
        break;
    case 5:
        for (int column = 0; column < columns; ++column)
            for (int row = 0; row < rows; ++row)
                cells.append(row * columns + column);
        break;
    default:
        for (int row = 0; row < rows; ++row) {
            for (int column = 0; column < columns; ++column)
                cells.append(row * columns + column);
        }
        break;
    }
    return cells;
}

namespace {

// Au-delà, un TIFF n'est plus décodé en entier pour son aperçu : QImageReader et imread chargent toute l'image avant de
// la réduire (la mosaïque finale de 20931 x 21585 px en RVB 16 bits dépasse 3 Go une fois décodée).
constexpr long long LARGE_TIFF_PIXELS = 100'000'000;
// Côté (pixels pleine résolution) des blocs lus : ~25 Mo en RVB 16 bits, quelle que soit la taille de l'image.
constexpr int PREVIEW_BLOCK_SIDE = 2048;

// Aperçu d'un TIFF tuilé lu par blocs et réduit au fur et à mesure : la mémoire ne dépend pas de la taille de l'image.
// Image vide si le fichier n'est pas un TIFF lisible, ou n'est pas trop grand pour justifier cette lecture.
QImage readLargeTiffPreview(const QString &path, const QSize &maximumSize)
{
    const std::filesystem::path sourcePath = IONs::pathFromUtf8(path.toStdString());
    // La sonde ne lit que les tags et écarte ce que la lecture par blocs rendrait faux ou trop cher :
    //   - orientation autre que TOPLEFT : readRegion rend les lignes telles que stockées, sans appliquer le tag ;
    //   - modèle colorimétrique autre que MINISBLACK / RGB (palette, YCbCr, CMJN...) : les canaux ne seraient pas
    //     de l'intensité ou du RVB ;
    //   - bandes compressées trop hautes (ou tout-en-un) : chaque bloc redécoderait des bandes entières.
    // Dans ces cas, on laisse QImageReader (orientation, palette) puis imread décoder le fichier.
    if (!IONs::probeSource(sourcePath).servesRegionsCheaply)
        return {};
    const IONs::PyramidalTiffReaderClass reader(sourcePath);
    int width = 0;
    int height = 0;
    std::string error;
    if (!reader.getLevelDimensions(0, width, height, error) || width <= 0 || height <= 0)
        return {};
    if (static_cast<long long>(width) * height <= LARGE_TIFF_PIXELS)
        return {};

    const double scale = std::min(1.0, std::min(static_cast<double>(maximumSize.width()) / width,
                                                static_cast<double>(maximumSize.height()) / height));
    const cv::Size previewSize(std::max(1, cvRound(width * scale)), std::max(1, cvRound(height * scale)));
    try {
        cv::Mat preview;
        for (int top = 0; top < height; top += PREVIEW_BLOCK_SIDE) {
            const int bottom = std::min(height, top + PREVIEW_BLOCK_SIDE);
            const int previewTop = std::min(previewSize.height, cvRound(top * scale));
            const int previewBottom = std::min(previewSize.height, cvRound(bottom * scale));
            if (previewBottom <= previewTop)
                continue;
            for (int left = 0; left < width; left += PREVIEW_BLOCK_SIDE) {
                const int right = std::min(width, left + PREVIEW_BLOCK_SIDE);
                const int previewLeft = std::min(previewSize.width, cvRound(left * scale));
                const int previewRight = std::min(previewSize.width, cvRound(right * scale));
                if (previewRight <= previewLeft)
                    continue;
                cv::Mat block;
                if (!reader.readRegion(0, cv::Rect(left, top, right - left, bottom - top), block, error))
                    return {};
                if (block.channels() != 1 && block.channels() != 3)
                    return {};
                cv::Mat reduced;
                cv::resize(block, reduced, cv::Size(previewRight - previewLeft, previewBottom - previewTop), 0, 0,
                           cv::INTER_AREA);
                if (reduced.depth() == CV_16U)
                    reduced.convertTo(reduced, CV_8U, 1.0 / 256.0);
                if (reduced.depth() != CV_8U)
                    return {};
                if (preview.empty())
                    preview = cv::Mat(previewSize, CV_8UC(reduced.channels()), cv::Scalar::all(0));
                if (reduced.channels() != preview.channels())
                    return {};
                reduced.copyTo(preview(cv::Rect(previewLeft, previewTop, reduced.cols, reduced.rows)));
            }
        }
        if (preview.empty())
            return {};
        // Les TIFF écrits par l'application sont en RVB : pas de permutation des canaux.
        const QImage::Format format = preview.channels() == 1 ? QImage::Format_Grayscale8 : QImage::Format_RGB888;
        return QImage(preview.data, preview.cols, preview.rows, static_cast<int>(preview.step), format).copy();
    } catch (const std::exception &) {
        return {};   // mémoire insuffisante ou lecture impossible : l'appelant garde ses autres lectures
    }
}

}

QImage readPreviewImage(const QString &path, const QSize &maximumSize)
{
    const QString pyramidPath = FrontendUtils::findPyramidPathForSource(path);
    if (!pyramidPath.isEmpty()) {
        const QImage pyramidPreview = FrontendUtils::readPyramidalPreview(path, pyramidPath, maximumSize);
        if (!pyramidPreview.isNull())
            return pyramidPreview;
    }

    // Sans pyramide, une très grande image ne se décode pas en entier : lecture par blocs.
    const QImage largePreview = readLargeTiffPreview(path, maximumSize);
    if (!largePreview.isNull())
        return largePreview;

    QImageReader reader(path);
    reader.setAutoTransform(true);
    reader.setAllocationLimit(0);
    const QSize sourceSize = reader.size();
    if (sourceSize.isValid()) {
        const double scale = qMin(static_cast<double>(maximumSize.width()) / sourceSize.width(),
                                  static_cast<double>(maximumSize.height()) / sourceSize.height());
        if (scale > 0.0 && scale < 1.0)
            reader.setScaledSize(QSize(qMax(1, qRound(sourceSize.width() * scale)),
                                       qMax(1, qRound(sourceSize.height() * scale))));
    }
    QImage image = reader.read();
    if (image.isNull()) {
        const cv::Mat mat = IONs::readImage(IONs::pathFromUtf8(path.toStdString()), 1 /* IMREAD_COLOR */);
        if (!mat.empty()) {
            cv::Mat rgb;
            cv::cvtColor(mat, rgb, cv::COLOR_BGR2RGB);
            image = FrontendUtils::matToQImage(rgb);
        }
    }
    if (!image.isNull() && (image.width() > maximumSize.width() || image.height() > maximumSize.height()))
        image = image.scaled(maximumSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    return image;
}
