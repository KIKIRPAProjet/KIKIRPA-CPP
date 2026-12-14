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
#include <opencv2/core/utility.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <limits>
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
    if (technicalName == "final-verification") return QObject::tr("Vérification finale");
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
    if (mat.depth() != CV_8U && mat.depth() != CV_16U)
        return {};

    const int width = mat.cols;
    const int height = mat.rows;
    const int channels = mat.channels();
    const bool is16Bit = (mat.depth() == CV_16U);

    if (channels == 1) {
        QImage image(width, height, QImage::Format_Grayscale8);
        if (image.isNull())
            return {};
        uchar *dstBits = image.bits();
        const qsizetype stride = image.bytesPerLine();
        if (!is16Bit) {
            for (int y = 0; y < height; ++y)
                std::memcpy(dstBits + static_cast<qsizetype>(y) * stride, mat.ptr<uchar>(y),
                            static_cast<std::size_t>(width));
        } else {
            cv::parallel_for_(cv::Range(0, height), [&](const cv::Range &range) {
                for (int y = range.start; y < range.end; ++y) {
                    const auto *src = mat.ptr<std::uint16_t>(y);
                    auto *dst = dstBits + static_cast<qsizetype>(y) * stride;
                    for (int x = 0; x < width; ++x)
                        dst[x] = static_cast<uchar>(src[x] >> 8);
                }
            });
        }
        return image;
    }

    // Format_RGB32 (3 canaux) et Format_ARGB32 (4 canaux) sont les formats natifs du moteur raster Qt :
    // aucun surcoût de conversion RGB888 -> RGB32 à chaque paintEvent, aucune perte d'arrondi de prémultiplication,
    // et l'ordre RGB(A) déclaré par le TIFF pyramidal est converti directement via qRgb / qRgba sans tampon mat8.
    if (channels == 3) {
        QImage image(width, height, QImage::Format_RGB32);
        if (image.isNull())
            return {};
        uchar *dstBits = image.bits();
        const qsizetype stride = image.bytesPerLine();
        if (!is16Bit) {
            cv::parallel_for_(cv::Range(0, height), [&](const cv::Range &range) {
                for (int y = range.start; y < range.end; ++y) {
                    const auto *src = mat.ptr<uchar>(y);
                    auto *dst = reinterpret_cast<QRgb *>(dstBits + static_cast<qsizetype>(y) * stride);
                    for (int x = 0; x < width; ++x) {
                        const int base = x * 3;
                        dst[x] = qRgb(src[base], src[base + 1], src[base + 2]);
                    }
                }
            });
        } else {
            cv::parallel_for_(cv::Range(0, height), [&](const cv::Range &range) {
                for (int y = range.start; y < range.end; ++y) {
                    const auto *src = mat.ptr<std::uint16_t>(y);
                    auto *dst = reinterpret_cast<QRgb *>(dstBits + static_cast<qsizetype>(y) * stride);
                    for (int x = 0; x < width; ++x) {
                        const int base = x * 3;
                        dst[x] = qRgb(src[base] >> 8, src[base + 1] >> 8, src[base + 2] >> 8);
                    }
                }
            });
        }
        return image;
    }

    if (channels == 4) {
        QImage image(width, height, QImage::Format_ARGB32);
        if (image.isNull())
            return {};
        uchar *dstBits = image.bits();
        const qsizetype stride = image.bytesPerLine();
        if (!is16Bit) {
            cv::parallel_for_(cv::Range(0, height), [&](const cv::Range &range) {
                for (int y = range.start; y < range.end; ++y) {
                    const auto *src = mat.ptr<uchar>(y);
                    auto *dst = reinterpret_cast<QRgb *>(dstBits + static_cast<qsizetype>(y) * stride);
                    for (int x = 0; x < width; ++x) {
                        const int base = x * 4;
                        dst[x] = qRgba(src[base], src[base + 1], src[base + 2], src[base + 3]);
                    }
                }
            });
        } else {
            cv::parallel_for_(cv::Range(0, height), [&](const cv::Range &range) {
                for (int y = range.start; y < range.end; ++y) {
                    const auto *src = mat.ptr<std::uint16_t>(y);
                    auto *dst = reinterpret_cast<QRgb *>(dstBits + static_cast<qsizetype>(y) * stride);
                    for (int x = 0; x < width; ++x) {
                        const int base = x * 4;
                        dst[x] = qRgba(src[base] >> 8, src[base + 1] >> 8, src[base + 2] >> 8, src[base + 3] >> 8);
                    }
                }
            });
        }
        return image;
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
    // Un lien ou une jonction à la place de pyramids/ n'est pas suivi : removeAllPyramids viderait le dossier visé,
    // hors du cache. Le lien lui-même part plus bas avec le reste (remove_all ne suit pas les liens).
    std::error_code statusError;
    const bool pyramidsIsDirectory =
        std::filesystem::symlink_status(pyramids, statusError).type() == std::filesystem::file_type::directory;
    std::size_t removed = pyramidsIsDirectory ? IONs::removeAllPyramids(pyramids, &anyFailure) : 0;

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
    double zoomPercent,
    const QString &sourcePath)
{
    if (path.isEmpty() || viewportScreenSize.width() <= 0 || viewportScreenSize.height() <= 0 || zoomPercent <= 0.0)
        return {};

    // Quand la source est distincte de la pyramide, passer par TilePixelReaderClass afin d'accéder aussi au niveau 0
    // dans la source lorsque le cache pyramidal ne stocke que les niveaux réduits.
    if (!sourcePath.isEmpty() && sourcePath != path) {
        const IONs::TilePixelReaderClass reader(IONs::pathFromUtf8(sourcePath.toStdString()),
                                                IONs::pathFromUtf8(path.toStdString()));
        const int levelCount = reader.getLevelCount();
        if (levelCount > 0) {
            std::vector<cv::Size> dimensions;
            dimensions.reserve(static_cast<std::size_t>(levelCount));
            std::string errorMessage;
            bool ok = true;
            for (int level = 0; level < levelCount; ++level) {
                int w = 0;
                int h = 0;
                if (!reader.getLevelDimensions(level, w, h, errorMessage) || w <= 0 || h <= 0) {
                    ok = false;
                    break;
                }
                dimensions.emplace_back(w, h);
            }
            if (ok && !dimensions.empty()) {
                const cv::Size fullSize = dimensions.front();
                const double scale = zoomPercent / 100.0;
                const double requestedRight = originInFullResolution.x() + viewportScreenSize.width() / scale;
                const double requestedBottom = originInFullResolution.y() + viewportScreenSize.height() / scale;
                if (std::isfinite(requestedRight) && std::isfinite(requestedBottom)) {
                    const double left = std::max(0.0, originInFullResolution.x());
                    const double top = std::max(0.0, originInFullResolution.y());
                    const double right = std::min(static_cast<double>(fullSize.width), requestedRight);
                    const double bottom = std::min(static_cast<double>(fullSize.height), requestedBottom);
                    if (right > left && bottom > top) {
                        int selectedLevel = 0;
                        double bestDistance = std::numeric_limits<double>::infinity();
                        for (int level = 0; level < static_cast<int>(dimensions.size()); ++level) {
                            const cv::Size levelSize = dimensions[static_cast<std::size_t>(level)];
                            const double distX = std::abs(std::log(scale * fullSize.width / levelSize.width));
                            const double distY = std::abs(std::log(scale * fullSize.height / levelSize.height));
                            const double distance = std::max(distX, distY);
                            if (distance < bestDistance) {
                                selectedLevel = level;
                                bestDistance = distance;
                            }
                        }
                        const cv::Size levelSize = dimensions[static_cast<std::size_t>(selectedLevel)];
                        const double levelScaleX = static_cast<double>(levelSize.width) / fullSize.width;
                        const double levelScaleY = static_cast<double>(levelSize.height) / fullSize.height;
                        const int regionLeft = static_cast<int>(std::floor(left * levelScaleX));
                        const int regionTop = static_cast<int>(std::floor(top * levelScaleY));
                        const int regionRight = std::min(levelSize.width, static_cast<int>(std::ceil(right * levelScaleX)));
                        const int regionBottom = std::min(levelSize.height, static_cast<int>(std::ceil(bottom * levelScaleY)));
                        if (regionRight > regionLeft && regionBottom > regionTop) {
                            const cv::Rect region(regionLeft, regionTop, regionRight - regionLeft, regionBottom - regionTop);
                            cv::Mat pixels;
                            if (reader.readRegion(selectedLevel, region, pixels, errorMessage)) {
                                PyramidalViewport result;
                                result.image = matToQImage(pixels);
                                result.level = selectedLevel;
                                result.fullResolutionRegion = QRectF(
                                    regionLeft / levelScaleX, regionTop / levelScaleY,
                                    region.width / levelScaleX, region.height / levelScaleY);
                                return result;
                            }
                        }
                    }
                }
            }
        }
    }

    IONs::PyramidViewportRegion output;
    std::string errorMessage;
    const IONs::PyramidalTiffReaderClass reader(IONs::pathFromUtf8(path.toStdString()));
    if (!reader.readViewport(cv::Point2d(originInFullResolution.x(), originInFullResolution.y()),
                             cv::Size(viewportScreenSize.width(), viewportScreenSize.height()),
                             zoomPercent, output, errorMessage))
        return {};

    PyramidalViewport result;
    result.image = matToQImage(output.pixels);
    result.level = output.level;
    result.fullResolutionRegion = QRectF(output.fullResolutionRegion.x, output.fullResolutionRegion.y,
                                         output.fullResolutionRegion.width, output.fullResolutionRegion.height);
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

QImage readPreviewImage(const QString &path, const QSize &maximumSize)
{
    const QString pyramidPath = FrontendUtils::findPyramidPathForSource(path);
    if (!pyramidPath.isEmpty()) {
        const QImage pyramidPreview = FrontendUtils::readPyramidalPreview(path, pyramidPath, maximumSize);
        if (!pyramidPreview.isNull())
            return pyramidPreview;
    }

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
