// tests/phase_correlation/test_phase_correlation.cpp
// Vérification de PhaseCorrelationMatcherClass (voir docs/algorithms/stitching/phase_correlation/PhaseCorrelation.md §7).
//
// Tests à vérité exacte (GoogleTest, ctest -L unit) : deux tuiles découpées dans une texture générée à des
// positions non entières connues, dans les 4 directions, puis les deux passes (recouvrement réel différent du
// nominal, première passe faite par le pipeline : OverlapEstimatorClass) et les cas limites.

#include "algorithms/stitching/overlap_estimation/overlap_estimator.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_matcher.h"
#include "algorithms/stitching/phase_correlation/phase_correlation_types.h"
#include "algorithms/stitching/phase_correlation/preparation.h"
#include "core/data/algorithm_types.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/cvdef.h>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <iostream>
#include <optional>
#include <ratio>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using DataNs::Direction;
using DataNs::Matches;
using DataNs::PairContext;
using OverlapEstimationNs::OverlapEstimatorClass;
using PhaseCorrelationNs::PhaseCorrelationMatcherClass;

constexpr double TOLERANCE_TRANSLATION = 0.05;  // px : écart maximal à la vérité pour la translation globale
constexpr double TOLERANCE_SOUS_PIXEL  = 0.01;  // px : même écart sur la paire du test de précision, au facteur 10
                                                // (grille au 1/10 px et parabole) comme au facteur 100
constexpr double TOLERANCE_POINTS      = 0.5;   // px : écart maximal de pointsA − pointsB à la vérité
constexpr int    COTE_TUILE            = 1000;  // px : tuiles carrées découpées dans la source
constexpr double RECOUVREMENT          = 0.2;
constexpr int    PERIODE_MOTIF         = 75;    // px : motif répété, période > marge du rail (50 px ici)
constexpr int    PERIODE_COURTE        = 30;    // px : motif répété, période < marge du rail
constexpr double PART_MOTIF            = 0.85;  // part du motif répété mêlé à la texture
constexpr int    COTE_REDUIT           = 900;   // px : côté de la tuile B quand les deux tuiles n'ont pas la même taille
constexpr double MARGE_PETITE          = 4;     // px : marge du rail trop petite pour chercher un second pic
constexpr int    MAXIMUM_12_BITS       = 4095;
constexpr int    MAXIMUM_16_BITS       = 65535;
constexpr int    CLAIR_12_BITS         = 3000;  // plaque claire non saturée d'une tuile 12 bits
constexpr int    CLAIR_16_BITS         = 60000; // plaque claire non saturée d'une tuile 16 bits
constexpr double PASSAGE_12_BITS_SOMBRE = 1.0 / 32;  // texture 16 bits ramenée sous 2000 : la plaque est le plus clair
constexpr int    COTE_PLAQUE           = 100;   // px : plaque claire posée dans la bande du bas de A
constexpr double PART_SATUREE          = 0.8;   // part de la largeur de B saturée
constexpr int    FACTEUR_FIN           = 100;   // upsamplingFactor de comparaison
constexpr int    NB_DECALAGES          = 8;     // décalages fractionnaires du test de précision
constexpr double PAS_FRACTION          = 0.13;  // px : pas entre deux décalages fractionnaires
constexpr double RESIDU_PRECISION[]    = {3.03, -4.09};   // px : premier résidu (x, y) au recouvrement nominal
constexpr double RESIDUS_TAILLES[][2]  = {{6.3721, 4.4187}, {-7.2913, -3.1834}, {2.6183, 4.7291}};
constexpr int    COTE_PREMIER          = 997;   // px : largeur première, pas une taille rapide pour la DFT
constexpr double RESIDU_PETITE_MARGE[] = {1.37, 2.21};
constexpr double RESIDU_12_BITS[]      = {7.373, 12.8167};
constexpr double RESIDU_MOTIF[]        = {5.0, 20.0};
constexpr double ECART_NUL             = 1e-6;  // px : translations égales au calcul près
constexpr int    COTE_SOURCE           = 2400;  // px : texture dans laquelle les tuiles sont découpées
constexpr int    COIN_A_X              = 300;   // px : coin de A dans la source
constexpr int    COIN_A_Y              = 400;
constexpr unsigned GRAINE_PRECISION    = 4;     // graines des textures générées
constexpr unsigned GRAINE_TAILLES      = 5;
constexpr unsigned GRAINE_PETITE_MARGE = 6;
constexpr unsigned GRAINE_12_BITS      = 8;
constexpr unsigned GRAINE_MOTIF        = 9;
constexpr double PASSAGE_12_BITS       = 1.0 / 16;   // texture 16 bits ramenée à 12 bits
constexpr int    MARGE_FOURIER         = 200;   // px : bord ajouté autour de B pour le décalage par FFT
constexpr double RECOUVREMENT_HORS_MARGE = 0.27; // recouvrement réel d'une paire annoncée à 20 % : 70 px hors marge
constexpr double MARGE_ELARGIE         = 100;   // px : marge du rail qui couvre ces 70 px
constexpr double RECOUVREMENTS_REELS[] = {0.23, 0.17};  // annoncés à 20 % : 30 px de part et d'autre, dans la marge
constexpr double ERREUR_PREMIERE_PASSE = 1.0;   // px : écart maximal de la première passe (au pixel) à la vérité
constexpr double ERREUR_PIPELINE[]     = {2, -2};    // px : translation du pipeline un peu fausse, dans la marge (4 px)
constexpr double ERREUR_HORS_MARGE[]   = {0, 10};    // px : translation du pipeline trop fausse pour la deuxième passe
constexpr double SANS_RECOUVREMENT[]   = {0, 2000};  // px : B placée hors de A
constexpr int    FORMAT_BUFFER_SIZE    = 256;   // caractères : message écrit par format()
constexpr int    LARGEST_NOISE_SCALE   = 128;   // px : plus grande échelle du bruit de textureGeneree
constexpr double TEXTURE_MINIMUM       = 3000;  // niveaux 16 bits extrêmes de la texture générée
constexpr double TEXTURE_MAXIMUM       = 60000;
constexpr int    RESIDUAL_MARGIN       = 60;    // px : résidu maximal des paires de testerDirections autour du rail
constexpr int    PERCENT               = 100;   // fraction → pourcentage
constexpr int    SPOT_DISTANCE         = 100;   // px : centre de la tache noire de A, au-dessus de son bord bas
constexpr int    SPOT_RADIUS           = 40;    // px : rayon de cette tache
constexpr double OUT_OF_RANGE_FRACTION = 1.5;   // fraction > 1 : hors de son domaine
constexpr double OVERLAP_TOLERANCE     = 0.005; // écart permis sur le recouvrement indiqué par le pic hors marge
constexpr double PERIODIC_TOLERANCE    = 0.5;   // px : écart permis sur la translation du motif périodique

