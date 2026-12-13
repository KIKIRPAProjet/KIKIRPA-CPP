// include/backend/algorithms/seamline/graph_cut/graph_cut_seam_finder.h
#pragma once

#include "core/data/algorithm_types.h"

#include <cstdint>
#include <limits>
#include <opencv2/core/mat.hpp>   // Pour cv::Mat, cv::UMat
#include <opencv2/core/types.hpp> // Pour cv::Size, cv::Point, cv::Rect
#include <string>
#include <vector>

namespace GraphCutNs {

    // Étiquette d'un pixel couvert par aucune tuile : la carte de provenance réduite est sur 16 bits (65534 tuiles max).
    constexpr std::uint16_t NO_TILE = std::numeric_limits<std::uint16_t>::max();

    // Géométrie pleine résolution des tuiles (une entrée par tuile).
    struct FullResolutionGeometry {
        const std::vector<cv::Size>& tileSizes;
        const std::vector<cv::Point>& originalCorners;
    };

    // Tuiles réduites de `scale` : ce que lit la coupe de graphe. Les masques sont mis à jour sur place.
    struct ReducedGrid {
        double scale;
        const std::vector<cv::Point>& cornersSmall;
        std::vector<cv::UMat>& masksUmatSmall;
    };

    // Informations optionnelles des tuiles : pyramides et correction d'intensité.
    struct TileSourceOptions {
        std::vector<std::string> pyramidPaths;
        std::vector<double> gains;
        double fieldStrength = 0.0;
        std::vector<int> isolatedTileIndices;
    };

    // Segment horizontal (RLE) d'une couture raffinée en pleine résolution, dans le repère de la mosaïque.
    struct RefinedRowSpan {
        int y = 0;
        int xBegin = 0;
        int xEnd = 0;
        std::uint16_t tileIndex = NO_TILE;
    };

    // Couture raffinée entre deux tuiles dans un couloir étroit en pleine résolution (aucune carte globale).
    struct RefinedPairCut {
        std::uint16_t tileIndexA = NO_TILE;
        std::uint16_t tileIndexB = NO_TILE;
        cv::Rect region;
        std::vector<RefinedRowSpan> spans;
    };

    // Entrées pour le raffinement local en pleine résolution des coutures issues de la carte réduite.
    struct SeamRefineRequest {
        const std::vector<std::string>& tilePaths;
        const FullResolutionGeometry& fullResolution;
        const cv::Mat& smallLabelMap;
        double gridScale = 1.0;
        cv::Point smallOrigin{0, 0};   // position du pixel (0, 0) de smallLabelMap dans la grille réduite
    };

    // Couture entre deux tuiles dont le raffinement pleine résolution a été abandonné : son tracé reste celui de la
    // grille réduite (en escalier de 1 / échelle pixels).
    struct SkippedSeam {
        int tileIndexA = 0;
        int tileIndexB = 0;
        std::string reason;
    };

    // Bilan du raffinement des coutures du dernier calcul.
    struct SeamRefinementReport {
        int refinedSeamCount = 0;
        std::vector<SkippedSeam> skippedSeams;
    };

    // Résultat de la vérification du pavage
    struct SeamCheck {
        bool isExactTiling = false;      // les polygones redessinés couvrent exactement les tuiles sans chevauchement
        std::int64_t differentPixelCount = 0;
        std::int64_t overlapPixelCount = 0;    // pixels dessinés par deux territoires (doit valoir 0)
        std::int64_t gapPixelCount = 0;        // pixels couverts par une tuile mais attribués à aucune (doit valoir 0)
        std::int64_t fallbackPixelCount = 0;   // pixels réattribués à une tuile voisine (arrondis de la grille réduite)
        int polygonCount = 0;
        int holeCount = 0;
        std::int64_t vertexCount = 0;
    };

    class GraphCutSeamFinderClass {

        public:
            // Optionnel : fournit les chemins des pyramides et la correction d'intensité (gain, fieldStrength).
            void setTileSourceOptions(TileSourceOptions options);

            // Coupe de graphe d'OpenCV (COST_COLOR) appliquée paire par paire à échelle réduite.
            // Produit la carte de provenance réduite `smallLabelMap` en CV_16U (NO_TILE = aucune tuile).
            // Aucune matrice pleine résolution n'est allouée.
            bool computeSeamline(const std::vector<std::string>& tilePaths,
                                 const FullResolutionGeometry& fullResolution,
                                 ReducedGrid& reducedGrid,
                                 cv::Mat& smallLabelMap);

            // Affine localement en pleine résolution chaque couture entre tuiles voisines dans un couloir étroit
            // (± 4 px à l'échelle réduite) avec cost_map + Dijkstra, en réutilisant les gains et fieldStrength.
            // Les coutures affinées et celles abandonnées (avec leur cause) sont comptées dans getRefinementReport().
            std::vector<RefinedPairCut> refineSeams(const SeamRefineRequest& request);

            // Calcule directement les territoires sans matérialiser de carte globale (ni pleine résolution, ni
            // carte réduite géante sur les canevas épars). Gère les composantes connexes et les grands canevas
            // bloc par bloc. Atomique pour l'état de l'appelant : en cas d'échec, `territories` est vide et les
            // masques de `reducedGrid` ne sont pas modifiés, ce qui permet de réessayer avec la même grille ; ils ne
            // changent qu'une fois toutes les composantes réussies.
            bool computeTerritories(const std::vector<std::string>& tilePaths,
                                    const FullResolutionGeometry& fullResolution,
                                    ReducedGrid& reducedGrid,
                                    std::vector<DataNs::TileTerritory>& territories);

            // Extrait les polygones pleine résolution (trous compris, RETR_CCOMP) directement depuis la carte réduite
            // `smallLabelMap` et le facteur d'échelle `scale` : un masque de la taille d'une tuile à la fois, rempli
            // par blocs de BLOCK_SIZE, jamais de carte de la taille de la mosaïque. Un territoire a un polygone par
            // région connexe. Renseigne getFallbackPixelCount().
            std::vector<DataNs::TileTerritory> extractPolygons(
                const cv::Mat& smallLabelMap,
                const std::vector<cv::Rect>& tileRects,
                double scale = 1.0,
                const std::vector<RefinedPairCut>& refinedCuts = {});

            // Vérifie le pavage des territoires par blocs de DataNs::BLOCK_SIZE (aucune allocation pleine mosaïque).
            SeamCheck verifyTiling(const std::vector<DataNs::TileTerritory>& territories,
                                   const std::vector<cv::Rect>& tileRects) const;

            // Cause du dernier échec de computeSeamline() / computeTerritories() ; vide si le dernier appel a réussi.
            const std::string& getErrorMessage() const {
                return errorMessage;
            }

            // Pixels pleine résolution dont la tuile lue sur la grille réduite ne les couvre pas, réattribués à la
            // tuile couvrante la plus proche (arrondis de la grille réduite). Renseigné par extractPolygons() et
            // computeTerritories().
            std::int64_t getFallbackPixelCount() const {
                return fallbackPixelCount;
            }

            // Coutures affinées et abandonnées par refineSeams() ou computeTerritories() (indices de tuiles de l'appel).
            const SeamRefinementReport& getRefinementReport() const {
                return refinementReport;
            }

        private:
            TileSourceOptions sourceOptions;
            std::int64_t fallbackPixelCount = 0;
            SeamRefinementReport refinementReport;
            std::string errorMessage;

    };

}
