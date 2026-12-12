// tests/core/test_export_step.cpp
#include "steps/export_step.h"

#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tiled_tiff_writer.h"
#include "core/io/unicode_path.h"
#include "core/step/data_store.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace FileSystemNs = std::filesystem;
using Json = StepsNs::Json;

namespace {
// Deux blocs : un complet et un bloc de bord.
constexpr int CANVAS_WIDTH = DataNs::BLOCK_SIZE + 88;
constexpr int CANVAS_HEIGHT = 300;
constexpr int PIXEL_TOLERANCE = 5;
constexpr int SAMPLE_OFFSET = 10;
constexpr int RIGHT_BLOCK_OFFSET = 20;
constexpr int CROP_X = 100;
constexpr int CROP_Y = 30;
constexpr int CROP_WIDTH = 450;
constexpr int CROP_HEIGHT = 200;
constexpr double SIXTEEN_TO_EIGHT_BIT_DIVISOR = 257.0;
constexpr double LEFT_VALUE = 100.0;
constexpr double RIGHT_VALUE = 3000.0;
constexpr int WIDE_CANVAS_WIDTH = 66000;
constexpr int WIDE_CANVAS_HEIGHT = 16;
constexpr int JPEG_MAX_SIDE = 65500;
constexpr int WIDE_SPLIT_BLOCK_INDEX = 64;
constexpr int WIDE_JUNCTION_MARGIN = 100;
constexpr int ICC_HEADER_BYTES = 14;
constexpr std::uint8_t ICC_TAG_BYTE_0 = 0x4B;
constexpr std::uint8_t ICC_TAG_BYTE_1 = 0x49;
constexpr std::uint8_t ICC_TAG_BYTE_2 = 0x4B;
constexpr std::uint8_t ICC_TAG_BYTE_3 = 0x31;
constexpr std::uint32_t BITS_PER_BYTE = 8;
constexpr std::uint32_t BYTES_PER_SAMPLE = 2;
constexpr std::uint32_t TWO_BYTE_SHIFT = 16;
constexpr std::uint32_t THREE_BYTE_SHIFT = 24;
constexpr std::uint32_t BITS_PER_UINT32 = 32;
constexpr std::size_t RGB_CHANNEL_COUNT = 3;
constexpr std::size_t PSD_CHANNEL_COUNT = 4;
constexpr std::size_t PSD_CHANNEL_COMPRESSION_BYTES = 2;
constexpr std::size_t PSD_GLOBAL_MASK_BYTES = 4;
constexpr std::size_t PSD_LAYER_MASK_OFFSET = 34;
constexpr std::size_t PSD_LAYER_CHANNEL_COUNT_OFFSET = 16;
constexpr std::size_t PSD_LAYER_COORDINATE_BYTES = 4;
constexpr std::size_t PSD_LAYER_RECORD_HEADER_BYTES = 18;
constexpr std::size_t PSD_LAYER_EXTRA_LENGTH_OFFSET = 12;
constexpr std::size_t PSD_LAYER_EXTRA_HEADER_BYTES = 16;
constexpr std::size_t PSD_PASCAL_NAME_OFFSET = 8;
constexpr std::size_t PSD_SECTION_LENGTH_BYTES = 4;
constexpr std::size_t PSB_SECTION_LENGTH_BYTES = 8;
constexpr std::size_t PSD_LAYER_COUNT_BYTES = 2;
constexpr std::size_t PSD_CHANNEL_ID_BYTES = 2;
constexpr int MASK_MAXIMUM_VALUE = 255;
constexpr std::uint16_t PSD_MAXIMUM_SAMPLE = 65535;
constexpr int PIXEL_TYPE_16UC1 = CV_16UC1; // NOLINT(bugprone-signed-bitwise)
constexpr int PIXEL_TYPE_8UC1 = CV_8UC1;   // NOLINT(bugprone-signed-bitwise)
constexpr int PIXEL_TYPE_16UC3 = CV_16UC3; // NOLINT(bugprone-signed-bitwise)
constexpr int PIXEL_TYPE_8UC3 = CV_8UC3;   // NOLINT(bugprone-signed-bitwise)

cv::Size testCanvasSize() { return {CANVAS_WIDTH, CANVAS_HEIGHT}; }

class TemporaryDirectoryClass {
public:
  TemporaryDirectoryClass() {
    const auto uniqueValue =
        std::chrono::steady_clock::now().time_since_epoch().count();
    path = FileSystemNs::temp_directory_path() /
           ("kikirpa-export-" + std::to_string(uniqueValue));
    FileSystemNs::create_directories(path);
  }

  ~TemporaryDirectoryClass() {
    std::error_code errorCode;
    FileSystemNs::remove_all(path, errorCode);
  }

  TemporaryDirectoryClass(const TemporaryDirectoryClass &) = delete;

  TemporaryDirectoryClass &operator=(const TemporaryDirectoryClass &) = delete;

