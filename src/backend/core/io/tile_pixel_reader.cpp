// src/backend/core/io/tile_pixel_reader.cpp
#include "core/io/tile_pixel_reader.h"

#include "core/data/tile.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <string>
#include <utility>
#include <opencv2/core/fast_math.hpp>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

namespace IONs {

    namespace fs = std::filesystem;

    namespace {

        // Au-delà, décoder une bande coûte plus que la région qu'on en tire : à la largeur d'une tuile du KIKIRPA,
        // 256 lignes de RGB 16 bits font déjà 17 Mio.
        constexpr std::uint32_t MAX_ROWS_PER_STRIP = 256;
        constexpr double LEVEL_REDUCTION = 0.5;   // chaque niveau de la pyramide divise les dimensions par deux
        constexpr std::uint16_t BITS_PER_SAMPLE_8 = 8;
        constexpr std::uint16_t BITS_PER_SAMPLE_16 = 16;
        constexpr std::uint16_t CHANNEL_COUNT_GRAY = 1;
        constexpr std::uint16_t CHANNEL_COUNT_RGB = 3;
        constexpr std::uint16_t CHANNEL_COUNT_RGBA = 4;

        // Un seul échantillon supplémentaire, déclaré « alpha prémultiplié » : la seule forme d'alpha que les deux
        // chemins de lecture rendent à l'identique en 8 bits (voir hasReadableFormat).
        bool hasAssociatedAlpha(TIFF* tiffFile) {
            std::uint16_t extraSampleCount = 0;
            std::uint16_t* extraSamples = nullptr;
            if (TIFFGetField(tiffFile, TIFFTAG_EXTRASAMPLES, &extraSampleCount, &extraSamples) == 0) return false;
            return extraSampleCount == 1 && extraSamples != nullptr && extraSamples[0] == EXTRASAMPLE_ASSOCALPHA;
        }

        // Les mêmes conditions que PyramidalTiffReaderClass, plus le modèle colorimétrique : une palette, du YCbCr ou
        // du CMJN ne donnent pas des canaux utilisables tels quels, et le reader les rendrait sans le dire.
        //
        // S'y ajoute tout ce que les DEUX chemins ne décodent pas pareil. Dire oui ici, c'est sortir le niveau 0 du
        // cache et le lire directement dans l'image de l'œuvre, par libtiff, tandis que les niveaux réduits viennent
        // du décodage d'OpenCV : ce qui les sépare donne une pyramide dont les niveaux ne montrent pas la même chose,
        // **sans aucune erreur**. Dire non ne coûte que la place du niveau 0 dans le cache, écrit par ce même
        // décodage que les niveaux réduits — donc cohérent.
        // NOLINTNEXTLINE(readability-function-size)
        bool hasReadableFormat(TIFF* tiffFile) {
            std::uint16_t bitsPerSample = 0;
            std::uint16_t samplesPerPixel = 0;
            std::uint16_t photometric = 0;
            if (!TIFFGetField(tiffFile, TIFFTAG_BITSPERSAMPLE, &bitsPerSample) ||
                !TIFFGetField(tiffFile, TIFFTAG_SAMPLESPERPIXEL, &samplesPerPixel) ||
                !TIFFGetField(tiffFile, TIFFTAG_PHOTOMETRIC, &photometric))
                return false;

            std::uint16_t planarConfig = PLANARCONFIG_CONTIG;
            std::uint16_t sampleFormat = SAMPLEFORMAT_UINT;
            // Defaulted, comme getImageMetadata : la sonde et le lecteur doivent répondre la même chose sur le
            // même fichier, sinon la sonde écarte le niveau 0 du cache en promettant une lecture par région que
            // le lecteur refuse ensuite — et fusion, qui lit par régions, échoue sur cette œuvre.
            TIFFGetFieldDefaulted(tiffFile, TIFFTAG_PLANARCONFIG, &planarConfig);
            TIFFGetFieldDefaulted(tiffFile, TIFFTAG_SAMPLEFORMAT, &sampleFormat);

            // Le modèle colorimétrique doit s'accorder au nombre de canaux : un MINISBLACK à trois canaux ou
            // un RGB à un seul ne décrivent pas ce que le cache dit contenir, et personne ne saurait les lire.
            const bool photometricMatchesChannels =
                (photometric == PHOTOMETRIC_MINISBLACK && samplesPerPixel == CHANNEL_COUNT_GRAY) ||
                (photometric == PHOTOMETRIC_RGB &&
                 (samplesPerPixel == CHANNEL_COUNT_RGB || samplesPerPixel == CHANNEL_COUNT_RGBA));

            // L'orientation : OpenCV l'applique. Son décodeur TIFF appelle fixOrientation à chaque lecture, sans
            // regarder les options (`grfmt_tiff.cpp`) ; le « Ignore EXIF orientation » documenté pour
            // IMREAD_UNCHANGED ne parle que de l'Exif d'un JPEG, pas de ce tag-ci — ce commentaire a d'abord
            // affirmé le contraire ici. PyramidalTiffReaderClass, lui, rend le raster tel qu'il est stocké. Les
            // deux chemins ne concordent donc que pour TOPLEFT : ailleurs le niveau 0 sortirait à l'endroit et les
            // niveaux réduits retournés, et pour une orientation transposée (5 à 8) les dimensions elles-mêmes ne
            // correspondraient plus.
            std::uint16_t orientation = ORIENTATION_TOPLEFT;
            TIFFGetFieldDefaulted(tiffFile, TIFFTAG_ORIENTATION, &orientation);

            // L'alpha : en 8 bits, OpenCV décode par TIFFReadRGBA*, et libtiff y prémultiplie les canaux par un
            // alpha déclaré non associé (`putRGBUAcontig8bittile`), ce qu'aucun échange de canaux ne défait. Un
            // pixel (200, 100, 50, 128) resterait tel quel au niveau 0 et vaudrait (100, 50, 25, 128) aux niveaux
            // réduits. En 16 bits OpenCV lit les bandes telles quelles : rien à écarter.
            const bool alphaDecodesTheSameWay = bitsPerSample != BITS_PER_SAMPLE_8 ||
                                                samplesPerPixel != CHANNEL_COUNT_RGBA ||
                                                hasAssociatedAlpha(tiffFile);

            return (bitsPerSample == BITS_PER_SAMPLE_8 || bitsPerSample == BITS_PER_SAMPLE_16) &&
                   photometricMatchesChannels && orientation == ORIENTATION_TOPLEFT &&
                   alphaDecodesTheSameWay &&
                   planarConfig == PLANARCONFIG_CONTIG && sampleFormat == SAMPLEFORMAT_UINT;
        }

