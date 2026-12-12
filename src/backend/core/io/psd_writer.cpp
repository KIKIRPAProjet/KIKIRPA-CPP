#include "core/io/psd_writer.h"

#include "core/io/file_replacement.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"

#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iosfwd>
#include <limits>
#include <map>
#include <memory>
#include <ostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace IONs {
namespace FileSystemNs = std::filesystem;

namespace {
constexpr std::uint32_t MAXIMUM_PSD_DIMENSION = 30000;
constexpr std::uint32_t MAXIMUM_PSB_DIMENSION = 300000;
constexpr std::uint64_t MAXIMUM_PSD_FILE_SIZE = 0x7fffffffULL;
constexpr std::size_t MAXIMUM_PSD_LAYER_COUNT = 32767;
constexpr int ROWS_PER_READ = 16;
constexpr std::uint32_t BITS_PER_BYTE = 8;
constexpr std::uint32_t BYTES_PER_SAMPLE = 2;
constexpr std::uint32_t RGB_CHANNEL_COUNT = 3;
constexpr std::uint32_t PSD_CHANNEL_COUNT = 4;
constexpr std::uint32_t PSD_CHANNEL_RECORD_BYTES = 18;
constexpr std::uint32_t PSD_LAYER_EXTRA_HEADER_BYTES = 16;
constexpr std::uint32_t PSD_DOCUMENT_HEADER_BYTES = 26;
constexpr std::uint32_t PHOTOSHOP_SIGNATURE_BYTES = 8;
constexpr std::uint32_t ICC_RESOURCE_HEADER_BYTES = 12;
constexpr std::uint32_t UNICODE_LAYER_NAME_HEADER_BYTES = 12;
constexpr std::uint32_t UNICODE_NAME_LENGTH_BYTES = 4;
constexpr std::uint32_t RESOURCE_LENGTH_FIELD_BYTES = 4;
constexpr std::uint32_t PSD_COLOR_MODE_BYTES = 4;
constexpr std::uint32_t PSD_LAYER_COUNT_BYTES = 2;
constexpr std::uint32_t PSD_GLOBAL_MASK_BYTES = 4;
constexpr std::uint32_t PSD_CHANNEL_COMPRESSION_BYTES = 2;
constexpr std::uint32_t PSD_SECTION_LENGTH_BYTES = 4;
constexpr std::uint32_t PSB_SECTION_LENGTH_BYTES = 8;
constexpr std::uint32_t PSD_CHANNEL_LENGTH_FIELD_BYTES = 2;
constexpr std::uint32_t PSD_BITS_PER_CHANNEL = 16;
constexpr std::uint32_t ICC_PROFILE_RESOURCE_ID = 0x040f;
constexpr std::uint32_t RESOURCE_SIGNATURE_BYTES = 4;
constexpr std::uint32_t MAXIMUM_PASCAL_NAME_BYTES = 255;
constexpr std::uint32_t SAMPLE_MAXIMUM = 65535;
constexpr std::uint32_t SAMPLE_MASK = 0xff;
constexpr std::uint32_t UTF8_CONTINUATION_MASK = 0xc0;
constexpr std::uint32_t UTF8_CONTINUATION_PREFIX = 0x80;
constexpr std::uint32_t UTF8_TWO_BYTE_MASK = 0xe0;
constexpr std::uint32_t UTF8_TWO_BYTE_PREFIX = 0xc0;
constexpr std::uint32_t UTF8_TWO_BYTE_PAYLOAD_MASK = 0x1f;
constexpr std::uint32_t UTF8_THREE_BYTE_MASK = 0xf0;
constexpr std::uint32_t UTF8_THREE_BYTE_PREFIX = 0xe0;
constexpr std::uint32_t UTF8_THREE_BYTE_PAYLOAD_MASK = 0x0f;
constexpr std::uint32_t UTF8_FOUR_BYTE_MASK = 0xf8;
constexpr std::uint32_t UTF8_FOUR_BYTE_PREFIX = 0xf0;
constexpr std::uint32_t UTF8_FOUR_BYTE_PAYLOAD_MASK = 0x07;
constexpr std::uint32_t UTF8_FOUR_BYTE_SHIFT = 6;
constexpr std::uint32_t UTF8_CONTINUATION_PAYLOAD_MASK = 0x3f;
constexpr std::uint32_t UTF16_SURROGATE_START = 0xd800;
constexpr std::uint32_t UTF16_SURROGATE_END = 0xdfff;
constexpr std::uint32_t UTF16_LOW_SURROGATE_START = 0xdc00;
constexpr std::uint32_t UTF16_SURROGATE_OFFSET = 0x10000;
constexpr std::uint32_t UTF16_SURROGATE_PAYLOAD_MASK = 0x3ff;
constexpr std::uint32_t UTF16_HIGH_SURROGATE_SHIFT = 10;
constexpr std::uint32_t UNICODE_MAXIMUM = 0x10ffff;
constexpr std::uint32_t UNICODE_REPLACEMENT_CHARACTER = 0xfffd;
constexpr int PIXEL_TYPE_16UC1 = CV_16UC1; // NOLINT(bugprone-signed-bitwise)
constexpr int PIXEL_TYPE_8UC1 = CV_8UC1;   // NOLINT(bugprone-signed-bitwise)
constexpr int PIXEL_TYPE_16UC3 = CV_16UC3; // NOLINT(bugprone-signed-bitwise)
constexpr std::array<char, 4> PSD_SIGNATURE{'8', 'B', 'P', 'S'};
constexpr std::array<char, 4> RESOURCE_SIGNATURE{'8', 'B', 'I', 'M'};

struct LayerBounds {
  int left = std::numeric_limits<int>::max();
  int top = std::numeric_limits<int>::max();
  int right = 0;
  int bottom = 0;

