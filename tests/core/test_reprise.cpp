// tests/core/test_reprise.cpp
// Reprise d'un pipeline (core/Pipeline::run, core/Checkpoint, core/RunState) avec des steps de test :
// "a" produit un entier, "b" lui ajoute sa valeur. Chaque step compte ses exécutions, ce qui permet de vérifier
// lesquels sont sautés à la reprise.
//
// GoogleTest, ctest -L unit : sans checkpoint, échec puis reprise, options modifiées, run.from, skip=false,
// pause, script réécrit après chaque step, lecture du champ "run", sérialisation des types du pipeline.

#include "core/checkpoint/checkpoint.h"
#include "core/checkpoint/checkpoint_types.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/exported_image.h"
#include "core/data/tile.h"
#include "core/pipeline/pipeline.h"
#include "core/pipeline/run_state.h"
#include "core/step/data_store.h"
#include "core/step/step.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/types.hpp>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <set>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

using Json = nlohmann::json;

constexpr int VALEUR_A = 10;
constexpr int VALEUR_B = 5;
constexpr int VALEUR_A_MODIFIEE = 20;

constexpr int LARGEUR_TUILE = 400;
constexpr int HAUTEUR_TUILE = 300;
constexpr float POINT_A_X = 1.25F;
constexpr float POINT_A_Y = 2.5F;
constexpr float POINT_B_X = 3.125F;
constexpr float POINT_B_Y = 4.0F;
constexpr float SCORE = 0.75F;
constexpr float TRANSLATION_X = 319.875F;
constexpr float TRANSLATION_Y = -0.03125F;
constexpr double POSITION_X = 320.123456789;
constexpr double POSITION_Y = -0.5;
constexpr double ROTATION = 0.001;
constexpr int COTE_POLYGONE = 10;
constexpr double GAIN_TUILE_0 = 0.75;
constexpr double GAIN_TUILE_1 = 1.25;
constexpr double FORCE_CHAMP = -0.03125;
constexpr double ESTIMATION_TRANSLATION_X = 319.875;
constexpr double ESTIMATION_TRANSLATION_Y = -0.03125;
constexpr float ESTIMATION_RECOUVREMENT = 0.1875F;
constexpr double ESTIMATION_RAPPORT_PIC = std::numeric_limits<double>::infinity();   // test du second pic non fait : écrit null
constexpr int ESTIMATION_LARGEUR_COMMUNE = 80;
constexpr int ESTIMATION_ORIGINE_EN_A = 320;
constexpr double OBSERVED_MAXIMUM_12_BITS = 4095.0;
constexpr int EFFECTIVE_DEPTH_12_BITS = 12;

// Vérification non bloquante : en cas d'échec, GoogleTest affiche le message
void verifier(bool ok, const std::string& message) {
    EXPECT_TRUE(ok) << message;
}

// Réglages d'un step de test.
struct CompteurConfig {
    std::string nom;
    int valeur = 0;
    std::string entree;   // clé lue, vide pour le premier step
    std::string sortie;   // clé écrite
};

// Step de test : sortie = valeur (+ entrée si elle existe). Option "echoue" : renvoie false.
class StepCompteurClass : public StepNs::StepClass {
    int& executions;
    std::string entree, sortie;
    std::function<void()> pendant;   // appelé pendant execute() (ex. demande de pause)
public:
    StepCompteurClass(const CompteurConfig& config, int& executions, std::function<void()> pendant = {})
        : executions(executions), entree(config.entree), sortie(config.sortie), pendant(std::move(pendant)) {
        ConfigNs::StepConfig cfg;
        cfg.name = config.nom;
        cfg.parameters = {{"int", "valeur", config.valeur}, {"bool", "echoue", false}};
        if (!entree.empty()) cfg.inputs = {{"Compteur", entree}};
        cfg.outputs = {{"Compteur", sortie}};
        configJson = cfg;
    }
    bool execute() override {
        ++executions;
        result = Json::object();
        if (getParameter("echoue").get<bool>()) {
            result["error"] = "échec demandé";
            return false;
        }
        int v = getParameter("valeur").get<int>();
        if (!entree.empty()) v += dataStore->get<int>(entree);
        dataStore->replace(sortie, v);
        result["valeur"] = v;
        if (pendant) pendant();
        return true;
    }
};

// Step de test dont le compte rendu restauré est revérifié à la reprise : `refus` non vide l'invalide.
class StepCompteurReverifieClass : public StepCompteurClass {
    const std::string& refus;
public:
    StepCompteurReverifieClass(const CompteurConfig& config, int& executions, const std::string& refus)
        : StepCompteurClass(config, executions), refus(refus) {}
    std::string checkRestoredResult() override { return refus; }
};

// Sérialisation du type de test "Compteur" : un entier dans <clé>.txt
void declarerCompteur() {
    CheckpointNs::CheckpointClass::registerType(
        "Compteur",
        [](const StepNs::DataStoreClass& d, const std::string& cle, const fs::path& dossier) {
            std::ofstream(dossier / (cle + ".txt")) << d.get<int>(cle);
        },
        [](StepNs::DataStoreClass& d, const std::string& cle, const fs::path& dossier) {
            std::ifstream in(dossier / (cle + ".txt"));
            int v = 0;
            if (!(in >> v)) throw std::runtime_error("lecture impossible");
            d.replace(cle, v);
        });
}

