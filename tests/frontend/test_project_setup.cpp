#include "project_setup_model.h"

#include "core/pipeline/pipeline_builder.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

const FrontendNs::Json &parameterValue(const FrontendNs::Json &step,
                                       const std::string &name) {
  for (const FrontendNs::Json &parameter : step.at("parameters")) {
    if (parameter.at("name") == name)
      return parameter.at("value");
  }
  throw std::out_of_range("missing parameter " + name);
}

class ProjectSetupTestClass : public ::testing::Test {

protected:
  void SetUp() override {
    // Un dossier par test : ctest lance chaque test dans son propre processus,
    // parfois en parallèle. random_seed() ne suffit pas : sans --gtest_random_seed
    // il dérive de l'heure en millisecondes, commune aux processus lancés ensemble.
    root = fs::temp_directory_path() /
           ("kikirpa_frontend_" +
            std::string(::testing::UnitTest::GetInstance()
                            ->current_test_info()
                            ->name()));
    fs::remove_all(root);
    fs::create_directories(root / "input");
    fs::create_directories(root / "cache");
    for (int row = 0; row < 3; ++row) {
      for (int column = 0; column < 2; ++column) {
        std::ofstream(root / "input" /
                      ("img_C" + std::to_string(column) + "_R" +
                       std::to_string(row) + ".tif"))
            << "test";
      }
    }
    FrontendNs::ProjectSetup setup;
    setup.projectName = "Parcours Nathan";
    setup.inputDirectory = root / "input";
    setup.cacheDirectory = root / "cache";
    model.setSetup(setup);
    model.importTiles();
  }

  void TearDown() override { fs::remove_all(root); }

  fs::path root;
  FrontendNs::ProjectSetupModelClass model;
};

TEST_F(ProjectSetupTestClass, CreatesBackendAcceptedJsonForThreeByTwoGrid) {
  const FrontendNs::Json script = model.createBackendScript();
  const FrontendNs::Json &importStep = script.at("pipeline").at("steps").at(0);
  const FrontendNs::Json &overlapStep = script.at("pipeline").at("steps").at(1);
  const FrontendNs::Json &phaseStep = script.at("pipeline").at("steps").at(2);
  EXPECT_NO_THROW(static_cast<void>(PipelineNs::buildPipeline(script)));
  EXPECT_EQ(script.at("project").at("grid").at("rows"), 3);
  EXPECT_EQ(script.at("project").at("grid").at("columns"), 2);
  EXPECT_EQ(importStep.at("name"), "import");
  EXPECT_EQ(parameterValue(importStep, "path"),
            fs::absolute(root / "input").string());
  // La liste des tuiles du step import : fichier et case de chaque tuile ; l'id est calculé par import.
  const FrontendNs::Json &tiles = parameterValue(importStep, "tiles");
  ASSERT_EQ(tiles.size(), 6);
  EXPECT_FALSE(tiles.at(0).contains("id"));
  EXPECT_EQ(tiles.at(0).at("row"), 0);
  EXPECT_EQ(tiles.at(0).at("column"), 0);
  EXPECT_EQ(tiles.at(0).at("file"),
            fs::absolute(root / "input" / "img_C0_R0.tif").string());
  EXPECT_EQ(tiles.at(5).at("row"), 2);
  EXPECT_EQ(tiles.at(5).at("column"), 1);
  EXPECT_EQ(overlapStep.at("name"), "overlap-estimation");
  EXPECT_DOUBLE_EQ(parameterValue(overlapStep, "overlap"), 0.2);
  EXPECT_FALSE(parameterValue(overlapStep, "allowMissingOverlaps").get<bool>());
  EXPECT_EQ(phaseStep.at("name"), "phase-correlation");
  EXPECT_DOUBLE_EQ(parameterValue(phaseStep, "overlap"), 0.2);
  EXPECT_EQ(parameterValue(phaseStep, "level"), 0);
  EXPECT_EQ(script.at("run").at("checkpointDirectory"),
            (fs::absolute(root / "cache") / "checkpoints").string());

  FrontendNs::ProjectSetup tolerantSetup = model.getSetup();
  tolerantSetup.allowMissingOverlaps = true;
  model.setSetup(tolerantSetup);
  const FrontendNs::Json tolerantScript = model.createBackendScript();
  EXPECT_NO_THROW(static_cast<void>(PipelineNs::buildPipeline(tolerantScript)));
  EXPECT_TRUE(parameterValue(tolerantScript.at("pipeline").at("steps").at(1), "allowMissingOverlaps").get<bool>());
}