  FileSystemNs::path path;
};

// Image de référence : le premier bloc d'une couleur, le bloc de bord d'une
// autre.
cv::Mat makeReferenceImage(int type) {
  // Canaux différents : une inversion RGB / BGR se verrait.
  cv::Mat image(testCanvasSize(), type,
                cv::Scalar(LEFT_VALUE, 2 * LEFT_VALUE, 3 * LEFT_VALUE));
  image(cv::Rect(0, 0, 1, 1)).setTo(cv::Scalar::all(0));
  image(cv::Rect(DataNs::BLOCK_SIZE, 0, CANVAS_WIDTH - DataNs::BLOCK_SIZE,
                 CANVAS_HEIGHT))
      .setTo(cv::Scalar(RIGHT_VALUE, 2 * RIGHT_VALUE, 3 * RIGHT_VALUE));
  return image;
}

// Écrit l'image comme le ferait l'assemblage : bloc par bloc, avec le writer
// partagé.
void writeTiledImage(const FileSystemNs::path &path, const cv::Mat &image) {
  IONs::TiledTiffWriterClass writer;
  std::string errorMessage;
  ASSERT_TRUE(writer.open(path, image.size(), image.type(), errorMessage))
      << errorMessage;
  for (int blockX = 0; blockX < image.cols; blockX += DataNs::BLOCK_SIZE) {
    const cv::Rect blockRect(blockX, 0,
                             std::min(DataNs::BLOCK_SIZE, image.cols - blockX),
                             image.rows);
    ASSERT_TRUE(
        writer.writeBlock(blockRect.tl(), image(blockRect), errorMessage))
        << errorMessage;
  }
  ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
}

DataNs::Mosaic makeMosaic(const FileSystemNs::path &directory, int imageType) {
  DataNs::Mosaic mosaic;
  mosaic.imagePath = directory / "mosaic_image.tif";
  mosaic.provenancePath = directory / "mosaic_provenance.tif";
  mosaic.maskPath = directory / "mosaic_mask.tif";
  mosaic.canvasSize = testCanvasSize();
  writeTiledImage(mosaic.imagePath, makeReferenceImage(imageType));
  cv::Mat provenance(testCanvasSize(), PIXEL_TYPE_16UC1, cv::Scalar(0));
  provenance(cv::Rect(DataNs::BLOCK_SIZE, 0, CANVAS_WIDTH - DataNs::BLOCK_SIZE,
                      CANVAS_HEIGHT))
      .setTo(cv::Scalar(1));
  cv::Mat mask(testCanvasSize(), PIXEL_TYPE_8UC1,
               cv::Scalar(MASK_MAXIMUM_VALUE));
  mask.at<std::uint8_t>(0, 0) = 0;
  writeTiledImage(mosaic.provenancePath, provenance);
  writeTiledImage(mosaic.maskPath, mask);
  return mosaic;
}

DataNs::TileList makeTiles() {
  return {std::make_shared<DataNs::TileClass>(0, "left.tif", "left-pyramid.tif",
                                              CANVAS_WIDTH, CANVAS_HEIGHT,
                                              PIXEL_TYPE_16UC3),
          std::make_shared<DataNs::TileClass>(1, "right.tif",
                                              "right-pyramid.tif", CANVAS_WIDTH,
                                              CANVAS_HEIGHT, PIXEL_TYPE_16UC3),
          std::make_shared<DataNs::TileClass>(2, "empty.tif",
                                              "empty-pyramid.tif", CANVAS_WIDTH,
                                              CANVAS_HEIGHT, PIXEL_TYPE_16UC3)};
}

void configureOutputDirectory(StepsNs::ExportStepClass &step,
                              const FileSystemNs::path &directory) {
  const Json config = {
      {"name", "export"},
      {"parameters", Json::array({Json{{"valueType", "string"},
                                       {"name", "outputDirectory"},
                                       {"value", directory.u8string()}}})}};
  step.importConfig(config);
}

void configureOutput(StepsNs::ExportStepClass &step,
                     const FileSystemNs::path &directory,
                     const std::string &filename) {
  Json parameters = Json::array({Json{{"valueType", "string"},
                                      {"name", "outputDirectory"},
                                      {"value", directory.u8string()}}});
  if (!filename.empty()) {
    parameters.push_back(Json{
        {"valueType", "string"}, {"name", "filename"}, {"value", filename}});
  }
  const Json config = {{"name", "export"}, {"parameters", parameters}};
  step.importConfig(config);
}

void configureFormat(StepsNs::ExportStepClass &step,
                     const FileSystemNs::path &directory,
                     const std::string &format, bool splitLayers = true) {
  const Json config = {
      {"name", "export"},
      {"parameters", Json::array({Json{{"valueType", "string"},
                                       {"name", "outputDirectory"},
                                       {"value", directory.u8string()}},
                                  Json{{"valueType", "string"},
                                       {"name", "format"},
                                       {"value", format}},
                                  Json{{"valueType", "bool"},
                                       {"name", "splitLayers"},
                                       {"value", splitLayers}}})}};
  step.importConfig(config);
}

std::vector<std::string> fileNames(const FileSystemNs::path &directory) {
  std::vector<std::string> names;
  for (const FileSystemNs::directory_entry &entry :
       FileSystemNs::directory_iterator(directory))
    names.push_back(entry.path().filename().string());
  return names;
}

std::uint16_t readU16(const std::vector<std::uint8_t> &bytes,
                      std::size_t offset) {
  const std::uint32_t high = static_cast<std::uint32_t>(bytes[offset])
                             << BITS_PER_BYTE;
  const std::uint32_t low = static_cast<std::uint32_t>(bytes[offset + 1]);
  return static_cast<std::uint16_t>(high | low);
}

std::uint32_t readU32(const std::vector<std::uint8_t> &bytes,
                      std::size_t offset) {
  return (static_cast<std::uint32_t>(bytes[offset]) << THREE_BYTE_SHIFT) |
         (static_cast<std::uint32_t>(bytes[offset + 1]) << TWO_BYTE_SHIFT) |
         (static_cast<std::uint32_t>(bytes[offset + 2]) << BITS_PER_BYTE) |
         static_cast<std::uint32_t>(bytes[offset + 3]);
}

std::uint64_t readU64(const std::vector<std::uint8_t> &bytes,
                      std::size_t offset) {
  return (static_cast<std::uint64_t>(readU32(bytes, offset))
          << BITS_PER_UINT32) |
         readU32(bytes, offset + 4);
}

struct ParsedLayer {
  int top = 0;
  int left = 0;
  int bottom = 0;
  int right = 0;
  std::string name;
  std::vector<std::int16_t> channelIds;
  std::vector<std::size_t> channelOffsets;
  std::vector<std::uint64_t> channelLengths;
};

struct ParsedPhotoshop {
  std::uint16_t version = 0;
  std::uint64_t layerMaskLength = 0;
  std::uint64_t layerInfoLength = 0;
  std::size_t compositeOffset = 0;
  std::vector<ParsedLayer> layers;
};

struct PhotoshopParserContext {
  const std::vector<std::uint8_t> &bytes;
  std::size_t lengthBytes = 0;
  std::size_t cursor = 0;
};

void readLayerChannelRecords(PhotoshopParserContext &context,
                             ParsedLayer &layer) {
  const std::uint16_t channelCount =
      readU16(context.bytes, context.cursor + PSD_LAYER_CHANNEL_COUNT_OFFSET);
  context.cursor += PSD_LAYER_RECORD_HEADER_BYTES;
  for (std::uint16_t channel = 0; channel < channelCount; ++channel) {
    layer.channelIds.push_back(
        static_cast<std::int16_t>(readU16(context.bytes, context.cursor)));
    context.cursor += PSD_CHANNEL_ID_BYTES;
    const std::uint64_t length = context.lengthBytes == PSB_SECTION_LENGTH_BYTES
                                     ? readU64(context.bytes, context.cursor)
                                     : readU32(context.bytes, context.cursor);
    layer.channelLengths.push_back(length);
    context.cursor += context.lengthBytes;
  }
}

void readLayerName(PhotoshopParserContext &context, ParsedLayer &layer) {
  const std::uint32_t extraLength =
      readU32(context.bytes, context.cursor + PSD_LAYER_EXTRA_LENGTH_OFFSET);
  const std::size_t extraStart = context.cursor + PSD_LAYER_EXTRA_HEADER_BYTES;
  const std::size_t nameOffset = extraStart + PSD_PASCAL_NAME_OFFSET;
  const std::uint8_t nameLength = context.bytes[nameOffset];
  layer.name.assign(
      context.bytes.begin() + static_cast<std::ptrdiff_t>(nameOffset + 1),
      context.bytes.begin() +
          static_cast<std::ptrdiff_t>(nameOffset + 1 + nameLength));
  context.cursor = extraStart + extraLength;
}

ParsedLayer parseLayerRecord(PhotoshopParserContext &context) {
  ParsedLayer layer;
  layer.top = static_cast<std::int32_t>(readU32(context.bytes, context.cursor));
  layer.left = static_cast<std::int32_t>(
      readU32(context.bytes, context.cursor + PSD_LAYER_COORDINATE_BYTES));
  layer.bottom = static_cast<std::int32_t>(
      readU32(context.bytes, context.cursor + 2 * PSD_LAYER_COORDINATE_BYTES));
  layer.right = static_cast<std::int32_t>(
      readU32(context.bytes, context.cursor + 3 * PSD_LAYER_COORDINATE_BYTES));
  readLayerChannelRecords(context, layer);
  readLayerName(context, layer);
  return layer;
}

void readLayerChannels(ParsedPhotoshop &result, std::size_t &cursor) {
  for (ParsedLayer &layer : result.layers) {
    for (const std::uint64_t length : layer.channelLengths) {
      layer.channelOffsets.push_back(cursor);
      cursor += static_cast<std::size_t>(length);
    }
  }
}

ParsedPhotoshop parsePhotoshop(const std::vector<std::uint8_t> &bytes) {
  ParsedPhotoshop result;
  result.version = readU16(bytes, 4);
  const std::size_t lengthBytes =
      result.version == 2 ? PSB_SECTION_LENGTH_BYTES : PSD_SECTION_LENGTH_BYTES;
  const std::size_t innerLengthOffset = PSD_LAYER_MASK_OFFSET + lengthBytes;
  const std::size_t layerInfoStart = innerLengthOffset + lengthBytes;
  result.layerMaskLength = lengthBytes == PSB_SECTION_LENGTH_BYTES
                               ? readU64(bytes, PSD_LAYER_MASK_OFFSET)
                               : readU32(bytes, PSD_LAYER_MASK_OFFSET);
  result.layerInfoLength = lengthBytes == PSB_SECTION_LENGTH_BYTES
                               ? readU64(bytes, innerLengthOffset)
                               : readU32(bytes, innerLengthOffset);
  const std::uint16_t layerCount = readU16(bytes, layerInfoStart);
  PhotoshopParserContext parser{bytes, lengthBytes,
                                layerInfoStart + PSD_LAYER_COUNT_BYTES};
  for (std::uint16_t layerIndex = 0; layerIndex < layerCount; ++layerIndex)
    result.layers.push_back(parseLayerRecord(parser));
  std::size_t cursor = parser.cursor;
  readLayerChannels(result, cursor);
  result.compositeOffset =
      innerLengthOffset + static_cast<std::size_t>(result.layerMaskLength);
  return result;
}

void expectPhotoshopHeader(const std::vector<std::uint8_t> &bytes,
                           std::uint16_t version) {
  EXPECT_EQ(std::string(bytes.begin(), bytes.begin() + 4), "8BPS");
  EXPECT_EQ(readU16(bytes, 4), version);
  EXPECT_EQ(readU16(bytes, 12), 3);
  EXPECT_EQ(readU32(bytes, 14), static_cast<std::uint32_t>(CANVAS_HEIGHT));
  EXPECT_EQ(readU32(bytes, 18), static_cast<std::uint32_t>(CANVAS_WIDTH));
  EXPECT_EQ(readU16(bytes, 22), 16);
  EXPECT_EQ(readU16(bytes, 24), 3);
  EXPECT_EQ(readU32(bytes, 26), 0);
  EXPECT_EQ(readU32(bytes, 30), 0);
}

void expectLayerBounds(const ParsedPhotoshop &parsed) {
  EXPECT_EQ(parsed.layers[0].name, "left.tif");
  EXPECT_EQ(parsed.layers[1].name, "right.tif");
  EXPECT_EQ(parsed.layers[0].left, 0);
  EXPECT_EQ(parsed.layers[0].top, 0);
  EXPECT_EQ(parsed.layers[0].right, DataNs::BLOCK_SIZE);
  EXPECT_EQ(parsed.layers[0].bottom, CANVAS_HEIGHT);
  EXPECT_EQ(parsed.layers[1].left, DataNs::BLOCK_SIZE);
  EXPECT_EQ(parsed.layers[1].top, 0);
  EXPECT_EQ(parsed.layers[1].right, CANVAS_WIDTH);
  EXPECT_EQ(parsed.layers[1].bottom, CANVAS_HEIGHT);
}

void expectLayerChannelContents(const std::vector<std::uint8_t> &bytes,
                                const ParsedPhotoshop &parsed) {
  for (std::size_t layerIndex = 0; layerIndex < parsed.layers.size();
       ++layerIndex) {
    const ParsedLayer &layer = parsed.layers[layerIndex];
    ASSERT_EQ(layer.channelIds, (std::vector<std::int16_t>{0, 1, 2, -1}));
    ASSERT_EQ(layer.channelOffsets.size(), PSD_CHANNEL_COUNT);
    const std::size_t area =
        static_cast<std::size_t>(layer.right - layer.left) *
        (layer.bottom - layer.top);
    for (std::size_t channel = 0; channel < PSD_CHANNEL_COUNT; ++channel) {
      EXPECT_EQ(layer.channelLengths[channel],
                PSD_CHANNEL_COMPRESSION_BYTES + area * BYTES_PER_SAMPLE);
      EXPECT_EQ(readU16(bytes, layer.channelOffsets[channel]), 0);
    }
    const std::size_t sampleInChannel =
        layerIndex == 0 ? 2 * BYTES_PER_SAMPLE : BYTES_PER_SAMPLE;
    const std::uint16_t alpha = readU16(
        bytes, layer.channelOffsets[PSD_CHANNEL_COUNT - 1] + sampleInChannel);
    EXPECT_EQ(alpha, PSD_MAXIMUM_SAMPLE);
    for (std::size_t channel = 0; channel < RGB_CHANNEL_COUNT; ++channel) {
      const std::uint16_t sample =
          readU16(bytes, layer.channelOffsets[channel] + sampleInChannel);
      const double layerMultiplier = layerIndex == 0 ? 1.0 : 30.0;
      const double channelMultiplier = static_cast<double>(channel + 1);
      const std::uint16_t expected = static_cast<std::uint16_t>(
          layerMultiplier * channelMultiplier * LEFT_VALUE);
      EXPECT_EQ(sample, expected);
    }
  }
}

void expectCompositeContents(const std::vector<std::uint8_t> &bytes,
                             const ParsedPhotoshop &parsed) {
  EXPECT_EQ(
      readU16(bytes, parsed.layers[0].channelOffsets[PSD_CHANNEL_COUNT - 1] +
                         BYTES_PER_SAMPLE),
      0);
  const std::size_t canvasChannelBytes =
      static_cast<std::size_t>(CANVAS_WIDTH) * CANVAS_HEIGHT * BYTES_PER_SAMPLE;
  const cv::Mat reference = makeReferenceImage(PIXEL_TYPE_16UC3);
  for (int channel = 0; channel < static_cast<int>(RGB_CHANNEL_COUNT);
       ++channel) {
    const std::size_t sampleOffset = parsed.compositeOffset + BYTES_PER_SAMPLE +
                                     channel * canvasChannelBytes;
    const std::uint16_t leftExpected =
        reference.at<cv::Vec<std::uint16_t, 3>>(0, 0)[channel];
    EXPECT_EQ(readU16(bytes, sampleOffset), leftExpected);
    const std::uint16_t nextLeftExpected =
        reference.at<cv::Vec<std::uint16_t, 3>>(0, 1)[channel];
    EXPECT_EQ(readU16(bytes, sampleOffset + BYTES_PER_SAMPLE),
              nextLeftExpected);
    const std::size_t rightSampleOffset =
        sampleOffset +
        static_cast<std::size_t>(DataNs::BLOCK_SIZE) * BYTES_PER_SAMPLE;
    const std::uint16_t rightExpected =
        reference.at<cv::Vec<std::uint16_t, 3>>(0, DataNs::BLOCK_SIZE)[channel];
    EXPECT_EQ(readU16(bytes, rightSampleOffset), rightExpected);
  }
}

void expectLayeredPhotoshop(const std::vector<std::uint8_t> &bytes,
                            std::uint16_t version) {
  ASSERT_GE(bytes.size(), 60U);
  expectPhotoshopHeader(bytes, version);
  const ParsedPhotoshop parsed = parsePhotoshop(bytes);
  EXPECT_GT(parsed.layerMaskLength, 0U);
  EXPECT_GT(parsed.layerInfoLength, 0U);
  ASSERT_EQ(parsed.layers.size(), 2U);
  expectLayerBounds(parsed);
  const std::size_t lengthBytes =
      version == 2 ? PSB_SECTION_LENGTH_BYTES : PSD_SECTION_LENGTH_BYTES;
  const std::size_t innerLengthOffset = PSD_LAYER_MASK_OFFSET + lengthBytes;
  const std::size_t layerInfoStart = innerLengthOffset + lengthBytes;
  EXPECT_EQ(layerInfoStart + parsed.layerInfoLength + PSD_GLOBAL_MASK_BYTES,
            PSD_LAYER_MASK_OFFSET + lengthBytes + parsed.layerMaskLength);
  EXPECT_EQ(readU32(bytes, layerInfoStart + static_cast<std::size_t>(
                                                parsed.layerInfoLength)),
            0);
  EXPECT_EQ(parsed.compositeOffset,
            PSD_LAYER_MASK_OFFSET + lengthBytes + parsed.layerMaskLength);
  expectLayerChannelContents(bytes, parsed);
  const std::size_t compositeBytes = static_cast<std::size_t>(CANVAS_WIDTH) *
                                     CANVAS_HEIGHT * RGB_CHANNEL_COUNT *
                                     BYTES_PER_SAMPLE;
  ASSERT_EQ(bytes.size(), parsed.compositeOffset +
                              PSD_CHANNEL_COMPRESSION_BYTES + compositeBytes);
  EXPECT_EQ(readU16(bytes, parsed.compositeOffset), 0);
  expectCompositeContents(bytes, parsed);
}

void expectFlattenedComposite(const std::vector<std::uint8_t> &bytes,
                              std::size_t compositeOffset) {
  const cv::Mat reference = makeReferenceImage(PIXEL_TYPE_16UC3);
  const std::size_t channelBytes =
      static_cast<std::size_t>(CANVAS_WIDTH) * CANVAS_HEIGHT * BYTES_PER_SAMPLE;
  for (int channel = 0; channel < static_cast<int>(RGB_CHANNEL_COUNT);
       ++channel) {
    const std::size_t sampleOffset = compositeOffset +
                                     PSD_CHANNEL_COMPRESSION_BYTES +
                                     channel * channelBytes;
    EXPECT_EQ(readU16(bytes, sampleOffset),
              (reference.at<cv::Vec<std::uint16_t, 3>>(0, 0)[channel]));
    EXPECT_EQ(readU16(bytes, sampleOffset + BYTES_PER_SAMPLE),
              (reference.at<cv::Vec<std::uint16_t, 3>>(0, 1)[channel]));
  }
}

void expectFlattenedPhotoshop(const std::vector<std::uint8_t> &bytes,
                              std::uint16_t version) {
  ASSERT_GE(bytes.size(), 60U);
  expectPhotoshopHeader(bytes, version);
  const std::size_t lengthBytes =
      version == 2 ? PSB_SECTION_LENGTH_BYTES : PSD_SECTION_LENGTH_BYTES;
  const std::uint64_t layerMaskLength =
      lengthBytes == PSB_SECTION_LENGTH_BYTES
          ? readU64(bytes, PSD_LAYER_MASK_OFFSET)
          : readU32(bytes, PSD_LAYER_MASK_OFFSET);
  EXPECT_EQ(layerMaskLength, 0U);
  const std::size_t compositeOffset = PSD_LAYER_MASK_OFFSET + lengthBytes;
  const std::size_t compositeBytes = static_cast<std::size_t>(CANVAS_WIDTH) *
                                     CANVAS_HEIGHT * RGB_CHANNEL_COUNT *
                                     BYTES_PER_SAMPLE;
  ASSERT_EQ(bytes.size(),
            compositeOffset + PSD_CHANNEL_COMPRESSION_BYTES + compositeBytes);
  EXPECT_EQ(readU16(bytes, compositeOffset), 0);
  expectFlattenedComposite(bytes, compositeOffset);
}

void configureCacheRemoval(StepsNs::ExportStepClass &step,
                           const FileSystemNs::path &directory, bool remove) {
  const Json config = {
      {"name", "export"},
      {"parameters", Json::array({Json{{"valueType", "string"},
                                       {"name", "outputDirectory"},
                                       {"value", directory.u8string()}},
                                  Json{{"valueType", "bool"},
                                       {"name", "removeMosaicCache"},
                                       {"value", remove}}})}};
  step.importConfig(config);
}

struct ExportFixture {
  TemporaryDirectoryClass temporaryDirectory;
  // `fusion` écrit dans <cacheDirectory>/mosaic et y dépose
  // DataNs::MOSAIC_CACHE_MARKER, et removeMosaicCache ne reconnaît un cache
  // qu’à ce marqueur : la fixture doit donc le reproduire, sinon elle testerait
  // autre chose.
  FileSystemNs::path fusionDirectory =
      temporaryDirectory.path / "cache" / "mosaic";
  FileSystemNs::path outputDirectory = temporaryDirectory.path / "output";
  StepNs::DataStoreClass dataStore;
  StepsNs::ExportStepClass step;

