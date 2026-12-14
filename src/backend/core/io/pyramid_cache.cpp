// src/backend/core/io/pyramid_cache.cpp
#include "core/io/pyramid_cache.h"

#include "core/data/tile.h"
#include "core/io/file_fingerprint.h"
#include "core/io/file_replacement.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/pyramidal_tiff_writer.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/unicode_path.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <utility>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>

namespace IONs {

    namespace fs = std::filesystem;

    namespace {
        double computeObservedMaximum(const cv::Mat& image);

        // Version du format du fichier produit, écrite dans la provenance et comparée à la relecture. À incrémenter
        // dès qu'un cache écrit par une version antérieure ne peut plus être relu tel quel.
        //   3 : le niveau 0 n'est écrit que si l'image de l'œuvre ne sait pas servir une région. La mise en page
        //       ne se lit **pas** dans la provenance mais dans le nombre de niveaux du fichier (voir
        //       core/io/tile_pixel_reader.h) ;
        //   2 : canaux dans l'ordre déclaré (RGB / RGBA), compression Deflate avec prédicteur horizontal ;
        //   1 : BGR déclaré RGB, compression LZW. Ces provenances n'ont pas de champ "formatVersion" : l'empreinte
        //       y est à la racine du JSON, donc elles n'ont pas de champ "source" non plus et sont invalides
        //       d'elles-mêmes. Il n'y a rien à migrer : elles sont réécrites au prochain import.
        //   4 : provenance contenant le maximum observé à pleine résolution, hors canal alpha ;
        constexpr int PYRAMID_FORMAT_VERSION = 4;

        // FNV-1a sur 32 bits : assez pour distinguer les images d'un même dossier, le nom de l'image restant lisible.
        constexpr std::uint32_t FNV_OFFSET_BASIS = 2166136261U;
        constexpr std::uint32_t FNV_PRIME = 16777619U;
        constexpr std::size_t HASH_TEXT_SIZE = 9;   // 8 chiffres hexadécimaux et le zéro final

        // Horloge murale : elle survit à un redémarrage, contrairement à steady_clock, et c'est bien d'un âge en
        // jours qu'il s'agit. L'époque n'a pas besoin d'être celle d'Unix : écriture et comparaison utilisent la même.
        std::int64_t nowInSeconds() {
            return std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
        }

        constexpr std::int64_t SECONDS_PER_DAY = std::int64_t{24} * 60 * 60;
        constexpr double HALF_RESOLUTION = 0.5;   // facteur du niveau 1 de la pyramide
        constexpr const char* PYRAMID_SUFFIX = "_pyramid.tif";

        bool endsWith(const std::string& text, const std::string& suffix) {
            return text.size() >= suffix.size() &&
                   text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
        }

        // Clé d'une source : son chemin **canonique**, pour qu'un même fichier atteint de plusieurs façons n'ait
        // qu'un seul cache. fs::canonical résout les liens, les « .. », les séparateurs, la casse réelle du disque
        // et, sous Windows, ramène un lecteur réseau monté à son chemin UNC : les mêmes images vues par Z:\oeuvre\
        // et par \\serveur\partage\oeuvre\ donnent donc la même clé, au lieu de deux caches complets (919 Mio
        // par image en double). Il faut pour cela que le fichier existe : sinon (source disparue, ou clé d'un
        // chemin qu'on vérifie) on retombe sur la normalisation purement lexicale, qui ne lit pas le disque.
        fs::path normalizedSource(const fs::path& sourcePath) {
            std::error_code errorCode;
            fs::path canonicalPath = fs::canonical(sourcePath, errorCode);
            if (!errorCode) return canonicalPath;
            const fs::path absolutePath = fs::absolute(sourcePath, errorCode);
            return (errorCode ? sourcePath : absolutePath).lexically_normal();
        }

        std::string pathHash(const fs::path& sourcePath) {
            std::uint32_t hash = FNV_OFFSET_BASIS;
            for (const char character : pathToUtf8(normalizedSource(sourcePath))) {
                hash ^= static_cast<unsigned char>(character);
                hash *= FNV_PRIME;
            }
            std::array<char, HASH_TEXT_SIZE> text{};
            std::snprintf(text.data(), text.size(), "%08x", static_cast<unsigned int>(hash));
            return text.data();
        }

        fs::path provenancePath(const fs::path& pyramidPath) {
            fs::path path = pyramidPath;
            path += ".source.json";
            return path;
        }

        // Lève std::filesystem::filesystem_error si la source existe mais ne peut pas être inspectée.
        nlohmann::json sourceFingerprint(const fs::path& sourcePath) {
            return computeFileFingerprint(normalizedSource(sourcePath));
        }

        // JSON nul si le fichier manque, valeur « discarded » s'il est invalide : jamais égal à une empreinte.
        nlohmann::json readProvenance(const fs::path& pyramidPath) {
            std::ifstream stream(provenancePath(pyramidPath), std::ios::binary);
            if (!stream) return {};
            return nlohmann::json::parse(stream, nullptr, false);
        }