// Issue #204 : tout ce que le calcul écrit va dans le cache du projet, jamais dans le dossier des photos. Même le
// mosaic.tif du step export : c'est la fenêtre d'export qui le copie ensuite où l'utilisateur le veut.
TEST_F(ProjectSetupTestClass, SendsEveryWritingStepToTheProjectCache) {
  const FrontendNs::Json script = model.createBackendScript();
  const std::string cacheDirectory = fs::absolute(root / "cache").lexically_normal().string();
  int checkedSteps = 0;
  for (const FrontendNs::Json &step : script.at("pipeline").at("steps")) {
    const std::string name = step.at("name");
    if (name == "import" || name == "fusion") {
      EXPECT_EQ(parameterValue(step, "cacheDirectory"), cacheDirectory) << name;
      ++checkedSteps;
    } else if (name == "export") {
      EXPECT_EQ(parameterValue(step, "outputDirectory"), cacheDirectory);
      ++checkedSteps;
    }
  }
  EXPECT_EQ(checkedSteps, 3);
  EXPECT_EQ(model.writeBackendScript().parent_path(), fs::absolute(root / "cache").lexically_normal());
}

TEST_F(ProjectSetupTestClass, WritesJsonAtomically) {
  const fs::path scriptPath = model.writeBackendScript();
  EXPECT_TRUE(fs::is_regular_file(scriptPath));
  EXPECT_FALSE(fs::exists(scriptPath.string() + ".tmp"));
  EXPECT_NO_THROW(
      static_cast<void>(PipelineNs::buildPipelineFromFile(scriptPath)));
}

TEST_F(ProjectSetupTestClass, ReportsDuplicateTile) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.tiles[1].path = setup.tiles[0].path;
  model.setSetup(setup);
  const auto errors = model.validate();
  EXPECT_TRUE(
      std::any_of(errors.begin(), errors.end(), [](const std::string &error) {
        return error.find("dupliquée") != std::string::npos;
      }));
}

TEST_F(ProjectSetupTestClass, ReportsMissingFile) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  fs::remove(setup.tiles.back().path);
  model.setSetup(setup);
  const auto errors = model.validate();
  EXPECT_TRUE(
      std::any_of(errors.begin(), errors.end(), [](const std::string &error) {
        return error.find("Fichier absent") != std::string::npos;
      }));
}

TEST_F(ProjectSetupTestClass, ReportsIncompleteGrid) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.tiles.pop_back();
  model.setSetup(setup);
  const auto errors = model.validate();
  EXPECT_TRUE(
      std::any_of(errors.begin(), errors.end(), [](const std::string &error) {
        return error.find("exactement") != std::string::npos;
      }));
}

// La case retenue est celle de la grille, même si elle diffère des coordonnées écrites dans le nom.
TEST_F(ProjectSetupTestClass, AcceptsTilesMovedInTheGrid) {
  model.swapTiles(0, 1);
  EXPECT_TRUE(model.validate().empty());
}