  explicit ExportFixture(int imageType) {
    dataStore.replace("mosaic", makeMosaic(fusionDirectory, imageType));
    dataStore.replace("tiles", makeTiles());
    const std::ofstream marker(fusionDirectory / DataNs::MOSAIC_CACHE_MARKER,
                               std::ios::binary);
    configureOutputDirectory(step, outputDirectory);
    step.setDataStore(dataStore);
  }
};

void expectNearRgbFrom16Bit(const cv::Vec3b &bgrPixel, double baseValue16) {
  // Le TIFF est en RGB et IONs::readImage (OpenCV) décode le JPEG en BGR.
  EXPECT_NEAR(bgrPixel[0],
              static_cast<int>(
                  std::round((3 * baseValue16) / SIXTEEN_TO_EIGHT_BIT_DIVISOR)),
              PIXEL_TOLERANCE);
  EXPECT_NEAR(bgrPixel[1],
              static_cast<int>(
                  std::round((2 * baseValue16) / SIXTEEN_TO_EIGHT_BIT_DIVISOR)),
              PIXEL_TOLERANCE);
  EXPECT_NEAR(
      bgrPixel[2],
      static_cast<int>(std::round(baseValue16 / SIXTEEN_TO_EIGHT_BIT_DIVISOR)),
      PIXEL_TOLERANCE);
}

} // namespace