// Coin de A dans la source
cv::Point coinA() {
    return {COIN_A_X, COIN_A_Y};
}

// Vérification non bloquante : en cas d'échec, GoogleTest affiche le message
void verifier(bool condition, const std::string& message) {
    EXPECT_TRUE(condition) << message;
}

// NOLINTNEXTLINE(readability-function-size) : 5 paramètres, le modèle et ses quatre nombres
std::string format(const char* modele, double a, double b = 0, double c = 0, double d = 0) {
    char tampon[FORMAT_BUFFER_SIZE];
    std::snprintf(tampon, sizeof tampon, modele, a, b, c, d);
    return tampon;
}

// Image décalée d'une fraction de pixel : resultat(y, x) = image(y + f.y, x + f.x), même type.
// Décalage exact par la FFT (théorème du décalage). Une interpolation bicubique (cv::warpAffine) ne convient
// pas : elle déforme la phase et biaise la vérité de 0,1 à 0,25 px, plus que la précision à vérifier.
cv::Mat decalerFourier(const cv::Mat& image, cv::Point2d f) {
    std::vector<cv::Mat> canaux;
    cv::split(image, canaux);
    const int h = image.rows, w = image.cols;
    cv::Mat rampe(h, w, CV_64FC2);
    for (int v = 0; v < h; ++v)
        for (int u = 0; u < w; ++u) {
            const double fu = (u <= w / 2 ? u : u - w) / static_cast<double>(w);
            const double fv = (v <= h / 2 ? v : v - h) / static_cast<double>(h);
            const double phase = 2 * CV_PI * (fu * f.x + fv * f.y);
            rampe.at<cv::Vec2d>(v, u) = {std::cos(phase), std::sin(phase)};
        }
    for (auto& canal : canaux) {
        cv::Mat spectre, decale;
        canal.convertTo(canal, CV_64F);
        cv::dft(canal, spectre, cv::DFT_COMPLEX_OUTPUT);
        cv::mulSpectrums(spectre, rampe, spectre, 0);
        cv::idft(spectre, decale, cv::DFT_REAL_OUTPUT | cv::DFT_SCALE);
        decale.convertTo(canal, image.depth());   // arrondi et écrêtage dans le type d'origine
    }
    cv::Mat resultat;
    cv::merge(canaux, resultat);
    return resultat;
}

// Deux tuiles découpées dans la source : A de COTE_TUILE px au coin entier `coinA`, B de taille `tailleB` au coin
// `coinA + vrai` (vrai non entier). Seule B est décalée : A est une découpe exacte de la source.
std::pair<cv::Mat, cv::Mat> decouperPaire(const cv::Mat& source, cv::Point coinA, cv::Point2d vrai,
                                          cv::Size tailleB = {COTE_TUILE, COTE_TUILE}) {
    const cv::Point entier(static_cast<int>(std::floor(vrai.x)), static_cast<int>(std::floor(vrai.y)));
    const cv::Rect rectA(coinA, cv::Size(COTE_TUILE, COTE_TUILE)), rectB(coinA + entier, tailleB);
    // Le décalage se fait sur une zone un peu plus grande que B : les bords de la FFT (périodique) restent loin
    const cv::Rect zone = cv::Rect(rectB.tl() - cv::Point(MARGE_FOURIER, MARGE_FOURIER),
                                   rectB.size() + cv::Size(2 * MARGE_FOURIER, 2 * MARGE_FOURIER))
                          & cv::Rect(cv::Point(), source.size());
    const cv::Mat decale = decalerFourier(source(zone), vrai - cv::Point2d(entier));
    return {source(rectA).clone(), decale(rectB - zone.tl()).clone()};
}

// Fausse peinture 16 bits : bruit à plusieurs échelles (du grain aux grandes taches)
cv::Mat textureGeneree(cv::Size taille, unsigned graine) {
    cv::RNG rng(graine);
    cv::Mat somme = cv::Mat::zeros(taille, CV_64F);
    for (int echelle = 1; echelle <= LARGEST_NOISE_SCALE; echelle *= 2) {
        cv::Mat bruit(std::max(2, taille.height / echelle), std::max(2, taille.width / echelle), CV_64F);
        rng.fill(bruit, cv::RNG::UNIFORM, 0.0, 1.0);
        cv::Mat agrandi;
        cv::resize(bruit, agrandi, taille, 0, 0, cv::INTER_CUBIC);
        somme += agrandi * std::sqrt(static_cast<double>(echelle));
    }
    cv::normalize(somme, somme, TEXTURE_MINIMUM, TEXTURE_MAXIMUM, cv::NORM_MINMAX);
    cv::Mat resultat;
    somme.convertTo(resultat, CV_16U);
    return resultat;
}

// Motif de `periode` px répété sur toute la taille
cv::Mat motifPeriodique(cv::Size taille, int periode = PERIODE_MOTIF) {
    const cv::Mat motif = textureGeneree(cv::Size(periode, periode), 7);
    cv::Mat resultat;
    cv::repeat(motif, taille.height / periode + 1, taille.width / periode + 1, resultat);
    return resultat(cv::Rect(cv::Point(), taille)).clone();
}

double mediane(std::vector<double> v) {
    if (v.empty()) return NAN;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
    return v[v.size() / 2];
}

// Écarts |pointsA − pointsB − attendu| de chaque paire de points
std::vector<double> ecartsPoints(const Matches& m, cv::Point2d attendu) {
    std::vector<double> ecarts;
    for (size_t i = 0; i < m.pointsInA.size(); ++i) {
        const cv::Point2d d = cv::Point2d(m.pointsInA[i] - m.pointsInB[i]) - attendu;
        ecarts.push_back(std::hypot(d.x, d.y));
    }
    return ecarts;
}