TEST_F(ProjectSetupTestClass, AcceptsPositionsChosenInExistingGrid) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  std::swap(setup.tiles.front().path, setup.tiles.back().path);
  model.setSetup(setup);

  const FrontendNs::Json script = model.createBackendScript();
  EXPECT_NO_THROW(static_cast<void>(PipelineNs::buildPipeline(script)));
  const FrontendNs::Json &importStep = script.at("pipeline").at("steps").at(0);
  const auto &tiles = parameterValue(importStep, "tiles");
  EXPECT_EQ(tiles.at(0).at("row"), 0);
  EXPECT_EQ(tiles.at(0).at("column"), 0);
  EXPECT_EQ(tiles.at(0).at("file"),
            fs::absolute(setup.tiles[0].path).string());
  EXPECT_EQ(tiles.back().at("row"), 2);
  EXPECT_EQ(tiles.back().at("column"), 1);
}

// Des noms de fichiers libres (sans ligne ni colonne) sont acceptés : la case vient de la grille.
TEST_F(ProjectSetupTestClass, AcceptsFreeFileNames) {
  const fs::path freeDirectory = root / "free";
  fs::create_directories(freeDirectory);
  for (int index = 1; index <= 4; ++index)
    std::ofstream(freeDirectory / (std::to_string(index) + "_no filter f8 v30 20cm.tif")) << "test";
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.inputDirectory = freeDirectory;
  setup.gridRows = 2;
  setup.gridColumns = 2;
  model.setSetup(setup);
  model.importTiles();

  EXPECT_TRUE(model.validate().empty());
  const FrontendNs::Json script = model.createBackendScript();
  const FrontendNs::Json &importStep = script.at("pipeline").at("steps").at(0);
  EXPECT_EQ(parameterValue(importStep, "tiles").size(), 4);
}

// --- Méthodes choisies dans l'onglet Chaîne ---

std::vector<std::string> stepNames(const FrontendNs::Json &script) {
  std::vector<std::string> names;
  for (const FrontendNs::Json &step : script.at("pipeline").at("steps"))
    names.push_back(step.at("name").get<std::string>());
  return names;
}

// Par défaut, le recouvrement est mesuré (#258) ; « Réglage de la grille » redonne le script d'avant les méthodes.
TEST_F(ProjectSetupTestClass, DefaultChoicesMeasureTheOverlap) {
  const std::vector<std::string> expected{"import", "overlap-estimation", "phase-correlation", "absolute-pos",
                                          "intensity-correction", "graphcut", "fusion", "export"};
  EXPECT_EQ(stepNames(model.createBackendScript()), expected);

  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.pipelineChoices.estimateOverlap = false;
  model.setSetup(setup);
  const std::vector<std::string> gridOverlap{"import", "phase-correlation", "absolute-pos", "intensity-correction",
                                             "graphcut", "fusion", "export"};
  EXPECT_EQ(stepNames(model.createBackendScript()), gridOverlap);
}

// Recouvrement réel et SIFT (avec son Vote 2D automatique) : les étapes sont ajoutées à leur place, et le backend
// accepte le script.
TEST_F(ProjectSetupTestClass, ChoicesAddOverlapEstimationMatcherAndVote) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.pipelineChoices.estimateOverlap = true;
  setup.pipelineChoices.matchingStep = "sift";
  setup.pipelineChoices.intensityMethod = "gain";
  model.setSetup(setup);

  const FrontendNs::Json script = model.createBackendScript();
  const std::vector<std::string> expected{"import", "overlap-estimation", "sift", "vote-2d", "absolute-pos",
                                          "intensity-correction", "graphcut", "fusion", "export"};
  EXPECT_EQ(stepNames(script), expected);
  EXPECT_NO_THROW(static_cast<void>(PipelineNs::buildPipeline(script)));
  EXPECT_DOUBLE_EQ(parameterValue(script.at("pipeline").at("steps").at(2), "overlap"), 0.2);
  EXPECT_EQ(parameterValue(script.at("pipeline").at("steps").at(5), "method"), "gain");
}