// Nombre d'exécutions attendues de a et de b pendant un run.
struct Executions {
    int a = 0;
    int b = 0;
};

struct Banc {
    int execA = 0, execB = 0;
    PipelineNs::PipelineClass p;
    Banc(const fs::path& checkpoints, std::function<void()> pendantA = {}) {
        p.addStep(std::make_unique<StepCompteurClass>(CompteurConfig{"a", VALEUR_A, "", "x"}, execA, std::move(pendantA)));
        p.addStep(std::make_unique<StepCompteurClass>(CompteurConfig{"b", VALEUR_B, "x", "y"}, execB));
        PipelineNs::RunState r;
        r.checkpointDirectory = checkpoints.string();
        p.setRunState(r);
    }
    // Change une option d'un step (index), comme le ferait un JSON relu
    void option(std::size_t index, const std::string& cle, Json valeur) {
        const auto& s = p.getSteps()[index];
        s->importConfig({{"name", s->getConfigJson().at("name")}, {"parameters", {{{"valueType", valeur.is_boolean() ? "bool" : "int"}, {"name", cle}, {"value", valeur}}}}});
    }
    // Change la consigne startFromStep (vide : aucune) ou skipCompletedSteps avant le prochain run
    void consignes(const std::string& startFromStep, bool skipCompletedSteps = true) {
        PipelineNs::RunState r = p.getRunState();
        r.startFromStep = startFromStep;
        r.skipCompletedSteps = skipCompletedSteps;
        p.setRunState(r);
    }
    bool lancer() { return p.run([](const std::string&) {}); }
    // Lance un run et vérifie le nombre d'exécutions de a et de b pendant ce run.
    bool lancerEtCompter(const Executions& attendues) {
        const int avantA = execA;
        const int avantB = execB;
        return lancer() && execA - avantA == attendues.a && execB - avantB == attendues.b;
    }
    int y() const { return p.getDataStore().has("y") ? p.getDataStore().get<int>("y") : -1; }
};

void testerSansCheckpoint() {
    std::cout << "Sans checkpoint\n";
    Banc b("");
    verifier(b.lancer() && b.lancer(), "deux runs réussis");
    verifier(b.execA == 2 && b.execB == 2, "chaque run refait tous les steps");
    verifier(b.p.getRunState().status == PipelineNs::RunStatus::Completed, "statut completed");
    verifier(b.y() == VALEUR_A + VALEUR_B, "sortie finale correcte");
}

void verifierEchecPuisReprise(Banc& b, const fs::path& dossier) {
    std::cout << "Échec puis reprise\n";
    b.option(1, "echoue", true);
    verifier(!b.lancer(), "run 1 en échec au step b");
    verifier(b.p.getRunState().status == PipelineNs::RunStatus::Failed, "statut failed");
    verifier(b.p.getRunState().completedSteps == std::vector<std::string>{"a"}, "completedSteps = [a]");
    verifier(fs::exists(dossier / "00_a" / "manifest.json"), "checkpoint de a écrit");

    b.option(1, "echoue", false);
    verifier(b.lancerEtCompter({0, 1}), "run 2 réussi : a sauté à la reprise, b refait");
    verifier(b.y() == VALEUR_A + VALEUR_B, "sortie de a restaurée depuis le checkpoint");
}

void verifierOptionsModifiees(Banc& b) {
    std::cout << "Options modifiées\n";
    b.option(0, "valeur", VALEUR_A_MODIFIEE);
    verifier(b.lancerEtCompter({1, 1}), "run 3 réussi : a et b refaits (checkpoint de a périmé)");
    verifier(b.y() == VALEUR_A_MODIFIEE + VALEUR_B, "nouvelle valeur prise en compte");

    std::cout << "Tout est déjà fait\n";
    verifier(b.lancerEtCompter({0, 0}), "aucun step refait");
    verifier(b.y() == VALEUR_A_MODIFIEE + VALEUR_B, "sorties restaurées");
}

void verifierConsignes(Banc& b) {
    std::cout << "run.from et skip\n";
    b.consignes("b");
    verifier(b.lancerEtCompter({0, 1}), "from=b : seul b refait");
    b.consignes("a");
    verifier(b.lancerEtCompter({1, 1}), "from=a : a et b refaits");
    b.consignes("", false);
    verifier(b.lancerEtCompter({1, 1}), "skip=false : tout refait");
    verifier(b.p.getRunState().skipCompletedSteps, "consigne skip remise à true après le run");

    b.consignes("inconnu");
    bool leve = false;
    try { b.lancer(); } catch (const std::invalid_argument&) { leve = true; }
    verifier(leve, "from inconnu : std::invalid_argument");
}

void verifierFromSansCheckpoint(const fs::path& dossier) {
    fs::remove_all(dossier);
    Banc vide(dossier);
    vide.consignes("b");
    bool leve = false;
    try { vide.lancer(); } catch (const std::invalid_argument&) { leve = true; }
    verifier(leve, "from=b sans checkpoint de a : std::invalid_argument");
}

