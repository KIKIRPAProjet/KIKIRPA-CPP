// include/backend/core/io/pyramidal_tiff_reader.h
#pragma once

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <tiffio.h>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#include <cstdint>

namespace IONs {

    struct PyramidViewportRegion {
        int level = 0;                           // niveau lu, 0 = résolution d'origine
        cv::Rect region;                         // rectangle lu dans les coordonnées de `level`
        cv::Rect2d fullResolutionRegion;         // rectangle couvert, dans le niveau 0
        cv::Mat pixels;                          // pixels correspondant à `region`
    };

    struct TileHeader {
        // Dimensions après application de l'orientation TIFF,
        // telles qu'elles seront produites par le décodage de l'import.
        int width = 0;
        int height = 0;
        int type = 0;
    };

    // Lecteur d'un TIFF pyramidal produit par createPyramidalTiledTiff.
    // Chaque lecture ouvre et ferme le fichier afin que les appels restent indépendants.
    class PyramidalTiffReaderClass {

        public:
            explicit PyramidalTiffReaderClass(std::filesystem::path tiffPath);

            // Lit l'intégralité d'un niveau donné de la pyramide (0 = pleine résolution, 1 = 1/2, etc.).
            bool readLevel(
                int level,
                cv::Mat& output,
                std::string& errorMessage,
                int* fileLevelCount = nullptr
            ) const;

            // Récupère les dimensions d'un niveau donné.
            bool getLevelDimensions(
                int level,
                int& width, // NOLINT(bugprone-easily-swappable-parameters)
                int& height,
                std::string& errorMessage,
                int* fileLevelCount = nullptr
            ) const;

            // Nombre total de niveaux dans la pyramide (1 si non pyramidal).
            int getLevelCount() const;

            // Inspecte les tailles décompressées sans lire les pixels.
            bool regionBlocksFit(std::uint64_t maxBytes, bool allLevels) const;

            // Dimensions des niveaux présents dans le TIFF, du niveau 0 aux niveaux réduits.
            bool readPyramidDimensions(
                std::vector<cv::Size>& dimensions,
                std::string& errorMessage
            ) const;

            // Lit la zone visible. origin est en pixels pleine résolution; viewportSize est en
            // pixels écran; zoomPercent est un facteur d'affichage (100 = 1 pixel source par
            // pixel écran). Une partie du viewport hors image est tronquée.
            // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
            bool readViewport(
                const cv::Point2d& origin,
                const cv::Size& viewportSize,
                double zoomPercent,
                PyramidViewportRegion& output,
                std::string& errorMessage
            ) const;

            // `region` est exprimée dans le repère du niveau demandé et doit y être entièrement contenue.
            // `output` reçoit exactement ses dimensions et son type.
            // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
            bool readRegion(
                int level,
                const cv::Rect& region,
                cv::Mat& output,
                std::string& errorMessage,
                int* fileLevelCount = nullptr
            ) const;

            // Récupère le profil ICC (si présent) et les échelles de résolution (X et Y).
            // Laisse scaleX et scaleY à 1.0 et iccProfile vide si non trouvés, mais renvoie true.
            // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
            bool readMetadata(
                std::vector<uint8_t>& iccProfile,
                double& scaleX,
                double& scaleY,
                std::string& errorMessage
            ) const;

            // Valide l'en-tête du niveau 0 sans décoder les pixels.
            // La lisibilité complète des pixels sera vérifiée pendant leur lecture.
            bool readHeader(TileHeader& header, std::string& errorMessage) const;

        private:
            std::filesystem::path tiffPath;

            // Méthodes propres à readMetadata
            void extractResolution(TIFF* tiffFile, double& scaleX, double& scaleY) const;
            void extractIccProfile(TIFF* tiffFile, std::vector<uint8_t>& iccProfile) const;
    };

    // Session de lecture persistante sur un TIFF pyramidal (mono-thread) : ouvre le descripteur une seule fois,
    // conserve le niveau courant positionné et réutilise le tampon de décodage de bloc entre les appels readRegion().
    class PyramidalTiffSessionClass {

        public:
            explicit PyramidalTiffSessionClass(std::filesystem::path tiffPath);
            ~PyramidalTiffSessionClass();
            PyramidalTiffSessionClass(const PyramidalTiffSessionClass&) = delete;
            PyramidalTiffSessionClass& operator=(const PyramidalTiffSessionClass&) = delete;
            PyramidalTiffSessionClass(PyramidalTiffSessionClass&&) noexcept;
            PyramidalTiffSessionClass& operator=(PyramidalTiffSessionClass&&) noexcept;

            bool open(std::string& errorMessage);
            void close();
            bool isOpen() const;

            bool readRegion(int level, const cv::Rect& region, cv::Mat& output, std::string& errorMessage);
            bool readPyramidDimensions(std::vector<cv::Size>& dimensions, std::string& errorMessage);

        private:
            struct Implementation;
            std::unique_ptr<Implementation> implementation;
    };

}
