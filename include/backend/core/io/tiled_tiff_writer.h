// include/backend/core/io/tiled_tiff_writer.h
#pragma once

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <tiff.h>
#include <tiffio.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace IONs {

    struct TiffResolution {
        double horizontal = 0.0;
        double vertical = 0.0;
        std::uint16_t unit = RESUNIT_NONE;
        std::uint16_t orientation = ORIENTATION_TOPLEFT;
    };

    // Tags physiques inchangés par un recadrage ; aucune résolution inventée si le fichier n'en porte pas.
    TiffResolution readTiffResolution(const std::filesystem::path& path);
    // Pour les pixels réorientés à l'import : les orientations 5–8 échangent les axes physiques.
    TiffResolution readDecodedTiffResolution(const std::filesystem::path& path);

    enum class TiffCompression : std::uint8_t { None, Lzw, Deflate, Zstd };

    // Étape de l'écriture d'un TIFF depuis une mosaïque existante.
    enum class TiffExportPhase : std::uint8_t {
        BaseImage,
        Pyramid
    };

    // Pourcentage global des blocs traités et phase en cours.
    // Le callback est exécuté sur le thread d'export.
    using TiffExportProgress =
        std::function<void(int, TiffExportPhase)>;
    struct TiledTiffOptions {
        TiffCompression compression = TiffCompression::Deflate;
        int deflateQuality = 1;
        std::vector<std::uint8_t> iccProfile;
        TiffResolution resolution;
        int pyramidLevelCount = 1;
        bool replaceExisting = true;
        std::string imageDescription;
        std::string dateTime;
        std::string artist;
        std::string copyright;
        std::string cameraMake;
        std::string cameraModel;
        TiffExportProgress progress;
    };

    // Écrit une image pleine résolution dans un TIFF tuilé, bloc par bloc, sans jamais l'avoir entière en mémoire.
    // Blocs de DataNs::BLOCK_SIZE pixels de côté, compression sélectionnée (Deflate par défaut) et prédicteur
    // horizontal quand il est pris en charge, TIFF classique ou BigTIFF selon la taille estimée.
    //
    // Utilisation : open(), writeBlock() une fois par bloc de la grille, dans n'importe quel ordre, puis close().
    // Le fichier est écrit sous un nom temporaire à côté de la destination, et renommé par close() seulement :
    // une destination existante n'est remplacée que par un fichier complet. Si close() n'a pas abouti (erreur, ou
    // objet détruit avant), le fichier temporaire est supprimé.
    //
    // Mémoire : un bloc (BLOCK_SIZE² pixels), quelle que soit la taille de l'image.
    class TiledTiffWriterClass {

        public:
            TiledTiffWriterClass() = default;
            // Ferme le fichier et supprime le temporaire si close() n'a pas réussi.
            ~TiledTiffWriterClass();
            TiledTiffWriterClass(const TiledTiffWriterClass&) = delete;
            TiledTiffWriterClass& operator=(const TiledTiffWriterClass&) = delete;
            TiledTiffWriterClass(TiledTiffWriterClass&&) = delete;
            TiledTiffWriterClass& operator=(TiledTiffWriterClass&&) = delete;

            // Prépare l'écriture de `outputPath`, image de `imageSize` pixels et de type OpenCV `imageType`.
            // Types acceptés : CV_8U ou CV_16U, 1 canal (niveaux de gris), 3 canaux RGB ou 4 canaux RGBA,
            // écrits dans l'ordre reçu (pas en BGR d'OpenCV).
            // Crée le dossier de destination si besoin. Renvoie false avec la cause dans errorMessage.
            bool open(const std::filesystem::path& outputPath, cv::Size imageSize, int imageType,
                      std::string& errorMessage);

            void setOptions(TiledTiffOptions writerOptions) { options = std::move(writerOptions); }

            // Profil ICC à embarquer dans le fichier : à appeler avant open(). Vide (par défaut) : aucun profil.
            void setIccProfile(std::vector<std::uint8_t> profile) { options.iccProfile = std::move(profile); }
            void setResolution(const TiffResolution& value) { options.resolution = value; }

            // Écrit le bloc dont le coin haut-gauche est `blockOrigin` (multiple de BLOCK_SIZE, dans l'image).
            // `block` a le type donné à open() et la taille du bloc : BLOCK_SIZE, ou moins sur les bords droit et bas.
            // Un bloc ne peut être écrit qu'une fois. Renvoie false avec la cause dans errorMessage.
            bool writeBlock(cv::Point blockOrigin, const cv::Mat& block, std::string& errorMessage);

            // Écrit un lot de blocs en parallélisant la compression DEFLATE sur les cœurs CPU disponibles.
            bool writeBlocksBatch(const std::vector<cv::Point>& origins, const std::vector<cv::Mat>& blocks,
                                  std::string& errorMessage);

            // Écrit directement une tuile déjà encodée (même compression, prédicteur et format que le répertoire courant).
            bool writeRawTile(cv::Point blockOrigin, const std::uint8_t* rawData, std::size_t rawSize,
                              std::string& errorMessage);

            // Termine le répertoire courant et commence le prochain niveau de la pyramide dans le même TIFF.
            bool nextDirectory(cv::Size imageSize, int imageType, std::string& errorMessage);

            // Termine le fichier et le renomme en `outputPath`. Échoue si un bloc de la grille n'a pas été écrit.
            // Après un échec, le temporaire est supprimé et la destination n'est pas touchée.
            bool close(std::string& errorMessage);

            // Vrai si le fichier est un BigTIFF (taille estimée au-delà de 4 Gio). Connu après open().
            bool isBigTiff() const { return bigTiff; }

        private:
            bool validateBlockOrigin(cv::Point blockOrigin, std::string& errorMessage) const;
            bool validateBlock(cv::Point blockOrigin, const cv::Mat& block, std::string& errorMessage) const;
            bool finishCurrentDirectory(std::string& errorMessage);
            bool configureDirectory(cv::Size imageSize, int imageType, std::string& errorMessage);
            std::size_t blockIndex(cv::Point blockOrigin) const;
            void abandon();

            std::filesystem::path destinationPath;
            std::filesystem::path temporaryPath;   // vide quand aucun fichier temporaire n'est à supprimer
            cv::Size baseImageSize;
            cv::Size canvasSize;
            int pixelType = -1;
            int columnCount = 0;   // nombre de blocs par ligne de la grille
            bool bigTiff = false;
            int subDirectoriesRemaining = 0;
            // libtiff retains this buffer until the base directory is finalized, then fills the SubIFD offsets.
            std::vector<toff_t> subIfdOffsets;
            std::unique_ptr<TIFF, decltype(&TIFFClose)> tiffFile{nullptr, &TIFFClose};
            cv::Mat tileBuffer;               // un bloc complet : libtiff n'écrit que des blocs entiers
            std::vector<bool> writtenBlocks;  // un indicateur par bloc de la grille, ligne par ligne
            TiffCompression activeDirectoryCompression = TiffCompression::Deflate;
            int activeDirectoryDeflateQuality = 1;
            TiledTiffOptions options;

    };

    // Copie la région `region` du niveau 0 de `sourcePath` (un TIFF tuilé, pyramidal ou non) dans un nouveau
    // TIFF tuilé `destinationPath`, bloc par bloc : la mémoire utilisée est celle d'un bloc, quelle que soit la
    // taille de la région. Les canaux sont recopiés tels quels, et le type de la source est conservé.
    // `region` doit être non vide et entièrement contenue dans le niveau 0. La destination est publiée par
    // renommage : elle n'est remplacée que par un fichier complet. Renvoie false avec la cause dans errorMessage.
    bool copyRegionToTiledTiff(const std::filesystem::path& sourcePath, cv::Rect region,
                               const std::filesystem::path& destinationPath, std::string& errorMessage,
                               const TiledTiffOptions& options = {});

    // Re-encode a tiled 16-bit RGB mosaic into a tiled TIFF pyramid. Pixels and optional mask are read by
    // 512-pixel blocks; each reduced level is staged as a tiled TIFF so memory use stays bounded.
    bool createPyramidalTiledTiffFromTiff(const std::filesystem::path& sourcePath,
                                          const std::filesystem::path& maskPath,
                                          const std::filesystem::path& destinationPath,
                                          bool includeAlpha, bool includePyramid,
                                          const TiledTiffOptions& options,
                                          std::string& errorMessage,
                                          const cv::Rect& region = {}, bool* outputIsBigTiff = nullptr);

}