void testerEchecPuisReprise(const fs::path& dossier) {
    fs::remove_all(dossier);
    Banc b(dossier);
    verifierEchecPuisReprise(b, dossier);
    verifierOptionsModifiees(b);
    verifierConsignes(b);
    verifierFromSansCheckpoint(dossier);
}

void testerPause(const fs::path& dossier) {
    std::cout << "Pause\n";
    fs::remove_all(dossier);
    PipelineNs::PipelineClass* cible = nullptr;
    Banc b(dossier, [&] { cible->requestPause(); });
    cible = &b.p;
    const fs::path scriptPath = dossier / "run.json";
    b.p.setScriptPath(scriptPath);
    verifier(!b.lancer(), "run interrompu");
    verifier(b.p.getRunState().status == PipelineNs::RunStatus::Paused, "statut paused");
    verifier(b.execA == 1 && b.execB == 0, "pause entre a et b");

    std::ifstream scriptInput(scriptPath, std::ios::binary);
    const Json pausedScript = Json::parse(scriptInput, nullptr, false);
    scriptInput.close();
    verifier(!pausedScript.is_discarded() && pausedScript.at("run").at("status") == "paused",
             "script de pause sauvegardé");
    Banc suite(dossier);   // nouveau processus : même script et dossier de checkpoints
    suite.p.configure(pausedScript);
    suite.p.setScriptPath(scriptPath);
    verifier(suite.lancer() && suite.execA == 0 && suite.execB == 1, "reprise : seul b exécuté");
    verifier(suite.y() == VALEUR_A + VALEUR_B, "sortie finale correcte");
    std::ifstream completedInput(scriptPath, std::ios::binary);
    const Json completedScript = Json::parse(completedInput, nullptr, false);
    completedInput.close();
    verifier(!completedScript.is_discarded() && completedScript.at("run").at("status") == "completed" &&
                 completedScript.at("run").at("completedSteps").size() == 2,
             "script terminé sauvegardé après la reprise");
}

Json lireScript(const fs::path& chemin) {
    std::ifstream input(chemin, std::ios::binary);
    return Json::parse(input, nullptr, false);
}

void testerArretAvantSuppressionCheckpoints(const fs::path& dossier) {
    fs::remove_all(dossier);
    const fs::path scriptPath = dossier / "run.json";
    Banc initial(dossier);
    initial.p.setScriptPath(scriptPath);
    verifier(initial.lancerEtCompter({1, 1}), "run initial complet");
    const Json scriptInitial = lireScript(scriptPath);
    verifier(!scriptInitial.is_discarded() && scriptInitial.at("run").at("status") == "completed" &&
                 scriptInitial.at("run").at("completedSteps").size() == 2,
             "run.json initial terminé");
    Banc modifie(dossier);
    modifie.p.configure(scriptInitial);
    modifie.p.setScriptPath(scriptPath);
    modifie.option(0, "valeur", VALEUR_A_MODIFIEE);
    modifie.p.requestPause();
    verifier(!modifie.lancer(), "arrêt pris avant suppression des checkpoints");
    verifier(modifie.p.getRunState().status == PipelineNs::RunStatus::Paused, "statut paused");
    verifier(modifie.execA == 0 && modifie.execB == 0, "aucun step exécuté");
    const Json scriptApres = lireScript(scriptPath);
    verifier(!scriptApres.is_discarded() && scriptApres.at("run").at("status") == "completed" &&
                 scriptApres.at("run").at("completedSteps").size() == 2,
             "run.json conservé intact");
    verifier(fs::exists(dossier / "00_a" / "x.txt") && fs::exists(dossier / "01_b" / "y.txt"),
             "fichiers de checkpoints conservés");
    Banc reprise(dossier);
    reprise.p.configure(scriptInitial);
    verifier(reprise.lancerEtCompter({0, 0}), "anciens checkpoints réutilisés");
    verifier(reprise.y() == VALEUR_A + VALEUR_B, "sortie finale conservée");
}

void testerScript(const fs::path& dossier) {
    std::cout << "Script réécrit après chaque step\n";
    fs::remove_all(dossier);
    Banc b(dossier);
    b.p.setScriptPath(dossier / "run.json");
    b.option(1, "echoue", true);
    b.lancer();
    std::ifstream in(dossier / "run.json");
    const Json script = Json::parse(in, nullptr, false);
    verifier(!script.is_discarded() && script.contains("pipeline") && script.contains("run"), "run.json lisible");
    verifier(!script.is_discarded() && script["run"].value("status", "") == "failed", "statut failed écrit");

    Banc relu(dossier);
    relu.p.configure(script);
    verifier(relu.p.getRunState().completedSteps == std::vector<std::string>{"a"}, "configure() relit le champ run");

    std::cout << "Champ run invalide\n";
    bool leve = false;
    try { PipelineNs::RunState::fromJson({{"status", "bidon"}}); } catch (const std::invalid_argument&) { leve = true; }
    verifier(leve, "statut inconnu refusé");
    leve = false;
    try { PipelineNs::RunState::fromJson({{"skipCompletedSteps", "oui"}}); } catch (const std::invalid_argument&) { leve = true; }
    verifier(leve, "skip non booléen refusé");
}

