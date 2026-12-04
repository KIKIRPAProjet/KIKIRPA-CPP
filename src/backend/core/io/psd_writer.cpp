#include "core/io/psd_writer.h"

#include "core/io/file_replacement.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"

#include <opencv2/core/mat.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace IONs {
    namespace fs = std::filesystem;

    namespace {
        constexpr std::uint32_t MAXIMUM_PSD_DIMENSION = 30000;
        constexpr std::uint32_t MAXIMUM_PSB_DIMENSION = 300000;
        constexpr std::uint64_t MAXIMUM_PSD_FILE_SIZE = 0x7fffffffULL;
        constexpr std::size_t MAXIMUM_PSD_LAYER_COUNT = 32767;
        constexpr int ROWS_PER_READ = 16;
        constexpr std::array<char, 4> PSD_SIGNATURE{'8', 'B', 'P', 'S'};
        constexpr std::array<char, 4> RESOURCE_SIGNATURE{'8', 'B', 'I', 'M'};

        struct LayerBounds {
            int left = std::numeric_limits<int>::max();
            int top = std::numeric_limits<int>::max();
            int right = 0;
            int bottom = 0;

            bool empty() const { return left == std::numeric_limits<int>::max(); }
            std::uint64_t area() const {
                return empty() ? 0 : static_cast<std::uint64_t>(right - left) * (bottom - top);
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

        void writeU16(std::ostream& output, std::uint16_t value) {
            const std::array<char, 2> bytes{static_cast<char>(value >> 8), static_cast<char>(value & 0xff)};
            output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }

        void writeU32(std::ostream& output, std::uint32_t value) {
            const std::array<char, 4> bytes{
                static_cast<char>(value >> 24), static_cast<char>((value >> 16) & 0xff),
                static_cast<char>((value >> 8) & 0xff), static_cast<char>(value & 0xff)
            };
            output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }

        void writeU64(std::ostream& output, std::uint64_t value) {
            writeU32(output, static_cast<std::uint32_t>(value >> 32));
            writeU32(output, static_cast<std::uint32_t>(value));
        }

        std::vector<std::uint16_t> utf16(const std::string& value) {
            std::vector<std::uint16_t> result;
            for (std::size_t index = 0; index < value.size();) {
                const auto first = static_cast<std::uint8_t>(value[index]);
                std::uint32_t codePoint = 0xfffd;
                std::size_t count = 1;
                if (first < 0x80) {
                    codePoint = first;
                } else if ((first & 0xe0) == 0xc0 && index + 1 < value.size()) {
                    codePoint = first & 0x1f;
                    count = 2;
                } else if ((first & 0xf0) == 0xe0 && index + 2 < value.size()) {
                    codePoint = first & 0x0f;
                    count = 3;
                } else if ((first & 0xf8) == 0xf0 && index + 3 < value.size()) {
                    codePoint = first & 0x07;
                    count = 4;
                }
                bool valid = count > 1;
                for (std::size_t offset = 1; valid && offset < count; ++offset) {
                    const auto next = static_cast<std::uint8_t>(value[index + offset]);
                    valid = (next & 0xc0) == 0x80;
                    if (valid) codePoint = (codePoint << 6) | (next & 0x3f);
                }
                if (!valid && count > 1) {
                    codePoint = 0xfffd;
                    count = 1;
                }
                if (codePoint > 0x10ffff || (codePoint >= 0xd800 && codePoint <= 0xdfff))
                    codePoint = 0xfffd;
                if (codePoint <= 0xffff) {
                    result.push_back(static_cast<std::uint16_t>(codePoint));
                } else {
                    codePoint -= 0x10000;
                    result.push_back(static_cast<std::uint16_t>(0xd800 + (codePoint >> 10)));
                    result.push_back(static_cast<std::uint16_t>(0xdc00 + (codePoint & 0x3ff)));
                }
                index += count;
            }
            return result;
        }

        std::string pascalFallback(const std::string& name) {
            return name.substr(0, std::min<std::size_t>(name.size(), 255));
        }

        std::uint64_t pascalNameBytes(const std::string& name) {
            const std::uint64_t unpadded = 1 + pascalFallback(name).size();
            return (unpadded + 3) & ~std::uint64_t{3};
        }

        std::uint64_t extraDataBytes(const std::string& name) {
            const std::uint64_t unicodeBytes = 4 + checkedMultiply(utf16(name).size(), 2);
            return checkedAdd(8 + pascalNameBytes(name), 12 + unicodeBytes);
        }

        void writePhotoshopHeader(std::ostream& output, bool isLargeDocument, std::uint32_t width,
                                  std::uint32_t height, const std::vector<std::uint8_t>& iccProfile) {
            output.write(PSD_SIGNATURE.data(), static_cast<std::streamsize>(PSD_SIGNATURE.size()));
            writeU16(output, isLargeDocument ? 2 : 1);
            const std::array<char, 6> reserved{};
            output.write(reserved.data(), static_cast<std::streamsize>(reserved.size()));
            writeU16(output, 3);
            writeU32(output, height);
            writeU32(output, width);
            writeU16(output, 16);
            writeU16(output, 3); // RGB
            writeU32(output, 0); // Color mode data

            const std::uint32_t resourcePadding = static_cast<std::uint32_t>(iccProfile.size() % 2);
            const std::uint32_t resourceSize = iccProfile.empty()
                                                   ? 0
                                                   : static_cast<std::uint32_t>(
                                                       12 + iccProfile.size() + resourcePadding);
            writeU32(output, resourceSize);
            if (!iccProfile.empty()) {
                output.write(RESOURCE_SIGNATURE.data(), static_cast<std::streamsize>(RESOURCE_SIGNATURE.size()));
                writeU16(output, 0x040f); // ICC profile
                output.put('\0');
                output.put('\0');
                writeU32(output, static_cast<std::uint32_t>(iccProfile.size()));
                output.write(reinterpret_cast<const char*>(iccProfile.data()),
                             static_cast<std::streamsize>(iccProfile.size()));
                if (resourcePadding != 0) output.put('\0');
            }
        }

        void writeUnicodeLayerName(std::ostream& output, const std::string& name) {
            const std::vector<std::uint16_t> value = utf16(name);
            output.write("8BIMluni", 8);
            writeU32(output, static_cast<std::uint32_t>(4 + value.size() * 2));
            writeU32(output, static_cast<std::uint32_t>(value.size()));
            for (const std::uint16_t character : value) writeU16(output, character);
        }

        void writeLayerRecord(std::ostream& output, bool isLargeDocument, const LayerBounds& bounds,
                              const std::string& name) {
            writeU32(output, static_cast<std::uint32_t>(bounds.top));
            writeU32(output, static_cast<std::uint32_t>(bounds.left));
            writeU32(output, static_cast<std::uint32_t>(bounds.bottom));
            writeU32(output, static_cast<std::uint32_t>(bounds.right));
            writeU16(output, 4);
            const std::uint64_t channelBytes = 2 + bounds.area() * 2;
            for (const std::int16_t channelId : {0, 1, 2, -1}) {
                writeU16(output, static_cast<std::uint16_t>(channelId));
                if (isLargeDocument)
                    writeU64(output, channelBytes);
                else
                    writeU32(output, static_cast<std::uint32_t>(channelBytes));
            }
            output.write("8BIMnorm", 8);
            output.put(static_cast<char>(255)); // opacity
            output.put('\0'); // clipping
            output.put('\0'); // flags
            output.put('\0'); // filler
            writeU32(output, static_cast<std::uint32_t>(extraDataBytes(name)));
            writeU32(output, 0); // layer mask data
            writeU32(output, 0); // blending ranges

            const std::string fallback = pascalFallback(name);
            const std::uint64_t paddedNameBytes = pascalNameBytes(name);
            output.put(static_cast<char>(fallback.size()));
            output.write(fallback.data(), static_cast<std::streamsize>(fallback.size()));
            for (std::uint64_t padding = 1 + fallback.size(); padding < paddedNameBytes; ++padding) output.put('\0');
            writeUnicodeLayerName(output, name);
        }

        bool readBand(PyramidalTiffReaderClass& reader, const cv::Rect& rectangle, int expectedType,
                      cv::Mat& pixels, std::string& errorMessage) {
            if (!reader.readRegion(0, rectangle, pixels, errorMessage)) return false;
            if (pixels.type() == expectedType) return true;
            errorMessage = "Photoshop layer export received a TIFF with an unexpected pixel type";
            return false;
        }

        void writeLayerChannel(std::ostream& output, PyramidalTiffReaderClass& imageReader,
                               PyramidalTiffReaderClass& provenanceReader, PyramidalTiffReaderClass& maskReader,
                               const cv::Rect& sourceRegion, const LayerBounds& bounds, int tileId, int channel,
                               std::string& errorMessage) {
            writeU16(output, 0); // Raw compression
            std::vector<std::uint8_t> rowBytes(static_cast<std::size_t>(bounds.right - bounds.left) * 2);
            for (int rowOffset = 0; rowOffset < bounds.bottom - bounds.top; rowOffset += ROWS_PER_READ) {
                const int rowCount = std::min(ROWS_PER_READ, bounds.bottom - bounds.top - rowOffset);
                const cv::Rect rectangle(sourceRegion.x + bounds.left,
                                         sourceRegion.y + bounds.top + rowOffset,
                                         bounds.right - bounds.left, rowCount);
                cv::Mat provenance;
                cv::Mat mask;
                if (!readBand(provenanceReader, rectangle, CV_16UC1, provenance, errorMessage) ||
                    !readBand(maskReader, rectangle, CV_8UC1, mask, errorMessage))
                    return;
                cv::Mat pixels;
                if (channel < 3 && !readBand(imageReader, rectangle, CV_16UC3, pixels, errorMessage)) return;
                for (int row = 0; row < rowCount; ++row) {
                    const auto* ids = provenance.ptr<std::uint16_t>(row);
                    const auto* valid = mask.ptr<std::uint8_t>(row);
                    const auto* samples = channel < 3 ? pixels.ptr<std::uint16_t>(row) : nullptr;
                    for (int column = 0; column < rectangle.width; ++column) {
                        const bool assigned = valid[column] != 0 && ids[column] == tileId;
                        const std::uint16_t sample = channel == 3
                                                         ? static_cast<std::uint16_t>(assigned ? 65535 : 0)
                                                         : static_cast<std::uint16_t>(
                                                               assigned ? samples[column * 3 + channel] : 0);
                        rowBytes[static_cast<std::size_t>(column) * 2] =
                            static_cast<std::uint8_t>(sample >> 8);
                        rowBytes[static_cast<std::size_t>(column) * 2 + 1] =
                            static_cast<std::uint8_t>(sample & 0xff);
                    }
                    output.write(reinterpret_cast<const char*>(rowBytes.data()),
                                 static_cast<std::streamsize>(rowBytes.size()));
                    if (!output) {
                        errorMessage = "cannot write Photoshop layer data";
                        return;
                    }
                }
            }
        }

        void writeComposite(std::ostream& output, PyramidalTiffReaderClass& reader,
                            const cv::Rect& region, std::string& errorMessage) {
            writeU16(output, 0); // Raw compression
            std::vector<std::uint8_t> rowBytes(static_cast<std::size_t>(region.width) * 2);
            for (int channel = 0; channel < 3; ++channel) {
                for (int rowOffset = 0; rowOffset < region.height; rowOffset += ROWS_PER_READ) {
                    const int rowCount = std::min(ROWS_PER_READ, region.height - rowOffset);
                    cv::Mat pixels;
                    if (!readBand(reader, cv::Rect(region.x, region.y + rowOffset, region.width, rowCount),
                                  CV_16UC3, pixels, errorMessage))
                        return;
                    for (int row = 0; row < rowCount; ++row) {
                        const std::uint16_t* pixel = pixels.ptr<std::uint16_t>(row);
                        for (int column = 0; column < pixels.cols; ++column) {
                            const std::uint16_t sample = pixel[column * 3 + channel];
                            rowBytes[static_cast<std::size_t>(column) * 2] = static_cast<std::uint8_t>(sample >> 8);
                            rowBytes[static_cast<std::size_t>(column) * 2 + 1] =
                                static_cast<std::uint8_t>(sample & 0xff);
                        }
                        output.write(reinterpret_cast<const char*>(rowBytes.data()),
                                     static_cast<std::streamsize>(rowBytes.size()));
                        if (!output) {
                            errorMessage = "cannot write Photoshop composite image data";
                            return;
                        }
                    }
                }
            }
        }

        std::uint64_t documentSize(const cv::Rect& region, const std::vector<PhotoshopLayer>& layers,
                                   const std::vector<LayerBounds>& bounds, std::size_t iccSize,
                                   bool isLargeDocument, bool includeLayers) {
            const std::uint64_t lengthBytes = isLargeDocument ? 8 : 4;
            if (!includeLayers) {
                const std::uint64_t resourceBytes = iccSize == 0 ? 0 : 4 + 12 + iccSize + iccSize % 2;
                const std::uint64_t compositeBytes = checkedAdd(
                    2, checkedMultiply(checkedMultiply(region.width, region.height), 6));
                std::uint64_t size = 26 + 4;
                size = checkedAdd(size, 4 + resourceBytes);
                size = checkedAdd(size, lengthBytes);
                return checkedAdd(size, compositeBytes);
            }
            std::uint64_t layerInfoBytes = 2;
            for (std::size_t index = 0; index < layers.size(); ++index) {
                const std::uint64_t area = bounds[index].area();
                const std::uint64_t channelBytes = checkedAdd(2, checkedMultiply(area, 2));
                const std::uint64_t channelsBytes = checkedMultiply(4, checkedAdd(2, lengthBytes));
                const std::uint64_t recordBytes = checkedAdd(
                    16 + 2 + channelsBytes + 16,
                    extraDataBytes(layers[index].name));
                layerInfoBytes = checkedAdd(layerInfoBytes, checkedAdd(recordBytes, checkedMultiply(4, channelBytes)));
            }
            const std::uint64_t layerMaskBytes = checkedAdd(checkedAdd(lengthBytes, layerInfoBytes), 4);
            const std::uint64_t resourceBytes = iccSize == 0 ? 0 : 4 + 12 + iccSize + iccSize % 2;
            const std::uint64_t compositeBytes = checkedAdd(
                2, checkedMultiply(checkedMultiply(region.width, region.height), 6));
            std::uint64_t size = 26 + 4; // Header and color mode data length
            size = checkedAdd(size, 4 + resourceBytes);
            size = checkedAdd(size, lengthBytes + layerMaskBytes);
            size = checkedAdd(size, compositeBytes);
            if (layerInfoBytes > (isLargeDocument ? std::numeric_limits<std::uint64_t>::max()
                                                  : std::numeric_limits<std::uint32_t>::max()) ||
                layerMaskBytes > (isLargeDocument ? std::numeric_limits<std::uint64_t>::max()
                                                  : std::numeric_limits<std::uint32_t>::max()))
                throw std::runtime_error("Photoshop layer section exceeds the format's length limit");
            return size;
        }

        void removeTemporaryFile(const fs::path& path) {
            std::error_code ignored;
            fs::remove(path, ignored);
        }

        bool writePhotoshopImage(const fs::path& sourceTiffPath, const cv::Rect& region,
                                 const fs::path& provenanceTiffPath, const fs::path& maskTiffPath,
                                 const std::vector<PhotoshopLayer>& inputLayers, const fs::path& destinationPath,
                                 std::string& errorMessage, bool isLargeDocument, bool includeLayers) {
            errorMessage.clear();
            const std::string format = isLargeDocument ? "PSB" : "PSD";
            if (region.x < 0 || region.y < 0 || region.width <= 0 || region.height <= 0) {
                errorMessage = format + " region must have positive dimensions and non-negative coordinates";
                return false;
            }
            const std::uint32_t maximumDimension = isLargeDocument ? MAXIMUM_PSB_DIMENSION : MAXIMUM_PSD_DIMENSION;
            if (static_cast<std::uint32_t>(region.width) > maximumDimension ||
                static_cast<std::uint32_t>(region.height) > maximumDimension) {
                errorMessage = format + (isLargeDocument ? " dimensions cannot exceed 300000 pixels"
                                                         : " dimensions cannot exceed 30000 pixels");
                return false;
            }
            if (includeLayers && inputLayers.size() > MAXIMUM_PSD_LAYER_COUNT) {
                errorMessage = format + " cannot contain more than 32767 layers";
                return false;
            }

            const fs::path temporaryPath = makeTemporaryPath(destinationPath);
            std::error_code filesystemError;
            try {
                PyramidalTiffReaderClass imageReader(sourceTiffPath);
                int sourceWidth = 0;
                int sourceHeight = 0;
                if (!imageReader.getLevelDimensions(0, sourceWidth, sourceHeight, errorMessage)) return false;
                if (static_cast<std::int64_t>(region.x) + region.width > sourceWidth ||
                    static_cast<std::int64_t>(region.y) + region.height > sourceHeight) {
                    errorMessage = format + " region extends beyond the source TIFF";
                    return false;
                }

                std::map<int, std::size_t> layerIndexById;
                std::unique_ptr<PyramidalTiffReaderClass> provenanceReader;
                std::unique_ptr<PyramidalTiffReaderClass> maskReader;
                std::vector<PhotoshopLayer> layers;
                std::vector<LayerBounds> activeBounds;
                if (includeLayers) {
                    provenanceReader = std::make_unique<PyramidalTiffReaderClass>(provenanceTiffPath);
                    maskReader = std::make_unique<PyramidalTiffReaderClass>(maskTiffPath);
                    int provenanceWidth = 0;
                    int provenanceHeight = 0;
                    int maskWidth = 0;
                    int maskHeight = 0;
                    if (!provenanceReader->getLevelDimensions(0, provenanceWidth, provenanceHeight, errorMessage) ||
                        !maskReader->getLevelDimensions(0, maskWidth, maskHeight, errorMessage))
                        return false;
                    if (provenanceWidth != sourceWidth || provenanceHeight != sourceHeight ||
                        maskWidth != sourceWidth || maskHeight != sourceHeight) {
                        errorMessage = format + " provenance and mask dimensions must match the source TIFF";
                        return false;
                    }
                    for (std::size_t index = 0; index < inputLayers.size(); ++index) {
                        if (inputLayers[index].tileId < 0 || inputLayers[index].tileId > 65535 ||
                            !layerIndexById.emplace(inputLayers[index].tileId, index).second) {
                            errorMessage = format + " layers must have unique tile IDs in the 16-bit range";
                            return false;
                        }
                    }
                    std::vector<LayerBounds> bounds(inputLayers.size());
                    for (int rowOffset = 0; rowOffset < region.height; rowOffset += ROWS_PER_READ) {
                        const int rowCount = std::min(ROWS_PER_READ, region.height - rowOffset);
                        const cv::Rect rectangle(region.x, region.y + rowOffset, region.width, rowCount);
                        cv::Mat provenance;
                        cv::Mat mask;
                        if (!readBand(*provenanceReader, rectangle, CV_16UC1, provenance, errorMessage) ||
                            !readBand(*maskReader, rectangle, CV_8UC1, mask, errorMessage))
                            return false;
                        for (int row = 0; row < rowCount; ++row) {
                            const auto* ids = provenance.ptr<std::uint16_t>(row);
                            const auto* valid = mask.ptr<std::uint8_t>(row);
                            for (int column = 0; column < region.width; ++column) {
                                if (valid[column] == 0) continue;
                                const auto found = layerIndexById.find(ids[column]);
                                if (found == layerIndexById.end()) {
                                    errorMessage = format + " provenance references unknown tile ID " +
                                                   std::to_string(ids[column]);
                                    return false;
                                }
                                LayerBounds& layerBounds = bounds[found->second];
                                const int x = column;
                                const int y = rowOffset + row;
                                layerBounds.left = std::min(layerBounds.left, x);
                                layerBounds.top = std::min(layerBounds.top, y);
                                layerBounds.right = std::max(layerBounds.right, x + 1);
                                layerBounds.bottom = std::max(layerBounds.bottom, y + 1);
                            }
                        }
                    }

                    for (std::size_t index = 0; index < inputLayers.size(); ++index) {
                        if (bounds[index].empty()) continue;
                        layers.push_back(inputLayers[index]);
                        activeBounds.push_back(bounds[index]);
                    }
                }

                std::vector<std::uint8_t> iccProfile;
                double scaleX = 1.0;
                double scaleY = 1.0;
                if (!imageReader.readMetadata(iccProfile, scaleX, scaleY, errorMessage)) return false;
                if (iccProfile.size() > std::numeric_limits<std::uint32_t>::max() - 12U) {
                    errorMessage = "ICC profile is too large to store in a Photoshop document";
                    return false;
                }
                const std::uint64_t expectedSize =
                    documentSize(region, layers, activeBounds, iccProfile.size(), isLargeDocument, includeLayers);
                if (!isLargeDocument && expectedSize > MAXIMUM_PSD_FILE_SIZE) {
                    errorMessage = "PSD file would exceed the 2 GiB format limit";
                    return false;
                }
                if (expectedSize > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max())) {
                    errorMessage = format + " file exceeds the supported file size";
                    return false;
                }

                std::ofstream output(temporaryPath, std::ios::binary | std::ios::trunc);
                if (!output) {
                    errorMessage = "cannot create Photoshop temporary file '" + pathToUtf8(temporaryPath) + "'";
                    return false;
                }
                writePhotoshopHeader(output, isLargeDocument, static_cast<std::uint32_t>(region.width),
                                     static_cast<std::uint32_t>(region.height), iccProfile);
                const std::streampos outerLengthPosition = output.tellp();
                if (!includeLayers) {
                    if (isLargeDocument)
                        writeU64(output, 0);
                    else
                        writeU32(output, 0);
                } else {
                    if (isLargeDocument)
                        writeU64(output, 0);
                    else
                        writeU32(output, 0);
                    const std::streampos layerInfoLengthPosition = output.tellp();
                    if (isLargeDocument)
                        writeU64(output, 0);
                    else
                        writeU32(output, 0);
                    const std::streampos layerInfoStart = output.tellp();
                    writeU16(output, static_cast<std::uint16_t>(layers.size()));
                    for (std::size_t index = 0; index < layers.size(); ++index)
                        writeLayerRecord(output, isLargeDocument, activeBounds[index], layers[index].name);
                    for (std::size_t index = 0; index < layers.size(); ++index) {
                        for (int channel = 0; channel < 4; ++channel) {
                            writeLayerChannel(output, imageReader, *provenanceReader, *maskReader, region,
                                              activeBounds[index], layers[index].tileId, channel, errorMessage);
                            if (!errorMessage.empty()) throw std::runtime_error(errorMessage);
                        }
                    }
                    const std::streampos layerInfoEnd = output.tellp();
                    const std::uint64_t layerInfoLength =
                        static_cast<std::uint64_t>(layerInfoEnd - layerInfoStart);
                    writeU32(output, 0); // Global layer mask info
                    const std::streampos layerMaskEnd = output.tellp();
                    const std::uint64_t layerMaskLength =
                        static_cast<std::uint64_t>(layerMaskEnd - layerInfoLengthPosition);

                    output.seekp(layerInfoLengthPosition);
                    if (isLargeDocument)
                        writeU64(output, layerInfoLength);
                    else
                        writeU32(output, static_cast<std::uint32_t>(layerInfoLength));
                    output.seekp(outerLengthPosition);
                    if (isLargeDocument)
                        writeU64(output, layerMaskLength);
                    else
                        writeU32(output, static_cast<std::uint32_t>(layerMaskLength));
                    output.seekp(layerMaskEnd);
                }
                writeComposite(output, imageReader, region, errorMessage);
                output.close();
                if (!errorMessage.empty()) {
                    removeTemporaryFile(temporaryPath);
                    return false;
                }
                if (!output) {
                    errorMessage = "cannot finish writing Photoshop image data";
                    removeTemporaryFile(temporaryPath);
                    return false;
                }
            } catch (const std::exception& exception) {
                removeTemporaryFile(temporaryPath);
                errorMessage = exception.what();
                return false;
            }

            if (replaceFile(temporaryPath, destinationPath, errorMessage)) return true;
            fs::remove(temporaryPath, filesystemError);
            return false;
        }
    }

    bool writePsd(const fs::path& sourceTiffPath, const cv::Rect& region, const fs::path& provenanceTiffPath,
                  const fs::path& maskTiffPath, const std::vector<PhotoshopLayer>& layers,
                  const fs::path& destinationPath, std::string& errorMessage) {
        return writePhotoshopImage(sourceTiffPath, region, provenanceTiffPath, maskTiffPath, layers,
                                   destinationPath, errorMessage, false, true);
    }

    bool writePsb(const fs::path& sourceTiffPath, const cv::Rect& region, const fs::path& provenanceTiffPath,
                  const fs::path& maskTiffPath, const std::vector<PhotoshopLayer>& layers,
                  const fs::path& destinationPath, std::string& errorMessage) {
        return writePhotoshopImage(sourceTiffPath, region, provenanceTiffPath, maskTiffPath, layers,
                                   destinationPath, errorMessage, true, true);
    }

    bool writeFlattenedPsd(const fs::path& sourceTiffPath, const cv::Rect& region,
                           const fs::path& destinationPath, std::string& errorMessage) {
        return writePhotoshopImage(sourceTiffPath, region, {}, {}, {}, destinationPath, errorMessage, false, false);
    }

    bool writeFlattenedPsb(const fs::path& sourceTiffPath, const cv::Rect& region,
                           const fs::path& destinationPath, std::string& errorMessage) {
        return writePhotoshopImage(sourceTiffPath, region, {}, {}, {}, destinationPath, errorMessage, true, false);
    }
}