TEST(ExportStepTest, PublishesOnlyTheMosaicImage) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
  const StepsNs::ExportOutput &output = fixture.step.getOutput();
  EXPECT_EQ(output.imagePath, fixture.outputDirectory / "mosaic.tif");
  EXPECT_EQ(output.canvasSize, testCanvasSize());
  EXPECT_FALSE(output.isBigTiff);

  cv::Mat published;
  std::string errorMessage;
  ASSERT_TRUE(IONs::PyramidalTiffReaderClass(output.imagePath)
                  .readRegion(0, cv::Rect({0, 0}, testCanvasSize()), published,
                              errorMessage))
      << errorMessage;
  EXPECT_EQ(
      cv::norm(published, makeReferenceImage(PIXEL_TYPE_16UC3), cv::NORM_INF),
      0.0);
  EXPECT_EQ(fileNames(fixture.outputDirectory),
            std::vector<std::string>{"mosaic.tif"});
  // La sortie de l'assemblage reste en place : l'export peut être refait sans
  // refaire l'assemblage.
  EXPECT_TRUE(FileSystemNs::exists(
      fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath));
}

TEST(ExportStepTest, WritesAnUncompressedRgb16PsdWhenRequested) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  configureFormat(fixture.step, fixture.outputDirectory, "psd");

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
  const FileSystemNs::path psdPath = fixture.outputDirectory / "mosaic.psd";
  EXPECT_EQ(fixture.step.getOutput().imagePath, psdPath);
  EXPECT_FALSE(fixture.step.getOutput().isBigTiff);
  EXPECT_EQ(fixture.step.getResult().at("image").at("format"), "psd");

  std::ifstream input(psdPath, std::ios::binary);
  ASSERT_TRUE(input);
  const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)),
                                        std::istreambuf_iterator<char>());
  expectLayeredPhotoshop(bytes, 1);
}