// Données d'essai de l'aller-retour des types du pipeline.
DataNs::PairMatches appariementDEssai() {
    DataNs::PairMatches pm{0, 1, DataNs::Direction::Bottom, {}};
    pm.featureMatches.pointsInA = {{POINT_A_X, POINT_A_Y}};
    pm.featureMatches.pointsInB = {{POINT_B_X, POINT_B_Y}};
    pm.featureMatches.confidenceScores = {SCORE};
    pm.featureMatches.translationX = TRANSLATION_X;
    pm.featureMatches.translationY = TRANSLATION_Y;
    return pm;
}

DataNs::TileTerritory territoireDEssai() {
    DataNs::TileTerritory territoire;
    territoire.tileIndex = 1;
    territoire.polygons = {{{0, 0}, {COTE_POLYGONE, 0}, {COTE_POLYGONE, COTE_POLYGONE}}};
    territoire.holes = {{{{2, 2}, {3, 2}, {3, 3}}}};
    return territoire;
}

DataNs::Seamline coutureDEssai() {
    return {0, 1, DataNs::Direction::Right, {{POSITION_X, POSITION_Y}, {POSITION_X, 1.0}}};
}

DataNs::Mosaic mosaiqueDEssai() {
    return {fs::u8path("fusion/mosaic_image.tif"), fs::u8path("fusion/mosaic_provenance.tif"),
            fs::u8path("fusion/mosaic_mask.tif"), cv::Size(LARGEUR_TUILE, HAUTEUR_TUILE)};
}

DataNs::PairOverlapEstimate estimationDEssai() {
    DataNs::PairOverlapEstimate estimation;
    estimation.tileIdA = 0;
    estimation.tileIdB = 1;
    estimation.direction = DataNs::Direction::Right;
    estimation.estimate.translationBInA = {ESTIMATION_TRANSLATION_X, ESTIMATION_TRANSLATION_Y};
    estimation.estimate.overlapFraction = ESTIMATION_RECOUVREMENT;
    estimation.estimate.peakRatio = ESTIMATION_RAPPORT_PIC;
    estimation.commonAreaInA = {ESTIMATION_ORIGINE_EN_A, 0, ESTIMATION_LARGEUR_COMMUNE, HAUTEUR_TUILE};
    estimation.commonAreaInB = {0, 0, ESTIMATION_LARGEUR_COMMUNE, HAUTEUR_TUILE};
    return estimation;
}

void remplirDonneesDEssai(StepNs::DataStoreClass& avant) {
    auto t0 = std::make_shared<DataNs::TileClass>(0, "a.tif", "", LARGEUR_TUILE, HAUTEUR_TUILE, CV_16UC3);
    auto t1 = std::make_shared<DataNs::TileClass>(1, "b.tif", "", LARGEUR_TUILE, HAUTEUR_TUILE, CV_16UC3);
    t0->setIntensityMetadata(OBSERVED_MAXIMUM_12_BITS, EFFECTIVE_DEPTH_12_BITS);
    t0->setNeighbours(nullptr, t1.get(), nullptr, nullptr);
    t1->setNeighbours(t0.get(), nullptr, nullptr, nullptr);
    t0->setGridPosition(0, 0);
    t1->setGridPosition(0, 1);
    avant.replace("tiles", DataNs::TileList{t0, t1});
    avant.replace("matches", std::vector<DataNs::PairMatches>{appariementDEssai()});
    avant.replace("positions", std::vector<DataNs::TilePositionData>{{1, {POSITION_X, POSITION_Y}, ROTATION}});
    avant.replace("territories", std::vector<DataNs::TileTerritory>{territoireDEssai()});
    avant.replace("seamlines", DataNs::Seamlines{coutureDEssai()});
    avant.replace("intensityCorrection", DataNs::IntensityCorrection{{GAIN_TUILE_0, GAIN_TUILE_1}, FORCE_CHAMP, {1}});
    avant.replace("mosaic", mosaiqueDEssai());
    avant.replace("overlapEstimates", DataNs::OverlapEstimates{estimationDEssai()});
    avant.replace("exportedImage", DataNs::ExportedImage{fs::u8path(u8"résultat/mosaic (1).tif"), "tiff"});
}