        // Les deux premiers octets d'un TIFF : « II » (petit-boutien) ou « MM » (gros-boutien). Les lire évite de
        // demander à libtiff d'ouvrir un JPEG ou un PNG, ce qu'il refuse en écrivant sur la sortie d'erreur — et
        // ce qu'openTiff réessaierait, puisqu'il ne sait pas distinguer un conflit d'accès d'un mauvais format.
        bool hasTiffMagic(const fs::path& path) {
            std::ifstream stream(path, std::ios::binary);
            char magic[2] = {};
            if (!stream.read(magic, sizeof(magic))) return false;
            return (magic[0] == 'I' && magic[1] == 'I') || (magic[0] == 'M' && magic[1] == 'M');
        }

        // Une région se lit-elle sans décoder toute l'image ? Voir le détail dans core/io/pyramidal_tiff_reader.cpp,
        // qui choisit le même chemin de lecture à partir des mêmes tags.
        bool servesRegionsCheaply(TIFF* tiffFile) {
            if (TIFFIsTiled(tiffFile) != 0) return true;

            std::uint16_t compression = COMPRESSION_NONE;
            std::uint32_t rowsPerStrip = 0;
            TIFFGetFieldDefaulted(tiffFile, TIFFTAG_COMPRESSION, &compression);
            if (compression == COMPRESSION_NONE && TIFFIsByteSwapped(tiffFile) == 0) return true;
            // RowsPerStrip omis vaut 0xFFFFFFFF (toute l'image dans une bande) : largement au-dessus du seuil,
            // donc la réponse est non, ce qui est bien l'intention.
            return TIFFGetFieldDefaulted(tiffFile, TIFFTAG_ROWSPERSTRIP, &rowsPerStrip) != 0 && rowsPerStrip > 0 &&
                   rowsPerStrip <= MAX_ROWS_PER_STRIP;
        }

    }

    SourceRegionSupport probeSource(const fs::path& sourcePath) {
        SourceRegionSupport support;
        if (sourcePath.empty() || !hasTiffMagic(sourcePath)) return support;
        TIFF* tiffFile = openTiff(sourcePath, "r");
        if (tiffFile == nullptr) return support;

        std::uint32_t width = 0;
        std::uint32_t height = 0;
        const auto maximum = static_cast<std::uint32_t>(std::numeric_limits<int>::max());
        if (TIFFGetField(tiffFile, TIFFTAG_IMAGEWIDTH, &width) != 0 &&
            TIFFGetField(tiffFile, TIFFTAG_IMAGELENGTH, &height) != 0 && width > 0 && height > 0 &&
            width <= maximum && height <= maximum && hasReadableFormat(tiffFile) && servesRegionsCheaply(tiffFile)) {
            support.servesRegionsCheaply = true;
            support.width = static_cast<int>(width);
            support.height = static_cast<int>(height);
        }
        TIFFClose(tiffFile);
        return support;
    }