TEST(ExportStepTest, WritesAnUncompressedRgb16PsbWhenRequested) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  configureFormat(fixture.step, fixture.outputDirectory, "psb");

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
  const FileSystemNs::path psbPath = fixture.outputDirectory / "mosaic.psb";
  EXPECT_EQ(fixture.step.getOutput().imagePath, psbPath);
  EXPECT_FALSE(fixture.step.getOutput().isBigTiff);
  EXPECT_EQ(fixture.step.getResult().at("image").at("format"), "psb");

  std::ifstream input(psbPath, std::ios::binary);
  ASSERT_TRUE(input);
  const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)),
                                        std::istreambuf_iterator<char>());
  expectLayeredPhotoshop(bytes, 2);
}

TEST(ExportStepTest, WritesAFlattenedRgb16PsdWhenLayerSplittingIsDisabled) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  configureFormat(fixture.step, fixture.outputDirectory, "psd", false);

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
  std::ifstream input(fixture.outputDirectory / "mosaic.psd", std::ios::binary);
  ASSERT_TRUE(input);
  const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)),
                                        std::istreambuf_iterator<char>());
  expectFlattenedPhotoshop(bytes, 1);
}

TEST(ExportStepTest, WritesAFlattenedRgb16PsbWhenLayerSplittingIsDisabled) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  configureFormat(fixture.step, fixture.outputDirectory, "psb", false);

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
  std::ifstream input(fixture.outputDirectory / "mosaic.psb", std::ios::binary);
  ASSERT_TRUE(input);
  const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)),
                                        std::istreambuf_iterator<char>());
  expectFlattenedPhotoshop(bytes, 2);
}

TEST(ExportStepTest, RejectsAnUnknownOutputFormat) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  configureFormat(fixture.step, fixture.outputDirectory, "gif");

  EXPECT_FALSE(fixture.step.execute());
  EXPECT_EQ(fixture.step.getResult().value("error", ""),
            "unsupported export format 'gif'");
  EXPECT_FALSE(FileSystemNs::exists(fixture.outputDirectory));
}