void verifierTuilesEtAppariements(const StepNs::DataStoreClass& apres) {
    const auto& tuiles = apres.get<DataNs::TileList>("tiles");
    verifier(tuiles.size() == 2 && tuiles[0]->getSource() == "a.tif" && tuiles[0]->getType() == CV_16UC3 &&
                 tuiles[0]->getLevel(0).width == LARGEUR_TUILE && tuiles[0]->getRight() == tuiles[1].get() &&
                 tuiles[1]->getLeft() == tuiles[0].get() && tuiles[0]->getLeft() == nullptr,
             "Tiles : fiches et voisins");
    verifier(tuiles[0]->getGridRow() == 0 && tuiles[0]->getGridColumn() == 0 && tuiles[1]->getGridRow() == 0 &&
                 tuiles[1]->getGridColumn() == 1,
             "Tiles : case de chaque tuile dans la grille");
    EXPECT_DOUBLE_EQ(
        tuiles[0]->getObservedMaximum(), OBSERVED_MAXIMUM_12_BITS);
    EXPECT_EQ(
        tuiles[0]->getEffectiveBitDepth(), EFFECTIVE_DEPTH_12_BITS);
    EXPECT_EQ(
        tuiles[0]->getEstimatedBitDepth(), EFFECTIVE_DEPTH_12_BITS);
    EXPECT_DOUBLE_EQ(
        DataNs::effectiveMaximumOf(*tuiles[0]), OBSERVED_MAXIMUM_12_BITS);

    // L'autre tuile conserve le cas « métadonnées inconnues ».
    EXPECT_DOUBLE_EQ(tuiles[1]->getObservedMaximum(), -1.0);
    EXPECT_EQ(tuiles[1]->getEffectiveBitDepth(), 0);
    const DataNs::PairMatches attendu = appariementDEssai();
    const auto& m = apres.get<std::vector<DataNs::PairMatches>>("matches");
    verifier(m.size() == 1 && m[0].direction == DataNs::Direction::Bottom && m[0].featureMatches.translationX == attendu.featureMatches.translationX &&
                 m[0].featureMatches.translationY == attendu.featureMatches.translationY && m[0].featureMatches.pointsInA == attendu.featureMatches.pointsInA &&
                 m[0].featureMatches.pointsInB == attendu.featureMatches.pointsInB && m[0].featureMatches.confidenceScores == attendu.featureMatches.confidenceScores,
             "PairMatches : valeurs exactes");
}

void verifierPositionsEtTerritoires(const StepNs::DataStoreClass& apres) {
    const auto& pos = apres.get<std::vector<DataNs::TilePositionData>>("positions");
    verifier(pos.size() == 1 && pos[0].tileId == 1 && pos[0].position == cv::Point2d(POSITION_X, POSITION_Y) &&
                 pos[0].rotationRadians == ROTATION,
             "Positions : valeurs exactes");
    const DataNs::TileTerritory attendu = territoireDEssai();
    const auto& tr = apres.get<std::vector<DataNs::TileTerritory>>("territories");
    verifier(tr.size() == 1 && tr[0].tileIndex == 1 && tr[0].polygons == attendu.polygons && tr[0].holes == attendu.holes,
             "Territories : polygones et trous");
}

void verifierCouturesEtCorrection(const StepNs::DataStoreClass& apres) {
    const DataNs::Seamline attendue = coutureDEssai();
    const auto& coutures = apres.get<DataNs::Seamlines>("seamlines");
    verifier(coutures.size() == 1 && coutures[0].tileIdA == 0 && coutures[0].tileIdB == 1 &&
                 coutures[0].direction == DataNs::Direction::Right && coutures[0].points == attendue.points,
             "Seamlines : coutures exactes");
    const auto& correction = apres.get<DataNs::IntensityCorrection>("intensityCorrection");
    verifier(correction.tileGains == std::vector<double>{GAIN_TUILE_0, GAIN_TUILE_1} && correction.fieldStrength == FORCE_CHAMP &&
                 correction.isolatedTileIndices == std::vector<int>{1},
             "IntensityCorrection : gains, champ et tuiles isolées");
    const DataNs::Mosaic mosaiqueAttendue = mosaiqueDEssai();
    const auto& mosaique = apres.get<DataNs::Mosaic>("mosaic");
    verifier(mosaique.imagePath == mosaiqueAttendue.imagePath && mosaique.provenancePath == mosaiqueAttendue.provenancePath &&
                 mosaique.maskPath == mosaiqueAttendue.maskPath && mosaique.canvasSize == mosaiqueAttendue.canvasSize,
             "Mosaic : chemins et dimensions");
}

void verifierEstimationsDeRecouvrement(const StepNs::DataStoreClass& apres) {
    const DataNs::PairOverlapEstimate attendue = estimationDEssai();
    const auto& estimations = apres.get<DataNs::OverlapEstimates>("overlapEstimates");
    verifier(estimations.size() == 1 && estimations[0].tileIdA == attendue.tileIdA &&
                 estimations[0].tileIdB == attendue.tileIdB && estimations[0].direction == attendue.direction &&
                 estimations[0].estimate.translationBInA == attendue.estimate.translationBInA &&
                 estimations[0].estimate.overlapFraction == attendue.estimate.overlapFraction &&
                 estimations[0].estimate.peakRatio == attendue.estimate.peakRatio &&
                 estimations[0].commonAreaInA == attendue.commonAreaInA &&
                 estimations[0].commonAreaInB == attendue.commonAreaInB,
             "OverlapEstimates : translation, recouvrement et zones communes");
}

void verifierImageExportee(const StepNs::DataStoreClass& apres) {
    const auto& exportee = apres.get<DataNs::ExportedImage>("exportedImage");
    verifier(exportee.path == fs::u8path(u8"résultat/mosaic (1).tif") && exportee.format == "tiff",
             "ExportedImage : chemin non ASCII et format");
}