// Recouvrements horizontal et vertical, et marge d'incertitude du rail : transmis à l'appariement. La marge de
// phase-correlation est en px du niveau analysé (ici niveau 1 : divisée par 2).
TEST_F(ProjectSetupTestClass, PassesBothOverlapsAndRailMarginToPhaseCorrelation) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.overlap = 0.21;
  setup.verticalOverlap = 0.26;
  setup.railMargin = 700.0;
  setup.pyramidLevel = 1;
  model.setSetup(setup);

  const FrontendNs::Json script = model.createBackendScript();
  EXPECT_NO_THROW(static_cast<void>(PipelineNs::buildPipeline(script)));
  const FrontendNs::Json &phaseStep = script.at("pipeline").at("steps").at(2);
  ASSERT_EQ(phaseStep.at("name"), "phase-correlation");
  EXPECT_DOUBLE_EQ(parameterValue(phaseStep, "overlap"), 0.21);
  EXPECT_DOUBLE_EQ(parameterValue(phaseStep, "verticalOverlap"), 0.26);
  EXPECT_DOUBLE_EQ(parameterValue(phaseStep, "railMargin"), 350.0);
}

TEST_F(ProjectSetupTestClass, PassesBothOverlapsAndRailMarginToOverlapEstimationAndSift) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.verticalOverlap = 0.26;
  setup.railMargin = 700.0;
  setup.pipelineChoices.estimateOverlap = true;
  setup.pipelineChoices.matchingStep = "sift";
  model.setSetup(setup);

  const FrontendNs::Json script = model.createBackendScript();
  EXPECT_NO_THROW(static_cast<void>(PipelineNs::buildPipeline(script)));
  for (const int index : {1, 2}) {
    const FrontendNs::Json &step = script.at("pipeline").at("steps").at(index);
    EXPECT_DOUBLE_EQ(parameterValue(step, "overlap"), 0.2) << step.at("name");
    EXPECT_DOUBLE_EQ(parameterValue(step, "verticalOverlap"), 0.26) << step.at("name");
    EXPECT_DOUBLE_EQ(parameterValue(step, "railMargin"), 700.0) << step.at("name");
  }
}

// absolute-pos place les tuiles sans paire valide sur la grille nominale : il reçoit les recouvrements du projet.
TEST_F(ProjectSetupTestClass, PassesBothOverlapsToAbsolutePos) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.overlap = 0.21;
  setup.verticalOverlap = 0.26;
  model.setSetup(setup);

  const FrontendNs::Json script = model.createBackendScript();
  EXPECT_NO_THROW(static_cast<void>(PipelineNs::buildPipeline(script)));
  const auto &steps = script.at("pipeline").at("steps");
  const auto absolutePos = std::find_if(steps.begin(), steps.end(), [](const FrontendNs::Json &step) {
    return step.at("name") == "absolute-pos";
  });
  ASSERT_NE(absolutePos, steps.end());
  EXPECT_DOUBLE_EQ(parameterValue(*absolutePos, "overlap"), 0.21);
  EXPECT_DOUBLE_EQ(parameterValue(*absolutePos, "verticalOverlap"), 0.26);
}

TEST_F(ProjectSetupTestClass, ReportsInvalidVerticalOverlap) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.verticalOverlap = 0.0;
  model.setSetup(setup);
  const auto errors = model.validate();
  EXPECT_TRUE(std::any_of(errors.begin(), errors.end(), [](const std::string &error) {
    return error.find("vertical") != std::string::npos;
  }));
}

// Le Vote 2D n'est jamais ajouté avec la corrélation de phase.
TEST_F(ProjectSetupTestClass, PhaseCorrelationNeverGetsVote2D) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.pipelineChoices.matchingStep = "phase-correlation";
  model.setSetup(setup);

  const std::vector<std::string> names = stepNames(model.createBackendScript());
  EXPECT_EQ(std::find(names.begin(), names.end(), "vote-2d"), names.end());
}

