// tests/brightness_equalization/test_brightness_equalization.cpp
// Vérification de BrightnessEqualizerClass (voir docs/algorithms/brightness_equalization/BrightnessEqualization.md §6).
//
// Tests à vérité exacte (GoogleTest, ctest -L unit) : 6 tuiles (grille 2 × 3) découpées dans une texture
// générée, à des positions connues (décalages perpendiculaires compris), puis multipliées par des gains et un
// champ d'éclairage connus. Tuiles 8 et 16 bits mélangées, gris puis couleur, une tuile plus haute que les autres.
// On vérifie les gains et le champ retrouvés, la tuile corrigée, puis les cas limites.

#include "algorithms/brightness_equalization/brightness_equalizer.h"
#include "algorithms/brightness_equalization/output.h"
#include "algorithms/brightness_equalization/preparation.h"
#include "algorithms/brightness_equalization/brightness_equalization_types.h"
#include "algorithms/brightness_equalization/algorithm.h"

#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <opencv2/imgproc.hpp>

#include <cmath>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <algorithm>
#include <utility>


// NOLINTBEGIN(readability-magic-numbers, readability-function-size)
namespace {

using BrightnessEqualizationNs::BrightnessEqualizerClass;
using BrightnessEqualizationNs::CorrectionMethod;
using BrightnessEqualizationNs::EqualizationResult;
using BrightnessEqualizationNs::NeighbourPair;
using BrightnessEqualizationNs::PreparationClass;
using BrightnessEqualizationNs::ReducedTile;

constexpr int    LIGNES = 2, COLONNES = 3;
constexpr int    COTE = 1600;              // px : tuiles carrées (sauf une, plus haute)
constexpr int    PAS = 1328;               // px : pas de la grille, recouvrement de 17 %
constexpr int    SURPLUS_HAUTEUR = 50;     // px ajoutés à la tuile (1, 0), comme la tuile 01 du dataset 05
constexpr double CHAMP = -0.12;            // champ d'éclairage appliqué : 0,887 au bord, 0,787 dans un coin
const double     GAINS[LIGNES * COLONNES] = {1.30, 1.00, 0.70, 1.10, 0.95, 0.85};
constexpr double TOLERANCE_GAIN_B = 0.01;  // écart relatif maximal des gains B à la vérité
constexpr double TOLERANCE_GAIN_A = 0.03;  // A ne modélise pas le champ : un peu moins précis
constexpr double TOLERANCE_CHAMP  = 0.005; // écart maximal de c à la vérité
constexpr double ECART_MAX_APRES  = 0.5;   // % : écart moyen dans les recouvrements après B

// Vérification non bloquante : en cas d'échec, GoogleTest affiche le message
void verifier(bool condition, const std::string& message) {
    EXPECT_TRUE(condition) << message;
}

TEST(BrightnessEqualization, UtiliseLaProfondeurEffectiveDesPixels16Bits) {
    const cv::Mat pixel12Bits(1, 1, CV_16UC1, cv::Scalar(4095));
    const float luminance12Bits = PreparationClass::computeLuminance(pixel12Bits, 12).at<float>(0, 0);
    const float luminance16Bits = PreparationClass::computeLuminance(pixel12Bits, 16).at<float>(0, 0);
    EXPECT_FLOAT_EQ(luminance12Bits, 1.0F);
    EXPECT_NEAR(luminance16Bits, 4095.0F / 65535.0F, 1e-6F);
}

std::string format(const char* modele, double a, double b = 0, double c = 0) {
    char tampon[256];
    std::snprintf(tampon, sizeof tampon, modele, a, b, c);
    return tampon;
}

// Texture multi-échelle dans [0,25 ; 0,75] (assez de contenu à toutes les échelles, pas de saturation)
cv::Mat textureGeneree(cv::Size taille, int graine) {
    cv::RNG rng(graine);
    cv::Mat somme = cv::Mat::zeros(taille, CV_32F);
    for (double sigma : {2.0, 5.0, 12.0, 30.0, 60.0}) {
        cv::Mat bruit(taille, CV_32F);
        rng.fill(bruit, cv::RNG::UNIFORM, 0.0, 1.0);
        cv::GaussianBlur(bruit, bruit, cv::Size(0, 0), sigma);
        cv::Scalar moyenne, ecart;
        cv::meanStdDev(bruit, moyenne, ecart);
        somme += (bruit - moyenne[0]) / ecart[0];
    }
    double mini, maxi;
    cv::minMaxLoc(somme, &mini, &maxi);
    return 0.25 + 0.5 * (somme - mini) / (maxi - mini);
}

struct Jeu {
    std::vector<cv::Mat> tuiles;              // tuiles « acquises » (gain et champ appliqués)
    std::vector<cv::Point2d> positions;       // coin haut-gauche de chaque tuile dans la scène
    std::vector<std::pair<int, int>> voisins; // (gauche, droite) et (haut, bas)
};

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- ordre fixé : nombre de canaux, puis graine.
Jeu genererJeu(int canaux, int graine) {
    const cv::Size scene(PAS * (COLONNES - 1) + COTE + 100, PAS * (LIGNES - 1) + COTE + SURPLUS_HAUTEUR + 100);
    const cv::Mat texture = textureGeneree(scene, graine);
    cv::RNG rng(graine + 100);
    Jeu jeu;
    jeu.tuiles.reserve(
        static_cast<std::size_t>(LIGNES) * static_cast<std::size_t>(COLONNES));
    jeu.positions.reserve(
        static_cast<std::size_t>(LIGNES) * static_cast<std::size_t>(COLONNES));
    jeu.voisins.reserve(
        LIGNES * (COLONNES - 1) + (LIGNES - 1) * COLONNES);
    for (int l = 0; l < LIGNES; ++l)
        for (int c = 0; c < COLONNES; ++c) {
            const int i = l * COLONNES + c;
            // Décalage perpendiculaire inconnu de l'algorithme, comme sur un vrai rail
            const cv::Point position(30 + c * PAS + rng.uniform(-8, 9), 30 + l * PAS + rng.uniform(-8, 9));
            const int hauteur = (l == 1 && c == 0) ? COTE + SURPLUS_HAUTEUR : COTE;
            cv::Mat t = texture(cv::Rect(position, cv::Size(COTE, hauteur))).clone();
            for (int y = 0; y < t.rows; ++y)
                for (int x = 0; x < t.cols; ++x) {
                    const double u = 2.0 * (x + 0.5) / t.cols - 1.0, v = 2.0 * (y + 0.5) / t.rows - 1.0;
                    t.at<float>(y, x) *= static_cast<float>(GAINS[i] * std::exp(CHAMP * (u * u + v * v)));
                }
            cv::Mat sortie;
            const bool huitBits = i % 2 == 0;
            t.convertTo(sortie, huitBits ? CV_8U : CV_16U, huitBits ? 255.0 : 65535.0);
            if (canaux == 3) {
                // Couleur : même luminance répartie avec une teinte fixe, canaux dans l'ordre du fichier
                std::vector<cv::Mat> plans;
                plans.reserve(3);
                for (double teinte : {0.6, 0.85, 1.0}) {
                    cv::Mat p;
                    sortie.convertTo(p, sortie.type(), teinte);
                    plans.push_back(p);
                }
                cv::merge(plans, sortie);
            }
            jeu.tuiles.push_back(sortie);
            jeu.positions.push_back(position);
        }
    for (int l = 0; l < LIGNES; ++l)
        for (int c = 0; c < COLONNES; ++c) {
            const int i = l * COLONNES + c;
            if (c + 1 < COLONNES) jeu.voisins.push_back({i, i + 1});
            if (l + 1 < LIGNES) jeu.voisins.push_back({i, i + COLONNES});
        }
    return jeu;
}

// Gains vrais ramenés à une moyenne des log nulle (la même jauge que l'algorithme)
std::vector<double> gainsVrais() {
    double somme = 0;
    for (double g : GAINS) somme += std::log(g);
    std::vector<double> g;
    g.reserve(
        static_cast<std::size_t>(LIGNES) * static_cast<std::size_t>(COLONNES));
    for (double x : GAINS) g.push_back(x / std::exp(somme / (LIGNES * COLONNES)));
    return g;
}

void testerJeu(const std::string& nom, int canaux) {
    std::cout << "\n=== " << nom << " ===\n";
    const Jeu jeu = genererJeu(canaux, canaux == 1 ? 7 : 11);
    BrightnessEqualizerClass eg;
    std::vector<ReducedTile> reduites;
    reduites.reserve(jeu.tuiles.size());
    for (const auto& t : jeu.tuiles) reduites.push_back(eg.reduceTile(t));
    const auto paires = BrightnessEqualizerClass::buildPairsFromPositions(jeu.positions, jeu.voisins);
    const auto r = eg.estimate(reduites, paires);
    if (!r.has_value()) {
        ADD_FAILURE() << "Échec de l'estimation : " << eg.getFailureReason();
        return;
    }

    const EqualizationResult& estimation = r.value();
    EXPECT_TRUE(estimation.disconnectedComponents.empty());
    std::cout << BrightnessEqualizationNs::OutputClass::buildReport(estimation);

    const auto vrais = gainsVrais();
    double pireA = 0, pireB = 0;
    for (int i = 0; i < LIGNES * COLONNES; ++i) {
        pireA = std::max(pireA, std::abs(estimation.gainsA[i] / vrais[i] - 1));
        pireB = std::max(pireB, std::abs(estimation.gainsB[i] / vrais[i] - 1));
    }
    verifier(pireB < TOLERANCE_GAIN_B, format("gains B à %.2f %% près de la vérité (tolérance %.1f %%)", 100 * pireB, 100 * TOLERANCE_GAIN_B));
    verifier(pireA < TOLERANCE_GAIN_A, format("gains A à %.2f %% près de la vérité (tolérance %.1f %%)", 100 * pireA, 100 * TOLERANCE_GAIN_A));
    verifier(std::abs(estimation.fieldStrength - CHAMP) < TOLERANCE_CHAMP, format("champ c = %.4f (vrai %.4f)", estimation.fieldStrength, CHAMP));
    verifier(estimation.afterB.meanDifference < ECART_MAX_APRES && estimation.afterB.meanDifference < estimation.afterA.meanDifference
             && estimation.afterA.meanDifference < estimation.before.meanDifference,
             format("écart moyen : avant %.2f %% > A %.2f %% > B %.2f %%", estimation.before.meanDifference, estimation.afterA.meanDifference, estimation.afterB.meanDifference));
    verifier(estimation.isolatedTiles.empty() && estimation.emptyPairs.empty(), "toutes les tuiles et paires sont utilisées");

    // Tuile corrigée : type, taille, teinte conservée, et même luminosité que sa voisine dans le recouvrement
    const cv::Mat c0 = BrightnessEqualizerClass::correctTile(jeu.tuiles[0], estimation, 0, CorrectionMethod::GainAndField);
    const cv::Mat c1 = BrightnessEqualizerClass::correctTile(jeu.tuiles[1], estimation, 1, CorrectionMethod::GainAndField);
    verifier(c0.depth() == CV_16U && c0.channels() == canaux && c0.size() == jeu.tuiles[0].size(),
             "tuile corrigée en 16 bits, même taille et mêmes canaux (entrée 8 bits)");
    const cv::Point t = jeu.positions[1] - jeu.positions[0];
    const cv::Rect zoneA(t.x + 100, std::max(0, t.y) + 100, COTE - t.x - 200, 600);
    const cv::Rect zoneB = zoneA - t;
    const double mA = cv::mean(c0(zoneA))[0], mB = cv::mean(c1(zoneB))[0];
    verifier(std::abs(mA / mB - 1) < 0.005, format("recouvrement 0-1 après B : luminosités moyennes %.0f et %.0f", mA, mB));
    if (canaux == 3) {
        const cv::Scalar m = cv::mean(c0);
        verifier(std::abs(m[0] / m[2] - 0.6) < 0.01 && std::abs(m[1] / m[2] - 0.85) < 0.01,
                 format("teinte conservée : B/R = %.3f, G/R = %.3f", m[0] / m[2], m[1] / m[2]));
    }
}

void testerCasLimites() {
    std::cout << "\n=== Cas limites ===\n";
    bool leve = false;
    try {
        BrightnessEqualizationNs::Parameters p;
        p.lowThreshold = 0.9;
        p.highThreshold = 0.5;
        BrightnessEqualizerClass eg(p);
    } catch (const std::invalid_argument&) { leve = true; }
    verifier(leve, "paramètre invalide (seuilBas >= seuilHaut) : std::invalid_argument");

    BrightnessEqualizerClass eg;
    const Jeu jeu = genererJeu(1, 3);
    std::vector<ReducedTile> reduites;
    reduites.reserve(jeu.tuiles.size());
    for (const auto& t : jeu.tuiles) reduites.push_back(eg.reduceTile(t));

    // estimate() d'abord, puis le message : dans une même expression, l'ordre d'évaluation n'est pas garanti
    auto echec = [&](const std::vector<ReducedTile>& t, const std::vector<NeighbourPair>& p, const std::string& cas) {
        const bool vide = !eg.estimate(t, p);
        verifier(vide && !eg.getFailureReason().empty(), cas + " : échec expliqué (" + eg.getFailureReason() + ")");
    };
    echec({reduites[0]}, {}, "une seule tuile");
    echec(reduites, {{0, 9, {0, 0}}}, "indice de paire hors limites");
    echec(reduites, {{0, 1, {50000, 0}}}, "aucun recouvrement");

    // Tuile 5 retirée de toutes les paires : gain exactement 1, signalée
    auto paires = BrightnessEqualizerClass::buildPairsFromPositions(jeu.positions, jeu.voisins);
    std::vector<NeighbourPair> sans5;
    sans5.reserve(paires.size() + 1);
    for (const auto& p : paires)
        if (p.tileIndexA != 5 && p.tileIndexB != 5) sans5.push_back(p);
    sans5.push_back({0, 1, {50000, 0}});   // paire sans recouvrement : ignorée, signalée
    const auto r = eg.estimate(reduites, sans5);
    verifier(r && r->isolatedTiles == std::vector<int>{5} && r->gainsB[5] == 1.0 && r->gainsA[5] == 1.0,
             "tuile sans paire : gain 1, signalée dans isolatedTiles");
    verifier(r && r->emptyPairs == std::vector<int>{static_cast<int>(sans5.size()) - 1},
             "paire sans recouvrement : ignorée, signalée dans emptyPairs");
    if (r.has_value()) {
        EXPECT_TRUE(r.value().disconnectedComponents.empty());
    }

    std::vector<NeighbourPair> disconnectedPairs;
    disconnectedPairs.reserve(paires.size());
    for (const auto& pair : paires)
        if ((pair.tileIndexA < 3 && pair.tileIndexB < 3) || (pair.tileIndexA >= 3 && pair.tileIndexB >= 3))
            disconnectedPairs.push_back(pair);
    const auto disconnectedResult = eg.estimate(reduites, disconnectedPairs);
    verifier(disconnectedResult && disconnectedResult->disconnectedComponents.size() == 2,
             "groupes sans recouvrement : composantes distinctes signalées");

    // La lecture par régions doit donner le même résultat qu'une image en mémoire.
    const cv::Mat& source = jeu.tuiles[1];
    BrightnessEqualizationNs::Parameters parameters;
    int largestReadHeight = 0;

    const ReducedTile direct =
        PreparationClass::reduceTile(source, parameters);

    const ReducedTile streamed = PreparationClass::reduceTile(
        source.size(),
        [&source, &largestReadHeight](const cv::Rect& region) -> cv::Mat {
            largestReadHeight = std::max(largestReadHeight, region.height);
            return source(region).clone();
        },
        parameters);

    EXPECT_LT(largestReadHeight, source.rows);
    ASSERT_EQ(direct.luminance.size(), streamed.luminance.size());
    EXPECT_EQ(
        cv::countNonZero(direct.validMask != streamed.validMask), 0);
    EXPECT_LT(
        cv::norm(direct.luminance, streamed.luminance, cv::NORM_INF),
        1e-6);
}

// Les poids de la luminance ne sont pas symétriques : 0,299 pour le rouge, 0,114 pour le bleu. Un pixel rouge
// pur et un pixel bleu pur doivent donc donner des luminances très différentes, et c'est le rouge qui doit
// être le plus clair. Lire les canaux dans l'ordre BGR échangerait les deux valeurs **sans rien casser** :
// les autres tests d'égalisation vérifient des rapports de gains et des rapports de teinte, tous insensibles
// à l'ordre des canaux. Celui-ci est le seul à tenir le contrat d'entrée (RGB, ce que rend readTileLevel).
TEST(BrightnessEqualization, LaLuminanceEmploieLesPoidsDuRgb) {
    const cv::Mat rouge(1, 1, CV_8UC3, cv::Scalar(255, 0, 0));   // canaux dans l'ordre R, G, B
    const cv::Mat bleu(1, 1, CV_8UC3, cv::Scalar(0, 0, 255));
    const float luminanceDuRouge = PreparationClass::computeLuminance(rouge).at<float>(0, 0);
    const float luminanceDuBleu = PreparationClass::computeLuminance(bleu).at<float>(0, 0);
    EXPECT_NEAR(luminanceDuRouge, 0.299, 0.01);
    EXPECT_NEAR(luminanceDuBleu, 0.114, 0.01);
    EXPECT_GT(luminanceDuRouge, luminanceDuBleu);
}

TEST(BrightnessEqualization, TuilesEnNiveauxDeGris) { testerJeu("Tuiles en niveaux de gris (8 et 16 bits)", 1); }
// Les canaux sont en RGB depuis le 24/11/2026 ; le test vérifie des rapports de teinte, donc il ne dépend pas
// de l'ordre — c'est LaLuminanceEmploieLesPoidsDuRgb qui le tient.
TEST(BrightnessEqualization, TuilesCouleur) { testerJeu("Tuiles couleur RGB (8 et 16 bits)", 3); }
TEST(BrightnessEqualization, CasLimites) { testerCasLimites(); }

TEST(BrightnessEqualization, ExclutLesSaturationsAvantReductionEtFloutage) {
    using BrightnessEqualizationNs::AlgorithmClass;
    using BrightnessEqualizationNs::Parameters;

    for (const int channelCount : {1, 3}) {
        Parameters parameters;
        parameters.effectiveBitDepth = 12;
        parameters.borderMargin = 0;

        const cv::Mat clean(
            256, 256, CV_MAKETYPE(CV_16U, channelCount),
            cv::Scalar::all(1024));

        cv::Mat saturated = clean.clone();

        // En couleur, seul le rouge sature : la luminance reste sous le seuil.
        const std::size_t channelOffset =
            std::size_t{ 32 } * static_cast<std::size_t>(channelCount);
        saturated.ptr<std::uint16_t>(32)[channelOffset] = 4095;

        const ReducedTile cleanTile =
            PreparationClass::reduceTile(clean, parameters);
        const ReducedTile saturatedTile =
            PreparationClass::reduceTile(saturated, parameters);

        ASSERT_FALSE(saturatedTile.validMask.empty());
        EXPECT_EQ(
            saturatedTile.validMask.at<unsigned char>(4, 4), 0);

        const NeighbourPair pair{ 0, 1, {0, 0} };
        const auto cleanSamples = AlgorithmClass::collectSamples(
            cleanTile, cleanTile, pair, parameters);
        const auto saturatedSamples = AlgorithmClass::collectSamples(
            saturatedTile, cleanTile, pair, parameters);

        ASSERT_FALSE(saturatedSamples.logDifferences.empty());
        EXPECT_LT(
            saturatedSamples.logDifferences.size(),
            cleanSamples.logDifferences.size());

        // Le pixel saturé ne doit pas contaminer les voisins via le flou.
        for (const float difference : saturatedSamples.logDifferences)
            EXPECT_NEAR(difference, 0.0F, 1e-5F);
    }
}

TEST(BrightnessEqualization, EchantillonnageProcheDuCalculExhaustif) {
    using BrightnessEqualizationNs::Parameters;

    for (const int channelCount : {1, 3}) {
        const Jeu jeu = genererJeu(channelCount, 17);

        Parameters sampledParameters;

        // À 1/4, les recouvrements dépassent réellement 10 000 pixels.
        sampledParameters.reductionFactor = 4;
        BrightnessEqualizerClass sampledEqualizer(sampledParameters);

        std::vector<ReducedTile> tiles;
        tiles.reserve(jeu.tuiles.size());
        for (const auto& tile : jeu.tuiles)
            tiles.push_back(sampledEqualizer.reduceTile(tile));

        const auto pairs = BrightnessEqualizerClass::buildPairsFromPositions(
            jeu.positions, jeu.voisins);

        const auto sampled = sampledEqualizer.estimate(tiles, pairs);
        if (!sampled.has_value()) {
            FAIL() << sampledEqualizer.getFailureReason();
        }

        Parameters exhaustiveParameters = sampledParameters;
        exhaustiveParameters.maxSamplesPerPair = 0;
        BrightnessEqualizerClass exhaustiveEqualizer(exhaustiveParameters);

        const auto exhaustive = exhaustiveEqualizer.estimate(tiles, pairs);
        if (!exhaustive.has_value()) {
            FAIL() << exhaustiveEqualizer.getFailureReason();
        }

        const EqualizationResult& sampledResult = sampled.value();
        const EqualizationResult& exhaustiveResult = exhaustive.value();

        // Empêche un test qui comparerait deux calculs tous deux exhaustifs.
        ASSERT_GT(
            exhaustiveResult.sampleCount, sampledResult.sampleCount);
        EXPECT_LE(
            sampledResult.sampleCount,
            pairs.size() * sampledParameters.maxSamplesPerPair);

        ASSERT_EQ(
            sampledResult.gainsA.size(), exhaustiveResult.gainsA.size());
        ASSERT_EQ(
            sampledResult.gainsB.size(), exhaustiveResult.gainsB.size());

        for (std::size_t index = 0;
            index < sampledResult.gainsA.size(); ++index) {
            EXPECT_LT(
                std::abs(sampledResult.gainsA[index] /
                    exhaustiveResult.gainsA[index] - 1.0),
                0.005);
            EXPECT_LT(
                std::abs(sampledResult.gainsB[index] /
                    exhaustiveResult.gainsB[index] - 1.0),
                0.005);
        }

        const auto repeated = sampledEqualizer.estimate(tiles, pairs);
        if (!repeated.has_value()) {
            FAIL() << sampledEqualizer.getFailureReason();
        }

        EXPECT_EQ(sampledResult.gainsA, repeated.value().gainsA);
        EXPECT_EQ(sampledResult.gainsB, repeated.value().gainsB);
        EXPECT_DOUBLE_EQ(
            sampledResult.fieldStrength, repeated.value().fieldStrength);
    }
}

}
// NOLINTEND(readability-magic-numbers, readability-function-size)