// Chaque type déclaré d'office, avec la clé du DataStoreClass qui lui sert d'exemple. Cette liste est la
// source de vérité de testerTypesDuPipeline : elle dit quels types doivent exister et lesquels voient leur
// aller-retour éprouvé. Un type ajouté à pipelineTypes() sans l'être ici fait échouer le test, en le nommant.
constexpr std::pair<const char*, const char*> CLES_DES_TYPES[] = {
    {"Tiles", "tiles"}, {"PairMatches", "matches"}, {"Positions", "positions"}, {"Territories", "territories"},
    {"Seamlines", "seamlines"}, {"IntensityCorrection", "intensityCorrection"}, {"Mosaic", "mosaic"},
    {"OverlapEstimates", "overlapEstimates"}, {"ExportedImage", "exportedImage"}};

// Les deux listes ne peuvent pas diverger : l'échec nomme le type fautif.
void verifierTypesDeclares() {
    std::set<std::string> attendus;
    for (const auto& entree : CLES_DES_TYPES) attendus.insert(entree.first);
    std::set<std::string> declares;
    for (const auto& entree : CheckpointNs::pipelineTypes()) declares.insert(entree.first);

    for (const auto& type : declares)
        verifier(attendus.count(type) == 1, "type '" + type + "' déclaré mais son aller-retour n'est pas vérifié");
    for (const auto& type : attendus)
        verifier(declares.count(type) == 1, "type '" + type + "' attendu mais absent de pipelineTypes()");
}

// Aller-retour save → load des types du pipeline (core/CheckpointTypes) sans passer par un step
void testerTypesDuPipeline(const fs::path& dossier) {
    std::cout << "Sérialisation des types du pipeline\n";
    fs::remove_all(dossier);
    fs::create_directories(dossier);
    const auto types = CheckpointNs::pipelineTypes();
    verifierTypesDeclares();

    StepNs::DataStoreClass avant;
    StepNs::DataStoreClass apres;
    remplirDonneesDEssai(avant);
    for (const auto& [type, cle] : CLES_DES_TYPES) {
        verifier(CheckpointNs::CheckpointClass::hasType(type), std::string(type) + " déclaré");
        types.at(type).first(avant, cle, dossier);
        types.at(type).second(apres, cle, dossier);
    }
    verifierTuilesEtAppariements(apres);
    verifierPositionsEtTerritoires(apres);
    verifierCouturesEtCorrection(apres);
    verifierEstimationsDeRecouvrement(apres);
    verifierImageExportee(apres);
}

