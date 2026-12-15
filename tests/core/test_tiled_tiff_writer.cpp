// tests/core/test_tiled_tiff_writer.cpp
#include "core/io/tiled_tiff_writer.h"
#include "core/io/unicode_path.h"

#include "core/data/tile.h"
#include "core/io/pyramidal_tiff_reader.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <system_error>
#include <vector>

namespace FsNs = std::filesystem;

namespace {

    // 3 × 2 blocs, dont une colonne et une ligne de bord incomplètes.
    constexpr int CANVAS_WIDTH = 2 * DataNs::BLOCK_SIZE + 76;
    constexpr int CANVAS_HEIGHT = DataNs::BLOCK_SIZE + 188;
    // Au-delà de 4 Gio en 16 bits RGB : le writer doit passer en BigTIFF.
    constexpr int BIG_TIFF_CANVAS_SIDE = 40000;
    constexpr int PIXEL_VALUE_MODULO = 251;

    cv::Size testCanvasSize() { return {CANVAS_WIDTH, CANVAS_HEIGHT}; }

    class TemporaryDirectoryClass {
        public:
            TemporaryDirectoryClass() {
                const auto uniqueValue = std::chrono::steady_clock::now().time_since_epoch().count();
                path = FsNs::temp_directory_path() / ("kikirpa-tiled-writer-" + std::to_string(uniqueValue));
                FsNs::create_directories(path);
            }

            ~TemporaryDirectoryClass() {
                std::error_code errorCode;
                FsNs::remove_all(path, errorCode);
            }

            TemporaryDirectoryClass(const TemporaryDirectoryClass&) = delete;
            TemporaryDirectoryClass& operator=(const TemporaryDirectoryClass&) = delete;

            FsNs::path path;
    };

    // Image de référence : chaque pixel a une valeur différente de ses voisins, pour détecter un bloc mal placé.
    cv::Mat makeReferenceImage(cv::Size size, int type) {
        cv::Mat image(size, type);
        const int channelCount = image.channels();
        for (int row = 0; row < size.height; ++row)
            for (int column = 0; column < size.width; ++column)
                for (int channelIndex = 0; channelIndex < channelCount; ++channelIndex) {
                    const int value = (row * 7 + column * 3 + channelIndex * 11) % PIXEL_VALUE_MODULO;
                    if (image.depth() == CV_8U)
                        image.ptr<std::uint8_t>(row)[column * channelCount + channelIndex] = static_cast<std::uint8_t>(value);
                    else
                        image.ptr<std::uint16_t>(row)[column * channelCount + channelIndex] =
                            static_cast<std::uint16_t>(value * PIXEL_VALUE_MODULO);
                }
        return image;
    }

    std::vector<cv::Rect> blockRectangles(cv::Size canvasSize) {
        std::vector<cv::Rect> rectangles;
        for (int blockY = 0; blockY < canvasSize.height; blockY += DataNs::BLOCK_SIZE)
            for (int blockX = 0; blockX < canvasSize.width; blockX += DataNs::BLOCK_SIZE)
                rectangles.emplace_back(blockX, blockY, std::min(DataNs::BLOCK_SIZE, canvasSize.width - blockX),
                                        std::min(DataNs::BLOCK_SIZE, canvasSize.height - blockY));
        return rectangles;
    }

    bool writeBlocks(IONs::TiledTiffWriterClass& writer, const cv::Mat& image,
                     const std::vector<cv::Rect>& rectangles, std::string& errorMessage) {
        for (const cv::Rect& rectangle : rectangles)
            if (!writer.writeBlock(rectangle.tl(), image(rectangle), errorMessage)) return false;
        return true;
    }

    cv::Mat readWholeImage(const FsNs::path& path, cv::Size canvasSize) {
        cv::Mat image;
        std::string errorMessage;
        const IONs::PyramidalTiffReaderClass reader(path);
        EXPECT_TRUE(reader.readRegion(0, cv::Rect({0, 0}, canvasSize), image, errorMessage)) << errorMessage;
        return image;
    }

    std::vector<std::string> fileNames(const FsNs::path& directory) {
        std::vector<std::string> names;
        for (const FsNs::directory_entry& entry : FsNs::directory_iterator(directory))
            names.push_back(entry.path().filename().string());
        return names;
    }