// Points de `m` : pointsA − pointsB proches de la vérité `vrai`, dans les tuiles, scores dans [0, 1] triés
void checkPoints(const Matches& m, cv::Point2d vrai) {
    const bool taillesCoherentes = m.pointsInA.size() == m.pointsInB.size() && m.pointsInA.size() == m.confidenceScores.size();
    verifier(taillesCoherentes && !m.pointsInA.empty(), format("%.0f points", static_cast<double>(m.pointsInA.size())));
    if (!taillesCoherentes || m.pointsInA.empty()) return;

    const auto ecarts = ecartsPoints(m, vrai);
    const double pire = *std::max_element(ecarts.begin(), ecarts.end());
    verifier(pire <= TOLERANCE_POINTS,
             format("pointsA - pointsB ~ vérité : écart médian %.3f px, max %.3f px", mediane(ecarts), pire));

    const cv::Rect tuile(0, 0, COTE_TUILE, COTE_TUILE);
    bool dansLesTuiles = true, confiancesValides = true;
    for (size_t i = 0; i < m.pointsInA.size(); ++i) {
        dansLesTuiles &= tuile.contains(cv::Point(m.pointsInA[i])) && tuile.contains(cv::Point(m.pointsInB[i]));
        confiancesValides &= m.confidenceScores[i] >= 0.f && m.confidenceScores[i] <= 1.f;
    }
    verifier(dansLesTuiles, "points dans les tuiles");
    verifier(confiancesValides && std::is_sorted(m.confidenceScores.rbegin(), m.confidenceScores.rend()),
             "scores dans [0, 1], triés par ordre décroissant");
}

// Une paire découpée dans la source : B est à `vrai` (coin de B dans le repère de A) par rapport à A
// NOLINTNEXTLINE(readability-function-size) : 5 paramètres, la paire décrite comme dans testerDirections
void testerPaire(const std::string& nom, const cv::Mat& source, cv::Point coinA, cv::Point2d vrai, Direction dir) {
    std::cout << nom << "  (vérité x = " << format("%.4f, y = %.4f)", vrai.x, vrai.y) << '\n';
    const auto [imageA, imageB] = decouperPaire(source, coinA, vrai);

    PhaseCorrelationMatcherClass cp;
    Matches m;
    const auto debut = std::chrono::steady_clock::now();
    const bool ok = cp.match(imageA, imageB, {dir, static_cast<float>(RECOUVREMENT)}, m);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - debut).count();

    verifier(ok, format("match renvoie true (%.0f ms)", ms));
    if (!ok) return;
    const double ex = m.translationX - vrai.x, ey = m.translationY - vrai.y;
    verifier(std::abs(ex) <= TOLERANCE_TRANSLATION && std::abs(ey) <= TOLERANCE_TRANSLATION,
             format("translation dx = %.4f, dy = %.4f (écart %+.4f, %+.4f px)", m.translationX, m.translationY, ex, ey));
    checkPoints(m, vrai);
}

// Les 4 directions sur une même source, avec des résidus non entiers différents autour du rail
void testerDirections(const std::string& nomSource, const cv::Mat& source) {
    const double pas = COTE_TUILE * (1 - RECOUVREMENT);
    const cv::Point2d centre(source.cols / 2.0 - COTE_TUILE / 2.0, source.rows / 2.0 - COTE_TUILE / 2.0);
    std::cout << "\n=== Source : " << nomSource << " (" << source.cols << " x " << source.rows << ") ===\n";
    if (source.cols < COTE_TUILE + pas + 2 * RESIDUAL_MARGIN + MARGE_FOURIER ||
        source.rows < COTE_TUILE + pas + 2 * RESIDUAL_MARGIN + MARGE_FOURIER) {
        verifier(false, "source trop petite pour deux tuiles de 1000 px");
        return;
    }
    // Chaque paire est centrée sur la source : A est décalée d'un demi-pas à l'opposé de B
    const std::vector<std::tuple<std::string, cv::Point2d, Direction>> cas = {
        {"Bottom", {7.373, pas + 12.8167},    Direction::Bottom},
        {"Right",  {pas - 21.6641, -9.1829},  Direction::Right},
        {"Top",    {-4.5532, -pas + 17.2918}, Direction::Top},
        {"Left",   {-pas - 30.7094, 3.2357},  Direction::Left},
    };
    for (const auto& [nom, vrai, dir] : cas)
        testerPaire(nom, source, cv::Point(centre - vrai / 2), vrai, dir);
}

// Première passe (OverlapEstimatorClass) sur la paire A, B, B à `vrai` : position au pixel près, recouvrement réel,
// Top(B, A) = -Bottom(A, B) et zone commune réelle. Vide si estimate échoue.
std::optional<DataNs::OverlapEstimate> checkFirstPass(OverlapEstimatorClass& estimation, const cv::Mat& imageA,
                                                      const cv::Mat& imageB, cv::Point2d vrai) {
    const PairContext bas{Direction::Bottom, static_cast<float>(RECOUVREMENT)};
    const PairContext haut{Direction::Top, static_cast<float>(RECOUVREMENT)};
    const auto r = estimation.estimate(imageA, imageB, bas);
    verifier(r.has_value(), "première passe : estimate renvoie un résultat " + estimation.getFailureReason());
    if (!r) return r;
    const double recouvrementAttendu = (COTE_TUILE - vrai.y) / COTE_TUILE;
    verifier(std::abs(r->translationBInA.x - vrai.x) <= ERREUR_PREMIERE_PASSE &&
                 std::abs(r->translationBInA.y - vrai.y) <= ERREUR_PREMIERE_PASSE &&
                 r->translationBInA.x == std::round(r->translationBInA.x) && r->translationBInA.y == std::round(r->translationBInA.y),
             format("première passe : translation entière (%.0f, %.0f)", r->translationBInA.x, r->translationBInA.y));
    verifier(std::abs(r->overlapFraction - recouvrementAttendu) <= ERREUR_PREMIERE_PASSE / COTE_TUILE,
             format("première passe : recouvrement réel %.2f %% (vérité %.2f %%)", r->overlapFraction * 100.0,
                    recouvrementAttendu * PERCENT));
    const auto rInverse = estimation.estimate(imageB, imageA, haut);
    verifier(rInverse && rInverse->translationBInA == -r->translationBInA && rInverse->overlapFraction == r->overlapFraction,
             "première passe : Top(B, A) = -Bottom(A, B), même recouvrement");

    // Zone commune réelle : toute la hauteur du recouvrement réel, pas les 20 % nominaux
    const auto [za, zb] = OverlapEstimatorClass::computeCommonAreas(imageA.size(), imageB.size(), r->translationBInA);
    verifier(za.size() == zb.size() && za.height == COTE_TUILE - static_cast<int>(r->translationBInA.y) &&
                 za.width == COTE_TUILE - static_cast<int>(std::abs(r->translationBInA.x)),
             format("zone commune : %.0f x %.0f px (bande nominale : %.0f px de haut)", za.width, za.height,
                    COTE_TUILE * RECOUVREMENT));
    return r;
}