// LightGlue : Vote 2D automatique (seuil/case en auto = 0), et le modèle téléchargé dans le dossier de build par CMake.
TEST_F(ProjectSetupTestClass, LightGlueGetsVote2DAndTheBuildModel) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.pipelineChoices.matchingStep = "lightglue";
  model.setSetup(setup);

  const FrontendNs::Json script = model.createBackendScript();
  EXPECT_NO_THROW(static_cast<void>(PipelineNs::buildPipeline(script)));
  const std::vector<std::string> expected{"import", "overlap-estimation", "lightglue", "vote-2d", "absolute-pos",
                                          "intensity-correction", "graphcut", "fusion", "export"};
  EXPECT_EQ(stepNames(script), expected);
  EXPECT_EQ(parameterValue(script.at("pipeline").at("steps").at(2), "modelPath"), FrontendNs::LIGHTGLUE_MODEL_PATH);
  EXPECT_DOUBLE_EQ(FrontendNs::DEFAULT_LIGHTGLUE_MIN_CONFIDENCE, 0.6);
  EXPECT_DOUBLE_EQ(parameterValue(script.at("pipeline").at("steps").at(2), "minConfidence"),
                   FrontendNs::DEFAULT_LIGHTGLUE_MIN_CONFIDENCE);
  EXPECT_DOUBLE_EQ(parameterValue(script.at("pipeline").at("steps").at(3), "seuil"), 0.0);
  EXPECT_DOUBLE_EQ(parameterValue(script.at("pipeline").at("steps").at(3), "case"), 0.0);
}

// Corrections manuelles (onglet Paire) : manual-matches est ajouté après l'appariement, avant le positionnement, avec
// les points saisis ; le backend accepte le script.
TEST_F(ProjectSetupTestClass, ManualCorrectionsAddManualMatchesBeforePositioning) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.pipelineChoices.manualCorrections = {{0, 1, {{500.0, 40.0}}, {{20.0, 40.0}}}};
  model.setSetup(setup);

  const FrontendNs::Json script = model.createBackendScript();
  const std::vector<std::string> expected{"import", "overlap-estimation", "phase-correlation", "manual-matches",
                                          "absolute-pos", "intensity-correction", "graphcut", "fusion", "export"};
  EXPECT_EQ(stepNames(script), expected);
  const FrontendNs::Json &corrections = parameterValue(script.at("pipeline").at("steps").at(3), "corrections");
  ASSERT_EQ(corrections.size(), 1U);
  EXPECT_EQ(corrections.at(0).at("tileIdB"), 1);
  EXPECT_EQ(corrections.at(0).at("pointsInA"), FrontendNs::Json::parse("[[500.0, 40.0]]"));
}

// Couture par programmation dynamique : remplace graphcut, et le backend accepte le script (territoires pour la fusion).
TEST_F(ProjectSetupTestClass, DynamicProgrammingReplacesGraphCut) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.pipelineChoices.seamStep = "dynamic-programming-dijkstra";
  model.setSetup(setup);

  const FrontendNs::Json script = model.createBackendScript();
  const std::vector<std::string> expected{"import", "overlap-estimation", "phase-correlation", "absolute-pos",
                                          "intensity-correction", "dynamic-programming-dijkstra", "fusion", "export"};
  EXPECT_EQ(stepNames(script), expected);
  EXPECT_NO_THROW(static_cast<void>(PipelineNs::buildPipeline(script)));
}

// « Contrôle qualité » (onglet Chaîne) ajoute final-verification après l'export ; le backend accepte le script.
TEST_F(ProjectSetupTestClass, QualityControlAddsFinalVerificationAfterExport) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.pipelineChoices.verificationStep = "final-verification";
  model.setSetup(setup);

  const FrontendNs::Json script = model.createBackendScript();
  const std::vector<std::string> names = stepNames(script);
  ASSERT_GE(names.size(), 2U);
  EXPECT_EQ(names.at(names.size() - 2), "export");
  EXPECT_EQ(names.back(), "final-verification");
  EXPECT_EQ(FrontendNs::pipelineStepNames(setup.pipelineChoices), names);
  EXPECT_NO_THROW(static_cast<void>(PipelineNs::buildPipeline(script)));
}