TEST(ExportStepTest, IncrementsFilenameWhenFileAlreadyExists) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  FileSystemNs::create_directories(fixture.outputDirectory);
  std::ofstream(fixture.outputDirectory / "mosaic.tif") << "old_output";

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
  const StepsNs::ExportOutput &output = fixture.step.getOutput();
  EXPECT_EQ(output.imagePath, fixture.outputDirectory / "mosaic (1).tif");
  EXPECT_EQ(output.canvasSize, testCanvasSize());

  // Vérifie que l'ancien fichier est conservé et n'a pas été écrasé
  std::string oldContent;
  std::ifstream(fixture.outputDirectory / "mosaic.tif") >> oldContent;
  EXPECT_EQ(oldContent, "old_output");

  std::vector<std::string> names = fileNames(fixture.outputDirectory);
  std::sort(names.begin(), names.end());
  const std::vector<std::string> expectedNames = {"mosaic (1).tif",
                                                  "mosaic.tif"};
  EXPECT_EQ(names, expectedNames);

  // Une exécution suivante incrémente vers (2)
  StepsNs::ExportStepClass secondStep;
  configureOutputDirectory(secondStep, fixture.outputDirectory);
  secondStep.setDataStore(fixture.dataStore);
  ASSERT_TRUE(secondStep.execute()) << secondStep.getResult().dump();
  EXPECT_EQ(secondStep.getOutput().imagePath,
            fixture.outputDirectory / "mosaic (2).tif");
}

// Un nouvel export suit le numéro le plus élevé présent, même si des copies
// intermédiaires ont été supprimées : le dernier export est toujours celui de
// rang maximal.
TEST(ExportStepTest, NewExportFollowsTheHighestExistingNumber) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  FileSystemNs::create_directories(fixture.outputDirectory);
  std::ofstream(fixture.outputDirectory / "mosaic.tif") << "old_output";
  std::ofstream(fixture.outputDirectory / "mosaic (3).tif") << "old_output";
  std::ofstream(fixture.outputDirectory / "mosaic (x).tif") << "not_a_copy";

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
  EXPECT_EQ(fixture.step.getOutput().imagePath,
            fixture.outputDirectory / "mosaic (4).tif");
}

// Reprise d'un run : un step neuf, avant execute(), retrouve le dernier export
// sur le disque. Son empreinte égale celle enregistrée à la sauvegarde du
// checkpoint, qui reste donc valable (pas de copie de plus) ; si le fichier
// exporté a disparu, elle change et l'export est refait.
TEST(ExportStepTest, ResumedStepKeepsItsCheckpointWhileTheExportIsUnchanged) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
  const Json savedFingerprint = fixture.step.externalInputsFingerprint();

  StepsNs::ExportStepClass resumedStep;
  configureOutputDirectory(resumedStep, fixture.outputDirectory);
  EXPECT_EQ(resumedStep.externalInputsFingerprint(), savedFingerprint);

  FileSystemNs::remove(fixture.step.getOutput().imagePath);
  EXPECT_NE(resumedStep.externalInputsFingerprint(), savedFingerprint);
}

TEST(ExportStepTest, SupportsCustomFilename) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  configureOutput(fixture.step, fixture.outputDirectory, "custom_artwork.tif");

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
  EXPECT_EQ(fixture.step.getOutput().imagePath,
            fixture.outputDirectory / "custom_artwork.tif");

  // En cas de ré-exécution avec le même nom personnalisé, il incrémente
  // proprement
  StepsNs::ExportStepClass secondStep;
  configureOutput(secondStep, fixture.outputDirectory, "custom_artwork.tif");
  secondStep.setDataStore(fixture.dataStore);
  ASSERT_TRUE(secondStep.execute()) << secondStep.getResult().dump();
  EXPECT_EQ(secondStep.getOutput().imagePath,
            fixture.outputDirectory / "custom_artwork (1).tif");
}

TEST(ExportStepTest, RejectsAnImageThatDoesNotMatchTheCanvasSize) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  DataNs::Mosaic mosaic = fixture.dataStore.get<DataNs::Mosaic>("mosaic");
  mosaic.canvasSize.width += 1;
  fixture.dataStore.replace("mosaic", mosaic);

  EXPECT_FALSE(fixture.step.execute());
  EXPECT_NE(fixture.step.getResult().value("error", "").find("canvas size"),
            std::string::npos);
  EXPECT_FALSE(FileSystemNs::exists(fixture.outputDirectory / "mosaic.tif"));
}

TEST(ExportStepTest, RejectsAnImageThatIsNotRgb16) {
  ExportFixture fixture(PIXEL_TYPE_16UC1);

  EXPECT_FALSE(fixture.step.execute());
  EXPECT_NE(fixture.step.getResult().value("error", "").find("16-bit RGB"),
            std::string::npos);
  EXPECT_FALSE(FileSystemNs::exists(fixture.outputDirectory / "mosaic.tif"));
}

TEST(ExportStepTest, ReportsAMissingMosaicImage) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  FileSystemNs::remove(
      fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath);

  EXPECT_FALSE(fixture.step.execute());
  EXPECT_NE(fixture.step.getResult()
                .value("error", "")
                .find("cannot open mosaic image"),
            std::string::npos);
}

TEST(ExportStepTest, ReportsAMissingMosaicInput) {
  StepsNs::ExportStepClass step;
  StepNs::DataStoreClass dataStore;
  step.setDataStore(dataStore);

  EXPECT_FALSE(step.execute());
  EXPECT_NE(step.getResult().value("error", "").find("mosaic"),
            std::string::npos);
}

// L'empreinte suit le fichier publié : le checkpoint de l'export se périme si
// ce fichier disparaît.
TEST(ExportStepTest, FingerprintFollowsThePublishedFile) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);

  EXPECT_TRUE(fixture.step.externalInputsFingerprint().is_null());

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

  const auto fingerprint = fixture.step.externalInputsFingerprint();
  ASSERT_TRUE(fingerprint.is_object());
  EXPECT_TRUE(fingerprint.at("exists").get<bool>());
}

TEST(ExportStepTest, PublishesBaselineJpegWhenFilenameIsJpg) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  configureOutput(fixture.step, fixture.outputDirectory, "mosaic.jpg");

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
  const StepsNs::ExportOutput &output = fixture.step.getOutput();
  EXPECT_EQ(output.imagePath, fixture.outputDirectory / "mosaic.jpg");
  EXPECT_EQ(output.canvasSize, testCanvasSize());
  EXPECT_FALSE(output.isBigTiff);

  const cv::Mat published = IONs::readImage(output.imagePath, cv::IMREAD_COLOR);
  ASSERT_FALSE(published.empty());
  EXPECT_EQ(published.type(), PIXEL_TYPE_8UC3);
  EXPECT_EQ(published.size(), testCanvasSize());

  expectNearRgbFrom16Bit(published.at<cv::Vec3b>(SAMPLE_OFFSET, SAMPLE_OFFSET),
                         LEFT_VALUE);
  expectNearRgbFrom16Bit(
      published.at<cv::Vec3b>(SAMPLE_OFFSET,
                              DataNs::BLOCK_SIZE + RIGHT_BLOCK_OFFSET),
      RIGHT_VALUE);
}