        // Contenu du .source.json : voir la règle dans core/io/pyramid_cache.h. Seuls `source` et `formatVersion`
        // sont comparés par isPyramidCacheValid ; `lastRead`, comme tout champ ajouté ici plus tard, reste hors
        // de cette comparaison. Une pyramide qui vient d'être écrite compte comme employée maintenant.
        nlohmann::json makeProvenance(
            const nlohmann::json& fingerprint,
            double observedMaximum) {
            return nlohmann::json::object({
                {"source", fingerprint},
                {"formatVersion", PYRAMID_FORMAT_VERSION},
                {"lastRead", nowInSeconds()},
                {"observedMaximum", observedMaximum}
                });
        }

        // Lecture défensive : la provenance est un fichier sur disque, un champ peut manquer ou avoir le mauvais
        // type. 0 n'est la version d'aucun format écrit : un fichier douteux est donc invalide.
        int provenanceFormatVersion(const nlohmann::json& provenance) {
            const auto field = provenance.find("formatVersion");
            return field != provenance.end() && field->is_number_integer() ? field->get<int>() : 0;
        }

        bool writeProvenance(
            const fs::path& pyramidPath,
            const nlohmann::json& fingerprint,
            double observedMaximum,
            std::string& errorMessage) {
            const fs::path destination = provenancePath(pyramidPath);
            const fs::path temporary = makeTemporaryPath(destination);
            bool written = false;
            {
                std::ofstream stream(temporary, std::ios::binary);   // ouverture en écriture : contenu remplacé
                stream << makeProvenance(fingerprint, observedMaximum).dump();
                written = static_cast<bool>(stream);
            }
            if (written && replaceFile(temporary, destination, errorMessage)) return true;
            if (!written) errorMessage = "cannot write " + pathToUtf8(temporary);
            std::error_code removeError;
            fs::remove(temporary, removeError);
            return false;
        }

        // Dimensions et type de la pleine résolution, sans charger de pixels : un pixel du dernier niveau suffit
        // pour le type. Passe par TilePixelReaderClass, qui sait où vit le niveau 0 de cette pyramide : les
        // dimensions doivent être celles de la pleine résolution, pas celles du premier niveau du fichier.
        bool readPyramidShape(const fs::path& sourcePath, PyramidCacheEntry& entry, std::string& errorMessage) {
            const TilePixelReaderClass reader(sourcePath, entry.pyramidPath);
            // La pyramide doit avoir tous ses niveaux. Sans ce contrôle, un fichier de cache corrompu mais non
            // vide passait : son compte de niveaux tombait à zéro, le niveau 0 était lu dans l'œuvre, et le
            // cache était « réutilisé » tel quel au lieu d'être refait.
            if (reader.getLevelCount() != DataNs::LEVEL_COUNT) {
                errorMessage = "cached pyramid '" + pathToUtf8(entry.pyramidPath) + "' does not have " +
                               std::to_string(DataNs::LEVEL_COUNT) + " levels";
                return false;
            }
            if (!reader.getLevelDimensions(0, entry.width, entry.height, errorMessage)) return false;
            cv::Mat pixel;
            if (!reader.readRegion(reader.getLevelCount() - 1, cv::Rect(0, 0, 1, 1), pixel, errorMessage)) return false;
            entry.type = pixel.type();
            entry.levelZeroInSource = reader.readsLevelZeroFromSource();
            return true;
        }

        // Écrit le TIFF de la pyramide. Si le niveau 0 sera lu dans l'image de l'œuvre, le cache ne garde que les
        // niveaux réduits, un peu plus du quart de ce qu'il pèserait. La demi-résolution est calculée ici exactement
        // comme le writer l'aurait faite, pour que le niveau 1 de la pyramide soit le même dans les deux cas.
        // `image` est libérée dès que possible : une seule image pleine résolution à la fois.
        bool writePyramidFile(cv::Mat& image, const PyramidCacheEntry& entry, const PyramidalTiffOptions& options,
                              std::string& errorMessage) {
            if (!entry.levelZeroInSource)
                return createPyramidalTiledTiff(image, entry.pyramidPath, errorMessage, options);
            cv::Mat reducedLevel;
            cv::resize(image, reducedLevel, cv::Size(), HALF_RESOLUTION, HALF_RESOLUTION, cv::INTER_AREA);
            image.release();
            PyramidalTiffOptions reducedOptions = options;
            reducedOptions.levelCount = DataNs::LEVEL_COUNT - 1;
            return createPyramidalTiledTiff(reducedLevel, entry.pyramidPath, errorMessage, reducedOptions);
        }