// Chaque test a son dossier de checkpoints (ctest lance chaque test dans un processus à part, parfois en
// parallèle) et déclare le type "Compteur" dans son processus
struct Reprise : public ::testing::Test {
protected:
    fs::path dossier;
    void SetUp() override {
        declarerCompteur();
        dossier = fs::temp_directory_path() /
                  ("kikirpa_test_reprise_" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
    }
    void TearDown() override { fs::remove_all(dossier); }
};

// NOLINTBEGIN(readability-function-size) -- Scénarios complets de conservation et d'invalidation des checkpoints.

TEST_F(Reprise, FailedFirstRecomputedStepPreservesPreviousCheckpoints) {
    Banc banc(dossier);
    ASSERT_TRUE(banc.lancer());

    const auto previousCompleted = banc.p.getRunState().completedSteps;
    const auto readJson = [](const fs::path& path) {
        std::ifstream input(path);
        Json value;
        input >> value;
        return value;
        };

    const fs::path firstManifest = dossier / "00_a" / "manifest.json";
    const fs::path secondManifest = dossier / "01_b" / "manifest.json";
    const Json firstBefore = readJson(firstManifest);
    const Json secondBefore = readJson(secondManifest);

    banc.option(0, "echoue", true);
    ASSERT_FALSE(banc.lancer());

    ASSERT_TRUE(fs::exists(firstManifest));
    ASSERT_TRUE(fs::exists(secondManifest));
    EXPECT_EQ(readJson(firstManifest), firstBefore);
    EXPECT_EQ(readJson(secondManifest), secondBefore);
    EXPECT_TRUE(fs::exists(dossier / "00_a" / "x.txt"));
    EXPECT_TRUE(fs::exists(dossier / "01_b" / "y.txt"));
    EXPECT_EQ(banc.p.getRunState().completedSteps, previousCompleted);

    // Revenir aux anciens paramètres permet de reprendre les anciens résultats.
    banc.option(0, "echoue", false);
    EXPECT_TRUE(banc.lancerEtCompter({ 0, 0 }));
    EXPECT_EQ(banc.y(), VALEUR_A + VALEUR_B);
}

TEST_F(Reprise, SuccessfulRecomputationInvalidatesDownstreamCheckpoints) {
    Banc banc(dossier);
    ASSERT_TRUE(banc.lancer());

    banc.option(0, "valeur", VALEUR_A_MODIFIEE);
    banc.option(1, "echoue", true);
    ASSERT_FALSE(banc.lancer());

    EXPECT_TRUE(fs::exists(dossier / "00_a" / "manifest.json"));
    EXPECT_FALSE(fs::exists(dossier / "01_b" / "manifest.json"));
    EXPECT_EQ(
        banc.p.getRunState().completedSteps,
        (std::vector<std::string>{"a"}));

    banc.option(1, "echoue", false);
    EXPECT_TRUE(banc.lancerEtCompter({ 0, 1 }));
    EXPECT_EQ(banc.y(), VALEUR_A_MODIFIEE + VALEUR_B);
}

// NOLINTEND(readability-function-size)

TEST_F(Reprise, OldTileCheckpointHasUnknownIntensityMetadata) {
    fs::create_directories(dossier);
    StepNs::DataStoreClass before;
    StepNs::DataStoreClass after;
    remplirDonneesDEssai(before);

    const auto types = CheckpointNs::pipelineTypes();
    types.at("Tiles").first(before, "tiles", dossier);

    const fs::path file = dossier / "tiles.json";
    Json saved;
    {
        std::ifstream stream(file);
        ASSERT_TRUE(stream.good());
        stream >> saved;
    }

    for (auto& tile : saved) {
        tile.erase("observedMaximum");
        tile.erase("effectiveBitDepth");
    }

    {
        std::ofstream stream(file);
        ASSERT_TRUE(stream.good());
        stream << saved.dump();
    }

    ASSERT_NO_THROW(
        types.at("Tiles").second(after, "tiles", dossier));

    const auto& tiles = after.get<DataNs::TileList>("tiles");
    ASSERT_FALSE(tiles.empty());
    EXPECT_DOUBLE_EQ(tiles.front()->getObservedMaximum(), -1.0);
    EXPECT_EQ(tiles.front()->getEffectiveBitDepth(), 0);
}

TEST_F(Reprise, SansCheckpoint) { testerSansCheckpoint(); }
TEST_F(Reprise, EchecPuisReprise) { testerEchecPuisReprise(dossier); }
TEST_F(Reprise, Pause) { testerPause(dossier); }
TEST_F(Reprise, ArretAvantSuppressionCheckpoints) { testerArretAvantSuppressionCheckpoints(dossier); }
TEST_F(Reprise, Script) { testerScript(dossier); }
TEST_F(Reprise, TypesDuPipeline) { testerTypesDuPipeline(dossier); }

TEST_F(Reprise, RestoreCompletedResultsWithoutExecutingOrWriting) {
    declarerCompteur();
    Banc initial(dossier);
    ASSERT_TRUE(initial.lancer());
    const auto manifest = dossier / "01_b" / "manifest.json";
    const auto modified = fs::last_write_time(manifest);
    Banc reopened(dossier);
    reopened.p.setRunState(initial.p.getRunState());
    EXPECT_EQ(reopened.p.restoreCompletedCheckpoints(), 2u);
    EXPECT_EQ(reopened.y(), VALEUR_A + VALEUR_B);
    EXPECT_EQ(reopened.p.getSteps()[1]->getResult().at("valeur"), VALEUR_A + VALEUR_B);
    EXPECT_EQ(reopened.execA + reopened.execB, 0);
    EXPECT_EQ(fs::last_write_time(manifest), modified);
    EXPECT_EQ(reopened.p.getRunState().status, PipelineNs::RunStatus::Completed);
}

TEST_F(Reprise, RestoreStopsAtMissingOutputAndKeepsEarlierResults) {
    declarerCompteur();
    Banc initial(dossier);
    ASSERT_TRUE(initial.lancer());
    fs::remove(dossier / "01_b" / "y.txt");
    Banc reopened(dossier);
    reopened.p.setRunState(initial.p.getRunState());
    EXPECT_EQ(reopened.p.restoreCompletedCheckpoints(), 1u);
    EXPECT_EQ(reopened.p.getDataStore().get<int>("x"), VALEUR_A);
    EXPECT_FALSE(reopened.p.getDataStore().has("y"));
    EXPECT_EQ(reopened.execA + reopened.execB, 0);
    EXPECT_TRUE(fs::exists(dossier / "01_b" / "manifest.json"));
}

TEST_F(Reprise, RestoreAcceptsLegacyCheckpointWithoutStepResult) {
    declarerCompteur();
    Banc initial(dossier);
    ASSERT_TRUE(initial.lancer());
    const auto path = dossier / "01_b" / "manifest.json";
    Json manifest;
    {
        std::ifstream input(path);
        input >> manifest;
    }
    manifest.erase("result");
    std::ofstream(path) << manifest.dump();
    Banc reopened(dossier);
    reopened.p.setRunState(initial.p.getRunState());
    EXPECT_EQ(reopened.p.restoreCompletedCheckpoints(), 2u);
    EXPECT_EQ(reopened.y(), VALEUR_A + VALEUR_B);
    EXPECT_TRUE(reopened.p.getSteps()[1]->getResult().is_null());
}

// Réécrit un champ du manifest d'un step (valeur nulle : champ retiré), comme un checkpoint d'une autre version.
void reecrireManifeste(const fs::path& chemin, const std::string& champ, const Json& valeur) {
    Json manifeste;
    {
        std::ifstream input(chemin);
        input >> manifeste;
    }
    if (valeur.is_null()) manifeste.erase(champ);
    else manifeste[champ] = valeur;
    std::ofstream(chemin) << manifeste.dump();
}

// Un checkpoint écrit avant les versions de format (manifest sans "formatVersion") reste valable pour un step de
// version 0 ; écrit avec une autre version, il est périmé : le step et les suivants sont refaits, pas ceux d'avant.
TEST_F(Reprise, CheckpointFormatVersionInvalidatesOnlyTheChangedStep) {
    declarerCompteur();
    Banc initial(dossier);
    ASSERT_TRUE(initial.lancer());
    for (const char* etape : {"00_a", "01_b"}) reecrireManifeste(dossier / etape / "manifest.json", "formatVersion", Json());
    Banc ancien(dossier);
    ancien.p.setRunState(initial.p.getRunState());
    EXPECT_EQ(ancien.p.restoreCompletedCheckpoints(), 2U);

    reecrireManifeste(dossier / "01_b" / "manifest.json", "formatVersion", 1);
    Banc autreVersion(dossier);
    autreVersion.p.setRunState(initial.p.getRunState());
    EXPECT_EQ(autreVersion.p.restoreCompletedCheckpoints(), 1U);
    EXPECT_TRUE(autreVersion.lancerEtCompter({0, 1}));
    EXPECT_EQ(autreVersion.y(), VALEUR_A + VALEUR_B);
}

// Un step sauté dont le compte rendu restauré ne tient plus (checkRestoredResult) arrête le run sur lui, sans être
// refait ni perdre son checkpoint ; quand il tient de nouveau, la reprise repart de ce checkpoint.
TEST_F(Reprise, RestoredResultRecheckStopsAtTheSkippedStep) {
    declarerCompteur();
    std::string refus;
    int execA = 0;
    int execB = 0;
    PipelineNs::PipelineClass pipeline;
    pipeline.addStep(std::make_unique<StepCompteurReverifieClass>(CompteurConfig{"a", VALEUR_A, "", "x"}, execA, refus));
    pipeline.addStep(std::make_unique<StepCompteurClass>(CompteurConfig{"b", VALEUR_B, "x", "y"}, execB));
    PipelineNs::RunState runState;
    runState.checkpointDirectory = dossier.string();
    pipeline.setRunState(runState);
    const auto runFromB = [&pipeline]() {
        PipelineNs::RunState state = pipeline.getRunState();
        state.startFromStep = "b";
        pipeline.setRunState(state);
        return pipeline.run([](const std::string&) {});
    };
    ASSERT_TRUE(pipeline.run([](const std::string&) {}));

    refus = "paire non reliée";
    EXPECT_FALSE(runFromB());
    EXPECT_EQ(pipeline.getFailedStepIndex(), 0U);
    EXPECT_EQ(pipeline.getRunState().status, PipelineNs::RunStatus::Failed);
    EXPECT_EQ(execA, 1);
    EXPECT_EQ(execB, 1);
    EXPECT_TRUE(fs::exists(dossier / "00_a" / "manifest.json"));

    refus.clear();
    EXPECT_TRUE(runFromB());
    EXPECT_EQ(execA, 1);
    EXPECT_EQ(execB, 2);
}

// Origine d'une paire (#327) : "manual" survit à l'aller-retour ; un checkpoint écrit avant #327, sans "source", se
// relit avec des paires automatiques ; une origine inconnue est refusée.
TEST_F(Reprise, PairMatchesKeepTheirSourceAndLegacyCheckpointsAreAutomatic) {
    fs::create_directories(dossier);
    const auto types = CheckpointNs::pipelineTypes();
    const auto& [save, load] = types.at("PairMatches");
    DataNs::PairMatches manual = appariementDEssai();
    manual.source = DataNs::MatchSource::Manual;
    StepNs::DataStoreClass avant;
    avant.replace("matches", std::vector<DataNs::PairMatches>{appariementDEssai(), manual});
    save(avant, "matches", dossier);
    StepNs::DataStoreClass apres;
    load(apres, "matches", dossier);
    const auto& relues = apres.get<std::vector<DataNs::PairMatches>>("matches");
    ASSERT_EQ(relues.size(), 2U);
    EXPECT_EQ(relues[0].source, DataNs::MatchSource::Automatic);
    EXPECT_EQ(relues[1].source, DataNs::MatchSource::Manual);

    Json paires;
    {
        std::ifstream input(dossier / "matches.json");
        input >> paires;
    }
    for (Json& paire : paires) paire.erase("source");
    std::ofstream(dossier / "matches.json") << paires.dump();
    StepNs::DataStoreClass ancien;
    load(ancien, "matches", dossier);
    for (const auto& paire : ancien.get<std::vector<DataNs::PairMatches>>("matches"))
        EXPECT_EQ(paire.source, DataNs::MatchSource::Automatic);

    paires[0]["source"] = "guessed";
    std::ofstream(dossier / "matches.json") << paires.dump();
    StepNs::DataStoreClass invalide;
    EXPECT_THROW(load(invalide, "matches", dossier), std::runtime_error);
}

}