// Deuxième passe sur la paire (A, B), B à `vrai` : les deux passes dans match(), puis la première passe `r` fournie
// par le pipeline (juste, un peu fausse, trop fausse)
void checkSecondPass(PhaseCorrelationMatcherClass& cp, const std::pair<cv::Mat, cv::Mat>& paire, cv::Point2d vrai,
                     const DataNs::OverlapEstimate& r) {
    const auto& [imageA, imageB] = paire;
    Matches m;
    const bool ok = cp.match(imageA, imageB, {Direction::Bottom, static_cast<float>(RECOUVREMENT)}, m);
    verifier(ok && std::abs(m.translationX - vrai.x) <= TOLERANCE_TRANSLATION && std::abs(m.translationY - vrai.y) <= TOLERANCE_TRANSLATION,
             format("match : dx = %.4f, dy = %.4f (écart %+.4f, %+.4f px)", m.translationX, m.translationY, m.translationX - vrai.x, m.translationY - vrai.y));

    // Première passe faite par le pipeline : même résultat, au bit près
    PairContext pipeline{Direction::Bottom, r.overlapFraction, r.translationBInA};
    Matches mp;
    verifier(cp.match(imageA, imageB, pipeline, mp) && mp.translationX == m.translationX && mp.translationY == m.translationY && mp.pointsInA == m.pointsInA &&
                 mp.pointsInB == m.pointsInB,
             "estimatedTranslation du pipeline : même translation et mêmes points que match() seul");

    // Translation du pipeline un peu fausse : la deuxième passe la rattrape
    pipeline.estimatedTranslation = r.translationBInA + cv::Point2d(ERREUR_PIPELINE[0], ERREUR_PIPELINE[1]);
    verifier(cp.match(imageA, imageB, pipeline, mp) && std::abs(mp.translationX - vrai.x) <= TOLERANCE_TRANSLATION &&
                 std::abs(mp.translationY - vrai.y) <= TOLERANCE_TRANSLATION,
             format("estimatedTranslation fausse de (%+.0f, %+.0f) px : dx = %.4f, dy = %.4f", ERREUR_PIPELINE[0],
                    ERREUR_PIPELINE[1], mp.translationX, mp.translationY));

    // Trop fausse : false plutôt qu'une translation tronquée au bord de la marge
    pipeline.estimatedTranslation = r.translationBInA + cv::Point2d(ERREUR_HORS_MARGE[0], ERREUR_HORS_MARGE[1]);
    const bool okHorsMarge = cp.match(imageA, imageB, pipeline, mp);
    verifier(!okHorsMarge && cp.getFailureReason().find("second pass") != std::string::npos,
             format("estimatedTranslation fausse de 10 px -> false (dx = %.4f, dy = %.4f) : ", mp.translationX, mp.translationY) +
                 cp.getFailureReason());
}

// Recouvrement réel différent du nominal (20 % annoncés) : la première passe (OverlapEstimatorClass) retrouve
// la position au pixel et le recouvrement réel ; la deuxième mesure la translation sur toute la zone commune
// réelle, que la première passe soit faite par match() ou fournie par le pipeline (estimatedTranslation)
void testerDeuxPasses(const cv::Mat& source) {
    std::cout << "\n=== Première et deuxième passe ===\n";
    const cv::Point coinA(300, 400);
    OverlapEstimatorClass estimation;
    PhaseCorrelationMatcherClass cp;

    for (const double reel : RECOUVREMENTS_REELS) {
        const cv::Point2d vrai(-6.4187, COTE_TUILE * (1 - reel) + 0.2913);
        std::cout << format("Recouvrement réel %.0f %% (vérité x = %.4f, y = %.4f)\n", reel * PERCENT, vrai.x, vrai.y);
        const auto paire = decouperPaire(source, coinA, vrai);
        const auto r = checkFirstPass(estimation, paire.first, paire.second, vrai);
        if (!r) continue;
        checkSecondPass(cp, paire, vrai, *r);
    }

    // Translation du pipeline qui ne fait pas se superposer les tuiles
    const auto [imageA, imageB] = decouperPaire(source, coinA, {0.3, COTE_TUILE * (1 - RECOUVREMENT) + 0.6});
    Matches m;
    const cv::Point2d sansRecouvrement(SANS_RECOUVREMENT[0], SANS_RECOUVREMENT[1]);
    const bool okSansRecouvrement = cp.match(imageA, imageB, {Direction::Bottom, static_cast<float>(RECOUVREMENT), sansRecouvrement}, m);
    verifier(!okSansRecouvrement && cp.getFailureReason().find("actual common area") != std::string::npos,
             "estimatedTranslation sans recouvrement -> false : " + cp.getFailureReason());
}

// Cas limites, paire A, B à `vrai` : échange de A et B, bandes noires, bande saturée, tache noire isolée
void checkModifiedTiles(PhaseCorrelationMatcherClass& cp, const cv::Mat& imageA, const cv::Mat& imageB, cv::Point2d vrai) {
    const PairContext bas{Direction::Bottom, static_cast<float>(RECOUVREMENT)};
    Matches m, inverse;

    // Échanger A et B en inversant la direction : même calcul, résultat opposé, points échangés
    const bool ok1 = cp.match(imageA, imageB, bas, m);
    const bool ok2 = cp.match(imageB, imageA, {Direction::Top, static_cast<float>(RECOUVREMENT)}, inverse);
    verifier(ok1 && ok2 && std::abs(m.translationX + inverse.translationX) < ECART_NUL && std::abs(m.translationY + inverse.translationY) < ECART_NUL
                 && m.pointsInA == inverse.pointsInB && m.pointsInB == inverse.pointsInA,
             format("Bottom(A, B) = -Top(B, A) : (%.3f, %.3f) / (%.3f, %.3f)", m.translationX, m.translationY, inverse.translationX, inverse.translationY));

    // Bandes noires reliées au bord : hors de l'œuvre, rien à mesurer
    cv::Mat blackA = imageA.clone(), blackB = imageB.clone();
    blackA.rowRange(COTE_TUILE / 2, COTE_TUILE).setTo(0);
    blackB.rowRange(0, COTE_TUILE / 2).setTo(0);
    verifier(!cp.match(blackA, blackB, bas, m), "bandes noires -> false");

    // Bande de B surtout saturée (reflet) : moins de 25 % de pixels exploitables
    cv::Mat saturatedB = imageB.clone();
    saturatedB.rowRange(0, COTE_TUILE / 2).colRange(0, static_cast<int>(COTE_TUILE * PART_SATUREE)).setTo(cv::Scalar::all(MAXIMUM_16_BITS));
    verifier(!cp.match(imageA, saturatedB, bas, m), "bande de B saturée à 80 % -> false");

    // Tache noire isolée dans la bande de A : vraie donnée, la mesure doit rester juste
    cv::Mat spottedA = imageA.clone();
    cv::circle(spottedA, {COTE_TUILE / 2, COTE_TUILE - SPOT_DISTANCE}, SPOT_RADIUS, cv::Scalar::all(0), cv::FILLED);
    const bool okTache = cp.match(spottedA, imageB, bas, m);
    verifier(okTache && std::abs(m.translationX - vrai.x) < TOLERANCE_TRANSLATION * 2 && std::abs(m.translationY - vrai.y) < TOLERANCE_TRANSLATION * 2,
             format("tache noire isolée dans A : dx = %.3f, dy = %.3f", m.translationX, m.translationY));
}