  bool empty() const { return left == std::numeric_limits<int>::max(); }
  std::uint64_t area() const {
    return empty() ? 0
                   : static_cast<std::uint64_t>(right - left) * (bottom - top);
  }
};

std::uint64_t checkedAdd(std::uint64_t first, std::uint64_t second) {
  if (second > std::numeric_limits<std::uint64_t>::max() - first)
    throw std::runtime_error(
        "Photoshop document size overflows 64-bit lengths");
  return first + second;
}

std::uint64_t checkedMultiply(std::uint64_t first, std::uint64_t second) {
  if (first != 0 && second > std::numeric_limits<std::uint64_t>::max() / first)
    throw std::runtime_error(
        "Photoshop document size overflows 64-bit lengths");
  return first * second;
}

void writeU16(std::ostream &output, std::uint16_t value) {
  const std::uint32_t wideValue = value;
  const std::array<char, 2> bytes{static_cast<char>(wideValue >> BITS_PER_BYTE),
                                  static_cast<char>(wideValue & SAMPLE_MASK)};
  output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void writeU32(std::ostream &output, std::uint32_t value) {
  const std::array<char, 4> bytes{
      static_cast<char>(value >> (3 * BITS_PER_BYTE)),
      static_cast<char>((value >> (2 * BITS_PER_BYTE)) & SAMPLE_MASK),
      static_cast<char>((value >> BITS_PER_BYTE) & SAMPLE_MASK),
      static_cast<char>(value & SAMPLE_MASK)};
  output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void writeU64(std::ostream &output, std::uint64_t value) {
  writeU32(output, static_cast<std::uint32_t>(value >> (4 * BITS_PER_BYTE)));
  writeU32(output, static_cast<std::uint32_t>(value));
}

struct Utf8CodePoint {
  std::uint32_t value = UNICODE_REPLACEMENT_CHARACTER;
  std::size_t byteCount = 1;
};

std::size_t utf8CodePointByteCount(std::uint32_t first,
                                   std::size_t remainingBytes) {
  if ((first & UTF8_TWO_BYTE_MASK) == UTF8_TWO_BYTE_PREFIX &&
      remainingBytes >= 2)
    return 2;
  if ((first & UTF8_THREE_BYTE_MASK) == UTF8_THREE_BYTE_PREFIX &&
      remainingBytes >= 3)
    return 3;
  if ((first & UTF8_FOUR_BYTE_MASK) == UTF8_FOUR_BYTE_PREFIX &&
      remainingBytes >= 4)
    return 4;
  return 0;
}

std::uint32_t utf8PayloadMask(std::size_t byteCount) {
  if (byteCount == 2)
    return UTF8_TWO_BYTE_PAYLOAD_MASK;
  if (byteCount == 3)
    return UTF8_THREE_BYTE_PAYLOAD_MASK;
  return UTF8_FOUR_BYTE_PAYLOAD_MASK;
}

bool appendUtf8ContinuationBytes(Utf8CodePoint &decoded,
                                 const std::string &value, std::size_t index) {
  for (std::size_t offset = 1; offset < decoded.byteCount; ++offset) {
    const auto next = static_cast<std::uint32_t>(
        static_cast<std::uint8_t>(value[index + offset]));
    if ((next & UTF8_CONTINUATION_MASK) != UTF8_CONTINUATION_PREFIX)
      return false;
    decoded.value = (decoded.value << UTF8_FOUR_BYTE_SHIFT) |
                    (next & UTF8_CONTINUATION_PAYLOAD_MASK);
  }
  return true;
}

Utf8CodePoint decodeUtf8CodePoint(const std::string &value, std::size_t index) {
  const auto first =
      static_cast<std::uint32_t>(static_cast<std::uint8_t>(value[index]));
  if (first < UTF8_CONTINUATION_PREFIX)
    return {first, 1};
  Utf8CodePoint decoded;
  decoded.byteCount = utf8CodePointByteCount(first, value.size() - index);
  if (decoded.byteCount == 0)
    return {UNICODE_REPLACEMENT_CHARACTER, 1};
  decoded.value = first & utf8PayloadMask(decoded.byteCount);
  if (!appendUtf8ContinuationBytes(decoded, value, index))
    return {UNICODE_REPLACEMENT_CHARACTER, 1};
  if (decoded.value > UNICODE_MAXIMUM ||
      (decoded.value >= UTF16_SURROGATE_START &&
       decoded.value <= UTF16_SURROGATE_END))
    return {UNICODE_REPLACEMENT_CHARACTER, 1};
  return decoded;
}

void appendUtf16(std::vector<std::uint16_t> &output, std::uint32_t codePoint) {
  if (codePoint <= std::numeric_limits<std::uint16_t>::max()) {
    output.push_back(static_cast<std::uint16_t>(codePoint));
    return;
  }
  codePoint -= UTF16_SURROGATE_OFFSET;
  output.push_back(static_cast<std::uint16_t>(
      UTF16_SURROGATE_START + (codePoint >> UTF16_HIGH_SURROGATE_SHIFT)));
  output.push_back(static_cast<std::uint16_t>(
      UTF16_LOW_SURROGATE_START + (codePoint & UTF16_SURROGATE_PAYLOAD_MASK)));
}

std::vector<std::uint16_t> utf16(const std::string &value) {
  std::vector<std::uint16_t> result;
  for (std::size_t index = 0; index < value.size();) {
    const Utf8CodePoint decoded = decodeUtf8CodePoint(value, index);
    appendUtf16(result, decoded.value);
    index += decoded.byteCount;
  }
  return result;
}

std::string pascalFallback(const std::string &name) {
  return name.substr(
      0, std::min<std::size_t>(name.size(), MAXIMUM_PASCAL_NAME_BYTES));
}

std::uint64_t pascalNameBytes(const std::string &name) {
  constexpr std::uint64_t PASCAL_LENGTH_BYTES = 1;
  constexpr std::uint64_t NAME_ALIGNMENT_BYTES = 4;
  const std::uint64_t unpadded =
      PASCAL_LENGTH_BYTES + pascalFallback(name).size();
  return (unpadded + NAME_ALIGNMENT_BYTES - 1) & ~(NAME_ALIGNMENT_BYTES - 1);
}

std::uint64_t extraDataBytes(const std::string &name) {
  const std::uint64_t unicodeBytes =
      UNICODE_NAME_LENGTH_BYTES +
      checkedMultiply(utf16(name).size(), BYTES_PER_SAMPLE);
  return checkedAdd(PHOTOSHOP_SIGNATURE_BYTES + pascalNameBytes(name),
                    UNICODE_LAYER_NAME_HEADER_BYTES + unicodeBytes);
}

void writeIccResource(std::ostream &output,
                      const std::vector<std::uint8_t> &iccProfile) {
  const std::uint32_t resourcePadding =
      static_cast<std::uint32_t>(iccProfile.size() % 2);
  if (!iccProfile.empty()) {
    output.write(RESOURCE_SIGNATURE.data(),
                 static_cast<std::streamsize>(RESOURCE_SIGNATURE.size()));
    writeU16(output, static_cast<std::uint16_t>(ICC_PROFILE_RESOURCE_ID));
    output.put('\0');
    output.put('\0');
    writeU32(output, static_cast<std::uint32_t>(iccProfile.size()));
    output.write(reinterpret_cast<const char *>(iccProfile.data()),
                 static_cast<std::streamsize>(iccProfile.size()));
    if (resourcePadding != 0)
      output.put('\0');
  }
}

void writeDocumentHeader(std::ostream &output, bool isLargeDocument,
                         std::uint32_t width, std::uint32_t height) {
  output.write(PSD_SIGNATURE.data(),
               static_cast<std::streamsize>(PSD_SIGNATURE.size()));
  writeU16(output, isLargeDocument ? 2 : 1);
  const std::array<char, 6> reserved{};
  output.write(reserved.data(), static_cast<std::streamsize>(reserved.size()));
  writeU16(output, 3);
  writeU32(output, height);
  writeU32(output, width);
  writeU16(output, static_cast<std::uint16_t>(PSD_BITS_PER_CHANNEL));
  writeU16(output, static_cast<std::uint16_t>(RGB_CHANNEL_COUNT));
  writeU32(output, 0);
}

void writeImageResources(std::ostream &output,
                         const std::vector<std::uint8_t> &iccProfile) {
  const std::uint32_t resourcePadding =
      static_cast<std::uint32_t>(iccProfile.size() % 2);
  const std::uint32_t resourceSize =
      iccProfile.empty()
          ? 0
          : static_cast<std::uint32_t>(ICC_RESOURCE_HEADER_BYTES +
                                       iccProfile.size() + resourcePadding);
  writeU32(output, resourceSize);
  writeIccResource(output, iccProfile);
}

struct PhotoshopHeaderRequest {
  bool isLargeDocument = false;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  const std::vector<std::uint8_t> &iccProfile;
};

void writePhotoshopHeader(std::ostream &output,
                          const PhotoshopHeaderRequest &request) {
  writeDocumentHeader(output, request.isLargeDocument, request.width,
                      request.height);
  writeImageResources(output, request.iccProfile);
}

void writeUnicodeLayerName(std::ostream &output, const std::string &name) {
  const std::vector<std::uint16_t> value = utf16(name);
  output.write("8BIMluni", PHOTOSHOP_SIGNATURE_BYTES);
  writeU32(output, static_cast<std::uint32_t>(UNICODE_NAME_LENGTH_BYTES +
                                              value.size() * BYTES_PER_SAMPLE));
  writeU32(output, static_cast<std::uint32_t>(value.size()));
  for (const std::uint16_t character : value)
    writeU16(output, character);
}

void writeLayerChannelsRecord(std::ostream &output, bool isLargeDocument,
                              const LayerBounds &bounds) {
  writeU16(output, static_cast<std::uint16_t>(PSD_CHANNEL_COUNT));
  const std::uint64_t channelBytes =
      PSD_CHANNEL_COMPRESSION_BYTES + bounds.area() * BYTES_PER_SAMPLE;
  for (const std::int16_t channelId :
       std::array<std::int16_t, PSD_CHANNEL_COUNT>{0, 1, 2, -1}) {
    writeU16(output, static_cast<std::uint16_t>(channelId));
    if (isLargeDocument)
      writeU64(output, channelBytes);
    else
      writeU32(output, static_cast<std::uint32_t>(channelBytes));
  }
}

void writeLayerNameData(std::ostream &output, const std::string &name) {
  output.write("8BIMnorm", PHOTOSHOP_SIGNATURE_BYTES);
  output.put(static_cast<char>(SAMPLE_MAXIMUM));
  output.put('\0'); // clipping
  output.put('\0'); // flags
  output.put('\0'); // filler
  writeU32(output, static_cast<std::uint32_t>(extraDataBytes(name)));
  writeU32(output, 0);
  writeU32(output, 0);

  const std::string fallback = pascalFallback(name);
  const std::uint64_t paddedNameBytes = pascalNameBytes(name);
  output.put(static_cast<char>(fallback.size()));
  output.write(fallback.data(), static_cast<std::streamsize>(fallback.size()));
  for (std::uint64_t padding = 1 + fallback.size(); padding < paddedNameBytes;
       ++padding)
    output.put('\0');
  writeUnicodeLayerName(output, name);
}

void writeLayerRecord(std::ostream &output, bool isLargeDocument,
                      const LayerBounds &bounds, const std::string &name) {
  writeU32(output, static_cast<std::uint32_t>(bounds.top));
  writeU32(output, static_cast<std::uint32_t>(bounds.left));
  writeU32(output, static_cast<std::uint32_t>(bounds.bottom));
  writeU32(output, static_cast<std::uint32_t>(bounds.right));
  writeLayerChannelsRecord(output, isLargeDocument, bounds);
  writeLayerNameData(output, name);
}

bool readBand(PyramidalTiffReaderClass &reader, const cv::Rect &rectangle,
              cv::Mat &pixels, std::string &errorMessage) {
  return reader.readRegion(0, rectangle, pixels, errorMessage);
}

bool validateBandType(const cv::Mat &pixels, int expectedType,
                      std::string &errorMessage) {
  if (pixels.type() == expectedType)
    return true;
  errorMessage =
      "Photoshop layer export received a TIFF with an unexpected pixel type";
  return false;
}

struct LayerChannelContext {
  std::ostream &output;
  PyramidalTiffReaderClass &imageReader;
  PyramidalTiffReaderClass &provenanceReader;
  PyramidalTiffReaderClass &maskReader;
  std::string &errorMessage;
};

struct LayerChannelRequest {
  cv::Rect sourceRegion;
  LayerBounds bounds;
  int tileId = 0;
  int channel = 0;
};

struct LayerRowPixels {
  cv::Mat provenance;
  cv::Mat mask;
  cv::Mat image;
};

bool readLayerRowPixels(const LayerChannelContext &context,
                        const LayerChannelRequest &request,
                        const cv::Rect &rectangle, LayerRowPixels &pixels) {
  if (!readBand(context.provenanceReader, rectangle, pixels.provenance,
                context.errorMessage) ||
      !validateBandType(pixels.provenance, PIXEL_TYPE_16UC1,
                        context.errorMessage) ||
      !readBand(context.maskReader, rectangle, pixels.mask,
                context.errorMessage) ||
      !validateBandType(pixels.mask, PIXEL_TYPE_8UC1, context.errorMessage))
    return false;
  if (request.channel >= static_cast<int>(RGB_CHANNEL_COUNT))
    return true;
  return readBand(context.imageReader, rectangle, pixels.image,
                  context.errorMessage) &&
         validateBandType(pixels.image, PIXEL_TYPE_16UC3, context.errorMessage);
}

std::uint16_t layerSample(int channel, bool assigned,
                          const std::uint16_t *samples, int column) {
  if (!assigned)
    return 0;
  if (channel == static_cast<int>(RGB_CHANNEL_COUNT))
    return static_cast<std::uint16_t>(SAMPLE_MAXIMUM);
  return samples[column * RGB_CHANNEL_COUNT + channel];
}

bool writeLayerRow(const LayerChannelContext &context,
                   const LayerChannelRequest &request,
                   const cv::Rect &rectangle, int row) {
  LayerRowPixels pixels;
  if (!readLayerRowPixels(context, request, rectangle, pixels))
    return false;
  const auto *ids = pixels.provenance.ptr<std::uint16_t>(row);
  const auto *valid = pixels.mask.ptr<std::uint8_t>(row);
  const auto *samples = request.channel < static_cast<int>(RGB_CHANNEL_COUNT)
                            ? pixels.image.ptr<std::uint16_t>(row)
                            : nullptr;
  std::vector<std::uint8_t> rowBytes(static_cast<std::size_t>(rectangle.width) *
                                     BYTES_PER_SAMPLE);
  for (int column = 0; column < rectangle.width; ++column) {
    const bool assigned = valid[column] != 0 && ids[column] == request.tileId;
    const std::uint16_t sample =
        layerSample(request.channel, assigned, samples, column);
    rowBytes[static_cast<std::size_t>(column) * BYTES_PER_SAMPLE] =
        static_cast<std::uint8_t>(sample >> BITS_PER_BYTE);
    rowBytes[static_cast<std::size_t>(column) * BYTES_PER_SAMPLE + 1] =
        static_cast<std::uint8_t>(sample & SAMPLE_MASK);
  }
  context.output.write(reinterpret_cast<const char *>(rowBytes.data()),
                       static_cast<std::streamsize>(rowBytes.size()));
  if (context.output)
    return true;
  context.errorMessage = "cannot write Photoshop layer data";
  return false;
}

struct RgbRowRequest {
  int width = 0;
  int channel = 0;
};

void writeLayerChannel(const LayerChannelContext &context,
                       const LayerChannelRequest &request) {
  writeU16(context.output, 0);
  for (int rowOffset = 0;
       rowOffset < request.bounds.bottom - request.bounds.top;
       rowOffset += ROWS_PER_READ) {
    const int rowCount = std::min(
        ROWS_PER_READ, request.bounds.bottom - request.bounds.top - rowOffset);
    const cv::Rect rectangle(
        request.sourceRegion.x + request.bounds.left,
        request.sourceRegion.y + request.bounds.top + rowOffset,
        request.bounds.right - request.bounds.left, rowCount);
    for (int row = 0; row < rowCount; ++row) {
      if (!writeLayerRow(context, request, rectangle, row))
        return;
    }
  }
}

void encodeRgbRow(const std::uint16_t *pixels, const RgbRowRequest &request,
                  std::vector<std::uint8_t> &rowBytes) {
  for (int column = 0; column < request.width; ++column) {
    const std::uint16_t sample =
        pixels[column * RGB_CHANNEL_COUNT + request.channel];
    rowBytes[static_cast<std::size_t>(column) * BYTES_PER_SAMPLE] =
        static_cast<std::uint8_t>(sample >> BITS_PER_BYTE);
    rowBytes[static_cast<std::size_t>(column) * BYTES_PER_SAMPLE + 1] =
        static_cast<std::uint8_t>(sample & SAMPLE_MASK);
  }
}

struct CompositeRowContext {
  std::ostream &output;
  RgbRowRequest request;
  std::vector<std::uint8_t> &rowBytes;
  std::string &errorMessage;
};

bool writeCompositeRow(const CompositeRowContext &context,
                       const std::uint16_t *pixels) {
  encodeRgbRow(pixels, context.request, context.rowBytes);
  context.output.write(reinterpret_cast<const char *>(context.rowBytes.data()),
                       static_cast<std::streamsize>(context.rowBytes.size()));
  if (context.output)
    return true;
  context.errorMessage = "cannot write Photoshop composite image data";
  return false;
}

struct CompositeContext {
  std::ostream &output;
  PyramidalTiffReaderClass &reader;
  const cv::Rect &region;
  std::string &errorMessage;
};

bool writeCompositeChannel(const CompositeContext &context, int channel,
                           std::vector<std::uint8_t> &rowBytes) {
  const CompositeRowContext rowContext{context.output,
                                       {context.region.width, channel},
                                       rowBytes,
                                       context.errorMessage};
  for (int rowOffset = 0; rowOffset < context.region.height;
       rowOffset += ROWS_PER_READ) {
    const int rowCount =
        std::min(ROWS_PER_READ, context.region.height - rowOffset);
    cv::Mat pixels;
    const cv::Rect rectangle(context.region.x, context.region.y + rowOffset,
                             context.region.width, rowCount);
    if (!readBand(context.reader, rectangle, pixels, context.errorMessage) ||
        !validateBandType(pixels, PIXEL_TYPE_16UC3, context.errorMessage))
      return false;
    for (int row = 0; row < rowCount; ++row) {
      if (!writeCompositeRow(rowContext, pixels.ptr<std::uint16_t>(row)))
        return false;
    }
  }
  return true;
}

void writeComposite(const CompositeContext &context) {
  writeU16(context.output, 0);
  std::vector<std::uint8_t> rowBytes(
      static_cast<std::size_t>(context.region.width) * BYTES_PER_SAMPLE);
  for (int channel = 0; channel < static_cast<int>(RGB_CHANNEL_COUNT);
       ++channel) {
    if (!writeCompositeChannel(context, channel, rowBytes))
      return;
  }
}

struct DocumentSizeRequest {
  const cv::Rect &region;
  const std::vector<PhotoshopLayer> &layers;
  const std::vector<LayerBounds> &bounds;
  std::size_t iccSize = 0;
  bool isLargeDocument = false;
  bool includeLayers = false;
};

std::uint64_t compositeDataBytes(const cv::Rect &region) {
  const std::uint64_t pixelCount =
      checkedMultiply(static_cast<std::uint64_t>(region.width),
                      static_cast<std::uint64_t>(region.height));
  const std::uint64_t bytesPerPixel =
      checkedMultiply(RGB_CHANNEL_COUNT, BYTES_PER_SAMPLE);
  const std::uint64_t compositeBytes =
      checkedMultiply(pixelCount, bytesPerPixel);
  return checkedAdd(PSD_CHANNEL_COMPRESSION_BYTES, compositeBytes);
}

std::uint64_t imageResourceBytes(std::size_t iccSize) {
  const std::uint64_t resourceRecordBytes =
      iccSize == 0 ? 0 : ICC_RESOURCE_HEADER_BYTES + iccSize + iccSize % 2;
  return checkedAdd(RESOURCE_LENGTH_FIELD_BYTES, resourceRecordBytes);
}

std::uint64_t documentBaseBytes(std::size_t iccSize) {
  std::uint64_t size = PSD_DOCUMENT_HEADER_BYTES + PSD_COLOR_MODE_BYTES;
  size = checkedAdd(size, imageResourceBytes(iccSize));
  return size;
}

std::uint64_t flattenedDocumentSize(const DocumentSizeRequest &request) {
  const std::uint64_t sectionLengthBytes = request.isLargeDocument
                                               ? PSB_SECTION_LENGTH_BYTES
                                               : PSD_SECTION_LENGTH_BYTES;
  return checkedAdd(
      checkedAdd(documentBaseBytes(request.iccSize), sectionLengthBytes),
      compositeDataBytes(request.region));
}

std::uint64_t layerInfoSize(const DocumentSizeRequest &request,
                            std::uint64_t sectionLengthBytes) {
  std::uint64_t size = PSD_LAYER_COUNT_BYTES;
  for (std::size_t index = 0; index < request.layers.size(); ++index) {
    const std::uint64_t channelBytes = checkedAdd(
        PSD_CHANNEL_COMPRESSION_BYTES,
        checkedMultiply(request.bounds[index].area(), BYTES_PER_SAMPLE));
    const std::uint64_t channelRecordBytes = checkedMultiply(
        PSD_CHANNEL_COUNT,
        checkedAdd(PSD_CHANNEL_LENGTH_FIELD_BYTES, sectionLengthBytes));
    const std::uint64_t recordBytes =
        checkedAdd(PSD_CHANNEL_RECORD_BYTES + PSD_LAYER_EXTRA_HEADER_BYTES +
                       channelRecordBytes,
                   extraDataBytes(request.layers[index].name));
    const std::uint64_t channelDataBytes =
        checkedMultiply(PSD_CHANNEL_COUNT, channelBytes);
    size = checkedAdd(size, checkedAdd(recordBytes, channelDataBytes));
  }
  return size;
}

std::uint64_t layeredDocumentSize(const DocumentSizeRequest &request) {
  const std::uint64_t sectionLengthBytes = request.isLargeDocument
                                               ? PSB_SECTION_LENGTH_BYTES
                                               : PSD_SECTION_LENGTH_BYTES;
  const std::uint64_t infoBytes = layerInfoSize(request, sectionLengthBytes);
  const std::uint64_t layerMaskBytes = checkedAdd(
      checkedAdd(sectionLengthBytes, infoBytes), PSD_GLOBAL_MASK_BYTES);
  const std::uint64_t size =
      checkedAdd(checkedAdd(documentBaseBytes(request.iccSize),
                            sectionLengthBytes + layerMaskBytes),
                 compositeDataBytes(request.region));
  const std::uint64_t maximumLength =
      request.isLargeDocument ? std::numeric_limits<std::uint64_t>::max()
                              : std::numeric_limits<std::uint32_t>::max();
  if (infoBytes > maximumLength || layerMaskBytes > maximumLength)
    throw std::runtime_error(
        "Photoshop layer section exceeds the format's length limit");
  return size;
}

std::uint64_t documentSize(const DocumentSizeRequest &request) {
  return request.includeLayers ? layeredDocumentSize(request)
                               : flattenedDocumentSize(request);
}

struct PhotoshopLayerData {
  std::unique_ptr<PyramidalTiffReaderClass> provenanceReader;
  std::unique_ptr<PyramidalTiffReaderClass> maskReader;
  std::map<int, std::size_t> layerIndexById;
  std::vector<PhotoshopLayer> activeLayers;
  std::vector<LayerBounds> activeBounds;
};

struct LayerSetupContext {
  const PhotoshopExportRequest &request;
  int sourceWidth = 0;
  int sourceHeight = 0;
  PhotoshopLayerData &layerData;
  std::string &errorMessage;
};

bool openLayerMaps(LayerSetupContext &context) {
  context.layerData.provenanceReader =
      std::make_unique<PyramidalTiffReaderClass>(
          context.request.provenanceTiffPath);
  context.layerData.maskReader =
      std::make_unique<PyramidalTiffReaderClass>(context.request.maskTiffPath);
  int provenanceWidth = 0;
  int provenanceHeight = 0;
  int maskWidth = 0;
  int maskHeight = 0;
  if (!context.layerData.provenanceReader->getLevelDimensions(
          0, provenanceWidth, provenanceHeight, context.errorMessage) ||
      !context.layerData.maskReader->getLevelDimensions(
          0, maskWidth, maskHeight, context.errorMessage))
    return false;
  if (provenanceWidth == context.sourceWidth &&
      provenanceHeight == context.sourceHeight &&
      maskWidth == context.sourceWidth && maskHeight == context.sourceHeight)
    return true;
  context.errorMessage =
      "Photoshop provenance and mask dimensions must match the source TIFF";
  return false;
}

bool indexPhotoshopLayers(LayerSetupContext &context) {
  for (std::size_t index = 0; index < context.request.layers.size(); ++index) {
    const int tileId = context.request.layers[index].tileId;
    if (tileId < 0 || tileId > static_cast<int>(SAMPLE_MAXIMUM) ||
        !context.layerData.layerIndexById.emplace(tileId, index).second) {
      context.errorMessage =
          "Photoshop layers must have unique tile IDs in the 16-bit range";
      return false;
    }
  }
  return true;
}

struct LayerScanBand {
  const cv::Mat &provenance;
  const cv::Mat &mask;
  int rowOffset = 0;
};

bool scanLayerRow(LayerSetupContext &context, const LayerScanBand &band,
                  int row, std::vector<LayerBounds> &bounds) {
  const auto *ids = band.provenance.ptr<std::uint16_t>(row);
  const auto *valid = band.mask.ptr<std::uint8_t>(row);
  for (int column = 0; column < context.request.region.width; ++column) {
    if (valid[column] == 0)
      continue;
    const auto found = context.layerData.layerIndexById.find(ids[column]);
    if (found == context.layerData.layerIndexById.end()) {
      context.errorMessage =
          "Photoshop provenance references unknown tile ID " +
          std::to_string(ids[column]);
      return false;
    }
    LayerBounds &layerBounds = bounds[found->second];
    const int y = band.rowOffset + row;
    layerBounds.left = std::min(layerBounds.left, column);
    layerBounds.top = std::min(layerBounds.top, y);
    layerBounds.right = std::max(layerBounds.right, column + 1);
    layerBounds.bottom = std::max(layerBounds.bottom, y + 1);
  }
  return true;
}

bool scanLayerBounds(LayerSetupContext &context,
                     std::vector<LayerBounds> &bounds) {
  const cv::Rect &region = context.request.region;
  for (int rowOffset = 0; rowOffset < region.height;
       rowOffset += ROWS_PER_READ) {
    const int rowCount = std::min(ROWS_PER_READ, region.height - rowOffset);
    const cv::Rect rectangle(region.x, region.y + rowOffset, region.width,
                             rowCount);
    cv::Mat provenance;
    cv::Mat mask;
    if (!readBand(*context.layerData.provenanceReader, rectangle, provenance,
                  context.errorMessage) ||
        !validateBandType(provenance, PIXEL_TYPE_16UC1, context.errorMessage) ||
        !readBand(*context.layerData.maskReader, rectangle, mask,
                  context.errorMessage) ||
        !validateBandType(mask, PIXEL_TYPE_8UC1, context.errorMessage))
      return false;
    const LayerScanBand band{provenance, mask, rowOffset};
    for (int row = 0; row < rowCount; ++row) {
      if (!scanLayerRow(context, band, row, bounds))
        return false;
    }
  }
  return true;
}

void retainActiveLayers(const PhotoshopExportRequest &request,
                        const std::vector<LayerBounds> &bounds,
                        PhotoshopLayerData &layerData) {
  for (std::size_t index = 0; index < request.layers.size(); ++index) {
    if (bounds[index].empty())
      continue;
    layerData.activeLayers.push_back(request.layers[index]);
    layerData.activeBounds.push_back(bounds[index]);
  }
}

bool prepareLayerData(LayerSetupContext &context) {
  if (!openLayerMaps(context) || !indexPhotoshopLayers(context))
    return false;
  std::vector<LayerBounds> bounds(context.request.layers.size());
  if (!scanLayerBounds(context, bounds))
    return false;
  retainActiveLayers(context.request, bounds, context.layerData);
  return true;
}

void writeDocumentLength(std::ostream &output, bool isLargeDocument,
                         std::uint64_t length) {
  if (isLargeDocument)
    writeU64(output, length);
  else
    writeU32(output, static_cast<std::uint32_t>(length));
}

struct LayerSectionContext {
  std::ostream &output;
  const PhotoshopExportRequest &request;
  PyramidalTiffReaderClass &imageReader;
  PhotoshopLayerData &layerData;
  std::string &errorMessage;
};

bool writeLayerChannels(LayerSectionContext &context) {
  const LayerChannelContext channels{
      context.output, context.imageReader, *context.layerData.provenanceReader,
      *context.layerData.maskReader, context.errorMessage};
  for (std::size_t index = 0; index < context.layerData.activeLayers.size();
       ++index) {
    for (int channel = 0; channel < static_cast<int>(PSD_CHANNEL_COUNT);
         ++channel) {
      const LayerChannelRequest request{
          context.request.region, context.layerData.activeBounds[index],
          context.layerData.activeLayers[index].tileId, channel};
      writeLayerChannel(channels, request);
      if (!context.errorMessage.empty())
        return false;
    }
  }
  return true;
}

bool writeLayerRecords(LayerSectionContext &context) {
  writeU16(context.output,
           static_cast<std::uint16_t>(context.layerData.activeLayers.size()));
  for (std::size_t index = 0; index < context.layerData.activeLayers.size();
       ++index)
    writeLayerRecord(context.output, context.request.isLargeDocument,
                     context.layerData.activeBounds[index],
                     context.layerData.activeLayers[index].name);
  if (!context.output) {
    context.errorMessage = "cannot write Photoshop layer records";
    return false;
  }
  return true;
}

bool patchLayerSectionLengths(LayerSectionContext &context,
                              std::streampos infoLengthPosition,
                              std::streampos infoStart,
                              std::streampos infoEnd) {
  const std::uint64_t infoLength =
      static_cast<std::uint64_t>(infoEnd - infoStart);
  writeU32(context.output, 0);
  const std::streampos maskEnd = context.output.tellp();
  const std::uint64_t maskLength =
      static_cast<std::uint64_t>(maskEnd - infoLengthPosition);
  context.output.seekp(infoLengthPosition);
  writeDocumentLength(context.output, context.request.isLargeDocument,
                      infoLength);
  context.output.seekp(
      infoLengthPosition -
      static_cast<std::streamoff>(context.request.isLargeDocument
                                      ? PSB_SECTION_LENGTH_BYTES
                                      : PSD_SECTION_LENGTH_BYTES));
  writeDocumentLength(context.output, context.request.isLargeDocument,
                      maskLength);
  context.output.seekp(maskEnd);
  if (context.output)
    return true;
  context.errorMessage = "cannot finish writing Photoshop layer sections";
  return false;
}

bool writeLayerSection(LayerSectionContext &context) {
  writeDocumentLength(context.output, context.request.isLargeDocument, 0);
  const std::streampos infoLengthPosition = context.output.tellp();
  writeDocumentLength(context.output, context.request.isLargeDocument, 0);
  const std::streampos infoStart = context.output.tellp();
  if (!writeLayerRecords(context) || !writeLayerChannels(context))
    return false;
  return patchLayerSectionLengths(context, infoLengthPosition, infoStart,
                                  context.output.tellp());
}

struct PhotoshopDocumentContext {
  const PhotoshopExportRequest &request;
  PyramidalTiffReaderClass &imageReader;
  PhotoshopLayerData &layerData;
  const std::vector<std::uint8_t> &iccProfile;
  const FileSystemNs::path &temporaryPath;
  std::string &errorMessage;
};

bool writeDocumentBody(PhotoshopDocumentContext &context,
                       std::ostream &output) {
  const PhotoshopHeaderRequest headerRequest{
      context.request.isLargeDocument,
      static_cast<std::uint32_t>(context.request.region.width),
      static_cast<std::uint32_t>(context.request.region.height),
      context.iccProfile};
  writePhotoshopHeader(output, headerRequest);
  if (context.request.splitLayers) {
    LayerSectionContext section{output, context.request, context.imageReader,
                                context.layerData, context.errorMessage};
    if (!writeLayerSection(section))
      return false;
  } else {
    writeDocumentLength(output, context.request.isLargeDocument, 0);
  }
  writeComposite({output, context.imageReader, context.request.region,
                  context.errorMessage});
  return true;
}

bool writeDocumentStream(PhotoshopDocumentContext &context) {
  std::ofstream output(context.temporaryPath,
                       std::ios::binary | std::ios::trunc);
  if (!output) {
    context.errorMessage = "cannot create Photoshop temporary file '" +
                           pathToUtf8(context.temporaryPath) + "'";
    return false;
  }
  if (!writeDocumentBody(context, output))
    return false;
  output.close();
  if (!context.errorMessage.empty())
    return false;
  if (output)
    return true;
  context.errorMessage = "cannot finish writing Photoshop image data";
  return false;
}

bool validatePhotoshopRequest(const PhotoshopExportRequest &request,
                              std::string &errorMessage) {
  const std::string format = request.isLargeDocument ? "PSB" : "PSD";
  if (request.region.x < 0 || request.region.y < 0 ||
      request.region.width <= 0 || request.region.height <= 0) {
    errorMessage =
        format +
        " region must have positive dimensions and non-negative coordinates";
    return false;
  }
  const std::uint32_t maximumDimension =
      request.isLargeDocument ? MAXIMUM_PSB_DIMENSION : MAXIMUM_PSD_DIMENSION;
  if (static_cast<std::uint32_t>(request.region.width) > maximumDimension ||
      static_cast<std::uint32_t>(request.region.height) > maximumDimension) {
    errorMessage = format + (request.isLargeDocument
                                 ? " dimensions cannot exceed 300000 pixels"
                                 : " dimensions cannot exceed 30000 pixels");
    return false;
  }
  if (request.splitLayers && request.layers.size() > MAXIMUM_PSD_LAYER_COUNT) {
    errorMessage = format + " cannot contain more than 32767 layers";
    return false;
  }
  return true;
}

bool validateSourceRegion(PyramidalTiffReaderClass &reader,
                          LayerSetupContext &context) {
  if (!reader.getLevelDimensions(0, context.sourceWidth, context.sourceHeight,
                                 context.errorMessage))
    return false;
  const cv::Rect &region = context.request.region;
  if (static_cast<std::int64_t>(region.x) + region.width <=
          context.sourceWidth &&
      static_cast<std::int64_t>(region.y) + region.height <=
          context.sourceHeight)
    return true;
  context.errorMessage = (context.request.isLargeDocument ? "PSB" : "PSD") +
                         std::string(" region extends beyond the source TIFF");
  return false;
}

bool validateExpectedFileSize(const PhotoshopExportRequest &request,
                              const PhotoshopLayerData &layerData,
                              std::size_t iccSize, std::string &errorMessage) {
  if (iccSize >
      std::numeric_limits<std::uint32_t>::max() - ICC_RESOURCE_HEADER_BYTES) {
    errorMessage = "ICC profile is too large to store in a Photoshop document";
    return false;
  }
  const DocumentSizeRequest sizeRequest{
      request.region, layerData.activeLayers,  layerData.activeBounds,
      iccSize,        request.isLargeDocument, request.splitLayers};
  const std::uint64_t expectedSize = documentSize(sizeRequest);
  if (!request.isLargeDocument && expectedSize > MAXIMUM_PSD_FILE_SIZE) {
    errorMessage = "PSD file would exceed the 2 GiB format limit";
    return false;
  }
  if (expectedSize <=
      static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max()))
    return true;
  errorMessage = (request.isLargeDocument ? "PSB" : "PSD") +
                 std::string(" file exceeds the supported size");
  return false;
}

bool writePhotoshopTempFile(const PhotoshopExportRequest &request,
                            const FileSystemNs::path &temporaryPath,
                            std::string &errorMessage) {
  PyramidalTiffReaderClass imageReader(request.sourceTiffPath);
  PhotoshopLayerData layerData;
  LayerSetupContext layerSetup{request, 0, 0, layerData, errorMessage};
  if (!validateSourceRegion(imageReader, layerSetup))
    return false;
  if (request.splitLayers && !prepareLayerData(layerSetup))
    return false;
  std::vector<std::uint8_t> iccProfile;
  double scaleX = 1.0;
  double scaleY = 1.0;
  if (!imageReader.readMetadata(iccProfile, scaleX, scaleY, errorMessage) ||
      !validateExpectedFileSize(request, layerData, iccProfile.size(),
                                errorMessage))
    return false;
  PhotoshopDocumentContext context{request,    imageReader,   layerData,
                                   iccProfile, temporaryPath, errorMessage};
  return writeDocumentStream(context);
}

void removeTemporaryFile(const FileSystemNs::path &path) {
  std::error_code ignored;
  FileSystemNs::remove(path, ignored);
}

bool writePhotoshopImage(const PhotoshopExportRequest &request,
                         std::string &errorMessage) {
  errorMessage.clear();
  if (!validatePhotoshopRequest(request, errorMessage))
    return false;
  const FileSystemNs::path temporaryPath =
      makeTemporaryPath(request.destinationPath);
  try {
    if (!writePhotoshopTempFile(request, temporaryPath, errorMessage)) {
      removeTemporaryFile(temporaryPath);
      return false;
    }
  } catch (const std::exception &exception) {
    removeTemporaryFile(temporaryPath);
    errorMessage = exception.what();
    return false;
  }
  if (replaceFile(temporaryPath, request.destinationPath, errorMessage))
    return true;
  removeTemporaryFile(temporaryPath);
  return false;
}
} // namespace

bool writePhotoshopDocument(const PhotoshopExportRequest &request,
                            std::string &errorMessage) {
  return writePhotoshopImage(request, errorMessage);
}
} // namespace IONs
