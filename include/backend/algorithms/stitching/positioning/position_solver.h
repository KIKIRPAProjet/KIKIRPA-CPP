// include/backend/algorithms/stitching/positioning/position_solver.h
#pragma once

#include <opencv2/core/types.hpp>

#include <cstddef>
#include <utility>
#include <vector>

namespace PositioningNs {

    // Mesure d'une paire : translation = position B − position A (coin haut-gauche de B dans le repère de A), en pixels.
    struct RelativeTilePosition {
        std::size_t tileIndexA = 0;
        std::size_t tileIndexB = 0;
        cv::Point2d translation;
        // Confiance de la mesure (fini, > 0) : poids de la paire dans les moindres carrés. Seul le rapport entre les
        // poids compte ; 1 pour toutes les paires redonne l'ajustement à poids égaux.
        double weight = 1.0;
        // false : mesure jamais retirée ni dépondérée par Huber (paire saisie à la main) ; si elle contredit les
        // autres, elle est gardée telle quelle et c'est à l'appelant de le signaler.
        bool isRejectable = true;
    };

    // Valeurs par défaut de l'ajustement robuste : l'erreur d'une bonne paire reste sous 1 à 2 px ; une paire décalée
    // d'une période de motif ou d'un pas de rail l'est de dizaines de pixels.
    inline constexpr int DEFAULT_HUBER_ITERATIONS = 10;
    inline constexpr double DEFAULT_HUBER_THRESHOLD_PIXELS = 2.5;
    inline constexpr double DEFAULT_REJECTION_THRESHOLD_PIXELS = 10.0;

    // Réglages de l'ajustement robuste, en pixels de pleine résolution.
    struct RobustSolverSettings {
        // Résolutions repondérées (IRLS) après la première ; 0 = moindres carrés pondérés simples.
        int huberIterations = DEFAULT_HUBER_ITERATIONS;
        // Au-delà de ce résidu, le poids d'une paire est multiplié par seuil / résidu (Huber) ; en deçà, il est gardé.
        double huberThresholdPixels = DEFAULT_HUBER_THRESHOLD_PIXELS;
        // Résidu au-delà duquel une paire fausse est cherchée et retirée, puis tout est recalculé sans elle.
        double rejectionThresholdPixels = DEFAULT_REJECTION_THRESHOLD_PIXELS;
    };

    struct PositionSolution {
        // Composante (tuiles reliées par des paires gardées) de chaque tuile : 0 = celle de la référence, puis 1, 2…
        // dans l'ordre de leur plus petit indice de tuile.
        std::vector<std::size_t> components;
        std::vector<bool> connected;   // components[i] == 0 : tuile reliée à la référence
        // Position de chaque tuile dans le repère de sa composante : la référence est en (0, 0) ; une autre composante
        // a sa tuile de plus petit indice en (0, 0) (voir placeComponentsOnGrid pour la ramener dans le repère commun).
        std::vector<cv::Point2d> positions;
        std::vector<bool> rejected;    // une entrée par mesure, dans l'ordre de offsets : true = paire retirée
    };

    // Ajuste toutes les contraintes B − A simultanément, par moindres carrés pondérés (matrice normale, Cholesky),
    // rendus robustes par une IRLS de Huber. Tant qu'un résidu dépasse settings.rejectionThresholdPixels, la paire dont
    // le retrait ferait le plus baisser l'erreur totale est retirée, et le calcul est refait sans elle.
    // Une paire n'est retirée que si son écart la désigne : jamais si elle n'est pas isRejectable, ni si cela sépare une
    // composante en deux, ni si une autre paire rejetable ferme exactement les mêmes boucles qu'elle (boucle unique,
    // tuile de coin : l'écart ne dit pas laquelle est fausse). Ce conflit est alors mis de côté pendant la recherche, pour
    // ne pas accuser une paire juste à sa place, et son écart reste réparti dans la solution. Les composantes de
    // solution.components sont celles du graphe complet des mesures.
    // Lève std::invalid_argument si les indices, les mesures, les poids ou les réglages sont invalides, et
    // std::runtime_error si la résolution échoue.
    PositionSolution solveRelativePositions(std::size_t tileCount, const std::vector<RelativeTilePosition>& offsets,
                                            std::size_t referenceIndex = 0, const RobustSolverSettings& settings = {});

    // Ramène chaque composante autre que celle de la référence dans le repère commun, d'après la grille nominale :
    // sa translation est la moyenne de ce que prédisent ses voisines de grille déjà placées
    // (position de la voisine + écart nominal), en partant de la composante de référence. Une composante sans voisine
    // placée est alignée sur la grille nominale, recalée par le décalage moyen de la composante de référence, puis la
    // propagation reprend depuis elle.
    // nominalPositions : position nominale de chaque tuile ; gridNeighbours : couples de tuiles voisines dans la grille.
    // La forme interne de chaque composante (ses propres paires) est gardée ; components et connected ne changent pas.
    // Lève std::invalid_argument si les tailles ou les indices sont faux.
    void placeComponentsOnGrid(PositionSolution& solution, const std::vector<cv::Point2d>& nominalPositions,
                               const std::vector<std::pair<std::size_t, std::size_t>>& gridNeighbours);

}