    // La mise en page du cache se lit dans le FICHIER, et non dans sa provenance : celle-ci peut manquer un
    // instant (réécriture en cours dans un autre processus, arrêt brutal), et un fichier mal interprété rendrait
    // des pixels de la mauvaise échelle **sans aucune erreur**. Un cache complet a DataNs::LEVEL_COUNT niveaux ;
    // un cache dont le niveau 0 est resté dans l'œuvre en a un de moins. Changer LEVEL_COUNT oblige donc à
    // incrémenter PYRAMID_FORMAT_VERSION, ce qui réécrit les caches (voir core/io/pyramid_cache.cpp).
    bool TilePixelReaderClass::decideLevelZeroFromSource() const {
        if (sourcePath.empty()) return false;
        const int cachedLevels = PyramidalTiffReaderClass(pyramidPath).getLevelCount();
        if (cachedLevels > 0) return cachedLevels == DataNs::LEVEL_COUNT - 1;
        // Cache illisible à cet instant — un remplacement en cours dans un autre fil, ou un fichier absent. On
        // retombe sur la sonde de la source, qui est précisément ce qui a décidé de la mise en page à l'écriture,
        // et **jamais** sur « le cache contient son niveau 0 » : ce défaut-là ferait lire les niveaux réduits
        // comme la pleine résolution, donc des pixels à la mauvaise échelle sans erreur.
        return probeSource(sourcePath).servesRegionsCheaply;
    }

    TilePixelReaderClass::TilePixelReaderClass(fs::path source, fs::path pyramid)
        : sourcePath(std::move(source)), pyramidPath(std::move(pyramid)) {
        levelZeroFromSource = decideLevelZeroFromSource();
    }

    cv::Mat readTileLevel(const fs::path& sourcePath, const fs::path& pyramidPath, int level) {
        if (level < 0) return {};
        if (!pyramidPath.empty()) {
            cv::Mat pixels;
            std::string errorMessage;
            if (TilePixelReaderClass(sourcePath, pyramidPath).readLevel(level, pixels, errorMessage))
                return pixels;
        }
        // Pas de cache, ou cache illisible : l'image de l'œuvre, réduite ici exactement comme le writer l'aurait
        // fait, puis ses canaux remis dans l'ordre RGB — cv::imread rend du BGR.
        cv::Mat pixels = readImage(sourcePath, cv::IMREAD_UNCHANGED);   // IMREAD_UNCHANGED garde les 16 bits
        for (int reduction = 0; reduction < level && !pixels.empty(); ++reduction) {
            // La réduction passe par les facteurs, comme dans le writer de pyramide : une taille explicite (64 / 129
            // au lieu de 0.5 pour une largeur impaire) donnerait d'autres pixels que le cache. cv::resize lève une
            // exception quand l'arrondi donne une dimension nulle : une tuile fine garde alors 1 px dans cette
            // dimension, et l'image rendue reste bien celle du niveau demandé (le writer, lui, ne sait pas écrire
            // ce niveau, donc aucun cache ne peut le contredire).
            const cv::Size reduced(cvRound(pixels.cols * LEVEL_REDUCTION), cvRound(pixels.rows * LEVEL_REDUCTION));
            if (reduced.width >= 1 && reduced.height >= 1) {
                cv::resize(pixels, pixels, cv::Size(), LEVEL_REDUCTION, LEVEL_REDUCTION, cv::INTER_AREA);
            } else {
                const cv::Size thinLevel(std::max(1, reduced.width), std::max(1, reduced.height));
                cv::resize(pixels, pixels, thinLevel, 0.0, 0.0, cv::INTER_AREA);
            }
        }
        if (pixels.channels() == 3) cv::cvtColor(pixels, pixels, cv::COLOR_BGR2RGB);
        if (pixels.channels() == 4) cv::cvtColor(pixels, pixels, cv::COLOR_BGRA2RGBA);
        return pixels;
    }

    TilePixelReaderClass::TilePixelReaderClass(fs::path source, fs::path pyramid, bool levelZeroInSource)
        : sourcePath(std::move(source)), pyramidPath(std::move(pyramid)) {
        levelZeroFromSource = levelZeroInSource && !sourcePath.empty();
    }