        template <typename Sample>
        // NOLINTNEXTLINE(readability-function-size) -- Permutation R<->B en place et parallèle sans copie mémoire.
        void swapRedBlueInPlace(cv::Mat& image) {
            const auto channels = static_cast<std::size_t>(image.channels());
            const int width = image.cols;
            cv::parallel_for_(cv::Range(0, image.rows), [&](const cv::Range& range) {
                for (int row = range.start; row < range.end; ++row) {
                    auto* pixels = image.ptr<Sample>(row);
                    for (int column = 0; column < width; ++column) {
                        const std::size_t base = static_cast<std::size_t>(column) * channels;
                        std::swap(pixels[base], pixels[base + 2U]);
                    }
                }
            });
        }

        // Canaux dans l'ordre que le TIFF déclare : OpenCV lit en BGR (BGRA avec alpha), le writer déclare
        // PHOTOMETRIC_RGB. Sans cet échange, le fichier mentirait sur ses canaux et chaque lecteur devrait défaire
        // l'erreur de son côté (dette T6/T7). Échange strictement en place (sans copie pleine résolution).
        void swapToDeclaredChannelOrder(cv::Mat& image) {
            const int channels = image.channels();
            if (image.empty() || (channels != 3 && channels != 4)) return;
            if (image.depth() == CV_8U) {
                swapRedBlueInPlace<std::uint8_t>(image);
            } else if (image.depth() == CV_16U) {
                swapRedBlueInPlace<std::uint16_t>(image);
            } else if (channels == 3) {
                cv::cvtColor(image, image, cv::COLOR_BGR2RGB);
            } else {
                cv::cvtColor(image, image, cv::COLOR_BGRA2RGBA);
            }
        }

        // Orientation déclarée par la source ; TOPLEFT si ce n'est pas un TIFF ou si le tag manque. Les deux
        // premiers octets sont lus d'abord : libtiff refuse un JPEG ou un PNG en écrivant sur la sortie d'erreur.
        std::uint16_t tiffOrientation(const fs::path& sourcePath) {
            std::uint16_t orientation = ORIENTATION_TOPLEFT;
            std::array<char, 2> magic{};
            std::ifstream stream(sourcePath, std::ios::binary);
            if (!stream.read(magic.data(), static_cast<std::streamsize>(magic.size())) ||
                magic[0] != magic[1] || (magic[0] != 'I' && magic[0] != 'M'))
                return orientation;
            stream.close();
            TIFF* tiffFile = openTiff(sourcePath, "r");
            if (tiffFile == nullptr) return orientation;
            TIFFGetFieldDefaulted(tiffFile, TIFFTAG_ORIENTATION, &orientation);
            TIFFClose(tiffFile);
            return orientation;
        }

        // Le décodeur TIFF d'OpenCV échoue sur les orientations transposées (5 à 8) : « original_ptr ==
        // real_mat.data » avec OpenCV 4.14. Ces fichiers sont lus par libtiff, canaux déjà dans l'ordre déclaré,
        // puis remis à l'endroit. Pour la ligne r et la colonne c du raster stocké (H lignes, W colonnes) :
        //   5 LEFTTOP  : (x = r, y = c)                 -> transposée ;
        //   6 RIGHTTOP : (x = H - 1 - r, y = c)         -> quart de tour horaire ;
        //   7 RIGHTBOT : (x = H - 1 - r, y = W - 1 - c) -> transposée puis demi-tour ;
        //   8 LEFTBOT  : (x = r, y = W - 1 - c)         -> quart de tour antihoraire.
        cv::Mat readTransposedTiff(const fs::path& sourcePath, std::uint16_t orientation) {
            cv::Mat stored;
            std::string errorMessage;
            if (!PyramidalTiffReaderClass(sourcePath).readLevel(0, stored, errorMessage)) return {};

            cv::Mat oriented;
            switch (orientation) {
            case ORIENTATION_LEFTTOP:
                cv::transpose(stored, oriented);
                break;
            case ORIENTATION_RIGHTTOP:
                cv::rotate(stored, oriented, cv::ROTATE_90_CLOCKWISE);
                break;
            case ORIENTATION_RIGHTBOT:
                cv::transpose(stored, oriented);
                cv::flip(oriented, oriented, -1);
                break;
            case ORIENTATION_LEFTBOT:
                cv::rotate(stored, oriented, cv::ROTATE_90_COUNTERCLOCKWISE);
                break;
            default:
                return {};
            }
            return oriented;
        }

        // Image de l'œuvre à pleine résolution, canaux dans l'ordre déclaré (RGB / RGBA), orientation TIFF
        // appliquée : entry garde les dimensions et le type de l'image telle qu'elle s'affiche.
        cv::Mat readSourceImage(const fs::path& sourcePath) {
            const std::uint16_t orientation = tiffOrientation(sourcePath);
            if (orientation >= ORIENTATION_LEFTTOP && orientation <= ORIENTATION_LEFTBOT)
                return readTransposedTiff(sourcePath, orientation);

            cv::Mat image = readImage(sourcePath, cv::IMREAD_UNCHANGED);   // IMREAD_UNCHANGED garde les 16 bits
            swapToDeclaredChannelOrder(image);
            return image;
        }

