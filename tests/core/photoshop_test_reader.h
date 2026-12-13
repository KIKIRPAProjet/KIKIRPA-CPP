// tests/core/photoshop_test_reader.h
#pragma once

// Lecteur PSD / PSB minimal, pour les tests : il relit tout le document que IONs::writePhotoshopDocument écrit (en-tête,
// ressource ICC, calques avec leurs noms et leurs canaux, composite) et contrôle chaque longueur déclarée par rapport à
// la section qui la contient. Toute lecture est bornée : un fichier tronqué ou incohérent donne une erreur, jamais une
// lecture hors du tampon.

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace PhotoshopTestNs {

    constexpr std::uint16_t ICC_PROFILE_RESOURCE_ID = 0x040f;
    constexpr std::size_t PASCAL_NAME_ALIGNMENT = 4;
    constexpr int RGB_CHANNEL_COUNT = 3;
    constexpr int BITS_PER_BYTE = 8;
    constexpr std::size_t LARGE_LENGTH_BYTES = 8;   // longueurs de section d'un PSB
    constexpr std::size_t HEADER_RESERVED_BYTES = 6;

    struct Layer {
        int top = 0;
        int left = 0;
        int bottom = 0;
        int right = 0;
        std::string pascalName;
        std::u16string unicodeName;   // tel quel : un nul compté dans la longueur y resterait, comme chez psd-tools
        std::vector<std::int16_t> channelIds;
        std::vector<std::vector<std::uint16_t>> channels;   // un plan par canal, ligne par ligne
    };

    struct Document {
        std::uint16_t version = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint16_t channelCount = 0;
        std::uint16_t depth = 0;
        std::uint16_t colorMode = 0;
        std::vector<std::uint8_t> iccProfile;
        bool hasLayerSection = false;
        std::vector<Layer> layers;
        std::array<std::vector<std::uint16_t>, RGB_CHANNEL_COUNT> composite;
    };

    // Lecture big-endian bornée par la fin d'une section.
    class CursorClass {
        public:
            CursorClass(const std::vector<std::uint8_t>& bytes, std::size_t begin, std::size_t end)
                : bytes(bytes), position(begin), limit(end) {
                if (end > bytes.size() || begin > end) throw std::runtime_error("section outside the file");
            }

            std::uint64_t read(std::size_t byteCount) {
                require(byteCount);
                std::uint64_t value = 0;
                for (std::size_t index = 0; index < byteCount; ++index)
                    value = (value << BITS_PER_BYTE) | bytes[position + index];
                position += byteCount;
                return value;
            }
            std::uint16_t u16() { return static_cast<std::uint16_t>(read(2)); }
            std::uint32_t u32() { return static_cast<std::uint32_t>(read(4)); }
            std::uint64_t length(bool isLarge) { return read(isLarge ? LARGE_LENGTH_BYTES : 4); }
            std::string text(std::size_t byteCount) {
                require(byteCount);
                std::string value(bytes.begin() + static_cast<std::ptrdiff_t>(position),
                                  bytes.begin() + static_cast<std::ptrdiff_t>(position + byteCount));
                position += byteCount;
                return value;
            }
            void skip(std::size_t byteCount) {
                require(byteCount);
                position += byteCount;
            }
            // Sous-curseur sur les `byteCount` octets suivants ; ce curseur passe après eux.
            CursorClass section(std::uint64_t byteCount) {
                require(byteCount);
                CursorClass inner(bytes, position, position + static_cast<std::size_t>(byteCount));
                position += static_cast<std::size_t>(byteCount);
                return inner;
            }
            std::size_t offset() const { return position; }
            std::size_t remaining() const { return limit - position; }

        private:
            void require(std::uint64_t byteCount) const {
                if (byteCount > limit - position) throw std::runtime_error("read past the end of its section");
            }

            const std::vector<std::uint8_t>& bytes;
            std::size_t position;
            std::size_t limit;
    };

    inline void readHeader(CursorClass& cursor, Document& document) {
        if (cursor.text(4) != "8BPS") throw std::runtime_error("bad signature");
        document.version = cursor.u16();
        cursor.skip(HEADER_RESERVED_BYTES);
        document.channelCount = cursor.u16();
        document.height = cursor.u32();
        document.width = cursor.u32();
        document.depth = cursor.u16();
        document.colorMode = cursor.u16();
        CursorClass colorModeData = cursor.section(cursor.u32());
        if (colorModeData.remaining() != 0) throw std::runtime_error("unexpected color mode data");
    }

    inline void readImageResources(CursorClass& cursor, Document& document) {
        CursorClass resources = cursor.section(cursor.u32());
        while (resources.remaining() > 0) {
            if (resources.text(4) != "8BIM") throw std::runtime_error("bad resource signature");
            const std::uint16_t id = resources.u16();
            const std::size_t nameLength = resources.read(1);
            resources.skip(nameLength + (nameLength + 1) % 2);   // chaîne Pascal paire
            const std::uint32_t dataLength = resources.u32();
            CursorClass data = resources.section(dataLength);
            if (dataLength % 2 != 0) resources.skip(1);
            if (id != ICC_PROFILE_RESOURCE_ID) continue;
            document.iccProfile.resize(dataLength);
            for (std::uint8_t& byte : document.iccProfile) byte = static_cast<std::uint8_t>(data.read(1));
        }
    }

    inline void readExtraData(CursorClass extra, Layer& layer) {
        CursorClass layerMask = extra.section(extra.u32());
        CursorClass blendingRanges = extra.section(extra.u32());
        static_cast<void>(layerMask);
        static_cast<void>(blendingRanges);
        const std::size_t nameLength = extra.read(1);
        layer.pascalName = extra.text(nameLength);
        const std::size_t padded = (1 + nameLength + PASCAL_NAME_ALIGNMENT - 1) / PASCAL_NAME_ALIGNMENT * PASCAL_NAME_ALIGNMENT;
        extra.skip(padded - 1 - nameLength);
        while (extra.remaining() > 0) {
            if (extra.text(4) != "8BIM") throw std::runtime_error("bad tagged block signature");
            const std::string key = extra.text(4);
            CursorClass block = extra.section(extra.u32());
            const std::size_t blockStart = block.offset();
            if (key != "luni") continue;
            const std::uint32_t characterCount = block.u32();
            for (std::uint32_t index = 0; index < characterCount; ++index)
                layer.unicodeName.push_back(static_cast<char16_t>(block.u16()));
            // Après les caractères, seul un mot nul de bourrage peut suivre, pour un bloc multiple de 4 octets.
            if (block.remaining() == 2 && block.u16() != 0) throw std::runtime_error("luni padding is not zero");
            if (block.remaining() != 0) throw std::runtime_error("luni length does not match its character count");
            if ((block.offset() - blockStart) % PASCAL_NAME_ALIGNMENT != 0)
                throw std::runtime_error("luni block is not a multiple of 4 bytes");
        }
    }

    inline Layer readLayerRecord(CursorClass& info, bool isLarge, std::vector<std::uint64_t>& channelLengths) {
        Layer layer;
        layer.top = static_cast<std::int32_t>(info.u32());
        layer.left = static_cast<std::int32_t>(info.u32());
        layer.bottom = static_cast<std::int32_t>(info.u32());
        layer.right = static_cast<std::int32_t>(info.u32());
        const std::uint16_t channelCount = info.u16();
        for (std::uint16_t channel = 0; channel < channelCount; ++channel) {
            layer.channelIds.push_back(static_cast<std::int16_t>(info.u16()));
            channelLengths.push_back(info.length(isLarge));
        }
        if (info.text(4) != "8BIM" || info.text(4) != "norm") throw std::runtime_error("unexpected blend mode");
        info.skip(4);   // opacité, détourage, drapeaux, remplissage
        readExtraData(info.section(info.u32()), layer);
        return layer;
    }

    inline std::vector<std::uint16_t> readRawPlane(CursorClass& data, std::uint64_t sampleCount) {
        std::vector<std::uint16_t> plane(static_cast<std::size_t>(sampleCount));
        for (std::uint16_t& sample : plane) sample = data.u16();
        return plane;
    }

    inline void readLayerInfo(CursorClass info, bool isLarge, Document& document) {
        const std::uint16_t layerCount = info.u16();
        std::vector<std::vector<std::uint64_t>> lengths(layerCount);
        for (std::uint16_t index = 0; index < layerCount; ++index)
            document.layers.push_back(readLayerRecord(info, isLarge, lengths[index]));
        for (std::uint16_t index = 0; index < layerCount; ++index) {
            Layer& layer = document.layers[index];
            const std::uint64_t area = static_cast<std::uint64_t>(layer.right - layer.left) * (layer.bottom - layer.top);
            for (const std::uint64_t length : lengths[index]) {
                CursorClass channel = info.section(length);
                if (channel.u16() != 0) throw std::runtime_error("layer channel is compressed");
                if (channel.remaining() != area * 2) throw std::runtime_error("layer channel length does not match its area");
                layer.channels.push_back(readRawPlane(channel, area));
            }
        }
        if (info.remaining() != 0) throw std::runtime_error("layer info length does not match its content");
    }

    inline void readLayerSection(CursorClass& cursor, Document& document) {
        const bool isLarge = document.version == 2;
        CursorClass section = cursor.section(cursor.length(isLarge));
        if (section.remaining() == 0) return;
        document.hasLayerSection = true;
        readLayerInfo(section.section(section.length(isLarge)), isLarge, document);
        CursorClass globalMask = section.section(section.u32());
        if (globalMask.remaining() != 0 || section.remaining() != 0)
            throw std::runtime_error("unexpected data after the layer info");
    }

    inline void readComposite(CursorClass& cursor, Document& document) {
        if (cursor.u16() != 0) throw std::runtime_error("composite is compressed");
        const std::uint64_t planeSamples = static_cast<std::uint64_t>(document.width) * document.height;
        if (cursor.remaining() != planeSamples * 2 * RGB_CHANNEL_COUNT)
            throw std::runtime_error("composite size does not match the image");
        for (auto& plane : document.composite) plane = readRawPlane(cursor, planeSamples);
    }

    // Relit tout le document ; false avec la cause dans `error` s'il est mal formé.
    inline bool parse(const std::vector<std::uint8_t>& bytes, Document& document, std::string& error) {
        try {
            CursorClass cursor(bytes, 0, bytes.size());
            readHeader(cursor, document);
            readImageResources(cursor, document);
            readLayerSection(cursor, document);
            readComposite(cursor, document);
            return true;
        } catch (const std::exception& exception) {
            error = exception.what();
            return false;
        }
    }

    inline std::vector<std::uint8_t> readFile(const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

}
