// include/backend/steps/fusion_step.h
#pragma once

#include "core/data/algorithm_types.h"
#include "core/step/step.h"

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace StepsNs {

    using Json = StepNs::Json;

    struct FusionInput {
        // Dossier de cache du projet (core/io/work_directory.h) : les trois TIFF vont dans <cacheDirectory>/mosaic.
        // Vide : <travail>/.cache/_default/mosaic. Jamais à côté des images.
        std::string cacheDirectory;
    };

    // Sortie du step : la description de la mosaïque écrite sur disque, et sa clé et son type dans le DataStore.
    struct FusionOutput {
        std::string key = "mosaic";
        DataNs::Mosaic value;
        std::string type = "Mosaic";
    };

    // Un polygone du territoire d'une tuile (contour extérieur et trous, dans le repère de la mosaïque), avec son
    // rectangle englobant : un polygone loin du bloc n'est pas dessiné.
    struct TerritoryPolygon {
        std::vector<cv::Point> outline;
        std::vector<std::vector<cv::Point>> holes;
        cv::Rect boundingBox;
    };

    // Une tuile placée dans la mosaïque, avec tout ce qu'il faut pour en tirer les pixels d'un bloc.
    struct PlacedTile {
        int tileId = 0;                         // TileClass::getId(), écrit dans la provenance
        std::filesystem::path sourcePath;       // image de l'œuvre : elle porte le niveau 0 quand elle sait le servir
        std::filesystem::path tiffPath;         // TIFF pyramidal de la tuile ; seul le niveau 0 est lu
        bool levelZeroInSource = false;         // décidé une fois par tuile, pas à chaque bloc
        cv::Rect mosaicRect;                    // place de la tuile dans la mosaïque (repère des territoires)
        double gain = 1.0;                      // correction : pixels divisés par gain · exp(fieldStrength · r²)
        double fieldStrength = 0.0;
        std::vector<TerritoryPolygon> territory;
        cv::Mat artworkMask;                    // repère local réduit, 255 = contenu valide
        std::vector<std::uint8_t> iccProfile;
    };

    // Tuiles placées et dimensions de la mosaïque, dans le repère des territoires (DataNs::computeMosaicCorners).
    struct FusionContext {
        std::vector<PlacedTile> tiles;
        cv::Size canvasSize;
        std::vector<std::uint8_t> iccProfile;    // profil de la mosaïque ; vide : mosaïque non étiquetée
        Json warnings = Json::array();           // { file, reason }, comme import : lus par l'interface
        std::filesystem::path metadataSource;    // résolution physique de la première tuile
    };

    // Chemins des trois TIFF que `fusion` écrit dans `directory` : image, provenance et masque. L'interface s'en sert
    // pour retrouver la provenance et le masque à côté de l'image de la mosaïque.
    DataNs::Mosaic mosaicCachePaths(const std::filesystem::path& directory, cv::Size canvasSize = {});

    // Calcule le bloc `blockRect` de la mosaïque : chaque pixel prend les détails de la tuile dont le territoire le
    // contient, corrigée en intensité et convertie en RGB 16 bits. Dans une bande de 24 pixels de chaque côté des
    // contacts entre territoires, seule la basse fréquence de luminance est fondue. Ne lit, dans le TIFF de chaque
    // tuile, que les régions utiles au bloc et à son halo. Pixel sans territoire : image et provenance à 0, masque à
    // 0. Lève std::runtime_error si un TIFF ne peut pas être lu.
    DataNs::CompositeBlock renderBlock(const cv::Rect& blockRect, const FusionContext& context);

    // Assemblage : écrit la mosaïque pleine résolution bloc par bloc (DataNs::BLOCK_SIZE), sans jamais la garder en
    // mémoire. Chaque bloc est calculé par renderBlock (avec un halo pour le fondu local) puis écrit aussitôt dans
    // trois TIFF tuilés (image RGB 16 bits, provenance 16 bits, masque 8 bits) avec IONs::TiledTiffWriterClass. Le
    // DataStore ne reçoit que leurs chemins.
    //
    // Nom : "fusion". Paramètre : cacheDirectory (string ; les TIFF vont dans <cacheDirectory>/mosaic,
    // vide = <travail>/.cache/_default/mosaic).
    // Entrées : "Tiles" ("tiles"), "Positions" ("positions"), "Territories" ("territories") ; "intensityCorrection"
    // est appliquée si un step précédent l'a produite (lue sans être déclarée : le moteur n'a pas d'entrée facultative).
    // Sortie : "Mosaic" ("mosaic").
    class FusionStepClass : public StepNs::StepClass {

        public:
            explicit FusionStepClass(const FusionInput& initialInput = {});
            bool execute() override;
            // Empreinte des trois TIFF produits : le step est refait si l'un d'eux disparaît ou change. Leur dossier
            // ne dépend que de cacheDirectory : elle est connue même avant le premier execute().
            Json externalInputsFingerprint() const override;
            const FusionOutput& getOutput() const { return output; }

        private:
            FusionOutput output;

    };

}