        // Chemin rapide en streaming pour les TIFF non tuilés, orientation TOPLEFT, hauteur paire et niveau 0 lu
        // dans la source : lit par bandes de 64 lignes via libtiff (ordre RGB déjà déclaré, 0 swap BGR->RGB, 0
        // allocation de 600 Mo en RAM) et construit directement le niveau 1 + le maximum observé en une seule passe.
        // NOLINTNEXTLINE(readability-function-size) -- Validation des tags TIFF et lecture en streaming 64 lignes.
        bool tryStreamReducedLevelFromTiff(const fs::path& sourcePath, PyramidCacheEntry& entry,
                                           cv::Mat& reducedLevelOut) {
            std::array<char, 2> magic{};
            {
                std::ifstream stream(sourcePath, std::ios::binary);
                if (!stream.read(magic.data(), static_cast<std::streamsize>(magic.size())) ||
                    magic[0] != magic[1] || (magic[0] != 'I' && magic[0] != 'M'))
                    return false;
            }
            const std::unique_ptr<TIFF, decltype(&TIFFClose)> tiffFile(openTiff(sourcePath, "r"), &TIFFClose);
            if (!tiffFile || TIFFIsTiled(tiffFile.get()) != 0) return false;

            std::uint32_t width = 0, height = 0, rowsPerStrip = 0;
            std::uint16_t samples = 1, bits = 0, planar = PLANARCONFIG_CONTIG, sampleFormat = SAMPLEFORMAT_UINT;
            std::uint16_t orientation = ORIENTATION_TOPLEFT, photometric = PHOTOMETRIC_MINISBLACK;
            if (!TIFFGetField(tiffFile.get(), TIFFTAG_IMAGEWIDTH, &width) ||
                !TIFFGetField(tiffFile.get(), TIFFTAG_IMAGELENGTH, &height) ||
                width < 2 || height < 2 || (width % 2) != 0 || (height % 2) != 0)
                return false;
            TIFFGetFieldDefaulted(tiffFile.get(), TIFFTAG_SAMPLESPERPIXEL, &samples);
            TIFFGetFieldDefaulted(tiffFile.get(), TIFFTAG_BITSPERSAMPLE, &bits);
            TIFFGetFieldDefaulted(tiffFile.get(), TIFFTAG_PLANARCONFIG, &planar);
            TIFFGetFieldDefaulted(tiffFile.get(), TIFFTAG_SAMPLEFORMAT, &sampleFormat);
            TIFFGetFieldDefaulted(tiffFile.get(), TIFFTAG_ORIENTATION, &orientation);
            TIFFGetFieldDefaulted(tiffFile.get(), TIFFTAG_PHOTOMETRIC, &photometric);
            TIFFGetFieldDefaulted(tiffFile.get(), TIFFTAG_ROWSPERSTRIP, &rowsPerStrip);

            constexpr std::uint16_t BITS_8 = 8U;
            constexpr std::uint16_t BITS_16 = 16U;
            constexpr std::uint32_t MAX_STREAM_ROWS_PER_STRIP = 64U;
            if (orientation != ORIENTATION_TOPLEFT || planar != PLANARCONFIG_CONTIG ||
                sampleFormat != SAMPLEFORMAT_UINT || (bits != BITS_8 && bits != BITS_16) ||
                (samples != 1 && samples != 3 && samples != 4))
                return false;
            if ((samples == 1 && photometric != PHOTOMETRIC_MINISBLACK) ||
                (samples >= 3 && photometric != PHOTOMETRIC_RGB))
                return false;

            const int cvDepth = (bits == BITS_8) ? CV_8U : CV_16U;
            const int cvType = CV_MAKETYPE(cvDepth, static_cast<int>(samples));
            const int fullW = static_cast<int>(width);
            const int fullH = static_cast<int>(height);
            const int halfW = fullW / 2;
            const int halfH = fullH / 2;
            const tmsize_t scanlineBytes = TIFFScanlineSize(tiffFile.get());
            const std::size_t expectedRowBytes =
                static_cast<std::size_t>(fullW) * static_cast<std::size_t>(samples) * (bits / BITS_8);
            if (scanlineBytes <= 0 || static_cast<std::size_t>(scanlineBytes) != expectedRowBytes)
                return false;

            // N'utilise TIFFReadScanline que pour les bandes raisonnablement fines (<= 64 lignes par bande).
            if (rowsPerStrip == 0 || rowsPerStrip > MAX_STREAM_ROWS_PER_STRIP) return false;

            constexpr int CHUNK_ROWS = 64;   // pair -> aligné sur 2 lignes pour INTER_AREA 2x2 exact
            cv::Mat chunk(CHUNK_ROWS, fullW, cvType);
            cv::Mat reduced(halfH, halfW, cvType);
            double maxObserved = 0.0;

            for (int row = 0; row < fullH; row += CHUNK_ROWS) {
                const int rowsInChunk = std::min(CHUNK_ROWS, fullH - row);
                for (int r = 0; r < rowsInChunk; ++r) {
                    if (TIFFReadScanline(tiffFile.get(), chunk.ptr(r), static_cast<std::uint32_t>(row + r), 0) < 0)
                        return false;
                }
                const cv::Mat activeChunk = (rowsInChunk == CHUNK_ROWS) ? chunk : chunk.rowRange(0, rowsInChunk);
                const double chunkMax = computeObservedMaximum(activeChunk);
                if (chunkMax > maxObserved) maxObserved = chunkMax;

                cv::Mat dstSlice = reduced.rowRange(row / 2, (row + rowsInChunk) / 2);
                cv::resize(activeChunk, dstSlice, dstSlice.size(), 0.0, 0.0, cv::INTER_AREA);
            }

            entry.width = fullW;
            entry.height = fullH;
            entry.type = cvType;
            entry.observedMaximum = maxObserved;
            reducedLevelOut = std::move(reduced);
            return true;
        }

