#pragma once

#include "project_setup_model.h"

#include "core/data/algorithm_types.h"

#include <QImage>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QVector>

#include <cstddef>
#include <cstdint>

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

class QAbstractSpinBox;
class QFormLayout;
class QLabel;
class QPushButton;
class QWidget;

namespace cv {
    class Mat;
}

namespace FrontendUtils {

extern const QStringList MODE_NAMES;

// Index des modes de l'espace de travail dans MODE_NAMES.
constexpr int kModeGrid = 1;     // Tuiles
constexpr int kModePair = 2;     // Alignement
constexpr int kModeSeam = 3;     // Ligne de couture
constexpr int kModeExport = 4;   // Image finale

struct PipelineStepInfo {
    std::string technicalName;
    QString displayName;
};

// Libellé lisible d'un step à partir de son nom technique dans le script ; renvoie le nom technique s'il est inconnu.
QString stepDisplayName(const std::string &technicalName);

// Étapes du script pour ces méthodes, dans l'ordre (liste de l'onglet Chaîne, relance, étape de départ).
std::vector<PipelineStepInfo> pipelineSteps(const FrontendNs::PipelineChoices &choices);

// Chemin absolu du modèle LightGlue : <dossier de l'exécutable>/LIGHTGLUE_MODEL_PATH. Le fichier peut ne pas exister
// (modèle non téléchargé, application lancée hors du dossier de build).
std::filesystem::path lightGlueModelPath();

// Détection et lecture d'un TIFF pyramidal pour l'affichage fluide
QImage matToQImage(const cv::Mat &mat);
// Pyramide de `sourcePath` dans le cache du projet ouvert (projectCacheDirectory) ; vide si elle n'existe pas ou
// est périmée.
QString findPyramidPathForSource(const QString &sourcePath);

// Dossier de cache du projet ouvert, <travail>/.cache/<clé> (core/io/work_directory.h) : l'aperçu y cherche les
// pyramides et la grille y prépare celles qui manquent. Un seul projet est ouvert à la fois ; la valeur est lue
// par les fils de calcul (aperçus du pipeline) et protégée par un verrou. Vide : le cache par défaut
// (IONs::defaultCacheDirectory), jamais le dossier des photos.
void setProjectCacheDirectory(const std::filesystem::path &cacheDirectory);
std::filesystem::path projectCacheDirectory();

// Place occupée par un dossier de cache, sous-dossiers compris. Les fichiers illisibles sont ignorés ; un parcours
// interrompu est signalé par errorCode. Un dossier absent pèse 0, sans erreur.
std::uintmax_t cacheDirectorySize(const std::filesystem::path &cacheDirectory, std::error_code &errorCode);
// Vide le cache d'un projet : pyramides, mosaïque intermédiaire, mosaic.tif du calcul, checkpoints et script. La
// reprise du calcul est donc perdue. Rend le nombre d'éléments supprimés ; `failed`, s'il est fourni, est mis à vrai
// si quelque chose n'a pas pu l'être. À n'appeler que quand aucun calcul ni aucune préparation ne tourne.
std::size_t clearProjectCache(const std::filesystem::path &cacheDirectory, bool *failed = nullptr);
// `sourcePath` peut être vide : le niveau 0 est alors cherché dans le cache, comme avant que l'image de l'œuvre
// puisse le porter (core/io/tile_pixel_reader.h).
QImage readPyramidalPreview(const QString &sourcePath, const QString &pyramidPath, const QSize &maximumSize);

//définition des 4 états possibles d'une paire de tuiles 
enum class PairStatus : std::uint8_t {
    Reliable,
    Dubious,
    Failed,
    Validated
};

//regroupe tout les données d'une paire qui seront affichées sur l'interface 
struct PairAlignmentInfo {
    int pairIndex = 0;
    int tileIndexA = 0;
    int tileIndexB = 1;
    QString tileA;
    QString tileB;
    QString direction;
    PairStatus status = PairStatus::Reliable;
    QString statusReason;
    double meanConfidence = 0.0;
    std::optional<double> nccScore;   // vide : non mesuré (SIFT, LightGlue, step repris d'un checkpoint)
    double dx = 0.0;
    double dy = 0.0;
    int inlierCount = 0;
    int totalMatches = 0;
    int shownInliers = 0;
    int shownOutliers = 0;
    std::optional<double> optimizationErrorPx;   // écart après positionnement ; vide : non calculé
    QString intervention;