    fs::path TilePixelReaderClass::fileOf(int level) const {
        return level == 0 && levelZeroFromSource ? sourcePath : pyramidPath;
    }

    // Le fichier de cache commence au niveau 1 de la pyramide quand le niveau 0 vit dans l'image de l'œuvre.
    int TilePixelReaderClass::fileLevelOf(int level) const {
        if (level == 0) return 0;
        return levelZeroFromSource ? level - 1 : level;
    }

    int TilePixelReaderClass::expectedCacheLevelCount() const {
        return levelZeroFromSource ? DataNs::LEVEL_COUNT - 1 : DataNs::LEVEL_COUNT;
    }

    // La décision prise à la construction décrit un fichier ; rien ne garantit que c'est encore celui-là.
    // Un autre fil (l'interface qui reconstruit ses pyramides, un import concurrent) peut l'avoir republié
    // avec une autre mise en page, si la source a changé d'organisation. La renumérotation serait alors
    // décalée d'un niveau et rendrait des pixels de la mauvaise échelle **sans erreur** : on refuse.
    //
    // `fileLevelCount` vient de l'ouverture qui a servi à lire les pixels, et de nulle part ailleurs : c'est
    // ce qui rend la vérification solide. La compter sur une ouverture à part laisserait passer une
    // republication survenue entre les deux, et ne dirait rien du fichier dont on tient les pixels.
    // Un compte nul n'est pas un changement de mise en page mais un fichier illisible à cet instant
    // (publication en cours) : la lecture a déjà échoué de son côté, avec sa propre cause.
    bool TilePixelReaderClass::cacheLayoutMatched(const fs::path& readFile, int fileLevelCount,
                                                  std::string& errorMessage) const {
        // Le niveau 0 lu dans l'image de l'œuvre n'a rien à vérifier : la pleine résolution de l'œuvre est le
        // niveau 0 de la pyramide par définition, quelle que soit la mise en page du cache à cet instant.
        if (readFile != pyramidPath || fileLevelCount <= 0 ||
            fileLevelCount == expectedCacheLevelCount())
            return true;
        errorMessage = "cache layout of '" + pathToUtf8(pyramidPath) + "' changed while it was open: " +
                       std::to_string(fileLevelCount) + " levels instead of " +
                       std::to_string(expectedCacheLevelCount()) + "; not reading it at the wrong scale";
        return false;
    }

    bool TilePixelReaderClass::readRegion(int level, const cv::Rect& region, cv::Mat& output,
                                          std::string& errorMessage) const {
        const fs::path file = fileOf(level);
        int fileLevelCount = 0;
        if (!PyramidalTiffReaderClass(file).readRegion(fileLevelOf(level), region, output, errorMessage,
                                                       &fileLevelCount))
            return false;
        if (cacheLayoutMatched(file, fileLevelCount, errorMessage)) return true;
        output.release();   // les pixels sont là, mais ils ne sont pas à l'échelle demandée
        return false;
    }

    bool TilePixelReaderClass::readLevel(int level, cv::Mat& output, std::string& errorMessage) const {
        const fs::path file = fileOf(level);
        int fileLevelCount = 0;
        if (!PyramidalTiffReaderClass(file).readLevel(fileLevelOf(level), output, errorMessage,
                                                      &fileLevelCount))
            return false;
        if (cacheLayoutMatched(file, fileLevelCount, errorMessage)) return true;
        output.release();
        return false;
    }

    bool TilePixelReaderClass::getLevelDimensions(int level, int& width, int& height,
                                                  std::string& errorMessage) const {
        const fs::path file = fileOf(level);
        int fileLevelCount = 0;
        if (!PyramidalTiffReaderClass(file).getLevelDimensions(fileLevelOf(level), width, height,
                                                               errorMessage, &fileLevelCount))
            return false;
        if (cacheLayoutMatched(file, fileLevelCount, errorMessage)) return true;
        width = 0;
        height = 0;
        return false;
    }

    // Zéro quand le fichier de cache ne se lit pas, même si le niveau 0 vit dans l'œuvre : rendre 1 ferait
    // passer un cache corrompu pour une pyramide d'un niveau, et preparePyramidCache le garderait au lieu de
    // le refaire (il lirait ce « niveau 0 » dans la source, avec succès). Un compte de niveaux doit décrire
    // une pyramide utilisable, pas la seule moitié qu'on sait encore atteindre.
    int TilePixelReaderClass::getLevelCount() const {
        const int cachedLevels = PyramidalTiffReaderClass(pyramidPath).getLevelCount();
        if (cachedLevels <= 0) return 0;
        return cachedLevels + (levelZeroFromSource ? 1 : 0);
    }

}