TEST_F(ProjectSetupTestClass, UnknownVerificationStepFallsBackToNone) {
  FrontendNs::PipelineChoices choices;
  choices.verificationStep = "final-verification-reference";   // entrée indisponible du menu
  EXPECT_EQ(FrontendNs::validatedChoices(choices).verificationStep, "");
}

// Le chemin du modèle fixé par l'interface (absolu, tiré du dossier de l'exécutable) est celui du script.
TEST_F(ProjectSetupTestClass, LightGlueUsesTheModelPathOfTheSetup) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.pipelineChoices.matchingStep = "lightglue";
  setup.lightGlueModelPath = root / "bin" / FrontendNs::LIGHTGLUE_MODEL_PATH;
  model.setSetup(setup);

  const FrontendNs::Json script = model.createBackendScript();
  const fs::path written(parameterValue(script.at("pipeline").at("steps").at(2), "modelPath").get<std::string>());
  EXPECT_TRUE(written.is_absolute());
  EXPECT_EQ(written, setup.lightGlueModelPath);
}

TEST_F(ProjectSetupTestClass, LightGlueMinConfidenceIsForwardedAndValidated) {
  FrontendNs::ProjectSetup setup = model.getSetup();
  setup.pipelineChoices.matchingStep = "lightglue";
  setup.pipelineChoices.lightGlueMinConfidence = 0.75;
  model.setSetup(setup);

  const FrontendNs::Json script = model.createBackendScript();
  EXPECT_DOUBLE_EQ(parameterValue(script.at("pipeline").at("steps").at(2), "minConfidence"), 0.75);

  setup.pipelineChoices.lightGlueMinConfidence = 1.5;
  model.setSetup(setup);
  EXPECT_FALSE(model.validate().empty());

  const FrontendNs::PipelineChoices cleaned = FrontendNs::validatedChoices(setup.pipelineChoices);
  EXPECT_DOUBLE_EQ(cleaned.lightGlueMinConfidence, FrontendNs::DEFAULT_LIGHTGLUE_MIN_CONFIDENCE);
}

// Une méthode inconnue lue dans un projet reprend sa valeur par défaut ; les méthodes connues sont gardées.
TEST(PipelineChoicesTest, UnknownMethodsFallBackToTheDefaults) {
  FrontendNs::PipelineChoices read;
  read.estimateOverlap = true;
  read.matchingStep = "manual-matches";
  read.intensityMethod = "gain";
  read.seamStep = "voronoi";

  const FrontendNs::PipelineChoices valid = FrontendNs::validatedChoices(read);
  const FrontendNs::PipelineChoices defaults;
  EXPECT_TRUE(valid.estimateOverlap);
  EXPECT_EQ(valid.matchingStep, defaults.matchingStep);
  EXPECT_EQ(valid.intensityMethod, "gain");
  EXPECT_EQ(valid.seamStep, defaults.seamStep);

  FrontendNs::PipelineChoices known;
  known.matchingStep = "lightglue";
  known.seamStep = "dynamic-programming-dijkstra";
  EXPECT_EQ(FrontendNs::validatedChoices(known), known);
}