        // Empreinte prise avant la lecture : si la source change pendant la conversion, la provenance écrite est
        // celle de l'ancienne version, et le cache sera refait au prochain passage.
        // Profil ICC de l'œuvre, reporté dans la pyramide écrite. Un échec de lecture des métadonnées n'est pas
        // bloquant : la pyramide est alors écrite sans profil.
        // NOLINTNEXTLINE(readability-function-size) -- Conserve ensemble le décodage, la mesure et la publication de la pyramide.
        bool createPyramid(const fs::path& sourcePath, PyramidCacheEntry& entry, std::string& errorMessage) {
            const nlohmann::json fingerprint = sourceFingerprint(sourcePath);
            // La sonde décide, image par image, si le niveau 0 peut rester dans l'œuvre : voir
            // core/io/tile_pixel_reader.h.
            const SourceRegionSupport support = probeSource(sourcePath);

            PyramidalTiffOptions options;
            double scaleX = 1.0;
            double scaleY = 1.0;
            std::string metaError;
            PyramidalTiffReaderClass(sourcePath).readMetadata(options.iccProfile, scaleX, scaleY, metaError);

            entry.reused = false;
            entry.levelZeroInSource = support.servesRegionsCheaply;

            cv::Mat streamedLevel1;
            if (entry.levelZeroInSource && tryStreamReducedLevelFromTiff(sourcePath, entry, streamedLevel1)) {
                std::error_code removeError;
                fs::remove(provenancePath(entry.pyramidPath), removeError);   // cache invalide pendant l'écriture
                PyramidalTiffOptions reducedOptions = options;
                reducedOptions.levelCount = DataNs::LEVEL_COUNT - 1;
                if (!createPyramidalTiledTiff(streamedLevel1, entry.pyramidPath, errorMessage, reducedOptions))
                    return false;
                return writeProvenance(entry.pyramidPath, fingerprint, entry.observedMaximum, errorMessage);
            }

            cv::Mat image = readSourceImage(sourcePath);   // RGB déclaré, orientation TIFF appliquée
            if (image.empty()) {
                errorMessage = "cannot read " + pathToUtf8(sourcePath);
                return false;
            }

            entry.width = image.cols;
            entry.height = image.rows;
            entry.type = image.type();
            entry.observedMaximum = computeObservedMaximum(image);

            std::error_code removeError;
            fs::remove(provenancePath(entry.pyramidPath), removeError);   // cache invalide pendant l'écriture
            if (!writePyramidFile(image, entry, options, errorMessage)) return false;
            return writeProvenance(
                entry.pyramidPath, fingerprint,
                entry.observedMaximum, errorMessage);
        }

        // Rafraîchit `lastRead` sans toucher au reste de la provenance : lire, modifier, réécrire par le
        // temporaire. Un jour de granularité : assez fin pour une politique en jours, et ça évite de réécrire la
        // provenance à chaque vignette que l'interface demande — ce chemin est déjà en course avec la publication
        // atomique. Un échec est sans conséquence (le cache reste valable), il n'est donc pas remonté.
        void touchProvenance(const fs::path& pyramidPath) {
            nlohmann::json provenance = readProvenance(pyramidPath);
            if (!provenance.is_object()) return;
            const auto field = provenance.find("lastRead");
            const std::int64_t recorded =
                field != provenance.end() && field->is_number_integer() ? field->get<std::int64_t>() : 0;
            const std::int64_t now = nowInSeconds();
            if (now - recorded < SECONDS_PER_DAY) return;
            provenance["lastRead"] = now;

            const fs::path destination = provenancePath(pyramidPath);
            const fs::path temporary = makeTemporaryPath(destination);
            bool written = false;
            {
                std::ofstream stream(temporary, std::ios::binary);
                stream << provenance.dump();
                written = static_cast<bool>(stream);
            }
            std::string ignoredError;
            if (!written || !replaceFile(temporary, destination, ignoredError)) {
                std::error_code removeError;
                fs::remove(temporary, removeError);
            }
        }