// Entrées impossibles : false, pas d'exception
void checkImpossibleInputs(PhaseCorrelationMatcherClass& cp, const cv::Mat& imageA, const cv::Mat& imageB) {
    const PairContext bas{Direction::Bottom, static_cast<float>(RECOUVREMENT)};
    Matches m;
    const cv::Mat uniforme(COTE_TUILE, COTE_TUILE, imageA.type(), cv::Scalar::all(20000));
    verifier(!cp.match(uniforme, uniforme, bas, m), "tuiles uniformes -> false");
    verifier(!cp.match(cv::Mat(), imageB, bas, m), "tuile vide -> false");
    verifier(!cp.match(imageA, imageB, {Direction::Bottom, 0.f}, m), "recouvrement 0 -> false");
    verifier(!cp.match(imageA, imageB, {Direction::Bottom, static_cast<float>(OUT_OF_RANGE_FRACTION)}, m), "recouvrement 1.5 -> false");
    verifier(cp.getFailureReason().find("nominal overlap") != std::string::npos,
             "getFailureReason : " + cp.getFailureReason());
}

// Recouvrement réel de 27 % pour 20 % annoncés : 70 px d'écart, au-delà de la marge du rail (50 px).
// false, avec un message qui dit d'augmenter la marge ; avec une marge suffisante, la mesure est juste.
void checkOutsideRailMargin(PhaseCorrelationMatcherClass& cp, const cv::Mat& source) {
    const PairContext bas{Direction::Bottom, static_cast<float>(RECOUVREMENT)};
    Matches m;
    const cv::Point2d vraiHorsMarge(4.2163, COTE_TUILE * (1 - RECOUVREMENT_HORS_MARGE) + 0.3721);
    const auto [outsideMarginA, outsideMarginB] = decouperPaire(source, coinA(), vraiHorsMarge);
    const bool okHorsMarge = cp.match(outsideMarginA, outsideMarginB, bas, m);
    verifier(!okHorsMarge && cp.getFailureReason().find("Increase the rail margin") != std::string::npos,
             "recouvrement réel 27 % hors marge -> false : " + cp.getFailureReason());
    // Le pic franc hors marge indique le recouvrement réel (pour le recalage des steps)
    const auto& picHorsMarge = cp.getOutOfMarginPeak();
    verifier(picHorsMarge && std::abs(picHorsMarge->overlapFraction - RECOUVREMENT_HORS_MARGE) < OVERLAP_TOLERANCE &&
                 picHorsMarge->peakRatio >= PhaseCorrelationNs::Parameters{}.minimumPeakRatio,
             format("getOutOfMarginPeak : recouvrement %.4f (vérité %.2f)",
                    picHorsMarge ? picHorsMarge->overlapFraction : -1.0, RECOUVREMENT_HORS_MARGE));
    PhaseCorrelationNs::Parameters margeLarge;
    margeLarge.railMargin = MARGE_ELARGIE;
    PhaseCorrelationMatcherClass cpMargeLarge(margeLarge);
    const bool okMargeLarge = cpMargeLarge.match(outsideMarginA, outsideMarginB, bas, m);
    verifier(okMargeLarge && cpMargeLarge.getFailureReason().empty() && !cpMargeLarge.getOutOfMarginPeak() && std::abs(m.translationX - vraiHorsMarge.x) < TOLERANCE_TRANSLATION &&
                 std::abs(m.translationY - vraiHorsMarge.y) < TOLERANCE_TRANSLATION,
             format("même paire, marge = 100 px : dx = %.3f, dy = %.3f (vérité %.3f, %.3f)", m.translationX, m.translationY,
                    vraiHorsMarge.x, vraiHorsMarge.y));
}

// Paramètres : nbPoints = 0 (translation seule) sur la paire A, B à `vrai`, puis valeurs invalides
void checkParameters(const cv::Mat& imageA, const cv::Mat& imageB, cv::Point2d vrai) {
    const PairContext bas{Direction::Bottom, static_cast<float>(RECOUVREMENT)};
    Matches m;
    // nbPoints = 0 : translation seule
    PhaseCorrelationNs::Parameters translationSeule;
    translationSeule.maximumPointCount = 0;
    PhaseCorrelationMatcherClass sansPoints(translationSeule);
    verifier(sansPoints.match(imageA, imageB, bas, m) && m.pointsInA.empty() && std::abs(m.translationY - vrai.y) < TOLERANCE_TRANSLATION,
             "nbPoints = 0 -> translation seule, aucun point");

    // Paramètres invalides : erreur de configuration, à la construction
    PhaseCorrelationNs::Parameters fenetreTropPetite;
    fenetreTropPetite.patchSize = 4;
    bool leve = false;
    try { PhaseCorrelationMatcherClass invalide(fenetreTropPetite); } catch (const std::invalid_argument&) { leve = true; }
    verifier(leve, "fenetre = 4 -> std::invalid_argument");
    PhaseCorrelationNs::Parameters fractionHorsDomaine;
    fractionHorsDomaine.minimumValidFraction = OUT_OF_RANGE_FRACTION;
    leve = false;
    try { PhaseCorrelationMatcherClass invalide(fractionHorsDomaine); } catch (const std::invalid_argument&) { leve = true; }
    verifier(leve, "fractionValideMin = 1.5 -> std::invalid_argument");
}

