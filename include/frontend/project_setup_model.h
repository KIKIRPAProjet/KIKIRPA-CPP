#pragma once

#include <nlohmann/json_fwd.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace FrontendNs {

using Json = nlohmann::json;

inline constexpr int MAX_GRID_DIMENSION = 20;
inline constexpr int MAX_PYRAMID_LEVEL = 5;
inline constexpr double DEFAULT_OVERLAP = 0.2;
inline constexpr double DEFAULT_LIGHTGLUE_MIN_CONFIDENCE = 0.6;

struct ProjectTile {
  std::filesystem::path path;
  int row = 0;
  int column = 0;
};

// Points appariés à la main pour une paire (onglet Paire, « Correction manuelle »), en pixels pleine résolution, chacun
// dans le repère de sa tuile : pointsInA[i] correspond à pointsInB[i]. Paramètre "corrections" du step manual-matches.
struct ManualCorrection {
  int tileIdA = 0;
  int tileIdB = 0;
  std::vector<std::array<double, 2>> pointsInA;
  std::vector<std::array<double, 2>> pointsInB;

  bool operator==(const ManualCorrection &other) const {
    return tileIdA == other.tileIdA && tileIdB == other.tileIdB && pointsInA == other.pointsInA &&
           pointsInB == other.pointsInB;
  }
};

// Méthode choisie pour chaque étape du pipeline (onglet Chaîne). Les noms sont ceux du registre des steps.
struct PipelineChoices {
  bool estimateOverlap = true;                     // ajoute overlap-estimation avant l'appariement
  std::string matchingStep = "phase-correlation";  // "phase-correlation", "sift" ou "lightglue"
  std::string intensityMethod = "gain-and-field";  // paramètre method de intensity-correction ("gain" ou "gain-and-field")
  std::string seamStep = "graphcut";               // "graphcut" ou "dynamic-programming-dijkstra" (territoires pour la fusion)
  // "final-verification" : contrôle qualité de la mosaïque après l'export ; vide (défaut) : pas de vérification.
  std::string verificationStep;
  // Non vide : manual-matches est ajouté avant absolute-pos et remplace les points de ces paires.
  std::vector<ManualCorrection> manualCorrections;
  // Seuil de confiance LightGlue dans [0, 1] (paramètre minConfidence du step lightglue).
  double lightGlueMinConfidence = DEFAULT_LIGHTGLUE_MIN_CONFIDENCE;

  bool operator==(const PipelineChoices &other) const {
    return estimateOverlap == other.estimateOverlap && matchingStep == other.matchingStep &&
           intensityMethod == other.intensityMethod && seamStep == other.seamStep &&
           verificationStep == other.verificationStep && manualCorrections == other.manualCorrections &&
           lightGlueMinConfidence == other.lightGlueMinConfidence;
  }
};

// Modèle de LightGlue, relatif au dossier de l'exécutable : CMake le télécharge dans le dossier de build, à côté de
// stitching (seulement si les tests sont activés).
inline constexpr const char *LIGHTGLUE_MODEL_PATH = "models/raco_aliked_lightglue_pipeline_k1024.onnx";

// Le Vote 2D filtre des points appariés : ajouté d'office après SIFT et LightGlue, jamais après la corrélation de phase,
// qui donne peu de points par paire.
inline bool usesVote2D(const PipelineChoices &choices) {
  return choices.matchingStep != "phase-correlation";
}

// Noms des steps du script, dans l'ordre, pour ces choix.
std::vector<std::string> pipelineStepNames(const PipelineChoices &choices);

// Choix lus dans un projet : une valeur inconnue (fichier modifié à la main, version plus récente) reprend sa valeur par
// défaut, pour que le menu affiché et le script envoyé restent d'accord.
PipelineChoices validatedChoices(const PipelineChoices &choices);

// Options de l'onglet Chaîne. Chacune règle un seul step : celui qu'elle ajoute, remplace ou paramètre.
// Matching règle aussi lightGlueMinConfidence (paramètre du step lightglue).
enum class PipelineOption : std::uint8_t { Overlap, Matching, Intensity, Seam, Verification };