        // Supprime une pyramide et sa provenance ; rend le nombre de fichiers supprimés. La provenance ne part
        // **qu'avec** son TIFF. Un TIFF verrouillé (un lecteur l'a ouvert à cet instant) dont on aurait supprimé la
        // provenance devient irrécupérable : l'âge et le chemin de la source ne se lisent que là, et pathHash est à
        // sens unique. Le prochain balayage le laisserait donc en place à jamais.
        std::size_t removePyramidWithProvenance(const fs::path& pyramidPath) {
            std::error_code removeError;
            const bool removed = fs::remove(pyramidPath, removeError);
            if (!removed && fs::exists(pyramidPath, removeError)) return 0;
            std::size_t removedCount = removed ? 1 : 0;
            if (fs::remove(provenancePath(pyramidPath), removeError)) ++removedCount;
            return removedCount;
        }

        // Le parcours s'est-il interrompu ? Un dossier de cache absent n'est pas un échec de parcours : il n'y a
        // simplement rien à balayer. Mais fs::exists rend false pour DEUX raisons opposées : le dossier n'est pas
        // là, ou son état n'a pas pu être lu (un partage réseau qui disparaît en plein ménage, justement le cas à
        // signaler). C'est le code d'erreur qui les distingue, pas la valeur rendue : [fs.op.exists] efface le code
        // quand l'état est connu, absence comprise, et le laisse posé quand la question est restée sans réponse.
        // Sans ce test, le « et » s'annulait dans le seul cas où il comptait, et l'interface annonçait un ménage
        // terminé après un parcours interrompu.
        bool walkWasInterrupted(const std::error_code& walkError, const fs::path& cacheDirectory) {
            std::error_code existsError;
            const bool directoryIsThere = fs::exists(cacheDirectory, existsError);
            return static_cast<bool>(walkError) && (directoryIsThere || static_cast<bool>(existsError));
        }

        // Parcourt les pyramides du cache et supprime celles que `shouldRemove` désigne, avec leur provenance.
        // Le suffixe EXACT est indispensable : makeTemporaryPath fabrique « ….tif.<horloge>.<n>.tmp », et un test
        // par « le nom contient _pyramid.tif » attraperait un fichier en cours de publication par un autre
        // processus.
        // `enumerationFailed`, quand il est fourni, dit que le parcours s'est **interrompu** : le nombre rendu
        // n'est alors qu'un compte partiel, et l'appelant ne doit pas l'annoncer comme un ménage terminé.
        std::size_t removePyramidsIf(
            const fs::path& cacheDirectory,
            const std::function<bool(const fs::path&, const nlohmann::json&)>& shouldRemove,
            bool* enumerationFailed = nullptr) {
            std::size_t removedCount = 0;
            // Boucle explicite, et non « for (… : directory_iterator(…, errorCode)) » : l'error_code ne couvre
            // que la construction de l'itérateur, et l'incrément, lui, **lève**. Or removeAllPyramids est
            // appelé depuis un slot Qt (le bouton « Libérer l'espace »), et Qt ne rattrape pas les exceptions
            // des slots : une erreur d'énumération y terminerait l'application, après avoir déjà supprimé une
            // partie des fichiers. Avec error_code, un dossier absent donne une plage vide au lieu de lever.
            std::error_code walkError;
            // Séparé du parcours : l'échec d'un test sur une entrée ne doit pas arrêter le balayage des autres.
            std::error_code entryError;
            auto entry = fs::directory_iterator(cacheDirectory, walkError);
            for (const auto end = fs::directory_iterator(); !walkError && entry != end;
                 entry.increment(walkError)) {
                if (!entry->is_regular_file(entryError) || entryError) continue;
                if (!endsWith(pathToUtf8(entry->path().filename()), PYRAMID_SUFFIX)) continue;
                // La provenance est passée telle quelle, même absente ou illisible : c'est au prédicat de
                // décider. Les balayages sur l'âge et sur la source la réclament et gardent le fichier sans
                // elle ; une demande de l'utilisateur (removeAllPyramids) n'en a pas besoin, et refuser
                // laisserait sur place un fichier que plus rien ne peut récupérer.
                const nlohmann::json provenance = readProvenance(entry->path());
                if (shouldRemove(entry->path(), provenance)) removedCount += removePyramidWithProvenance(entry->path());
            }
            if (enumerationFailed != nullptr) *enumerationFailed = walkWasInterrupted(walkError, cacheDirectory);
            return removedCount;
        }