// Motif périodique : ses copies (tous les 75 px) sont hors de la marge du rail (50 px),
// seul le pic dans la marge est retenu
void checkPeriodicPattern(PhaseCorrelationMatcherClass& cp, const cv::Mat& source) {
    const double pas = COTE_TUILE * (1 - RECOUVREMENT);
    const PairContext bas{Direction::Bottom, static_cast<float>(RECOUVREMENT)};
    Matches m;
    const cv::Mat periodique = motifPeriodique(source.size());
    const cv::Point2d vraiPeriodique(5.0, pas + 20.0);
    const auto [periodicA, periodicB] = decouperPaire(periodique, coinA(), vraiPeriodique);
    const bool okPeriodique = cp.match(periodicA, periodicB, bas, m);
    verifier(okPeriodique && std::abs(m.translationX - vraiPeriodique.x) < PERIODIC_TOLERANCE &&
                 std::abs(m.translationY - vraiPeriodique.y) < PERIODIC_TOLERANCE,
             format("motif de période 75 px, vérité (5, 820) : dx = %.2f, dy = %.2f", m.translationX, m.translationY));
}

void testerCasLimites(const cv::Mat& source) {
    std::cout << "\n=== Cas limites ===\n";
    const double pas = COTE_TUILE * (1 - RECOUVREMENT);
    const cv::Point coinA(300, 400);
    const cv::Point2d vrai(7.373, pas + 12.8167);
    const auto [imageA, imageB] = decouperPaire(source, coinA, vrai);
    PhaseCorrelationMatcherClass cp;
    checkModifiedTiles(cp, imageA, imageB, vrai);
    checkImpossibleInputs(cp, imageA, imageB);
    checkOutsideRailMargin(cp, source);
    checkParameters(imageA, imageB, vrai);
    checkPeriodicPattern(cp, source);
}

// Précision sous-pixel sur des décalages fractionnaires répartis dans [0, 1[ : au facteur 10 (défaut, avec la
// parabole entre deux points de la grille) comme au facteur 100
void testerPrecisionSousPixel(const cv::Mat& source) {
    std::cout << "\n=== Précision sous-pixel ===\n";
    const double pas = COTE_TUILE * (1 - RECOUVREMENT);
    PhaseCorrelationNs::Parameters facteurFin;
    facteurFin.upsamplingFactor = FACTEUR_FIN;
    facteurFin.maximumPointCount = 0;
    PhaseCorrelationMatcherClass cp, cpFin(facteurFin);
    double pireDefaut = 0, pireFin = 0;
    for (int index = 0; index < NB_DECALAGES; ++index) {
        // Fractions 0,03 ; 0,16 ; 0,29… en x, 0,91 ; 0,78… en y : tous les écarts à la grille de 1/10 px
        const cv::Point2d vrai(RESIDU_PRECISION[0] + index * PAS_FRACTION, pas + RESIDU_PRECISION[1] - index * PAS_FRACTION);
        const auto [imageA, imageB] = decouperPaire(source, coinA(), vrai);
        Matches m, mFin;
        const PairContext bas{Direction::Bottom, static_cast<float>(RECOUVREMENT)};
        verifier(cp.match(imageA, imageB, bas, m) && cpFin.match(imageA, imageB, bas, mFin),
                 "match renvoie true : " + cp.getFailureReason());
        pireDefaut = std::max({pireDefaut, std::abs(m.translationX - vrai.x), std::abs(m.translationY - vrai.y)});
        pireFin = std::max({pireFin, std::abs(mFin.translationX - vrai.x), std::abs(mFin.translationY - vrai.y)});
    }
    std::cout << format("écart maximal : facteur 10 %.4f px, facteur 100 %.4f px\n", pireDefaut, pireFin);
    verifier(pireDefaut <= TOLERANCE_SOUS_PIXEL, format("facteur 10 : écart maximal %.4f px", pireDefaut));
    verifier(pireFin <= TOLERANCE_SOUS_PIXEL, format("facteur 100 : écart maximal %.4f px", pireFin));
}

// Tuiles de tailles différentes (tuile de bord recadrée) : B plus petite en travers du déplacement. Le dernier cas a
// une largeur première : les images sont recadrées à une taille rapide pour la DFT, l'origine doit rester juste.
void testerTaillesDifferentes(const cv::Mat& source) {
    std::cout << "\n=== Tailles différentes ===\n";
    const double pas = COTE_TUILE * (1 - RECOUVREMENT);
    const std::vector<std::tuple<std::string, cv::Point2d, cv::Size, Direction>> cas = {
        {"Right, B moins haute", {pas + RESIDUS_TAILLES[0][0], RESIDUS_TAILLES[0][1]}, {COTE_TUILE, COTE_REDUIT},
         Direction::Right},
        {"Bottom, B moins large", {RESIDUS_TAILLES[1][0], pas + RESIDUS_TAILLES[1][1]}, {COTE_REDUIT, COTE_TUILE},
         Direction::Bottom},
        {"Bottom, B de largeur première", {RESIDUS_TAILLES[2][0], pas + RESIDUS_TAILLES[2][1]}, {COTE_PREMIER, COTE_TUILE},
         Direction::Bottom},
    };
    PhaseCorrelationMatcherClass cp;
    for (const auto& [nom, vrai, tailleB, dir] : cas) {
        const auto [imageA, imageB] = decouperPaire(source, coinA(), vrai, tailleB);
        Matches m;
        const bool ok = cp.match(imageA, imageB, {dir, static_cast<float>(RECOUVREMENT)}, m);
        verifier(ok && std::abs(m.translationX - vrai.x) <= TOLERANCE_TRANSLATION &&
                     std::abs(m.translationY - vrai.y) <= TOLERANCE_TRANSLATION && !m.pointsInA.empty(),
                 nom + format(" : dx = %.4f, dy = %.4f (vérité %.4f, %.4f), ", m.translationX, m.translationY, vrai.x, vrai.y) +
                     std::to_string(m.pointsInA.size()) + " points " + cp.getFailureReason());
        // Même paire vue depuis B : résultat opposé
        Matches inverse;
        const bool okInverse = cp.match(imageB, imageA, {dir == Direction::Right ? Direction::Left : Direction::Top,
                                                         static_cast<float>(RECOUVREMENT)}, inverse);
        verifier(okInverse && std::abs(inverse.translationX + m.translationX) < ECART_NUL &&
                     std::abs(inverse.translationY + m.translationY) < ECART_NUL,
                 nom + " : la paire inversée donne la translation opposée");
    }
}