inline constexpr std::array<PipelineOption, 5> ALL_PIPELINE_OPTIONS{
    PipelineOption::Overlap, PipelineOption::Matching, PipelineOption::Intensity, PipelineOption::Seam,
    PipelineOption::Verification};

// Index (à partir de 0) dans pipelineStepNames(choices) du step réglé par l'option ; pour une option qui n'ajoute pas
// son step avec ces choix (recouvrement « réglage de la grille », pas de vérification), la place où elle l'ajouterait.
std::size_t pipelineOptionStepIndex(const PipelineChoices &choices, PipelineOption option);

// Une relance à partir de firstStep (1-indexé) peut changer les options des steps recalculés, step de départ compris.
// Celles des steps précédents restent figées : ces steps sont réutilisés depuis leur checkpoint, et le backend refuse
// un checkpoint dont les paramètres ont changé.
bool isPipelineOptionEditable(const PipelineChoices &choices, PipelineOption option, int firstStep);

// Choix d'une relance à partir de firstStep : ceux de requested pour les options modifiables, ceux de current pour les
// autres et pour les corrections manuelles. Les steps qui précèdent firstStep sont ainsi ceux de current.
PipelineChoices restartChoices(const PipelineChoices &current, const PipelineChoices &requested, int firstStep);

struct ProjectSetup {
  std::string projectName;
  std::filesystem::path inputDirectory;
  // Dossier de cache du projet, <travail>/.cache/<clé> (core/io/work_directory.h) : pyramides, mosaïque
  // intermédiaire, mosaic.tif produit par le step export, checkpoints et script. Jamais le dossier des photos.
  std::filesystem::path cacheDirectory;
  int gridRows = 3;
  int gridColumns = 2;
  // Sert seulement à proposer une case à chaque tuile à l'import (importTiles) si
  // les noms la contiennent ; la case retenue est celle de la grille.
  std::string filenameFormat = R"(img_C(\d+)_R(\d+)\.tif)";
  double overlap = DEFAULT_OVERLAP;          // recouvrement nominal des paires horizontales (voisine de droite)
  double verticalOverlap = DEFAULT_OVERLAP;  // recouvrement nominal des paires verticales (voisine du dessous)
  // Marge d'incertitude du rail (px de pleine résolution) : écart permis entre la translation mesurée et le
  // recouvrement nominal à la première passe. 0 = automatique (règle de chaque step).
  double railMargin = 0.0;
  int pyramidLevel = 0;
  std::vector<ProjectTile> tiles;
  PipelineChoices pipelineChoices;
  // Drapeau temporaire d'un run : autorise overlap-estimation à poursuivre si des paires manquent (non persisté).
  bool allowMissingOverlaps = false;
  // Chemin du modèle écrit dans le script (paramètre modelPath de lightglue). L'interface y met un chemin absolu, tiré
  // du dossier de l'exécutable, pour que le script ne dépende pas du dossier courant.
  std::filesystem::path lightGlueModelPath = LIGHTGLUE_MODEL_PATH;
};

// Modèle indépendant de l'affichage pour que le parcours puisse être validé
// sans ouvrir Qt.
class ProjectSetupModelClass {

public:
  const ProjectSetup &getSetup() const { return setup; }
  void setSetup(ProjectSetup newSetup);

  // Liste les TIFF du dossier et les place ligne par ligne dans les cases
  // disponibles.
  void importTiles();
  void resizeGrid(int rows, int columns);
  void swapTiles(std::size_t firstIndex, std::size_t secondIndex);

  // Retourne toutes les anomalies afin que l'interface puisse les présenter en
  // une fois.
  std::vector<std::string> validate() const;

  // Produit le script commun, puis le fait relire par le vrai PipelineBuilder
  // du backend.
  Json createBackendScript() const;
  std::filesystem::path writeBackendScript() const;
  std::filesystem::path writeBackendScript(const Json &script) const;

private:
  ProjectSetup setup;
};

} // namespace FrontendNs
