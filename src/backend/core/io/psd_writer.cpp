// src/backend/core/io/psd_writer.cpp
#include "core/io/psd_writer.h"

#include "core/data/tile.h"
#include "core/io/cached_tiff_reader.h"
#include "core/io/file_replacement.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"

#include <opencv2/core/cvdef.h>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <ios>
#include <iosfwd>
#include <limits>
#include <memory>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace IONs {

    namespace {

        namespace fs = std::filesystem;

        constexpr std::uint32_t MAXIMUM_PSD_DIMENSION = 30000;
        constexpr std::uint32_t MAXIMUM_PSB_DIMENSION = 300000;
        constexpr std::uint64_t MAXIMUM_PSD_FILE_SIZE = 0x7fffffffULL;
        constexpr std::size_t MAXIMUM_LAYER_COUNT = 32767;
        constexpr std::uint32_t BITS_PER_BYTE = 8;
        constexpr std::uint32_t BYTES_PER_SAMPLE = 2;
        constexpr int RGB_CHANNEL_COUNT = 3;
        constexpr int LAYER_CHANNEL_COUNT = 4;   // R, G, B et transparence
        constexpr std::uint16_t PHOTOSHOP_BITS_PER_CHANNEL = 16;
        constexpr std::uint16_t RGB_COLOR_MODE = 3;
        constexpr std::uint16_t PSD_VERSION = 1;
        constexpr std::uint16_t PSB_VERSION = 2;
        constexpr std::uint16_t RAW_COMPRESSION = 0;
        constexpr std::uint16_t ICC_PROFILE_RESOURCE_ID = 0x040f;
        constexpr std::uint16_t SAMPLE_MAXIMUM = 65535;
        constexpr std::uint32_t BYTE_MASK = 0xff;
        constexpr char OPAQUE = static_cast<char>(BYTE_MASK);
        constexpr std::uint32_t ASCII_LIMIT = 0x80;
        constexpr std::size_t MAXIMUM_PASCAL_NAME_BYTES = 255;
        constexpr std::uint64_t PASCAL_NAME_ALIGNMENT = 4;
        // Tailles des champs fixes, pour l'estimation de la taille du fichier avant de l'écrire.
        constexpr std::uint64_t DOCUMENT_HEADER_BYTES = 26;
        constexpr std::uint64_t COLOR_MODE_SECTION_BYTES = 4;
        constexpr std::uint64_t RESOURCE_SECTION_LENGTH_BYTES = 4;
        constexpr std::uint64_t ICC_RESOURCE_HEADER_BYTES = 12;
        constexpr std::uint64_t PSD_LENGTH_BYTES = 4;
        constexpr std::uint64_t PSB_LENGTH_BYTES = 8;
        constexpr std::uint64_t LAYER_COUNT_BYTES = 2;
        constexpr std::uint64_t LAYER_RECT_AND_CHANNEL_COUNT_BYTES = 18;
        constexpr std::uint64_t CHANNEL_ID_BYTES = 2;
        constexpr std::uint64_t BLEND_HEADER_BYTES = 16;   // signature, mode, opacité, drapeaux, longueur des extras
        constexpr std::uint64_t MASK_AND_BLENDING_LENGTH_BYTES = 8;
        constexpr std::uint64_t TAGGED_BLOCK_HEADER_BYTES = 12;   // "8BIM", clé, longueur
        constexpr std::uint64_t UNICODE_LENGTH_BYTES = 4;
        constexpr std::uint64_t GLOBAL_MASK_BYTES = 4;
        constexpr std::uint64_t COMPRESSION_BYTES = 2;
        constexpr std::array<char, 4> PHOTOSHOP_SIGNATURE{'8', 'B', 'P', 'S'};
        constexpr std::array<char, 4> RESOURCE_SIGNATURE{'8', 'B', 'I', 'M'};
        constexpr std::array<char, 8> NORMAL_BLEND{'8', 'B', 'I', 'M', 'n', 'o', 'r', 'm'};
        constexpr std::array<char, 8> UNICODE_NAME_KEY{'8', 'B', 'I', 'M', 'l', 'u', 'n', 'i'};
        constexpr std::array<std::int16_t, LAYER_CHANNEL_COUNT> LAYER_CHANNEL_IDS{0, 1, 2, -1};
        // Cache lecteur dimensionné pour tenir au moins une bande horizontale complète (évite le thrashing entre
        // les passes R/G/B/A de chaque calque et les 3 passes du composite), plafonné à 128 Mio par lecteur.
        constexpr std::size_t MAXIMUM_READER_CACHE_BYTES = 128ULL * 1024 * 1024;
        constexpr std::size_t MINIMUM_STRIP_READER_CACHE_BYTES =
            static_cast<std::size_t>(2) * DataNs::BLOCK_SIZE * DataNs::BLOCK_SIZE *
            RGB_CHANNEL_COUNT * BYTES_PER_SAMPLE;
        constexpr std::size_t OUTPUT_STREAM_BUFFER_BYTES = 4ULL * 1024 * 1024;
        constexpr int PIXEL_TYPE_16UC3 = CV_16UC3;   // NOLINT(bugprone-signed-bitwise)
        constexpr int PIXEL_TYPE_16UC1 = CV_16UC1;   // NOLINT(bugprone-signed-bitwise)
        constexpr int PIXEL_TYPE_8UC1 = CV_8UC1;     // NOLINT(bugprone-signed-bitwise)

        // Décodage UTF-8 -> UTF-16 des noms de calques ; une séquence invalide devient U+FFFD.
        constexpr std::uint32_t UTF8_CONTINUATION_MASK = 0xc0;
        constexpr std::uint32_t UTF8_CONTINUATION_PREFIX = 0x80;
        constexpr std::uint32_t UTF8_CONTINUATION_PAYLOAD_MASK = 0x3f;
        constexpr std::uint32_t UTF8_CONTINUATION_SHIFT = 6;
        constexpr std::uint32_t UTF8_TWO_BYTE_MASK = 0xe0;
        constexpr std::uint32_t UTF8_TWO_BYTE_PREFIX = 0xc0;
        constexpr std::uint32_t UTF8_TWO_BYTE_PAYLOAD_MASK = 0x1f;
        constexpr std::uint32_t UTF8_THREE_BYTE_MASK = 0xf0;
        constexpr std::uint32_t UTF8_THREE_BYTE_PREFIX = 0xe0;
        constexpr std::uint32_t UTF8_THREE_BYTE_PAYLOAD_MASK = 0x0f;
        constexpr std::uint32_t UTF8_FOUR_BYTE_MASK = 0xf8;
        constexpr std::uint32_t UTF8_FOUR_BYTE_PREFIX = 0xf0;
        constexpr std::uint32_t UTF8_FOUR_BYTE_PAYLOAD_MASK = 0x07;
        constexpr std::uint32_t UTF8_TWO_BYTE_MINIMUM = 0x80;
        constexpr std::uint32_t UTF8_THREE_BYTE_MINIMUM = 0x800;
        constexpr std::uint32_t UTF8_FOUR_BYTE_MINIMUM = 0x10000;
        constexpr std::uint32_t UTF16_SURROGATE_START = 0xd800;
        constexpr std::uint32_t UTF16_SURROGATE_END = 0xdfff;
        constexpr std::uint32_t UTF16_LOW_SURROGATE_START = 0xdc00;
        constexpr std::uint32_t UTF16_SURROGATE_OFFSET = 0x10000;
        constexpr std::uint32_t UTF16_SURROGATE_PAYLOAD_MASK = 0x3ff;
        constexpr std::uint32_t UTF16_HIGH_SURROGATE_SHIFT = 10;
        constexpr std::uint32_t UNICODE_MAXIMUM = 0x10ffff;
        constexpr std::uint32_t UNICODE_REPLACEMENT_CHARACTER = 0xfffd;

        // Boîte englobante des pixels d'un calque, dans le repère de la région exportée ; vide tant qu'aucun pixel
        // n'a été vu.
        struct LayerBounds {
            int left = std::numeric_limits<int>::max();
            int top = std::numeric_limits<int>::max();
            int right = 0;
            int bottom = 0;

            bool empty() const { return left == std::numeric_limits<int>::max(); }
            std::uint64_t area() const {
                return empty() ? 0 : static_cast<std::uint64_t>(right - left) * static_cast<std::uint64_t>(bottom - top);
            }
        };

        std::uint64_t checkedAdd(std::uint64_t first, std::uint64_t second) {
            if (second > std::numeric_limits<std::uint64_t>::max() - first)
                throw std::runtime_error("Photoshop document size overflows 64-bit lengths");
            return first + second;
        }

        std::uint64_t checkedMultiply(std::uint64_t first, std::uint64_t second) {
            if (first != 0 && second > std::numeric_limits<std::uint64_t>::max() / first)
                throw std::runtime_error("Photoshop document size overflows 64-bit lengths");
            return first * second;
        }

        // Le format Photoshop est big-endian.
        void writeU16(std::ostream& output, std::uint16_t value) {
            const std::uint32_t wide = value;
            const std::array<char, 2> bytes{static_cast<char>(wide >> BITS_PER_BYTE), static_cast<char>(wide & BYTE_MASK)};
            output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }

        void writeU32(std::ostream& output, std::uint32_t value) {
            writeU16(output, static_cast<std::uint16_t>(value >> (2 * BITS_PER_BYTE)));
            writeU16(output, static_cast<std::uint16_t>(value));
        }

        void writeU64(std::ostream& output, std::uint64_t value) {
            writeU32(output, static_cast<std::uint32_t>(value >> (4 * BITS_PER_BYTE)));
            writeU32(output, static_cast<std::uint32_t>(value));
        }

        // Longueur de section : 4 octets en PSD, 8 en PSB.
        void writeLength(std::ostream& output, bool isLargeDocument, std::uint64_t length) {
            if (isLargeDocument)
                writeU64(output, length);
            else
                writeU32(output, static_cast<std::uint32_t>(length));
        }

        void storeSample(std::vector<std::uint8_t>& rowBytes, int column,   // NOLINT(bugprone-easily-swappable-parameters)
                         std::uint16_t sample) {
            const auto offset = static_cast<std::size_t>(column) * BYTES_PER_SAMPLE;
            rowBytes[offset] = static_cast<std::uint8_t>(sample >> BITS_PER_BYTE);
            rowBytes[offset + 1] = static_cast<std::uint8_t>(sample & BYTE_MASK);
        }

        struct Utf8CodePoint {
            std::uint32_t value = UNICODE_REPLACEMENT_CHARACTER;
            std::size_t byteCount = 1;
        };

        std::size_t utf8SequenceLength(std::uint32_t first, std::size_t remainingBytes) {
            if ((first & UTF8_TWO_BYTE_MASK) == UTF8_TWO_BYTE_PREFIX && remainingBytes >= 2) return 2;
            if ((first & UTF8_THREE_BYTE_MASK) == UTF8_THREE_BYTE_PREFIX && remainingBytes >= 3) return 3;
            if ((first & UTF8_FOUR_BYTE_MASK) == UTF8_FOUR_BYTE_PREFIX && remainingBytes >= 4) return 4;
            return 0;
        }

        std::uint32_t utf8PayloadMask(std::size_t byteCount) {
            if (byteCount == 2) return UTF8_TWO_BYTE_PAYLOAD_MASK;
            if (byteCount == 3) return UTF8_THREE_BYTE_PAYLOAD_MASK;
            return UTF8_FOUR_BYTE_PAYLOAD_MASK;
        }

        // Plus petit point de code qu'une séquence de cette longueur peut encoder sans être trop longue.
        std::uint32_t utf8MinimumValue(std::size_t byteCount) {
            if (byteCount == 2) return UTF8_TWO_BYTE_MINIMUM;
            if (byteCount == 3) return UTF8_THREE_BYTE_MINIMUM;
            return UTF8_FOUR_BYTE_MINIMUM;
        }

        bool appendContinuationBytes(Utf8CodePoint& decoded, const std::string& value, std::size_t index) {
            for (std::size_t offset = 1; offset < decoded.byteCount; ++offset) {
                const auto next = static_cast<std::uint32_t>(static_cast<std::uint8_t>(value[index + offset]));
                if ((next & UTF8_CONTINUATION_MASK) != UTF8_CONTINUATION_PREFIX) return false;
                decoded.value = (decoded.value << UTF8_CONTINUATION_SHIFT) | (next & UTF8_CONTINUATION_PAYLOAD_MASK);
            }
            return true;
        }

        Utf8CodePoint decodeUtf8(const std::string& value, std::size_t index) {
            const auto first = static_cast<std::uint32_t>(static_cast<std::uint8_t>(value[index]));
            if (first < ASCII_LIMIT) return {first, 1};
            Utf8CodePoint decoded;
            decoded.byteCount = utf8SequenceLength(first, value.size() - index);
            if (decoded.byteCount == 0) return {UNICODE_REPLACEMENT_CHARACTER, 1};
            decoded.value = first & utf8PayloadMask(decoded.byteCount);
            if (!appendContinuationBytes(decoded, value, index)) return {UNICODE_REPLACEMENT_CHARACTER, 1};
            // Contrôles sur le point de code complet : une demi-paire UTF-16 (ED A0 80 = U+D800), une valeur hors
            // d'Unicode ou un encodage trop long (C0 80 pour U+0000) deviennent un caractère de remplacement.
            const bool isSurrogate = decoded.value >= UTF16_SURROGATE_START && decoded.value <= UTF16_SURROGATE_END;
            const bool isOverlong = decoded.value < utf8MinimumValue(decoded.byteCount);
            if (decoded.value > UNICODE_MAXIMUM || isSurrogate || isOverlong) return {UNICODE_REPLACEMENT_CHARACTER, 1};
            return decoded;
        }

        void appendUtf16(std::vector<std::uint16_t>& output, std::uint32_t codePoint) {
            if (codePoint <= std::numeric_limits<std::uint16_t>::max()) {
                output.push_back(static_cast<std::uint16_t>(codePoint));
                return;
            }
            codePoint -= UTF16_SURROGATE_OFFSET;
            output.push_back(static_cast<std::uint16_t>(UTF16_SURROGATE_START + (codePoint >> UTF16_HIGH_SURROGATE_SHIFT)));
            output.push_back(static_cast<std::uint16_t>(UTF16_LOW_SURROGATE_START + (codePoint & UTF16_SURROGATE_PAYLOAD_MASK)));
        }

        // Nom en UTF-16, sans nul final : la longueur du bloc `luni` compte les caractères du nom seulement (un nul
        // compté apparaîtrait dans le nom chez les lecteurs qui ne le retirent pas, comme psd-tools).
        std::vector<std::uint16_t> utf16Name(const std::string& value) {
            std::vector<std::uint16_t> result;
            for (std::size_t index = 0; index < value.size();) {
                const Utf8CodePoint decoded = decodeUtf8(value, index);
                appendUtf16(result, decoded.value);
                index += decoded.byteCount;
            }
            return result;
        }

        // Nom Pascal lu par les logiciels qui ignorent le bloc `luni` : ASCII seulement (un caractère non ASCII
        // devient « _ »), pour ne jamais couper une séquence UTF-8 ni l'afficher dans un autre encodage.
        std::string pascalFallback(const std::string& name) {
            std::string fallback;
            for (std::size_t index = 0; index < name.size() && fallback.size() < MAXIMUM_PASCAL_NAME_BYTES;) {
                const Utf8CodePoint decoded = decodeUtf8(name, index);
                fallback.push_back(decoded.value < ASCII_LIMIT ? static_cast<char>(decoded.value) : '_');
                index += decoded.byteCount;
            }
            return fallback;
        }

        // Longueur, nom, puis bourrage jusqu'à un multiple de 4 octets.
        std::uint64_t pascalNameBytes(const std::string& name) {
            const std::uint64_t unpadded = 1 + pascalFallback(name).size();
            return (unpadded + PASCAL_NAME_ALIGNMENT - 1) & ~(PASCAL_NAME_ALIGNMENT - 1);
        }

        // Données du bloc `luni` : nombre de caractères, caractères, puis un mot nul de bourrage, hors du compte, si
        // nécessaire pour finir sur un multiple de 4 octets (comme Photoshop).
        std::uint64_t unicodeNameBytes(const std::string& name) {
            const std::uint64_t unpadded = UNICODE_LENGTH_BYTES + checkedMultiply(utf16Name(name).size(), BYTES_PER_SAMPLE);
            return (unpadded + PASCAL_NAME_ALIGNMENT - 1) & ~(PASCAL_NAME_ALIGNMENT - 1);
        }

        // Données supplémentaires d'un calque : longueurs du masque et des plages de fusion, nom Pascal, bloc `luni`.
        std::uint64_t extraDataBytes(const std::string& name) {
            return checkedAdd(MASK_AND_BLENDING_LENGTH_BYTES + pascalNameBytes(name),
                              TAGGED_BLOCK_HEADER_BYTES + unicodeNameBytes(name));
        }

        void writeDocumentHeader(std::ostream& output, bool isLargeDocument, cv::Size size) {
            output.write(PHOTOSHOP_SIGNATURE.data(), static_cast<std::streamsize>(PHOTOSHOP_SIGNATURE.size()));
            writeU16(output, isLargeDocument ? PSB_VERSION : PSD_VERSION);
            const std::array<char, 6> reserved{};
            output.write(reserved.data(), static_cast<std::streamsize>(reserved.size()));
            writeU16(output, static_cast<std::uint16_t>(RGB_CHANNEL_COUNT));
            writeU32(output, static_cast<std::uint32_t>(size.height));
            writeU32(output, static_cast<std::uint32_t>(size.width));
            writeU16(output, PHOTOSHOP_BITS_PER_CHANNEL);
            writeU16(output, RGB_COLOR_MODE);
            writeU32(output, 0);   // pas de table de couleurs
        }

        std::uint64_t iccResourceBytes(std::size_t iccSize) {
            return iccSize == 0 ? 0 : ICC_RESOURCE_HEADER_BYTES + iccSize + iccSize % 2;
        }

        // Section des ressources : sa longueur (sans compter le champ lui-même), puis le profil ICC éventuel.
        void writeImageResources(std::ostream& output, const std::vector<std::uint8_t>& iccProfile) {
            writeU32(output, static_cast<std::uint32_t>(iccResourceBytes(iccProfile.size())));
            if (iccProfile.empty()) return;
            output.write(RESOURCE_SIGNATURE.data(), static_cast<std::streamsize>(RESOURCE_SIGNATURE.size()));
            writeU16(output, ICC_PROFILE_RESOURCE_ID);
            writeU16(output, 0);   // nom de ressource vide (chaîne Pascal paire)
            writeU32(output, static_cast<std::uint32_t>(iccProfile.size()));
            output.write(reinterpret_cast<const char*>(iccProfile.data()),   // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
                         static_cast<std::streamsize>(iccProfile.size()));
            if (iccProfile.size() % 2 != 0) output.put('\0');
        }

        void writeUnicodeName(std::ostream& output, const std::string& name) {
            const std::vector<std::uint16_t> value = utf16Name(name);
            output.write(UNICODE_NAME_KEY.data(), static_cast<std::streamsize>(UNICODE_NAME_KEY.size()));
            writeU32(output, static_cast<std::uint32_t>(unicodeNameBytes(name)));
            writeU32(output, static_cast<std::uint32_t>(value.size()));
            for (const std::uint16_t character : value) writeU16(output, character);
            if (value.size() % 2 != 0) writeU16(output, 0);   // bourrage, hors du nombre de caractères
        }

        void writeLayerChannelRecords(std::ostream& output, bool isLargeDocument, const LayerBounds& bounds) {
            writeU16(output, static_cast<std::uint16_t>(LAYER_CHANNEL_COUNT));
            const std::uint64_t channelBytes = COMPRESSION_BYTES + bounds.area() * BYTES_PER_SAMPLE;
            for (const std::int16_t channelId : LAYER_CHANNEL_IDS) {
                writeU16(output, static_cast<std::uint16_t>(channelId));
                writeLength(output, isLargeDocument, channelBytes);
            }
        }

        void writeLayerNameData(std::ostream& output, const std::string& name) {
            output.write(NORMAL_BLEND.data(), static_cast<std::streamsize>(NORMAL_BLEND.size()));
            const std::array<char, 4> opacityAndFlags{OPAQUE, '\0', '\0', '\0'};   // opacité, détourage, drapeaux, remplissage
            output.write(opacityAndFlags.data(), static_cast<std::streamsize>(opacityAndFlags.size()));
            writeU32(output, static_cast<std::uint32_t>(extraDataBytes(name)));
            writeU32(output, 0);   // pas de masque de calque
            writeU32(output, 0);   // pas de plages de fusion
            const std::string fallback = pascalFallback(name);
            output.put(static_cast<char>(fallback.size()));
            output.write(fallback.data(), static_cast<std::streamsize>(fallback.size()));
            for (std::uint64_t written = 1 + fallback.size(); written < pascalNameBytes(name); ++written) output.put('\0');
            writeUnicodeName(output, name);
        }

        void writeLayerRecord(std::ostream& output, bool isLargeDocument, const LayerBounds& bounds,
                              const std::string& name) {
            writeU32(output, static_cast<std::uint32_t>(bounds.top));
            writeU32(output, static_cast<std::uint32_t>(bounds.left));
            writeU32(output, static_cast<std::uint32_t>(bounds.bottom));
            writeU32(output, static_cast<std::uint32_t>(bounds.right));
            writeLayerChannelRecords(output, isLargeDocument, bounds);
            writeLayerNameData(output, name);
        }

        // Bande de `area` qui commence à la ligne `y` (repère de la source) et s'arrête au bord du bloc TIFF suivant :
        // chaque bloc est ainsi décodé une seule fois par passe sur la zone.
        cv::Rect bandAt(const cv::Rect& area, int y) {
            const int blockEnd = (y / DataNs::BLOCK_SIZE + 1) * DataNs::BLOCK_SIZE;
            return {area.x, y, area.width, std::min(area.br().y, blockEnd) - y};
        }

        // Les trois TIFF de la mosaïque, chacun ouvert une fois pour toute l'écriture.
        struct SourceReaders {
            std::unique_ptr<CachedTiffReaderClass> image;
            std::unique_ptr<CachedTiffReaderClass> provenance;
            std::unique_ptr<CachedTiffReaderClass> mask;
        };

        struct TileLayout {
            int tileWidth = DataNs::BLOCK_SIZE;
            std::size_t tileBytes = 0;
            bool tiled = false;
        };

        struct BandCacheSpec {
            int regionWidth = 0;
            TileLayout layout;
        };

        // Sonde les dimensions réelles des tuiles (ou des bandes) du TIFF pour dimensionner le cache lecteur sans jamais
        // rejeter un bloc valide (même sur un recadrage étroit ou une bande compressée > 1 bloc).
        TileLayout probeTileLayout(const fs::path& path, int expectedType) {
            TileLayout layout;
            const std::size_t defaultElemBytes = CV_ELEM_SIZE(expectedType);
            layout.tileBytes = static_cast<std::size_t>(DataNs::BLOCK_SIZE) * DataNs::BLOCK_SIZE * defaultElemBytes;
            const std::unique_ptr<TIFF, decltype(&TIFFClose)> tiff(openTiff(path, "r"), &TIFFClose);
            if (!tiff) return layout;
            if (TIFFIsTiled(tiff.get()) == 0) {
                const tmsize_t stripBytes = TIFFStripSize(tiff.get());
                if (stripBytes > 0)
                    layout.tileBytes = std::max(layout.tileBytes, static_cast<std::size_t>(stripBytes));
                return layout;
            }
            std::uint32_t tileWidth = 0;
            std::uint32_t tileLength = 0;
            const tmsize_t tiffTileBytes = TIFFTileSize(tiff.get());
            if (!TIFFGetField(tiff.get(), TIFFTAG_TILEWIDTH, &tileWidth) || tileWidth == 0 ||
                !TIFFGetField(tiff.get(), TIFFTAG_TILELENGTH, &tileLength) || tileLength == 0 ||
                tiffTileBytes <= 0 || tileWidth > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
                return layout;
            }
            const std::size_t expectedTileBytes =
                static_cast<std::size_t>(tileWidth) * static_cast<std::size_t>(tileLength) * defaultElemBytes;
            layout.tileWidth = static_cast<int>(tileWidth);
            layout.tileBytes = std::max(static_cast<std::size_t>(tiffTileBytes), expectedTileBytes);
            layout.tiled = true;
            return layout;
        }

        std::size_t cacheBytesForBand(const BandCacheSpec& spec) {
            const int tileWidth = std::max(1, spec.layout.tileWidth);
            const std::size_t blocksAcross = static_cast<std::size_t>(
                (std::max(1, spec.regionWidth) - 1) / tileWidth + 2);
            const std::size_t blockBytes = std::max<std::size_t>(1, spec.layout.tileBytes);
            const std::size_t budgetCeiling = std::max(MAXIMUM_READER_CACHE_BYTES, blockBytes);
            std::size_t minimumBytes =
                blockBytes > budgetCeiling / std::size_t{2} ? budgetCeiling : std::size_t{2} * blockBytes;
            if (!spec.layout.tiled)
                minimumBytes = std::max(minimumBytes, std::min(MINIMUM_STRIP_READER_CACHE_BYTES, budgetCeiling));
            const std::size_t bandBytes = blocksAcross > budgetCeiling / blockBytes
                ? budgetCeiling
                : blocksAcross * blockBytes;
            return std::clamp(bandBytes, minimumBytes, budgetCeiling);
        }

        struct ReaderSpec {
            const fs::path& path;
            int expectedType = 0;
            int regionWidth = 0;
        };

        bool openReader(const ReaderSpec& spec, std::unique_ptr<CachedTiffReaderClass>& reader,
                        std::string& errorMessage) {
            const TileLayout layout = probeTileLayout(spec.path, spec.expectedType);
            reader = std::make_unique<CachedTiffReaderClass>(spec.path, cacheBytesForBand({spec.regionWidth, layout}));
            if (!reader->open(errorMessage)) return false;
            if (!layout.tiled) reader->reserveForRows(DataNs::BLOCK_SIZE);
            if (reader->getType() == spec.expectedType) return true;
            errorMessage = "Photoshop export received a TIFF with an unexpected pixel type: " + pathToUtf8(spec.path);
            return false;
        }

        std::uint64_t decodeCount(const std::unique_ptr<CachedTiffReaderClass>& reader) {
            if (!reader) return 0;
            const TiffReadStatistics& statistics = reader->getStatistics();
            return statistics.tileDecodeCount + statistics.stripDecodeCount;
        }

        // ---- Calques : première passe, boîtes englobantes ----

        struct LayerData {
            std::vector<int> layerIndexById;   // table plate indexée par tileId (0..65535), -1 si absent
            std::vector<PhotoshopLayer> activeLayers;
            std::vector<LayerBounds> activeBounds;
        };

        struct LayerScan {
            const PhotoshopExportRequest& request;
            SourceReaders& readers;
            LayerData& layerData;
            std::string& errorMessage;
        };

        bool openLayerMaps(const LayerScan& scan) {
            const int width = scan.request.region.width;
            if (!openReader({scan.request.provenanceTiffPath, PIXEL_TYPE_16UC1, width}, scan.readers.provenance,
                            scan.errorMessage) ||
                !openReader({scan.request.maskTiffPath, PIXEL_TYPE_8UC1, width}, scan.readers.mask, scan.errorMessage))
                return false;
            const cv::Size imageSize = scan.readers.image->getSize();
            if (scan.readers.provenance->getSize() == imageSize && scan.readers.mask->getSize() == imageSize) return true;
            scan.errorMessage = "Photoshop provenance and mask dimensions must match the source TIFF";
            return false;
        }

        bool indexLayers(const LayerScan& scan) {
            scan.layerData.layerIndexById.assign(static_cast<std::size_t>(SAMPLE_MAXIMUM) + 1, -1);
            for (std::size_t index = 0; index < scan.request.layers.size(); ++index) {
                const int tileId = scan.request.layers[index].tileId;
                if (tileId < 0 || tileId > SAMPLE_MAXIMUM ||
                    scan.layerData.layerIndexById[static_cast<std::size_t>(tileId)] != -1) {
                    scan.errorMessage = "Photoshop layers must have unique tile IDs in the 16-bit range";
                    return false;
                }
                scan.layerData.layerIndexById[static_cast<std::size_t>(tileId)] = static_cast<int>(index);
            }
            return true;
        }

        void extendBounds(LayerBounds& bounds, int column, int row) {
            bounds.left = std::min(bounds.left, column);
            bounds.top = std::min(bounds.top, row);
            bounds.right = std::max(bounds.right, column + 1);
            bounds.bottom = std::max(bounds.bottom, row + 1);
        }

        // Une bande de provenance et de masque ; `regionRow` est la ligne de sa première rangée dans le repère de la
        // région exportée.
        struct ScanBand {
            cv::Mat provenance;
            cv::Mat mask;
            int regionRow = 0;
        };

        bool scanRow(const LayerScan& scan, const ScanBand& band, int row, std::vector<LayerBounds>& bounds) {
            const auto* ids = band.provenance.ptr<std::uint16_t>(row);
            const auto* valid = band.mask.ptr<std::uint8_t>(row);
            const int* indexById = scan.layerData.layerIndexById.data();
            for (int column = 0; column < band.provenance.cols; ++column) {
                if (valid[column] == 0) continue;
                const int foundIndex = indexById[ids[column]];
                if (foundIndex < 0) {
                    scan.errorMessage = "Photoshop provenance references unknown tile ID " + std::to_string(ids[column]);
                    return false;
                }
                extendBounds(bounds[static_cast<std::size_t>(foundIndex)], column, band.regionRow + row);
            }
            return true;
        }

        bool scanLayerBounds(const LayerScan& scan, std::vector<LayerBounds>& bounds) {
            const cv::Rect& region = scan.request.region;
            ScanBand band;
            for (int y = region.y; y < region.br().y;) {
                const cv::Rect rectangle = bandAt(region, y);
                band.regionRow = y - region.y;
                if (!scan.readers.provenance->readRegion(rectangle, band.provenance, scan.errorMessage) ||
                    !scan.readers.mask->readRegion(rectangle, band.mask, scan.errorMessage))
                    return false;
                for (int row = 0; row < rectangle.height; ++row)
                    if (!scanRow(scan, band, row, bounds)) return false;
                y += rectangle.height;
            }
            return true;
        }

        bool prepareLayers(const LayerScan& scan) {
            if (!openLayerMaps(scan) || !indexLayers(scan)) return false;
            std::vector<LayerBounds> bounds(scan.request.layers.size());
            if (!scanLayerBounds(scan, bounds)) return false;
            // Une tuile sans aucun pixel retenu dans la région ne donne pas de calque.
            for (std::size_t index = 0; index < scan.request.layers.size(); ++index) {
                if (bounds[index].empty()) continue;
                scan.layerData.activeLayers.push_back(scan.request.layers[index]);
                scan.layerData.activeBounds.push_back(bounds[index]);
            }
            return true;
        }

        // ---- Taille du document, contrôlée avant d'écrire ----

        struct DocumentSizeRequest {
            const PhotoshopExportRequest& request;
            const LayerData& layerData;
            std::size_t iccSize = 0;
        };

        std::uint64_t compositeBytes(const cv::Rect& region) {
            const std::uint64_t pixelCount = checkedMultiply(static_cast<std::uint64_t>(region.width),
                                                             static_cast<std::uint64_t>(region.height));
            return checkedAdd(COMPRESSION_BYTES, checkedMultiply(pixelCount, std::uint64_t{RGB_CHANNEL_COUNT} * BYTES_PER_SAMPLE));
        }

        std::uint64_t layerBytes(const PhotoshopLayer& layer, const LayerBounds& bounds, std::uint64_t lengthBytes) {
            const std::uint64_t channelBytes = checkedAdd(COMPRESSION_BYTES, checkedMultiply(bounds.area(), BYTES_PER_SAMPLE));
            const std::uint64_t recordBytes = LAYER_RECT_AND_CHANNEL_COUNT_BYTES +
                                              LAYER_CHANNEL_COUNT * (CHANNEL_ID_BYTES + lengthBytes) + BLEND_HEADER_BYTES;
            return checkedAdd(checkedAdd(recordBytes, extraDataBytes(layer.name)),
                              checkedMultiply(LAYER_CHANNEL_COUNT, channelBytes));
        }

        // Contenu de la section « calques et masques », sans son propre champ de longueur.
        std::uint64_t layerSectionBytes(const DocumentSizeRequest& size, std::uint64_t lengthBytes) {
            if (!size.request.splitLayers) return 0;
            std::uint64_t infoBytes = LAYER_COUNT_BYTES;
            for (std::size_t index = 0; index < size.layerData.activeLayers.size(); ++index)
                infoBytes = checkedAdd(infoBytes, layerBytes(size.layerData.activeLayers[index],
                                                             size.layerData.activeBounds[index], lengthBytes));
            const std::uint64_t sectionBytes = checkedAdd(checkedAdd(lengthBytes, infoBytes), GLOBAL_MASK_BYTES);
            if (!size.request.isLargeDocument && sectionBytes > std::numeric_limits<std::uint32_t>::max())
                throw std::runtime_error("Photoshop layer section exceeds the PSD length limit");
            return sectionBytes;
        }

        std::uint64_t documentSize(const DocumentSizeRequest& size) {
            const std::uint64_t lengthBytes = size.request.isLargeDocument ? PSB_LENGTH_BYTES : PSD_LENGTH_BYTES;
            const std::uint64_t headerBytes = DOCUMENT_HEADER_BYTES + COLOR_MODE_SECTION_BYTES +
                                              RESOURCE_SECTION_LENGTH_BYTES + iccResourceBytes(size.iccSize);
            const std::uint64_t layerSection = checkedAdd(lengthBytes, layerSectionBytes(size, lengthBytes));
            return checkedAdd(checkedAdd(headerBytes, layerSection), compositeBytes(size.request.region));
        }

        constexpr double BYTES_PER_GIBIBYTE = 1024.0 * 1024.0 * 1024.0;
        constexpr int GIBIBYTE_DECIMALS = 2;

        std::string gibibytes(std::uint64_t bytes) {
            std::ostringstream text;
            text << std::fixed << std::setprecision(GIBIBYTE_DECIMALS) << static_cast<double>(bytes) / BYTES_PER_GIBIBYTE
                 << " GiB";
            return text.str();
        }

        // Un PSB uncompressé peut faire des dizaines de Gio : on vérifie la place avant d'écrire plutôt que de remplir
        // le volume et d'échouer à la fin. Une taille de volume illisible ne bloque pas l'export.
        bool checkFreeSpace(const fs::path& destinationPath, std::uint64_t expectedSize, std::string& errorMessage) {
            std::error_code errorCode;
            const fs::path directory = destinationPath.has_parent_path() ? destinationPath.parent_path() : fs::path(".");
            const fs::space_info space = fs::space(directory, errorCode);
            if (errorCode || space.available >= expectedSize) return true;
            errorMessage = "not enough free disk space for the Photoshop document: " + gibibytes(expectedSize) +
                           " needed, " + gibibytes(space.available) + " available";
            return false;
        }

        bool validateExpectedSize(const DocumentSizeRequest& size, std::string& errorMessage) {
            if (size.iccSize > std::numeric_limits<std::uint32_t>::max() - ICC_RESOURCE_HEADER_BYTES - 1) {
                errorMessage = "ICC profile is too large to store in a Photoshop document";
                return false;
            }
            const std::uint64_t expectedSize = documentSize(size);
            if (!size.request.isLargeDocument && expectedSize > MAXIMUM_PSD_FILE_SIZE) {
                errorMessage = "PSD file would exceed the 2 GiB format limit; export as PSB instead";
                return false;
            }
            if (expectedSize > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max())) {
                errorMessage = "Photoshop file exceeds the supported size";
                return false;
            }
            return checkFreeSpace(size.request.destinationPath, expectedSize, errorMessage);
        }

        // ---- Écriture des pixels ----

        struct PixelWriter {
            std::ostream& output;
            SourceReaders& readers;
            std::string& errorMessage;
        };

        bool writeRow(const PixelWriter& writer, const std::vector<std::uint8_t>& rowBytes) {
            writer.output.write(reinterpret_cast<const char*>(rowBytes.data()),   // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
                                static_cast<std::streamsize>(rowBytes.size()));
            if (writer.output) return true;
            writer.errorMessage = "cannot write Photoshop image data";
            return false;
        }

        struct LayerChannel {
            int tileId = 0;
            int channel = 0;   // 0 à 2 : R, G, B ; 3 : transparence
        };

        struct LayerPixels {
            cv::Mat provenance;
            cv::Mat mask;
            cv::Mat image;
        };

        std::uint16_t layerSample(const LayerChannel& channel, bool assigned, const std::uint16_t* samples, int column) {
            if (!assigned) return 0;
            if (channel.channel == RGB_CHANNEL_COUNT) return SAMPLE_MAXIMUM;
            return samples[column * RGB_CHANNEL_COUNT + channel.channel];   // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        }

        void encodeLayerRow(const LayerPixels& pixels, int row, const LayerChannel& channel,
                            std::vector<std::uint8_t>& rowBytes) {
            const auto* ids = pixels.provenance.ptr<std::uint16_t>(row);
            const auto* valid = pixels.mask.ptr<std::uint8_t>(row);
            const auto* samples = channel.channel < RGB_CHANNEL_COUNT ? pixels.image.ptr<std::uint16_t>(row) : nullptr;
            for (int column = 0; column < pixels.provenance.cols; ++column) {
                const bool assigned = valid[column] != 0 && ids[column] == channel.tileId;
                storeSample(rowBytes, column, layerSample(channel, assigned, samples, column));
            }
        }

        // Une bande lue une seule fois (provenance, masque et, pour R/G/B, image), puis écrite ligne par ligne.
        bool writeLayerBand(const PixelWriter& writer, const cv::Rect& band, const LayerChannel& channel) {
            LayerPixels pixels;
            if (!writer.readers.provenance->readRegion(band, pixels.provenance, writer.errorMessage) ||
                !writer.readers.mask->readRegion(band, pixels.mask, writer.errorMessage) ||
                (channel.channel < RGB_CHANNEL_COUNT &&
                 !writer.readers.image->readRegion(band, pixels.image, writer.errorMessage)))
                return false;
            std::vector<std::uint8_t> rowBytes(static_cast<std::size_t>(band.width) * BYTES_PER_SAMPLE);
            for (int row = 0; row < band.height; ++row) {
                encodeLayerRow(pixels, row, channel, rowBytes);
                if (!writeRow(writer, rowBytes)) return false;
            }
            return true;
        }

        // `area` : boîte englobante du calque dans le repère de la source.
        bool writeLayerChannel(const PixelWriter& writer, const cv::Rect& area, const LayerChannel& channel) {
            writeU16(writer.output, RAW_COMPRESSION);
            for (int y = area.y; y < area.br().y;) {
                const cv::Rect band = bandAt(area, y);
                if (!writeLayerBand(writer, band, channel)) return false;
                y += band.height;
            }
            return true;
        }

        bool writeLayerPixels(const PixelWriter& writer, const PhotoshopExportRequest& request,
                              const LayerData& layerData) {
            for (std::size_t index = 0; index < layerData.activeLayers.size(); ++index) {
                const LayerBounds& bounds = layerData.activeBounds[index];
                const cv::Rect area(request.region.x + bounds.left, request.region.y + bounds.top,
                                    bounds.right - bounds.left, bounds.bottom - bounds.top);
                for (int channel = 0; channel < LAYER_CHANNEL_COUNT; ++channel)
                    if (!writeLayerChannel(writer, area, {layerData.activeLayers[index].tileId, channel})) return false;
            }
            return true;
        }

        void encodeCompositeRow(const cv::Mat& pixels, int row,   // NOLINT(bugprone-easily-swappable-parameters)
                                int channel, std::vector<std::uint8_t>& rowBytes) {
            const auto* samples = pixels.ptr<std::uint16_t>(row);
            for (int column = 0; column < pixels.cols; ++column)
                storeSample(rowBytes, column, samples[column * RGB_CHANNEL_COUNT + channel]);   // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        }

        bool writeCompositeChannel(const PixelWriter& writer, const cv::Rect& region, int channel) {
            std::vector<std::uint8_t> rowBytes(static_cast<std::size_t>(region.width) * BYTES_PER_SAMPLE);
            cv::Mat pixels;
            for (int y = region.y; y < region.br().y;) {
                const cv::Rect band = bandAt(region, y);
                if (!writer.readers.image->readRegion(band, pixels, writer.errorMessage)) return false;
                for (int row = 0; row < band.height; ++row) {
                    encodeCompositeRow(pixels, row, channel, rowBytes);
                    if (!writeRow(writer, rowBytes)) return false;
                }
                y += band.height;
            }
            return true;
        }

        // Image fusionnée, plan par plan (R, puis G, puis B), comme le veut le format.
        bool writeComposite(const PixelWriter& writer, const cv::Rect& region) {
            writeU16(writer.output, RAW_COMPRESSION);
            for (int channel = 0; channel < RGB_CHANNEL_COUNT; ++channel)
                if (!writeCompositeChannel(writer, region, channel)) return false;
            return true;
        }

        // ---- Assemblage du document ----

        struct DocumentContext {
            const PhotoshopExportRequest& request;
            SourceReaders& readers;
            const LayerData& layerData;
            const std::vector<std::uint8_t>& iccProfile;
        };

        bool writeLayerRecords(std::ostream& output, const DocumentContext& document) {
            writeU16(output, static_cast<std::uint16_t>(document.layerData.activeLayers.size()));
            for (std::size_t index = 0; index < document.layerData.activeLayers.size(); ++index)
                writeLayerRecord(output, document.request.isLargeDocument, document.layerData.activeBounds[index],
                                 document.layerData.activeLayers[index].name);
            return static_cast<bool>(output);
        }

        // Les longueurs de section ne sont connues qu'après coup : elles sont réservées, puis réécrites à leur place.
        bool patchLength(std::ostream& output, std::streampos position, bool isLargeDocument, std::uint64_t length) {
            const std::streampos end = output.tellp();
            output.seekp(position);
            writeLength(output, isLargeDocument, length);
            output.seekp(end);
            return static_cast<bool>(output);
        }

        bool writeLayerSection(std::ostream& output, const DocumentContext& document, std::string& errorMessage) {
            const bool isLarge = document.request.isLargeDocument;
            const std::streampos sectionLength = output.tellp();
            writeLength(output, isLarge, 0);
            const std::streampos infoLength = output.tellp();
            writeLength(output, isLarge, 0);
            const std::streampos infoStart = output.tellp();
            const PixelWriter writer{output, document.readers, errorMessage};
            if (!writeLayerRecords(output, document) || !writeLayerPixels(writer, document.request, document.layerData))
                return false;
            const auto infoBytes = static_cast<std::uint64_t>(output.tellp() - infoStart);
            writeU32(output, 0);   // pas de masque global
            const auto sectionBytes = static_cast<std::uint64_t>(output.tellp() - infoLength);
            if (patchLength(output, infoLength, isLarge, infoBytes) && patchLength(output, sectionLength, isLarge, sectionBytes))
                return true;
            errorMessage = "cannot finish writing the Photoshop layer section";
            return false;
        }

        bool writeDocumentBody(std::ostream& output, const DocumentContext& document, std::string& errorMessage) {
            writeDocumentHeader(output, document.request.isLargeDocument, document.request.region.size());
            writeImageResources(output, document.iccProfile);
            if (document.request.splitLayers) {
                if (!writeLayerSection(output, document, errorMessage)) return false;
            } else {
                writeLength(output, document.request.isLargeDocument, 0);   // pas de calque
            }
            return writeComposite({output, document.readers, errorMessage}, document.request.region);
        }

        bool writeDocumentFile(const fs::path& temporaryPath, const DocumentContext& document, std::string& errorMessage) {
            std::vector<char> ioBuffer(OUTPUT_STREAM_BUFFER_BYTES);
            std::ofstream output;
            output.rdbuf()->pubsetbuf(ioBuffer.data(), static_cast<std::streamsize>(ioBuffer.size()));
            output.open(temporaryPath, std::ios::binary | std::ios::trunc);
            if (!output) {
                errorMessage = "cannot create Photoshop temporary file '" + pathToUtf8(temporaryPath) + "'";
                return false;
            }
            if (!writeDocumentBody(output, document, errorMessage)) {
                if (errorMessage.empty()) errorMessage = "cannot write Photoshop image data";
                return false;
            }
            output.close();
            if (output) return true;
            errorMessage = "cannot finish writing Photoshop image data";
            return false;
        }

        // ---- Contrôles et publication ----

        bool validateRequest(const PhotoshopExportRequest& request, std::string& errorMessage) {
            const std::string format = request.isLargeDocument ? "PSB" : "PSD";
            const cv::Rect& region = request.region;
            if (region.x < 0 || region.y < 0 || region.width <= 0 || region.height <= 0) {
                errorMessage = format + " region must have positive dimensions and non-negative coordinates";
                return false;
            }
            const std::uint32_t maximum = request.isLargeDocument ? MAXIMUM_PSB_DIMENSION : MAXIMUM_PSD_DIMENSION;
            if (static_cast<std::uint32_t>(region.width) > maximum || static_cast<std::uint32_t>(region.height) > maximum) {
                errorMessage = format + " dimensions cannot exceed " + std::to_string(maximum) + " pixels";
                return false;
            }
            if (request.splitLayers && request.layers.size() > MAXIMUM_LAYER_COUNT) {
                errorMessage = format + " cannot contain more than " + std::to_string(MAXIMUM_LAYER_COUNT) + " layers";
                return false;
            }
            return true;
        }

        bool openSource(const PhotoshopExportRequest& request, SourceReaders& readers, std::string& errorMessage) {
            if (!openReader({request.sourceTiffPath, PIXEL_TYPE_16UC3, request.region.width}, readers.image, errorMessage))
                return false;
            const cv::Rect source({0, 0}, readers.image->getSize());
            if ((request.region & source) == request.region) return true;
            errorMessage = std::string(request.isLargeDocument ? "PSB" : "PSD") + " region extends beyond the source TIFF";
            return false;
        }

        bool readIccProfile(const fs::path& sourcePath, std::vector<std::uint8_t>& iccProfile, std::string& errorMessage) {
            double scaleX = 1.0;
            double scaleY = 1.0;
            return PyramidalTiffReaderClass(sourcePath).readMetadata(iccProfile, scaleX, scaleY, errorMessage);
        }

        bool writeTemporaryDocument(const PhotoshopExportRequest& request, const fs::path& temporaryPath,
                                    std::string& errorMessage, PhotoshopWriteStatistics& statistics) {
            SourceReaders readers;
            LayerData layerData;
            std::vector<std::uint8_t> iccProfile;
            const bool ready = openSource(request, readers, errorMessage) &&
                               (!request.splitLayers || prepareLayers({request, readers, layerData, errorMessage})) &&
                               readIccProfile(request.sourceTiffPath, iccProfile, errorMessage) &&
                               validateExpectedSize({request, layerData, iccProfile.size()}, errorMessage);
            const bool written =
                ready && writeDocumentFile(temporaryPath, {request, readers, layerData, iccProfile}, errorMessage);
            statistics.tileDecodeCount =
                decodeCount(readers.image) + decodeCount(readers.provenance) + decodeCount(readers.mask);
            return written;
        }

        void removeTemporaryFile(const fs::path& path) {
            std::error_code ignored;
            fs::remove(path, ignored);
        }

        // Sans remplacement, le contrôle de la destination et le renommage sont une seule opération du système : un
        // fichier créé par un autre processus pendant l'écriture n'est jamais écrasé.
        bool publish(const fs::path& temporaryPath, const PhotoshopExportRequest& request, std::string& errorMessage) {
            if (request.replaceExisting) return replaceFile(temporaryPath, request.destinationPath, errorMessage);
            return renameWithoutReplacing(temporaryPath, request.destinationPath, errorMessage);
        }

        bool writeAndPublish(const PhotoshopExportRequest& request, std::string& errorMessage,
                             PhotoshopWriteStatistics& statistics) {
            const fs::path temporaryPath = makeTemporaryPath(request.destinationPath);
            try {
                if (writeTemporaryDocument(request, temporaryPath, errorMessage, statistics) &&
                    publish(temporaryPath, request, errorMessage))
                    return true;
            } catch (const std::exception& exception) {
                errorMessage = exception.what();
            }
            removeTemporaryFile(temporaryPath);
            return false;
        }

    }

    bool writePhotoshopDocument(const PhotoshopExportRequest& request, std::string& errorMessage,
                                PhotoshopWriteStatistics* statistics) {
        errorMessage.clear();
        PhotoshopWriteStatistics localStatistics;
        PhotoshopWriteStatistics& target = statistics ? *statistics : localStatistics;
        target = {};
        if (!validateRequest(request, errorMessage)) return false;
        return writeAndPublish(request, errorMessage, target);
    }

}