// Marge du rail plus petite que deux fois le lissage : le second pic ne peut pas être cherché hors du flanc du premier.
// La mesure est faite, et le saut du test est signalé.
void testerPetiteMarge(const cv::Mat& source) {
    std::cout << "\n=== Marge du rail de 4 px ===\n";
    const double pas = COTE_TUILE * (1 - RECOUVREMENT);
    const cv::Point2d vrai(RESIDU_PETITE_MARGE[0], pas + RESIDU_PETITE_MARGE[1]);
    const auto [imageA, imageB] = decouperPaire(source, coinA(), vrai);
    const PairContext bas{Direction::Bottom, static_cast<float>(RECOUVREMENT)};
    PhaseCorrelationNs::Parameters petiteMarge;
    petiteMarge.railMargin = MARGE_PETITE;
    PhaseCorrelationMatcherClass cpPetiteMarge(petiteMarge), cp;
    Matches m;
    verifier(cpPetiteMarge.match(imageA, imageB, bas, m) && std::abs(m.translationX - vrai.x) <= TOLERANCE_TRANSLATION &&
                 std::abs(m.translationY - vrai.y) <= TOLERANCE_TRANSLATION,
             "marge de 4 px : mesure juste " + cpPetiteMarge.getFailureReason());
    verifier(cpPetiteMarge.isAmbiguityTestSkipped(), "marge de 4 px : isAmbiguityTestSkipped");
    verifier(cp.match(imageA, imageB, bas, m) && !cp.isAmbiguityTestSkipped(), "marge par défaut : le second pic est contrôlé");
}

// Capteur 12 bits rangé en 16 bits : un reflet à 4095 est bien saturé, même si 4095 est loin de 65 535
void testerSaturation12Bits(const cv::Mat& source) {
    std::cout << "\n=== Saturation sur des données 12 bits ===\n";
    cv::Mat source12;
    source.convertTo(source12, CV_16U, PASSAGE_12_BITS);
    const double pas = COTE_TUILE * (1 - RECOUVREMENT);
    const cv::Point2d vrai(RESIDU_12_BITS[0], pas + RESIDU_12_BITS[1]);
    const auto [imageA, imageB] = decouperPaire(source12, coinA(), vrai);
    const PairContext bas{Direction::Bottom, static_cast<float>(RECOUVREMENT)};
    PhaseCorrelationMatcherClass cp;
    Matches m;
    verifier(cp.match(imageA, imageB, bas, m) && std::abs(m.translationY - vrai.y) <= TOLERANCE_TRANSLATION,
             "12 bits sans reflet : mesure juste " + cp.getFailureReason());
    // Comme le cas limite 16 bits : bande de B saturée à 80 %, moins de 25 % de pixels exploitables
    cv::Mat imageBSaturee = imageB.clone();
    imageBSaturee.rowRange(0, COTE_TUILE / 2).colRange(0, static_cast<int>(COTE_TUILE * PART_SATUREE))
        .setTo(cv::Scalar::all(MAXIMUM_12_BITS));
    verifier(!cp.match(imageA, imageBSaturee, bas, m) &&
                 cp.getFailureReason().find("not enough common content") != std::string::npos,
             "bande de B saturée à 80 % (4095) -> false : " + cp.getFailureReason());
}

// Plafond de saturation : seule une plaque au maximum d'un capteur (4095 en 12 bits, 65 535 en 16 bits) est retirée.
// Une plaque claire qui n'atteint pas ce plafond (papier blanc, ciel) reste une donnée, même si c'est le plus clair
// de la bande.
void testerPlafondSaturation(const cv::Mat& source) {
    std::cout << "\n=== Plafond de saturation ===\n";
    cv::Mat source12;
    source.convertTo(source12, CV_16U, PASSAGE_12_BITS_SOMBRE);   // texture sous 2000 : la plaque est le plus clair
    const cv::Rect plaque(COTE_TUILE / 2, COTE_TUILE - COTE_PLAQUE - COTE_PLAQUE / 2, COTE_PLAQUE, COTE_PLAQUE);
    const std::vector<std::tuple<std::string, cv::Mat, int, bool>> cas = {
        {"12 bits, plaque à 4095", source12, MAXIMUM_12_BITS, true},
        {"12 bits, plaque à 3000", source12, CLAIR_12_BITS, false},
        {"16 bits, plaque à 65535", source, MAXIMUM_16_BITS, true},
        {"16 bits, plaque à 60000", source, CLAIR_16_BITS, false},
    };
    for (const auto& [nom, image, valeur, retiree] : cas) {
        cv::Mat imageA = image(cv::Rect(coinA(), cv::Size(COTE_TUILE, COTE_TUILE))).clone();
        imageA(plaque).setTo(cv::Scalar::all(valeur));
        const cv::Mat imageB = image(cv::Rect(coinA() + cv::Point(0, COTE_TUILE - COTE_PLAQUE * 2), imageA.size())).clone();
        const auto pair = PhaseCorrelationNs::PreparationClass::orientPair(imageA, imageB,
                                                                           {Direction::Bottom, static_cast<float>(RECOUVREMENT)});
        const auto strips = pair ? PhaseCorrelationNs::PreparationClass::extractNominalStrips(*pair, RECOUVREMENT, {})
                                 : std::nullopt;
        if (!strips) {
            verifier(false, nom + " : bandes non extraites");
            continue;
        }
        const cv::Mat validMask = PhaseCorrelationNs::PreparationClass::computeValidMask(strips->stripA);
        const auto emptyCount = static_cast<int>(validMask.total()) - cv::countNonZero(validMask);
        verifier(retiree ? emptyCount >= plaque.area() : emptyCount == 0,
                 nom + " : " + std::to_string(emptyCount) + (retiree ? " px retirés (plaque saturée)" : " px retirés (aucun attendu)"));
    }
}