    std::string readText(const FsNs::path& path) {
        std::ifstream input(path);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

    bool areEqual(const cv::Mat& first, const cv::Mat& second) {
        return first.size() == second.size() && first.type() == second.type() &&
               cv::norm(first, second, cv::NORM_INF) == 0.0;
    }

    constexpr int PYRAMID_TEST_WIDTH = 1200;
    constexpr int PYRAMID_TEST_HEIGHT = 1100;
    constexpr int CROP_ORIGIN_X = 137;
    constexpr int CROP_ORIGIN_Y = 59;
    constexpr int CROP_EXPORT_WIDTH = 1048;
    constexpr int CROP_EXPORT_HEIGHT = 900;
    constexpr int HALF_OPAQUE_SPLIT = 524;
    constexpr int OPAQUE_TEST_COL = 10;
    constexpr int TRANSPARENT_TEST_COL = 300;
    constexpr std::uint8_t MASK_OPAQUE_8U = 255U;
    constexpr std::uint16_t ALPHA_OPAQUE_16U = 65535U;
    constexpr std::uint16_t BITS_PER_SAMPLE_16 = 16U;
    constexpr std::uint16_t RGB_CHANNELS = 3U;
    constexpr std::uint16_t RGBA_CHANNELS = 4U;
    constexpr std::uint16_t EXPECTED_SUBIFD_COUNT = 1U;
    constexpr int BOX_AREA = 4;
    constexpr double MAX_PYRAMID_ROUNDING_ERROR = 2.0;

    struct SixteenBitTagExpectation {
        std::uint16_t channels = RGB_CHANNELS;
        std::uint16_t subIfdCount = EXPECTED_SUBIFD_COUNT;
    };

    void writeTiledMat(const FsNs::path& path, const cv::Mat& image) {
        IONs::TiledTiffWriterClass writer;
        std::string errorMessage;
        ASSERT_TRUE(writer.open(path, image.size(), image.type(), errorMessage)) << errorMessage;
        ASSERT_TRUE(writeBlocks(writer, image, blockRectangles(image.size()), errorMessage)) << errorMessage;
        ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    }

    cv::Mat makeHalfOpaqueMask(cv::Size size, int splitCol) {
        cv::Mat mask(size, CV_8UC1, cv::Scalar(0));
        mask(cv::Rect(0, 0, splitCol, size.height)).setTo(MASK_OPAQUE_8U);
        return mask;
    }

    cv::Vec3w boxAverageRgb16Pixel(const cv::Mat& source, cv::Point origin) {
        cv::Vec3w averaged;
        for (int ch = 0; ch < 3; ++ch) {
            const std::uint32_t sum =
                static_cast<std::uint32_t>(source.at<cv::Vec3w>(origin.y, origin.x)[ch]) +
                source.at<cv::Vec3w>(origin.y, origin.x + 1)[ch] +
                source.at<cv::Vec3w>(origin.y + 1, origin.x)[ch] +
                source.at<cv::Vec3w>(origin.y + 1, origin.x + 1)[ch];
            averaged[ch] = static_cast<std::uint16_t>((sum + 2U) / BOX_AREA);
        }
        return averaged;
    }

    cv::Mat expectedBoxDownsampledRgb16(const cv::Mat& source) {
        const cv::Size halfSize(source.cols / 2, source.rows / 2);
        cv::Mat reduced(halfSize, CV_16UC3);
        for (int r = 0; r < halfSize.height; ++r) {
            auto* dst = reduced.ptr<cv::Vec3w>(r);
            for (int c = 0; c < halfSize.width; ++c) {
                dst[c] = boxAverageRgb16Pixel(source, {c * 2, r * 2});
            }
        }
        return reduced;
    }

    cv::Mat readLevelImage(const FsNs::path& path, int level, cv::Size size) {
        cv::Mat image;
        std::string errorMessage;
        const IONs::PyramidalTiffReaderClass reader(path);
        EXPECT_TRUE(reader.readRegion(level, cv::Rect({0, 0}, size), image, errorMessage)) << errorMessage;
        return image;
    }

    void verifyBaseSixteenBitTags(const FsNs::path& path, const SixteenBitTagExpectation& expected) {
        TIFF* tiff = IONs::openTiff(path, "r");
        ASSERT_NE(tiff, nullptr);
        std::uint16_t bitsPerSample = 0;
        std::uint16_t samplesPerPixel = 0;
        std::uint16_t subIfdCount = 0;
        toff_t* subIfdOffsets = nullptr;
        EXPECT_TRUE(TIFFGetFieldDefaulted(tiff, TIFFTAG_BITSPERSAMPLE, &bitsPerSample));
        EXPECT_TRUE(TIFFGetFieldDefaulted(tiff, TIFFTAG_SAMPLESPERPIXEL, &samplesPerPixel));
        EXPECT_EQ(bitsPerSample, BITS_PER_SAMPLE_16);
        EXPECT_EQ(samplesPerPixel, expected.channels);
        EXPECT_TRUE(TIFFGetField(tiff, TIFFTAG_SUBIFD, &subIfdCount, &subIfdOffsets));
        EXPECT_EQ(subIfdCount, expected.subIfdCount);
        TIFFClose(tiff);
    }

    void verifyCroppedAlphaLevels(const FsNs::path& outputPath, const cv::Mat& reference,
                                  const cv::Rect& crop, cv::Size level1Size) {
        const cv::Mat level0 = readLevelImage(outputPath, 0, crop.size());
        std::vector<cv::Mat> ch0;
        cv::split(level0, ch0);
        EXPECT_EQ(cv::countNonZero(ch0[3].col(OPAQUE_TEST_COL) == ALPHA_OPAQUE_16U), crop.height);
        EXPECT_EQ(cv::countNonZero(ch0[3].col(CROP_EXPORT_WIDTH - OPAQUE_TEST_COL) == 0), crop.height);
        cv::Mat rgb0;
        cv::merge(std::vector<cv::Mat>{ch0[0], ch0[1], ch0[2]}, rgb0);
        EXPECT_TRUE(areEqual(rgb0, reference(crop)));

        const cv::Mat level1 = readLevelImage(outputPath, 1, level1Size);
        std::vector<cv::Mat> ch1;
        cv::split(level1, ch1);
        EXPECT_EQ(ch1[3].at<std::uint16_t>(OPAQUE_TEST_COL, OPAQUE_TEST_COL), ALPHA_OPAQUE_16U);
        EXPECT_EQ(ch1[3].at<std::uint16_t>(OPAQUE_TEST_COL, TRANSPARENT_TEST_COL), 0U);
    }

    class TiledTiffWriterTypeTestClass : public testing::TestWithParam<int> {};

}

// Les blocs arrivent dans n'importe quel ordre ; ceux du bord sont plus petits. Relu, le TIFF redonne l'image.
TEST_P(TiledTiffWriterTypeTestClass, WritesBlocksInAnyOrderAndReadsThemBack) {
    const TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path outputPath = temporaryDirectory.path / "image.tif";
    const cv::Mat reference = makeReferenceImage(testCanvasSize(), GetParam());
    std::vector<cv::Rect> rectangles = blockRectangles(testCanvasSize());
    std::reverse(rectangles.begin(), rectangles.end());
    std::swap(rectangles.front(), rectangles[2]);

    IONs::TiledTiffWriterClass writer;
    std::string errorMessage;
    ASSERT_TRUE(writer.open(outputPath, testCanvasSize(), GetParam(), errorMessage)) << errorMessage;
    ASSERT_TRUE(writeBlocks(writer, reference, rectangles, errorMessage)) << errorMessage;
    ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;

    EXPECT_FALSE(writer.isBigTiff());
    EXPECT_TRUE(areEqual(readWholeImage(outputPath, testCanvasSize()), reference));
    EXPECT_EQ(fileNames(temporaryDirectory.path), std::vector<std::string>{"image.tif"});
}

INSTANTIATE_TEST_SUITE_P(SupportedTypes, TiledTiffWriterTypeTestClass, testing::Values(CV_16UC3, CV_16UC1, CV_8UC1));

TEST(TiledTiffWriterTest, CloseFailsWhenABlockIsMissingAndLeavesNoFile) {
    const TemporaryDirectoryClass temporaryDirectory;
    const cv::Mat reference = makeReferenceImage(testCanvasSize(), CV_16UC3);
    std::vector<cv::Rect> rectangles = blockRectangles(testCanvasSize());
    rectangles.pop_back();

    IONs::TiledTiffWriterClass writer;
    std::string errorMessage;
    ASSERT_TRUE(writer.open(temporaryDirectory.path / "image.tif", testCanvasSize(), CV_16UC3, errorMessage));
    ASSERT_TRUE(writeBlocks(writer, reference, rectangles, errorMessage)) << errorMessage;

    EXPECT_FALSE(writer.close(errorMessage));
    EXPECT_NE(errorMessage.find("not written"), std::string::npos) << errorMessage;
    EXPECT_TRUE(fileNames(temporaryDirectory.path).empty());
}

// Sans close() (erreur en cours d'écriture), le destructeur supprime le temporaire et garde l'ancien fichier.
TEST(TiledTiffWriterTest, DestructionWithoutCloseKeepsThePreviousFile) {
    const TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path outputPath = temporaryDirectory.path / "image.tif";
    std::ofstream(outputPath) << "previous output";
    {
        IONs::TiledTiffWriterClass writer;
        std::string errorMessage;
        ASSERT_TRUE(writer.open(outputPath, testCanvasSize(), CV_8UC1, errorMessage)) << errorMessage;
        const cv::Mat reference = makeReferenceImage(testCanvasSize(), CV_8UC1);
        ASSERT_TRUE(writeBlocks(writer, reference, {cv::Rect(0, 0, DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE)},
                                errorMessage));
    }
    EXPECT_EQ(fileNames(temporaryDirectory.path), std::vector<std::string>{"image.tif"});
    EXPECT_EQ(readText(outputPath), "previous output");
}

TEST(TiledTiffWriterTest, KeepsDestinationCreatedDuringExportWhenReplacementIsDisabled) {
    const TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path outputPath = temporaryDirectory.path / "image.tif";
    IONs::TiledTiffOptions options;
    options.replaceExisting = false;
    IONs::TiledTiffWriterClass writer;
    writer.setOptions(options);

    std::string errorMessage;
    const cv::Mat block(1, 1, CV_8UC1, cv::Scalar(0));
    ASSERT_TRUE(writer.open(outputPath, block.size(), block.type(), errorMessage)) << errorMessage;
    ASSERT_TRUE(writer.writeBlock({0, 0}, block, errorMessage)) << errorMessage;
    std::ofstream(outputPath) << "concurrent output";

    EXPECT_FALSE(writer.close(errorMessage));
    EXPECT_EQ(readText(outputPath), "concurrent output");
    EXPECT_EQ(fileNames(temporaryDirectory.path), std::vector<std::string>{"image.tif"});
}

TEST(TiledTiffWriterTest, RejectsMisalignedOrMissizedBlocks) {
    const TemporaryDirectoryClass temporaryDirectory;
    IONs::TiledTiffWriterClass writer;
    std::string errorMessage;
    ASSERT_TRUE(writer.open(temporaryDirectory.path / "image.tif", testCanvasSize(), CV_16UC1, errorMessage));
    const cv::Mat fullBlock(DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE, CV_16UC1, cv::Scalar(1));

    EXPECT_FALSE(writer.writeBlock({1, 0}, fullBlock, errorMessage));
    EXPECT_FALSE(writer.writeBlock({0, CANVAS_HEIGHT}, fullBlock, errorMessage));
    // Le dernier bloc de la ligne est un bloc de bord : un bloc complet n'y a pas la bonne taille.
    EXPECT_FALSE(writer.writeBlock({2 * DataNs::BLOCK_SIZE, 0}, fullBlock, errorMessage));
    EXPECT_FALSE(writer.writeBlock({0, 0}, cv::Mat(fullBlock.size(), CV_8UC1, cv::Scalar(1)), errorMessage));
}

TEST(TiledTiffWriterTest, RejectsABlockWrittenTwice) {
    const TemporaryDirectoryClass temporaryDirectory;
    IONs::TiledTiffWriterClass writer;
    std::string errorMessage;
    ASSERT_TRUE(writer.open(temporaryDirectory.path / "image.tif", testCanvasSize(), CV_16UC1, errorMessage));
    const cv::Mat fullBlock(DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE, CV_16UC1, cv::Scalar(1));

    ASSERT_TRUE(writer.writeBlock({0, 0}, fullBlock, errorMessage)) << errorMessage;
    EXPECT_FALSE(writer.writeBlock({0, 0}, fullBlock, errorMessage));
    EXPECT_NE(errorMessage.find("already written"), std::string::npos) << errorMessage;
}

TEST(TiledTiffWriterTest, RejectsUnsupportedTypesAndEmptyImages) {
    const TemporaryDirectoryClass temporaryDirectory;
    IONs::TiledTiffWriterClass writer;
    std::string errorMessage;

    EXPECT_FALSE(writer.open(temporaryDirectory.path / "image.tif", testCanvasSize(), CV_32FC1, errorMessage));
    EXPECT_FALSE(writer.open(temporaryDirectory.path / "image.tif", testCanvasSize(), CV_16UC2, errorMessage));
    EXPECT_FALSE(writer.open(temporaryDirectory.path / "image.tif", {0, 1}, CV_16UC3, errorMessage));
    EXPECT_TRUE(fileNames(temporaryDirectory.path).empty());
}

// Seuls l'en-tête et le choix du format sont vérifiés : écrire 9,6 Gio de pixels ne tient pas dans un test.
TEST(TiledTiffWriterTest, ChoosesBigTiffForLargeImages) {
    const TemporaryDirectoryClass temporaryDirectory;
    {
        IONs::TiledTiffWriterClass writer;
        std::string errorMessage;
        ASSERT_TRUE(writer.open(temporaryDirectory.path / "image.tif", cv::Size(BIG_TIFF_CANVAS_SIDE, BIG_TIFF_CANVAS_SIDE), CV_16UC3, errorMessage))
            << errorMessage;
        EXPECT_TRUE(writer.isBigTiff());
    }
    EXPECT_TRUE(fileNames(temporaryDirectory.path).empty());
}

TEST(TiledTiffWriterTest, EstimatesPaddedTilesAcrossEveryPyramidLevel) {
    const TemporaryDirectoryClass temporaryDirectory;
    std::string errorMessage;
    IONs::TiledTiffOptions options;
    options.compression = IONs::TiffCompression::None;

    IONs::TiledTiffWriterClass baseWriter;
    baseWriter.setOptions(options);
    ASSERT_TRUE(baseWriter.open(temporaryDirectory.path / "base.tif", {1, 700000}, CV_16UC4, errorMessage))
        << errorMessage;
    EXPECT_FALSE(baseWriter.isBigTiff());

    options.pyramidLevelCount = 2;
    IONs::TiledTiffWriterClass pyramidWriter;
    pyramidWriter.setOptions(options);
    ASSERT_TRUE(pyramidWriter.open(temporaryDirectory.path / "pyramid.tif", {1, 700000}, CV_16UC4, errorMessage))
        << errorMessage;
    EXPECT_TRUE(pyramidWriter.isBigTiff());
}

TEST(TiledTiffWriterTest, MarksSubIfdsAndScalesTheirPhysicalResolution) {
    const TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path outputPath = temporaryDirectory.path / u8"pyramid_\u4F5C\u54C1.tif";
    std::string errorMessage;
    IONs::TiledTiffOptions options;
    options.pyramidLevelCount = 2;
    constexpr double HORIZONTAL_DPI = 300.0;
    constexpr double VERTICAL_DPI = 200.0;
    options.resolution = {HORIZONTAL_DPI, VERTICAL_DPI, RESUNIT_INCH};
    IONs::TiledTiffWriterClass writer;
    writer.setOptions(options);
    ASSERT_TRUE(writer.open(outputPath, {16, 16}, CV_16UC3, errorMessage)) << errorMessage;
    ASSERT_TRUE(writer.writeBlock({0, 0}, cv::Mat(16, 16, CV_16UC3, cv::Scalar(1, 2, 3)), errorMessage))
        << errorMessage;
    ASSERT_TRUE(writer.nextDirectory({8, 8}, CV_16UC3, errorMessage)) << errorMessage;
    ASSERT_TRUE(writer.writeBlock({0, 0}, cv::Mat(8, 8, CV_16UC3, cv::Scalar(4, 5, 6)), errorMessage))
        << errorMessage;
    ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;

    TIFF* tiff = IONs::openTiff(outputPath, "r");
    ASSERT_NE(tiff, nullptr);
    std::uint32_t subfileType = std::numeric_limits<std::uint32_t>::max();
    ASSERT_TRUE(TIFFGetFieldDefaulted(tiff, TIFFTAG_SUBFILETYPE, &subfileType));
    EXPECT_EQ(subfileType, 0U);
    const auto expectResolution = [tiff](double horizontal, double vertical) {
        float xResolution = 0.0F, yResolution = 0.0F;
        std::uint16_t unit = RESUNIT_NONE;
        EXPECT_TRUE(TIFFGetField(tiff, TIFFTAG_XRESOLUTION, &xResolution));
        EXPECT_TRUE(TIFFGetField(tiff, TIFFTAG_YRESOLUTION, &yResolution));
        EXPECT_TRUE(TIFFGetField(tiff, TIFFTAG_RESOLUTIONUNIT, &unit));
        EXPECT_FLOAT_EQ(xResolution, static_cast<float>(horizontal));
        EXPECT_FLOAT_EQ(yResolution, static_cast<float>(vertical));
        EXPECT_EQ(unit, RESUNIT_INCH);
    };
    expectResolution(HORIZONTAL_DPI, VERTICAL_DPI);

    std::uint16_t subIfdCount = 0;
    toff_t* subIfdOffsets = nullptr;
    ASSERT_TRUE(TIFFGetField(tiff, TIFFTAG_SUBIFD, &subIfdCount, &subIfdOffsets));
    ASSERT_EQ(subIfdCount, 1);
    ASSERT_TRUE(TIFFSetSubDirectory(tiff, subIfdOffsets[0]));
    subfileType = 0;
    ASSERT_TRUE(TIFFGetFieldDefaulted(tiff, TIFFTAG_SUBFILETYPE, &subfileType));
    EXPECT_EQ(subfileType, FILETYPE_REDUCEDIMAGE);
    expectResolution(HORIZONTAL_DPI / 2, VERTICAL_DPI / 2);
    TIFFClose(tiff);
}

// Recopie d'une région, bloc par bloc (IONs::copyRegionToTiledTiff) : l'export recadré de l'interface passe par là.
// La région commence volontairement hors d'une frontière de bloc et ne mesure pas un multiple de BLOCK_SIZE : c'est
// le cas qui attrape une erreur d'un bloc dans le calcul des décalages.
TEST(CopyRegionToTiledTiffTest, CopiesAnUnalignedRegionAndKeepsItsPixels) {
    const TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path sourcePath = temporaryDirectory.path / "source.tif";
    const FsNs::path destinationPath = temporaryDirectory.path / "crop.tif";
    const cv::Mat reference = makeReferenceImage(testCanvasSize(), CV_16UC3);

    std::string errorMessage;
    {
        IONs::TiledTiffWriterClass writer;
        ASSERT_TRUE(writer.open(sourcePath, testCanvasSize(), CV_16UC3, errorMessage)) << errorMessage;
        ASSERT_TRUE(writeBlocks(writer, reference, blockRectangles(testCanvasSize()), errorMessage)) << errorMessage;
        ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    }

    const cv::Rect region(137, 59, 700, 400);   // 2 colonnes de blocs, 1 ligne, bords incomplets des deux côtés
    ASSERT_LE(region.br().x, testCanvasSize().width);
    ASSERT_LE(region.br().y, testCanvasSize().height);
    ASSERT_TRUE(IONs::copyRegionToTiledTiff(sourcePath, region, destinationPath, errorMessage)) << errorMessage;

    EXPECT_TRUE(areEqual(readWholeImage(destinationPath, region.size()), reference(region)));
}

// Une région vide ou qui dépasse l'image est refusée, et rien n'est laissé derrière : ni destination, ni temporaire.
TEST(CopyRegionToTiledTiffTest, RejectsAnEmptyOrOutsideRegionAndLeavesNoFile) {
    const TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path sourcePath = temporaryDirectory.path / "source.tif";
    const FsNs::path destinationPath = temporaryDirectory.path / "crop.tif";

    std::string errorMessage;
    {
        IONs::TiledTiffWriterClass writer;
        ASSERT_TRUE(writer.open(sourcePath, testCanvasSize(), CV_16UC3, errorMessage)) << errorMessage;
        ASSERT_TRUE(writeBlocks(writer, makeReferenceImage(testCanvasSize(), CV_16UC3),
                                blockRectangles(testCanvasSize()), errorMessage)) << errorMessage;
        ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    }

    EXPECT_FALSE(IONs::copyRegionToTiledTiff(sourcePath, cv::Rect(0, 0, 0, 10), destinationPath, errorMessage));
    EXPECT_FALSE(errorMessage.empty());
    EXPECT_FALSE(IONs::copyRegionToTiledTiff(sourcePath, cv::Rect(-1, 0, 10, 10), destinationPath, errorMessage));
    EXPECT_FALSE(errorMessage.empty());
    const cv::Rect beyond(testCanvasSize().width - 10, 0, 20, 20);
    EXPECT_FALSE(IONs::copyRegionToTiledTiff(sourcePath, beyond, destinationPath, errorMessage));
    EXPECT_FALSE(errorMessage.empty());

    EXPECT_EQ(fileNames(temporaryDirectory.path), std::vector<std::string>{"source.tif"});
}

TEST(PyramidalTiffExportTest, PreservesSixteenBitPixelsAndPyramidLevelsInRawCopyPath) {
    const TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path sourcePath = temporaryDirectory.path / "source.tif";
    const FsNs::path outputPath = temporaryDirectory.path / "pyramidal.tif";
    const cv::Size fullSize(PYRAMID_TEST_WIDTH, PYRAMID_TEST_HEIGHT);
    const cv::Mat reference = makeReferenceImage(fullSize, CV_16UC3);
    writeTiledMat(sourcePath, reference);

    std::string errorMessage;
    ASSERT_TRUE(IONs::createPyramidalTiledTiffFromTiff(
        sourcePath, {}, outputPath, false, true, {}, errorMessage)) << errorMessage;

    std::vector<cv::Size> dimensions;
    ASSERT_TRUE(IONs::PyramidalTiffReaderClass(outputPath).readPyramidDimensions(dimensions, errorMessage));
    ASSERT_EQ(dimensions, (std::vector<cv::Size>{fullSize, {fullSize.width / 2, fullSize.height / 2}}));
    verifyBaseSixteenBitTags(outputPath, {RGB_CHANNELS, EXPECTED_SUBIFD_COUNT});
    EXPECT_TRUE(areEqual(readLevelImage(outputPath, 0, fullSize), reference));
    const cv::Mat level1 = readLevelImage(outputPath, 1, dimensions[1]);
    EXPECT_LE(cv::norm(level1, expectedBoxDownsampledRgb16(reference), cv::NORM_INF), MAX_PYRAMID_ROUNDING_ERROR);
}

TEST(PyramidalTiffExportTest, PreservesSixteenBitCroppedAlphaAndPyramidLevels) {
    const TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path sourcePath = temporaryDirectory.path / "source.tif";
    const FsNs::path maskPath = temporaryDirectory.path / "mask.tif";
    const FsNs::path outputPath = temporaryDirectory.path / "cropped_alpha.tif";
    const cv::Size fullSize(PYRAMID_TEST_WIDTH, PYRAMID_TEST_HEIGHT);
    const cv::Mat reference = makeReferenceImage(fullSize, CV_16UC3);
    writeTiledMat(sourcePath, reference);
    const cv::Rect crop(CROP_ORIGIN_X, CROP_ORIGIN_Y, CROP_EXPORT_WIDTH, CROP_EXPORT_HEIGHT);
    writeTiledMat(maskPath, makeHalfOpaqueMask(fullSize, CROP_ORIGIN_X + HALF_OPAQUE_SPLIT));

    std::string errorMessage;
    ASSERT_TRUE(IONs::createPyramidalTiledTiffFromTiff(
        sourcePath, maskPath, outputPath, true, true, {}, errorMessage, crop)) << errorMessage;

    std::vector<cv::Size> dimensions;
    ASSERT_TRUE(IONs::PyramidalTiffReaderClass(outputPath).readPyramidDimensions(dimensions, errorMessage));
    ASSERT_EQ(dimensions, (std::vector<cv::Size>{crop.size(), {crop.width / 2, crop.height / 2}}));
    verifyBaseSixteenBitTags(outputPath, {RGBA_CHANNELS, EXPECTED_SUBIFD_COUNT});
    verifyCroppedAlphaLevels(outputPath, reference, crop, dimensions[1]);
}