namespace {

void configureJpegCacheRemoval(StepsNs::ExportStepClass &step,
                               const FileSystemNs::path &directory,
                               const std::string &filename, bool remove) {
  const Json config = {
      {"name", "export"},
      {"parameters", Json::array({Json{{"valueType", "string"},
                                       {"name", "outputDirectory"},
                                       {"value", directory.u8string()}},
                                  Json{{"valueType", "string"},
                                       {"name", "filename"},
                                       {"value", filename}},
                                  Json{{"valueType", "bool"},
                                       {"name", "removeMosaicCache"},
                                       {"value", remove}}})}};
  step.importConfig(config);
}

std::vector<std::uint8_t> makeTestIccProfile() {
  return {ICC_TAG_BYTE_0, ICC_TAG_BYTE_1, ICC_TAG_BYTE_2, ICC_TAG_BYTE_3};
}

std::vector<std::uint8_t> readFileBytes(const FileSystemNs::path &path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input),
          std::istreambuf_iterator<char>()};
}

void writeWideSplitTiff(const FileSystemNs::path &path,
                        const cv::Size &canvasSize, int splitX) {
  IONs::TiledTiffWriterClass writer;
  std::string errorMessage;
  ASSERT_TRUE(writer.open(path, canvasSize, PIXEL_TYPE_16UC3, errorMessage))
      << errorMessage;
  const cv::Mat leftBlock(
      canvasSize.height, DataNs::BLOCK_SIZE, PIXEL_TYPE_16UC3,
      cv::Scalar(LEFT_VALUE, 2 * LEFT_VALUE, 3 * LEFT_VALUE));
  const cv::Mat rightBlock(
      canvasSize.height, DataNs::BLOCK_SIZE, PIXEL_TYPE_16UC3,
      cv::Scalar(RIGHT_VALUE, 2 * RIGHT_VALUE, 3 * RIGHT_VALUE));
  for (int blockX = 0; blockX < canvasSize.width;
       blockX += DataNs::BLOCK_SIZE) {
    const int width = std::min(DataNs::BLOCK_SIZE, canvasSize.width - blockX);
    const cv::Mat &source = blockX < splitX ? leftBlock : rightBlock;
    ASSERT_TRUE(
        writer.writeBlock({blockX, 0}, source.colRange(0, width), errorMessage))
        << errorMessage;
  }
  ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
}

} // namespace

TEST(ExportStepTest, ExportsCroppedRegionToBaselineJpeg) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  const FileSystemNs::path sourceTiff =
      fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;
  const FileSystemNs::path jpegPath =
      fixture.outputDirectory / "cropped_region.jpg";
  const cv::Rect cropRegion(CROP_X, CROP_Y, CROP_WIDTH, CROP_HEIGHT);
  std::string errorMessage;

  ASSERT_TRUE(StepsNs::exportTiffRegionToBaselineJpeg(sourceTiff, cropRegion,
                                                      jpegPath, errorMessage))
      << errorMessage;

  const cv::Mat published = IONs::readImage(jpegPath, cv::IMREAD_COLOR);
  ASSERT_FALSE(published.empty());
  EXPECT_EQ(published.type(), PIXEL_TYPE_8UC3);
  EXPECT_EQ(published.size(), cropRegion.size());

  const cv::Vec3b &leftCropPixel =
      published.at<cv::Vec3b>(SAMPLE_OFFSET, SAMPLE_OFFSET);
  EXPECT_NEAR(
      leftCropPixel[2],
      static_cast<int>(std::round(LEFT_VALUE / SIXTEEN_TO_EIGHT_BIT_DIVISOR)),
      PIXEL_TOLERANCE);

  const cv::Vec3b &rightCropPixel =
      published.at<cv::Vec3b>(SAMPLE_OFFSET, cropRegion.width - SAMPLE_OFFSET);
  EXPECT_NEAR(
      rightCropPixel[2],
      static_cast<int>(std::round(RIGHT_VALUE / SIXTEEN_TO_EIGHT_BIT_DIVISOR)),
      PIXEL_TOLERANCE);
}

TEST(ExportStepTest, KeepsTheMosaicCacheWhenExportingJpeg) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  configureJpegCacheRemoval(fixture.step, fixture.outputDirectory, "mosaic.jpg",
                            true);
  const FileSystemNs::path mosaicImage =
      fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

  EXPECT_FALSE(fixture.step.getResult().contains("removedMosaicCacheFiles"));
  EXPECT_TRUE(FileSystemNs::exists(mosaicImage));
  EXPECT_TRUE(FileSystemNs::exists(fixture.outputDirectory / "mosaic.jpg"));
}