// Plafond pris sur la tuile entière, pas sur la bande : la bande du bas d'une tuile 16 bits est sombre, avec une plage
// plate à 4095 sur 80 % de sa largeur (le plus clair de la bande). Le reste de la tuile monte plus haut : ce n'est pas
// un capteur 12 bits, la plage reste une donnée.
void testerPlafondTuileEntiere(const cv::Mat& source) {
    std::cout << "\n=== Plafond pris sur la tuile entière ===\n";
    cv::Mat imageA = source(cv::Rect(coinA(), cv::Size(COTE_TUILE, COTE_TUILE))).clone();
    const int debutBande = static_cast<int>(std::lround(COTE_TUILE * (1 - RECOUVREMENT)));
    cv::Mat bande = imageA.rowRange(debutBande, COTE_TUILE);   // en-tête : écrire dans bande modifie imageA
    cv::Mat bandeSombre;
    bande.convertTo(bandeSombre, CV_16U, PASSAGE_12_BITS_SOMBRE);   // bande sous 2000
    bandeSombre.colRange(0, static_cast<int>(COTE_TUILE * PART_SATUREE)).setTo(cv::Scalar::all(MAXIMUM_12_BITS));
    bandeSombre.copyTo(bande);
    const cv::Mat imageB = source(cv::Rect(coinA() + cv::Point(0, debutBande), imageA.size())).clone();
    const auto pair = PhaseCorrelationNs::PreparationClass::orientPair(imageA, imageB,
                                                                       {Direction::Bottom, static_cast<float>(RECOUVREMENT)});
    const auto strips = pair ? PhaseCorrelationNs::PreparationClass::extractNominalStrips(*pair, RECOUVREMENT, {})
                             : std::nullopt;
    if (!strips) {   // pas d'ASSERT_TRUE : clang-tidy ne voit pas qu'il arrête le test (bugprone-unchecked-optional-access)
        verifier(false, "bandes non extraites : la plage à 4095 a été prise pour une saturation");
        return;
    }
    const cv::Mat validMask = PhaseCorrelationNs::PreparationClass::computeValidMask(strips->stripA);
    EXPECT_EQ(cv::countNonZero(validMask), static_cast<int>(validMask.total())) << "pixels de la plage retirés";
}

// B moins haute dans le sens du déplacement (tuile de bord recadrée) : l'épaisseur de la bande nominale est une part de
// A, comme le recouvrement que mesurent overlap-estimation et le recalage, et non de la plus petite des deux tuiles.
void testerEpaisseurBandeNominale(const cv::Mat& source) {
    std::cout << "\n=== Épaisseur de la bande nominale, B moins haute ===\n";
    const int debutB = static_cast<int>(std::lround(COTE_TUILE * (1 - RECOUVREMENT)));
    const cv::Mat imageA = source(cv::Rect(coinA(), cv::Size(COTE_TUILE, COTE_TUILE)));
    const cv::Mat imageB = source(cv::Rect(coinA() + cv::Point(0, debutB), cv::Size(COTE_TUILE, COTE_TUILE / 2)));
    const auto pair = PhaseCorrelationNs::PreparationClass::orientPair(imageA, imageB,
                                                                       {Direction::Bottom, static_cast<float>(RECOUVREMENT)});
    const auto strips = pair ? PhaseCorrelationNs::PreparationClass::extractNominalStrips(*pair, RECOUVREMENT, {})
                             : std::nullopt;
    if (!strips) {
        verifier(false, "bandes non extraites");
        return;
    }
    EXPECT_EQ(strips->stripA.rows, COTE_TUILE - debutB);
}

// Deuxième passe : le second pic est contrôlé comme à la première, même quand celle-ci a été faite ailleurs
// (estimatedTranslation fournie par overlap-estimation). Motif de 30 px mêlé d'un peu de texture, position fournie
// fausse d'une période : à ±4 px, le pic du motif seul est franc, mais le vrai pic, 30 px plus loin et dans la marge du
// rail (50 px), est plus haut. Avant ce contrôle, la mesure fausse d'une période était acceptée.
void testerSecondPicDeuxiemePasse(const cv::Mat& source) {
    std::cout << "\n=== Second pic en deuxième passe ===\n";
    cv::Mat melange;
    cv::addWeighted(motifPeriodique(source.size(), PERIODE_COURTE), PART_MOTIF, source, 1 - PART_MOTIF, 0, melange);
    const double pas = COTE_TUILE * (1 - RECOUVREMENT);
    const cv::Point2d vrai(RESIDU_MOTIF[0], pas + RESIDU_MOTIF[1]);
    const auto [imageA, imageB] = decouperPaire(melange, coinA(), vrai);
    PhaseCorrelationMatcherClass cp;
    Matches m;
    const cv::Point2d faussePeriode = vrai + cv::Point2d(0, PERIODE_COURTE);
    const bool ok = cp.match(imageA, imageB, {Direction::Bottom, static_cast<float>(RECOUVREMENT), faussePeriode}, m);
    verifier(!ok && cp.getFailureReason().find("second pass: ambiguous") != std::string::npos,
             format("position fournie fausse d'une période (dy = %.2f) -> false : ", m.translationY) + cp.getFailureReason());
    // Position juste : la mesure passe
    verifier(cp.match(imageA, imageB, {Direction::Bottom, static_cast<float>(RECOUVREMENT), vrai}, m) &&
                 std::abs(m.translationY - vrai.y) <= TOLERANCE_TRANSLATION,
             "position fournie juste -> true : " + cp.getFailureReason());
}

TEST(PhaseCorrelation, QuatreDirections) { testerDirections("texture générée", textureGeneree({COTE_SOURCE, COTE_SOURCE}, 1)); }
TEST(PhaseCorrelation, DeuxPasses) { testerDeuxPasses(textureGeneree({COTE_SOURCE, COTE_SOURCE}, 3)); }
TEST(PhaseCorrelation, CasLimites) { testerCasLimites(textureGeneree({COTE_SOURCE, COTE_SOURCE}, 2)); }
TEST(PhaseCorrelation, PrecisionSousPixel) { testerPrecisionSousPixel(textureGeneree({COTE_SOURCE, COTE_SOURCE}, GRAINE_PRECISION)); }
TEST(PhaseCorrelation, TaillesDifferentes) { testerTaillesDifferentes(textureGeneree({COTE_SOURCE, COTE_SOURCE}, GRAINE_TAILLES)); }
TEST(PhaseCorrelation, PetiteMarge) { testerPetiteMarge(textureGeneree({COTE_SOURCE, COTE_SOURCE}, GRAINE_PETITE_MARGE)); }
TEST(PhaseCorrelation, Saturation12Bits) { testerSaturation12Bits(textureGeneree({COTE_SOURCE, COTE_SOURCE}, GRAINE_12_BITS)); }
TEST(PhaseCorrelation, PlafondSaturation) { testerPlafondSaturation(textureGeneree({COTE_SOURCE, COTE_SOURCE}, GRAINE_12_BITS)); }
TEST(PhaseCorrelation, PlafondTuileEntiere) { testerPlafondTuileEntiere(textureGeneree({COTE_SOURCE, COTE_SOURCE}, GRAINE_12_BITS)); }
TEST(PhaseCorrelation, EpaisseurBandeNominale) { testerEpaisseurBandeNominale(textureGeneree({COTE_SOURCE, COTE_SOURCE}, GRAINE_TAILLES)); }
TEST(PhaseCorrelation, SecondPicDeuxiemePasse) { testerSecondPicDeuxiemePasse(textureGeneree({COTE_SOURCE, COTE_SOURCE}, GRAINE_MOTIF)); }

}