        template <typename Sample>
        // NOLINTNEXTLINE(readability-function-size) -- Recherche parallèle du maximum observé hors canal alpha.
        double computeObservedMaximumTyped(const cv::Mat& image, int colorChannels) {
            const int channels = image.channels();
            const int width = image.cols;
            std::atomic<unsigned int> globalMax{0U};
            cv::parallel_for_(cv::Range(0, image.rows), [&](const cv::Range& range) {
                unsigned int localMax = 0U;
                for (int row = range.start; row < range.end; ++row) {
                    const auto* pixels = image.ptr<Sample>(row);
                    if (channels == colorChannels) {
                        const int count = width * channels;
                        for (int index = 0; index < count; ++index)
                            localMax = std::max(localMax, static_cast<unsigned int>(pixels[index]));
                    } else {
                        for (int column = 0; column < width; ++column) {
                            const Sample* pixel = pixels + static_cast<std::size_t>(column) * channels;
                            localMax = std::max(localMax, static_cast<unsigned int>(pixel[0]));
                            localMax = std::max(localMax, static_cast<unsigned int>(pixel[1]));
                            localMax = std::max(localMax, static_cast<unsigned int>(pixel[2]));
                        }
                    }
                }
                unsigned int previous = globalMax.load(std::memory_order_relaxed);
                while (localMax > previous &&
                       !globalMax.compare_exchange_weak(previous, localMax, std::memory_order_relaxed)) {
                }
            });
            return static_cast<double>(globalMax.load(std::memory_order_relaxed));
        }

        double computeObservedMaximum(const cv::Mat& image) {
            const int depth = image.depth();
            const int channels = image.channels();

            if ((depth != CV_8U && depth != CV_16U) ||
                (channels != 1 && channels != 3 && channels != 4))
                throw std::invalid_argument(
                    "unsupported image type for intensity statistics");
            if (image.empty()) return 0.0;

            if ((channels == 1 || channels == 3) && image.isContinuous()) {
                double maximum = 0.0;
                cv::minMaxLoc(image.reshape(1), nullptr, &maximum);
                return maximum;
            }

            const int imageChannels = std::min(channels, 3);
            return depth == CV_8U
                ? computeObservedMaximumTyped<std::uint8_t>(image, imageChannels)
                : computeObservedMaximumTyped<std::uint16_t>(image, imageChannels);
        }

        bool readObservedMaximum(
            const nlohmann::json& provenance,
            double& maximum) {
            if (!provenance.is_object())
                return false;

            const auto field = provenance.find("observedMaximum");
            if (field == provenance.end() || !field->is_number())
                return false;

            maximum = field->get<double>();
            return std::isfinite(maximum) &&
                maximum >= 0.0 &&
                maximum <= DataNs::storageMaximumOf(CV_16U);
        }

        constexpr std::size_t CACHE_LOCK_COUNT = 64;

        std::mutex& cacheMutex(const fs::path& pyramidPath) {
            static std::array<std::mutex, CACHE_LOCK_COUNT> mutexes;
            const std::size_t index =
                std::hash<std::string>{}(pathToUtf8(pyramidPath)) % mutexes.size();
            return mutexes[index];
        }

        // L'appelant détient le verrou associé à entry.pyramidPath.
        bool reusePyramidCache(
            const fs::path& sourcePath,
            PyramidCacheEntry& entry,
            std::string& errorMessage) {
            if (!isPyramidCacheValid(sourcePath, entry.pyramidPath) ||
                !readPyramidShape(sourcePath, entry, errorMessage) ||
                !readObservedMaximum(
                    readProvenance(entry.pyramidPath), entry.observedMaximum) ||
                entry.observedMaximum > DataNs::storageMaximumOf(entry.type))
                return false;

            touchProvenance(entry.pyramidPath);
            entry.reused = true;
            return true;
        }

    }

    fs::path pyramidCacheDirectory(const fs::path& cacheDirectory) {
        return cacheDirectory / "pyramids";
    }

    // Deux chemins de même type : l'ordre (dossier du cache, puis source) est celui de toute l'API du cache.
    fs::path pyramidCachePath(const fs::path& cacheDirectory,  // NOLINT(bugprone-easily-swappable-parameters)
                              const fs::path& sourcePath) {
        fs::path fileName = sourcePath.stem();
        fileName += pathFromUtf8("_" + pathHash(sourcePath) + "_pyramid.tif");
        return cacheDirectory / fileName;
    }