TEST(ExportStepTest, PreservesIccProfileInBaselineJpeg) {
  TemporaryDirectoryClass temporaryDirectory;
  const FileSystemNs::path sourceTiff =
      temporaryDirectory.path / "with_icc.tif";
  const FileSystemNs::path jpegPath = temporaryDirectory.path / "with_icc.jpg";
  const std::vector<std::uint8_t> iccProfile = makeTestIccProfile();

  IONs::TiledTiffWriterClass writer;
  writer.setIccProfile(iccProfile);
  std::string errorMessage;
  ASSERT_TRUE(
      writer.open(sourceTiff, testCanvasSize(), PIXEL_TYPE_16UC3, errorMessage))
      << errorMessage;
  const cv::Mat reference = makeReferenceImage(PIXEL_TYPE_16UC3);
  for (int blockX = 0; blockX < CANVAS_WIDTH; blockX += DataNs::BLOCK_SIZE) {
    const cv::Rect rect(blockX, 0,
                        std::min(DataNs::BLOCK_SIZE, CANVAS_WIDTH - blockX),
                        CANVAS_HEIGHT);
    ASSERT_TRUE(writer.writeBlock(rect.tl(), reference(rect), errorMessage))
        << errorMessage;
  }
  ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
  ASSERT_TRUE(StepsNs::exportTiffRegionToBaselineJpeg(sourceTiff, {}, jpegPath,
                                                      errorMessage))
      << errorMessage;

  const std::vector<std::uint8_t> bytes = readFileBytes(jpegPath);
  const std::vector<std::uint8_t> expectedMarker = {
      'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0, 1, 1};
  ASSERT_EQ(expectedMarker.size(), static_cast<std::size_t>(ICC_HEADER_BYTES));
  const auto headerPos = std::search(
      bytes.begin(), bytes.end(), expectedMarker.begin(), expectedMarker.end());
  ASSERT_NE(headerPos, bytes.end());
  const auto payloadStart = headerPos + ICC_HEADER_BYTES;
  ASSERT_GE(std::distance(payloadStart, bytes.end()),
            static_cast<std::ptrdiff_t>(iccProfile.size()));
  EXPECT_TRUE(std::equal(iccProfile.begin(), iccProfile.end(), payloadStart));
}

TEST(ExportStepTest, DownscalesBaselineJpegAboveMaxSide) {
  TemporaryDirectoryClass temporaryDirectory;
  const FileSystemNs::path sourceTiff = temporaryDirectory.path / "wide.tif";
  const FileSystemNs::path jpegPath = temporaryDirectory.path / "wide.jpg";
  const int splitX = DataNs::BLOCK_SIZE * WIDE_SPLIT_BLOCK_INDEX;
  writeWideSplitTiff(sourceTiff, {WIDE_CANVAS_WIDTH, WIDE_CANVAS_HEIGHT},
                     splitX);

  std::string errorMessage;
  ASSERT_TRUE(StepsNs::exportTiffRegionToBaselineJpeg(sourceTiff, {}, jpegPath,
                                                      errorMessage))
      << errorMessage;

  const cv::Mat published = IONs::readImage(jpegPath, cv::IMREAD_COLOR);
  ASSERT_FALSE(published.empty());
  EXPECT_EQ(published.cols, JPEG_MAX_SIDE);
  EXPECT_EQ(published.rows, WIDE_CANVAS_HEIGHT);

  const int scaledSplitX = static_cast<int>(std::round(
      splitX * (static_cast<double>(JPEG_MAX_SIDE) / WIDE_CANVAS_WIDTH)));
  expectNearRgbFrom16Bit(published.at<cv::Vec3b>(SAMPLE_OFFSET, SAMPLE_OFFSET),
                         LEFT_VALUE);
  expectNearRgbFrom16Bit(
      published.at<cv::Vec3b>(SAMPLE_OFFSET,
                              scaledSplitX - WIDE_JUNCTION_MARGIN),
      LEFT_VALUE);
  expectNearRgbFrom16Bit(
      published.at<cv::Vec3b>(SAMPLE_OFFSET,
                              scaledSplitX + WIDE_JUNCTION_MARGIN),
      RIGHT_VALUE);
  expectNearRgbFrom16Bit(
      published.at<cv::Vec3b>(SAMPLE_OFFSET, JPEG_MAX_SIDE - SAMPLE_OFFSET),
      RIGHT_VALUE);
}

// Avec removeMosaicCache, le cache de la mosaïque part après la copie : l'image
// publiée en est une copie exacte, et `fusion` sait la refaire. Le dossier suit
// s'il ne reste rien dedans.
TEST(ExportStepTest, RemovesTheMosaicCacheWhenAsked) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  configureCacheRemoval(fixture.step, fixture.outputDirectory, true);
  const FileSystemNs::path mosaicImage =
      fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;
  ASSERT_TRUE(FileSystemNs::exists(mosaicImage));

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

  EXPECT_EQ(fixture.step.getResult().value("removedMosaicCacheFiles", -1), 3);
  EXPECT_FALSE(FileSystemNs::exists(mosaicImage));
  EXPECT_FALSE(FileSystemNs::exists(
      fixture.fusionDirectory)); // il ne restait que ce fichier
  // L'export, lui, est bien là : c'est tout l'intérêt.
  EXPECT_TRUE(FileSystemNs::exists(fixture.step.getOutput().imagePath));
  EXPECT_EQ(fileNames(fixture.outputDirectory),
            std::vector<std::string>{"mosaic.tif"});
}

namespace {
// Une mosaïque sans le marqueur de fusion (checkpoint d'une version où fusion
// écrivait dans un dossier choisi par l'utilisateur) n'est pas un cache : ce
// sont ses fichiers, et « libérer le cache » n'a pas à les effacer, ni à
// supprimer leur dossier — quel que soit le nom de ce dossier.
void expectMosaicKeptIn(const std::string &folderName) {
  TemporaryDirectoryClass temporaryDirectory;
  const FileSystemNs::path chosenByTheUser =
      temporaryDirectory.path / folderName;
  const FileSystemNs::path outputDirectory = temporaryDirectory.path / "output";
  StepNs::DataStoreClass dataStore;
  dataStore.replace("mosaic", makeMosaic(chosenByTheUser, PIXEL_TYPE_16UC3));
  StepsNs::ExportStepClass step;
  step.setDataStore(dataStore);
  configureCacheRemoval(step, outputDirectory, true);
  const FileSystemNs::path mosaicImage =
      dataStore.get<DataNs::Mosaic>("mosaic").imagePath;
  ASSERT_TRUE(FileSystemNs::exists(mosaicImage));

  ASSERT_TRUE(step.execute()) << step.getResult().dump();

  EXPECT_EQ(step.getResult().value("removedMosaicCacheFiles", -1), 0);
  EXPECT_TRUE(FileSystemNs::exists(mosaicImage));
  EXPECT_TRUE(FileSystemNs::exists(chosenByTheUser));
  EXPECT_TRUE(FileSystemNs::exists(
      step.getOutput().imagePath)); // l'export, lui, a bien eu lieu
}
} // namespace

TEST(ExportStepTest, DoesNotRemoveAMosaicThatLivesOutsideTheCache) {
  expectMosaicKeptIn("travail");
}

// Le nom du dossier ne suffit pas : un dossier de l'utilisateur nommé « mosaic
// » n'a pas le marqueur de fusion.
TEST(ExportStepTest, DoesNotRemoveAMosaicFromAFolderMerelyNamedMosaic) {
  expectMosaicKeptIn("mosaic");
}

// Par défaut, rien n'est supprimé et le résultat ne parle pas de suppression.
TEST(ExportStepTest, KeepsTheMosaicCacheByDefault) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  const FileSystemNs::path mosaicImage =
      fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

  EXPECT_TRUE(FileSystemNs::exists(mosaicImage));
  EXPECT_FALSE(fixture.step.getResult().contains("removedMosaicCacheFiles"));
}

// Le paramètre posé à faux explicitement se comporte comme le défaut.
TEST(ExportStepTest, KeepsTheMosaicCacheWhenTheParameterIsFalse) {
  ExportFixture fixture(PIXEL_TYPE_16UC3);
  configureCacheRemoval(fixture.step, fixture.outputDirectory, false);
  const FileSystemNs::path mosaicImage =
      fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;

  ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

  // Le résultat ne porte la clé que lorsqu'une suppression a été demandée.
  EXPECT_FALSE(fixture.step.getResult().contains("removedMosaicCacheFiles"));
  EXPECT_TRUE(FileSystemNs::exists(mosaicImage));
}