    // Données calculées par le backend (vide tant qu'aucun calcul n'a été fait) : images, tailles pleine résolution et
    // points appariés, chacun dans le repère de sa tuile.
    QString imagePathA;
    QString imagePathB;
    QSize tileSizeA;
    QSize tileSizeB;
    QVector<QPointF> pointsInA;
    QVector<QPointF> pointsInB;
    QVector<bool> isInlier;
    // Zone commune estimée par le step overlap-estimation (pixels pleine résolution, repères de A et de B) ; vide si ce
    // step n'a pas été lancé ou n'a pas pu mesurer la paire.
    QRect overlapInA;
    QRect overlapInB;

    QString pairLabel() const { return tileA + QStringLiteral(" → ") + tileB; }
    bool isDubious() const { return status == PairStatus::Dubious; }
};

QPushButton *makeButton(const QString &text, QWidget *parent, bool primary = false);
QLabel *mutedLabel(const QString &text, QWidget *parent);
// Formulaire aligné à gauche avec champs extensibles, pour uniformiser les onglets du panneau latéral.
QFormLayout *makePanelFormLayout(QWidget *parent = nullptr);
// Masque automatiquement les poignées des QScrollBar enfants quand le curseur quitte `container`.
void installAutoHideScrollBars(QWidget *container);
// Ajoute une marge interne horizontale au QLineEdit d'un QSpinBox / QDoubleSpinBox : QStyleSheetStyle ignore
// `padding-left` sur SC_SpinBoxEditField dès que ::up-button / ::down-button sont stylés.
void applySpinBoxTextMargins(QAbstractSpinBox *spinBox);
// Largeur d'un panneau ramenée entre un plancher lisible et un plafond. Le plancher l'emporte : sur une très
// grande police, mieux vaut un panneau trop large qu'un panneau illisible.
int boundedPanelWidth(int contentWidth, int minimumWidth, int maximumWidth);
// Raccourcit le milieu d'un texte trop long en gardant son début et sa fin. Un nom de fichier n'a pas d'espaces :
// un QLabel en retour à la ligne lui réserve toute sa largeur, ce qui élargit le panneau qui le contient.
// Rendu tel quel si maximumCharacters ne laisse pas la place aux points de suspension.
QString elideMiddle(const QString &text, int maximumCharacters);
// Logo du projet dans un carré de sideInPixels pixels logiques, net sur écran haute densité.
// resourcePath : ":/logo/logo.png" (avec fond, en-têtes) ou ":/logo/logo_home.png" (gris sans fond, accueil).
// Sans la ressource (cible qui n'embarque pas resources.qrc, comme les tests), le label est vide et caché.
QLabel *logoLabel(int sideInPixels, QWidget *parent, const QString &resourcePath = QStringLiteral(":/logo/logo.png"));

PairAlignmentInfo pairInfoFromBackend(int pairIndex,
                                      const QString &tileAName,
                                      const QString &tileBName,
                                      const DataNs::PairMatches &pairMatches,
                                      const DataNs::Alignment *alignment = nullptr,
                                      std::optional<double> nccScore = std::nullopt,
                                      std::optional<double> optimizationErrorPx = std::nullopt);

// Valeur mesurée avec `decimals` décimales (virgule) suivie de `suffix`, ou « non disponible ».
QString formatMeasure(const std::optional<double> &value, int decimals, const QString &suffix = QString());
// Zoom affiché avec au plus une décimale (virgule), sans le signe %.
QString formatZoomPercent(double zoomPercent);

struct PyramidalViewport {
    QImage image;               // nulle si la lecture a échoué
    int level = 0;              // niveau de pyramide lu
    QRectF fullResolutionRegion;   // rectangle réellement couvert en pixels pleine résolution
};

// Zone visible de la pyramide `path` (IONs::PyramidalTiffReaderClass::readViewport ou TilePixelReaderClass quand
// `sourcePath` distinct est fourni pour servir le niveau 0 absent d'un cache réduit).
PyramidalViewport readPyramidalViewport(
    const QString &path,
    const QPointF &originInFullResolution,
    const QSize &viewportScreenSize,
    double zoomPercent,
    const QString &sourcePath = QString()
);

// Palier de zoom suivant, strictement au-dessus ou au-dessous de `currentZoom` (boutons + et −).
int nextZoomIn(double currentZoom);
int nextZoomOut(double currentZoom);

}

QVector<int> captureOrderCells(int rows, int columns, int order);
QImage readPreviewImage(const QString &path, const QSize &maximumSize);