// Relance à partir d'un step : seules les options des steps recalculés, step de départ compris, sont modifiables.
TEST(PipelineChoicesTest, RestartUnlocksOnlyTheOptionsOfRecalculatedSteps) {
  using FrontendNs::PipelineOption;
  FrontendNs::PipelineChoices choices;
  choices.estimateOverlap = true;
  choices.matchingStep = "sift";
  // import, overlap-estimation, sift, vote-2d, absolute-pos, intensity-correction, graphcut, fusion, export
  ASSERT_EQ(FrontendNs::pipelineStepNames(choices).size(), 9U);

  // Départ à sift (step 3) : le recouvrement (step 2) est figé, l'appariement et la suite sont modifiables.
  EXPECT_FALSE(FrontendNs::isPipelineOptionEditable(choices, PipelineOption::Overlap, 3));
  EXPECT_TRUE(FrontendNs::isPipelineOptionEditable(choices, PipelineOption::Matching, 3));
  EXPECT_TRUE(FrontendNs::isPipelineOptionEditable(choices, PipelineOption::Seam, 3));
  EXPECT_TRUE(FrontendNs::isPipelineOptionEditable(choices, PipelineOption::Verification, 3));

  // Départ à la couture (step 7) : seules la couture et la vérification restent modifiables.
  EXPECT_FALSE(FrontendNs::isPipelineOptionEditable(choices, PipelineOption::Matching, 7));
  EXPECT_FALSE(FrontendNs::isPipelineOptionEditable(choices, PipelineOption::Intensity, 7));
  EXPECT_TRUE(FrontendNs::isPipelineOptionEditable(choices, PipelineOption::Seam, 7));
  EXPECT_TRUE(FrontendNs::isPipelineOptionEditable(choices, PipelineOption::Verification, 7));

  FrontendNs::PipelineChoices requested = choices;
  requested.estimateOverlap = false;
  requested.matchingStep = "lightglue";
  requested.lightGlueMinConfidence = 0.5;
  requested.intensityMethod = "gain";
  requested.seamStep = "dynamic-programming-dijkstra";
  requested.verificationStep = "final-verification";

  const FrontendNs::PipelineChoices fromSeam = FrontendNs::restartChoices(choices, requested, 7);
  EXPECT_TRUE(fromSeam.estimateOverlap);
  EXPECT_EQ(fromSeam.matchingStep, "sift");
  EXPECT_EQ(fromSeam.intensityMethod, choices.intensityMethod);
  EXPECT_EQ(fromSeam.seamStep, "dynamic-programming-dijkstra");
  EXPECT_EQ(fromSeam.verificationStep, "final-verification");

  const FrontendNs::PipelineChoices fromMatching = FrontendNs::restartChoices(choices, requested, 3);
  EXPECT_TRUE(fromMatching.estimateOverlap);
  EXPECT_EQ(fromMatching.matchingStep, "lightglue");
  EXPECT_DOUBLE_EQ(fromMatching.lightGlueMinConfidence, 0.5);
  EXPECT_EQ(fromMatching.intensityMethod, "gain");

  // Les steps réutilisés restent ceux des choix actuels.
  const auto before = FrontendNs::pipelineStepNames(choices);
  for (int firstStep = 1; firstStep <= static_cast<int>(before.size()); ++firstStep) {
    const auto after = FrontendNs::pipelineStepNames(FrontendNs::restartChoices(choices, requested, firstStep));
    ASSERT_GE(after.size(), static_cast<std::size_t>(firstStep - 1));
    EXPECT_TRUE(std::equal(before.begin(), before.begin() + (firstStep - 1), after.begin())) << firstStep;
  }
}

// Sans recouvrement mesuré, une relance à partir de l'appariement (step 2) peut l'ajouter : il prend la place du départ.
TEST(PipelineChoicesTest, RestartFromMatchingCanAddOverlapEstimation) {
  FrontendNs::PipelineChoices choices;
  choices.estimateOverlap = false;
  ASSERT_EQ(FrontendNs::pipelineStepNames(choices).at(1), choices.matchingStep);
  EXPECT_TRUE(FrontendNs::isPipelineOptionEditable(choices, FrontendNs::PipelineOption::Overlap, 2));

  FrontendNs::PipelineChoices requested = choices;
  requested.estimateOverlap = true;
  const auto names = FrontendNs::pipelineStepNames(FrontendNs::restartChoices(choices, requested, 2));
  EXPECT_EQ(names.at(0), "import");
  EXPECT_EQ(names.at(1), "overlap-estimation");
}

} // namespace