    bool isPyramidCacheValid(const fs::path& sourcePath,  // NOLINT(bugprone-easily-swappable-parameters) : source, puis pyramide
                             const fs::path& pyramidPath) {
        try {
            std::error_code errorCode;
            if (!fs::is_regular_file(pyramidPath, errorCode)) return false;
            const std::uintmax_t pyramidSize = fs::file_size(pyramidPath, errorCode);
            if (errorCode || pyramidSize == 0) return false;
            const nlohmann::json provenance = readProvenance(pyramidPath);
            if (!provenance.is_object()) return false;
            // La version d'abord : un entier contre trois appels système, et un cache d'un autre format n'a pas à
            // être comparé à sa source pour être refusé.
            if (provenanceFormatVersion(provenance) != PYRAMID_FORMAT_VERSION) return false;
            double observedMaximum = 0.0;
            if (!readObservedMaximum(provenance, observedMaximum))
                return false;
            return provenance.value("source", nlohmann::json()) == sourceFingerprint(sourcePath);
        } catch (const std::exception&) {
            return false;
        }
    }

    bool tryReusePyramidCache(
        const fs::path& sourcePath,
        const fs::path& cacheDirectory,
        PyramidCacheEntry& entry,
        std::string& errorMessage) {
        entry = {};
        errorMessage.clear();

        try {
            entry.pyramidPath = pyramidCachePath(cacheDirectory, sourcePath);
            const std::lock_guard<std::mutex> cacheLock(
                cacheMutex(entry.pyramidPath));
            return reusePyramidCache(sourcePath, entry, errorMessage);
        }
        catch (const std::exception& exception) {
            errorMessage = exception.what();
            return false;
        }
    }

    bool preparePyramidCache(const fs::path& sourcePath, const fs::path& cacheDirectory, PyramidCacheEntry& entry,
                             std::string& errorMessage) {
        return preparePyramidCache(PyramidPreparationRequest{sourcePath, cacheDirectory, {}}, entry, errorMessage);
    }

    bool preparePyramidCache(const PyramidPreparationRequest& request, PyramidCacheEntry& entry,
                             std::string& errorMessage) {
        const auto& sourcePath = request.sourcePath;
        const auto& cacheDirectory = request.cacheDirectory;
        entry = {};
        entry.pyramidPath = pyramidCachePath(cacheDirectory, sourcePath);
        errorMessage.clear();
        try {
            std::error_code errorCode;
            const std::lock_guard<std::mutex> cacheLock(
                cacheMutex(entry.pyramidPath));
            if (request.isCanceled && request.isCanceled()) {
                errorMessage = "pyramid preparation canceled";
                return false;
            }
            fs::create_directories(cacheDirectory, errorCode);
            if (errorCode) {
                errorMessage = "cannot create " + pathToUtf8(cacheDirectory) + ": " + errorCode.message();
                return false;
            }
            if (reusePyramidCache(sourcePath, entry, errorMessage))
                return true;
            errorMessage.clear();   // cache illisible : on le refait
            return createPyramid(sourcePath, entry, errorMessage);
        } catch (const std::exception& exception) {
            errorMessage = exception.what();
            return false;
        }
    }

    std::size_t removeOrphanPyramids(const fs::path& cacheDirectory) {
        return removePyramidsIf(cacheDirectory, [&cacheDirectory](const fs::path& pyramidPath,
                                                                  const nlohmann::json& provenance) {
            // Le nom du fichier ne permet pas de retrouver la source : pathHash est à sens unique. Seule la
            // provenance garde le chemin.
            const auto source = provenance.find("source");
            if (source == provenance.end() || !source->is_object()) return false;
            const auto path = source->find("path");
            if (path == source->end() || !path->is_string()) return false;
            const fs::path recordedSource = pathFromUtf8(path->get<std::string>());
            std::error_code errorCode;
            if (!fs::exists(recordedSource, errorCode)) return true;   // la source a disparu
            // Clé périmée : ce fichier ne porte plus le nom que sa propre source produirait aujourd'hui, donc
            // personne ne le retrouvera. Arrive quand la clé change de règle (chemin enregistré avant la
            // canonicalisation) ou quand le dossier de l'œuvre a été déplacé.
            return pyramidCachePath(cacheDirectory, recordedSource).filename() != pyramidPath.filename();
        });
    }

    std::size_t removeStalePyramids(const fs::path& cacheDirectory, int maximumAgeDays) {
        if (maximumAgeDays <= 0) return 0;
        const std::int64_t limit = static_cast<std::int64_t>(maximumAgeDays) * SECONDS_PER_DAY;
        return removePyramidsIf(cacheDirectory, [limit](const fs::path&, const nlohmann::json& provenance) {
            const auto field = provenance.find("lastRead");
            if (field == provenance.end() || !field->is_number_integer()) return false;   // date inconnue : on garde
            return nowInSeconds() - field->get<std::int64_t>() > limit;
        });
    }

    std::size_t removeAllPyramids(const fs::path& cacheDirectory, bool* enumerationFailed) {
        return removePyramidsIf(
            cacheDirectory, [](const fs::path&, const nlohmann::json&) { return true; }, enumerationFailed);
    }
}
