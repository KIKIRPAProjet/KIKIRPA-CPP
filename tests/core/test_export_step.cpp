// tests/core/test_export_step.cpp
#include "steps/export_step.h"

#include "core/data/algorithm_types.h"
#include "core/data/exported_image.h"
#include "core/data/tile.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tiled_tiff_writer.h"
#include "core/io/unicode_path.h"
#include "core/step/data_store.h"
#include "photoshop_test_reader.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>
#include <tiff.h>
#include <tiffio.h>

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

namespace FsNs = std::filesystem;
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
    constexpr int MASK_VALID_VALUE = 255;
    constexpr std::uint16_t RGBA_TEST_RED = 40000;
    constexpr std::uint16_t RGBA_TEST_GREEN = 20000;
    constexpr std::uint16_t RGBA_TEST_BLUE = 10000;
    constexpr int INVALID_MASK_X = 10;
    constexpr int INVALID_MASK_Y = 10;
    constexpr int INVALID_MASK_WIDTH = 20;
    constexpr int INVALID_MASK_HEIGHT = 20;
    using Rgba16 = cv::Vec<std::uint16_t, 4>;

    cv::Size testCanvasSize() { return {CANVAS_WIDTH, CANVAS_HEIGHT}; }

    class TemporaryDirectoryClass {
        public:
            TemporaryDirectoryClass() {
                const auto uniqueValue = std::chrono::steady_clock::now().time_since_epoch().count();
                path = FsNs::temp_directory_path() / ("kikirpa-export-" + std::to_string(uniqueValue));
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

    // Image de référence : le premier bloc d'une couleur, le bloc de bord d'une autre.
    cv::Mat makeReferenceImage(int type, cv::Size size = testCanvasSize()) {
        // Canaux différents : une inversion RGB / BGR se verrait.
        cv::Mat image(size, type, cv::Scalar(LEFT_VALUE, 2 * LEFT_VALUE, 3 * LEFT_VALUE));
        image(cv::Rect(DataNs::BLOCK_SIZE, 0, size.width - DataNs::BLOCK_SIZE, size.height))
            .setTo(cv::Scalar(RIGHT_VALUE, 2 * RIGHT_VALUE, 3 * RIGHT_VALUE));
        return image;
    }

    // Écrit l'image comme le ferait l'assemblage : bloc par bloc, avec le writer partagé.
    void writeTiledImage(const FsNs::path& path, const cv::Mat& image,
                         const std::vector<std::uint8_t>& iccProfile = {}) {
        IONs::TiledTiffWriterClass writer;
        writer.setIccProfile(iccProfile);
        std::string errorMessage;
        ASSERT_TRUE(writer.open(path, image.size(), image.type(), errorMessage)) << errorMessage;
    << errorMessage;
        for (int blockX = 0; blockX < image.cols; blockX += DataNs::BLOCK_SIZE) {
            const cv::Rect blockRect(blockX, 0, std::min(DataNs::BLOCK_SIZE, image.cols - blockX), image.rows);
            ASSERT_TRUE(writer.writeBlock(blockRect.tl(), image(blockRect), errorMessage)) << errorMessage;
        }
        ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    }

    DataNs::Mosaic makeMosaic(const FsNs::path& directory, int imageType, cv::Size canvasSize = testCanvasSize()) {
        DataNs::Mosaic mosaic;
        mosaic.imagePath = directory / "mosaic_image.tif";
        mosaic.maskPath = directory / "mosaic_mask.tif";
        mosaic.canvasSize = canvasSize;
        writeTiledImage(mosaic.imagePath, makeReferenceImage(imageType, canvasSize));
        return mosaic;
    }

    void configureOutputDirectory(StepsNs::ExportStepClass& step, const FsNs::path& directory) {
        const Json config = {{"name", "export"},
                             {"parameters", Json::array({Json{{"valueType", "string"},
                                                               {"name", "outputDirectory"},
                                                               {"value", IONs::pathToUtf8(directory)}}})}};
        step.importConfig(config);
    }

    void configureOutput(StepsNs::ExportStepClass& step, const FsNs::path& directory, const std::string& filename) {
        Json parameters = Json::array({Json{{"valueType", "string"},
                                            {"name", "outputDirectory"},
                                            {"value", IONs::pathToUtf8(directory)}}});
        if (!filename.empty()) {
            parameters.push_back(Json{{"valueType", "string"},
                                      {"name", "filename"},
                                      {"value", filename}});
        }
        const Json config = {{"name", "export"}, {"parameters", parameters}};
        step.importConfig(config);
    }

    std::vector<std::string> fileNames(const FsNs::path& directory) {
        std::vector<std::string> names;
        for (const FsNs::directory_entry& entry : FsNs::directory_iterator(directory))
            names.push_back(entry.path().filename().string());
        return names;
    }

    void configureCacheRemoval(StepsNs::ExportStepClass& step, const FsNs::path& directory, bool remove) {
        const Json config = {{"name", "export"},
                             {"parameters", Json::array({Json{{"valueType", "string"},
                                                               {"name", "outputDirectory"},
                                                               {"value", IONs::pathToUtf8(directory)}},
                                                          Json{{"valueType", "bool"},
                                                               {"name", "removeMosaicCache"},
                                                               {"value", remove}}})}};
        step.importConfig(config);
    }

    void configurePyramidalAlphaPreview(StepsNs::ExportStepClass& step, const FsNs::path& directory,  // NOLINT(readability-function-size)
                                         bool pyramid, bool alpha, bool preview,
                                         const std::string& compression) {
        const Json config = {{"name", "export"},
                             {"parameters", Json::array({Json{{"valueType", "string"}, {"name", "outputDirectory"},
                                                               {"value", IONs::pathToUtf8(directory)}},
                                                          Json{{"valueType", "bool"}, {"name", "pyramid"},
                                                               {"value", pyramid}},
                                                          Json{{"valueType", "bool"}, {"name", "alpha"},
                                                               {"value", alpha}},
                                                          Json{{"valueType", "bool"}, {"name", "preview"},
                                                               {"value", preview}},
                                                          Json{{"valueType", "string"}, {"name", "compression"},
                                                               {"value", compression}}})}};
        step.importConfig(config);
    }

    void writeValidityMask(const FsNs::path& path, const cv::Size& size, const cv::Rect& invalid) {
        IONs::TiledTiffWriterClass writer;
        std::string errorMessage;
        ASSERT_TRUE(writer.open(path, size, CV_8UC1, errorMessage)) << errorMessage;
        for (int top = 0; top < size.height; top += DataNs::BLOCK_SIZE) {
            for (int left = 0; left < size.width; left += DataNs::BLOCK_SIZE) {
                const cv::Rect blockRect(left, top, std::min(DataNs::BLOCK_SIZE, size.width - left),
                                         std::min(DataNs::BLOCK_SIZE, size.height - top));
                cv::Mat block(blockRect.size(), CV_8UC1, cv::Scalar(MASK_VALID_VALUE));
                const cv::Rect clipped = (invalid - blockRect.tl()) & cv::Rect(0, 0, block.cols, block.rows);
                if (!clipped.empty()) block(clipped).setTo(0);
                ASSERT_TRUE(writer.writeBlock(blockRect.tl(), block, errorMessage)) << errorMessage;
            }
        }
        ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    }

    void writeSparseValidityMask(const cv::Size& size, const FsNs::path& path, cv::Point validPixel) {
        IONs::TiledTiffWriterClass writer;
        std::string errorMessage;
        ASSERT_TRUE(writer.open(path, size, CV_8UC1, errorMessage)) << errorMessage;
        for (int top = 0; top < size.height; top += DataNs::BLOCK_SIZE) {
            for (int left = 0; left < size.width; left += DataNs::BLOCK_SIZE) {
                const cv::Rect blockRect(left, top, std::min(DataNs::BLOCK_SIZE, size.width - left),
                                         std::min(DataNs::BLOCK_SIZE, size.height - top));
                cv::Mat block(blockRect.size(), CV_8UC1, cv::Scalar(0));
                if (blockRect.contains(validPixel))
                    block.at<std::uint8_t>(validPixel.y - top, validPixel.x - left) = MASK_VALID_VALUE;
                ASSERT_TRUE(writer.writeBlock(blockRect.tl(), block, errorMessage)) << errorMessage;
            }
        }
        ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    }

    struct ExportFixture {
        TemporaryDirectoryClass temporaryDirectory;
        // `fusion` écrit dans <cacheDirectory>/mosaic et y dépose DataNs::MOSAIC_CACHE_MARKER, et removeMosaicCache
        // ne reconnaît un cache qu’à ce marqueur : la fixture doit donc le reproduire, sinon elle testerait autre
        // chose.
        FsNs::path fusionDirectory = temporaryDirectory.path / "cache" / "mosaic";
        FsNs::path outputDirectory = temporaryDirectory.path / "output";
        StepNs::DataStoreClass dataStore;
        StepsNs::ExportStepClass step;

        explicit ExportFixture(int imageType, cv::Size canvasSize = testCanvasSize()) {
            dataStore.replace("mosaic", makeMosaic(fusionDirectory, imageType, canvasSize));
            const std::ofstream marker(fusionDirectory / DataNs::MOSAIC_CACHE_MARKER, std::ios::binary);
            configureOutputDirectory(step, outputDirectory);
            step.setDataStore(dataStore);
        }
    };

    void expectNearRgbFrom16Bit(const cv::Vec3b& bgrPixel, double baseValue16) {
        // Le TIFF est en RGB et IONs::readImage (OpenCV) décode le JPEG en BGR.
        EXPECT_NEAR(bgrPixel[0], static_cast<int>(std::round((3 * baseValue16) / SIXTEEN_TO_EIGHT_BIT_DIVISOR)),
                    PIXEL_TOLERANCE);
        EXPECT_NEAR(bgrPixel[1], static_cast<int>(std::round((2 * baseValue16) / SIXTEEN_TO_EIGHT_BIT_DIVISOR)),
                    PIXEL_TOLERANCE);
        EXPECT_NEAR(bgrPixel[2], static_cast<int>(std::round(baseValue16 / SIXTEEN_TO_EIGHT_BIT_DIVISOR)),
                    PIXEL_TOLERANCE);
    }

}

TEST(ExportStepTest, PublishesMosaicAndPreview) {
    ExportFixture fixture(CV_16UC3);

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    const StepsNs::ExportOutput& output = fixture.step.getOutput();
    EXPECT_EQ(output.imagePath, fixture.outputDirectory / "mosaic.tif");
    EXPECT_EQ(output.canvasSize, testCanvasSize());
    EXPECT_FALSE(output.isBigTiff);

    cv::Mat published;
    std::string errorMessage;
    ASSERT_TRUE(IONs::PyramidalTiffReaderClass(output.imagePath)
                    .readRegion(0, cv::Rect({0, 0}, testCanvasSize()), published, errorMessage)) << errorMessage;
    EXPECT_EQ(cv::norm(published, makeReferenceImage(CV_16UC3), cv::NORM_INF), 0.0);
    std::vector<std::string> names = fileNames(fixture.outputDirectory);
    std::sort(names.begin(), names.end());
    EXPECT_EQ(names, (std::vector<std::string>{"mosaic.tif", "mosaic_preview.jpg"}));
    // La sortie de l'assemblage reste en place : l'export peut être refait sans refaire l'assemblage.
    EXPECT_TRUE(FsNs::exists(fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath));
}

TEST(ExportStepTest, WritesPyramidAlphaAndBoundedJpegPreview) {
    const cv::Size pyramidCanvasSize(4096, CANVAS_HEIGHT);
    ExportFixture fixture(CV_16UC3, pyramidCanvasSize);
    const DataNs::Mosaic mosaic = fixture.dataStore.get<DataNs::Mosaic>("mosaic");
    writeValidityMask(mosaic.maskPath, mosaic.canvasSize,
                      cv::Rect(INVALID_MASK_X, INVALID_MASK_Y, INVALID_MASK_WIDTH, INVALID_MASK_HEIGHT));
    configurePyramidalAlphaPreview(fixture.step, fixture.outputDirectory, true, true, true, "lzw");

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    const IONs::PyramidalTiffReaderClass reader(fixture.step.getOutput().imagePath);
    std::vector<cv::Size> dimensions;
    std::string errorMessage;
    ASSERT_TRUE(reader.readPyramidDimensions(dimensions, errorMessage)) << errorMessage;
    ASSERT_EQ(dimensions.size(), 3U);
    EXPECT_LT(dimensions[1].width, dimensions[0].width);
    EXPECT_LT(dimensions[2].width, dimensions[1].width);

    cv::Mat pixels;
    ASSERT_TRUE(reader.readRegion(0, cv::Rect(0, 0, mosaic.canvasSize.width, mosaic.canvasSize.height),
                                  pixels, errorMessage)) << errorMessage;
    ASSERT_EQ(pixels.type(), CV_16UC4);
    EXPECT_EQ((pixels.at<Rgba16>(15, 15)[3]), 0);
    EXPECT_EQ((pixels.at<Rgba16>(50, 50)[3]), 65535);

    const cv::Mat preview = IONs::readImage(fixture.outputDirectory / "mosaic_preview.jpg", cv::IMREAD_COLOR);
    ASSERT_FALSE(preview.empty());
    EXPECT_EQ(preview.cols, 4000);
    EXPECT_LT(preview.rows, mosaic.canvasSize.height);
    EXPECT_LE(preview.rows, 4000);
}

TEST(ExportStepTest, ExistingPreviewForcesANewTiffNameAndIsPreserved) {
    ExportFixture fixture(CV_16UC3);
    FsNs::create_directories(fixture.outputDirectory);
    const FsNs::path existingPreview = fixture.outputDirectory / "mosaic_preview.jpg";
    std::ofstream(existingPreview, std::ios::binary) << "keep this preview";
    EXPECT_TRUE(StepsNs::isExportPathOccupied(fixture.outputDirectory / "mosaic.tif", true));
    EXPECT_FALSE(StepsNs::isExportPathOccupied(fixture.outputDirectory / "mosaic.tif", false));

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    EXPECT_EQ(fixture.step.getOutput().imagePath, fixture.outputDirectory / "mosaic (1).tif");
    EXPECT_TRUE(FsNs::exists(fixture.outputDirectory / "mosaic (1)_preview.jpg"));
    std::ifstream input(existingPreview, std::ios::binary);
    const std::string existingContents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    EXPECT_EQ(existingContents, "keep this preview");
}

TEST(ExportStepTest, PremultipliesRgbaBeforeFilteringPyramidOverviews) {
    const cv::Size canvasSize(1025, 16);
    ExportFixture fixture(CV_16UC3, canvasSize);
    const DataNs::Mosaic mosaic = fixture.dataStore.get<DataNs::Mosaic>("mosaic");
    cv::Mat source(canvasSize, CV_16UC3, cv::Scalar(0, 0, 0));
    source.at<cv::Vec<std::uint16_t, 3>>(0, 0) = {RGBA_TEST_RED, RGBA_TEST_GREEN, RGBA_TEST_BLUE};
    writeTiledImage(mosaic.imagePath, source);
    writeSparseValidityMask(canvasSize, mosaic.maskPath, {0, 0});
    configurePyramidalAlphaPreview(fixture.step, fixture.outputDirectory, true, true, false, "none");

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    cv::Mat overviewPixel;
    std::string errorMessage;
    ASSERT_TRUE(IONs::PyramidalTiffReaderClass(fixture.step.getOutput().imagePath)
                    .readRegion(1, cv::Rect(0, 0, 1, 1), overviewPixel, errorMessage)) << errorMessage;
    ASSERT_EQ(overviewPixel.type(), CV_16UC4);
    const Rgba16 pixel = overviewPixel.at<Rgba16>(0, 0);
    EXPECT_NEAR(pixel[0], RGBA_TEST_RED, 1);
    EXPECT_NEAR(pixel[1], RGBA_TEST_GREEN, 1);
    EXPECT_NEAR(pixel[2], RGBA_TEST_BLUE, 1);
    EXPECT_NEAR(pixel[3], 16384, 1);
}

TEST(ExportStepTest, SingleLevelAlphaExportHasNoOverview) {
    ExportFixture fixture(CV_16UC3);
    const DataNs::Mosaic mosaic = fixture.dataStore.get<DataNs::Mosaic>("mosaic");
    writeValidityMask(mosaic.maskPath, mosaic.canvasSize,
                      cv::Rect(0, 0, mosaic.canvasSize.width, mosaic.canvasSize.height));
    configurePyramidalAlphaPreview(fixture.step, fixture.outputDirectory, false, true, false, "none");

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    std::vector<cv::Size> dimensions;
    std::string errorMessage;
    ASSERT_TRUE(IONs::PyramidalTiffReaderClass(fixture.step.getOutput().imagePath)
                    .readPyramidDimensions(dimensions, errorMessage)) << errorMessage;
    EXPECT_EQ(dimensions.size(), 1U);
    cv::Mat pixels;
    ASSERT_TRUE(IONs::PyramidalTiffReaderClass(fixture.step.getOutput().imagePath)
                    .readRegion(0, cv::Rect(0, 0, 1, 1), pixels, errorMessage)) << errorMessage;
    ASSERT_EQ(pixels.type(), CV_16UC4);
    EXPECT_EQ(pixels.at<Rgba16>(0, 0)[3], 0);
    EXPECT_EQ(fileNames(fixture.outputDirectory), std::vector<std::string>{"mosaic.tif"});
}

TEST(ExportStepTest, InheritsTiffDefaultResolutionUnitWhenSourceOmitsTag) {
    TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path sourcePath = temporaryDirectory.path / u8"source_\u4F5C\u54C1.tif";
    const FsNs::path outputPath = temporaryDirectory.path / "export.tif";
    TIFF* source = IONs::openTiff(sourcePath, "w");
    ASSERT_NE(source, nullptr);
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_IMAGEWIDTH, DataNs::BLOCK_SIZE));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_IMAGELENGTH, DataNs::BLOCK_SIZE));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_SAMPLESPERPIXEL, 3));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_BITSPERSAMPLE, 16));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_COMPRESSION, COMPRESSION_NONE));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_TILEWIDTH, DataNs::BLOCK_SIZE));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_TILELENGTH, DataNs::BLOCK_SIZE));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_XRESOLUTION, 300.0F));
    ASSERT_TRUE(TIFFSetField(source, TIFFTAG_YRESOLUTION, 300.0F));
    cv::Mat tile(DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE, CV_16UC3, cv::Scalar(1, 2, 3));
    const tmsize_t tileBytes = static_cast<tmsize_t>(tile.total() * tile.elemSize());
    ASSERT_NE(TIFFWriteEncodedTile(source, TIFFComputeTile(source, 0, 0, 0, 0), tile.data, tileBytes), -1);
    TIFFClose(source);

    std::string errorMessage;
    ASSERT_TRUE(IONs::createPyramidalTiledTiffFromTiff(
        sourcePath, {}, outputPath, false, false, {}, errorMessage))
        << errorMessage;
    TIFF* output = IONs::openTiff(outputPath, "r");
    ASSERT_NE(output, nullptr);
    std::uint16_t resolutionUnit = RESUNIT_NONE;
    ASSERT_TRUE(TIFFGetField(output, TIFFTAG_RESOLUTIONUNIT, &resolutionUnit));
    EXPECT_EQ(resolutionUnit, RESUNIT_INCH);
    TIFFClose(output);
}

TEST(ExportStepTest, ReportsIntermediateProgressAndPyramidPhase) {
    constexpr int SOURCE_WIDTH = 4096;
    constexpr int CROP_WIDTH = 3072;
    constexpr int CROP_OFFSET = 128;
    constexpr int LAST_BLOCK_PERCENTAGE = 99;

    ExportFixture fixture(
        CV_16UC3, cv::Size(SOURCE_WIDTH, CANVAS_HEIGHT));

    const auto& mosaic =
        fixture.dataStore.get<DataNs::Mosaic>("mosaic");

    const FsNs::path outputPath =
        fixture.temporaryDirectory.path / "progress.tif";

    std::vector<int> percentages;
    std::vector<IONs::TiffExportPhase> phases;
    IONs::TiledTiffOptions options;

    options.progress = [&](int percentage, IONs::TiffExportPhase phase) {
        percentages.push_back(percentage);
        phases.push_back(phase);
        };

    std::string errorMessage;
    const cv::Rect region(CROP_OFFSET, 0, CROP_WIDTH, CANVAS_HEIGHT);

    ASSERT_TRUE(IONs::createPyramidalTiledTiffFromTiff(
        mosaic.imagePath, {}, outputPath, false, true,
        options, errorMessage, region)) << errorMessage;

    ASSERT_GT(percentages.size(), 2U);
    ASSERT_EQ(percentages.size(), phases.size());
    EXPECT_TRUE(std::is_sorted(percentages.begin(), percentages.end()));
    EXPECT_EQ(phases.front(), IONs::TiffExportPhase::BaseImage);
    EXPECT_EQ(phases.back(), IONs::TiffExportPhase::Pyramid);
    EXPECT_EQ(percentages.back(), LAST_BLOCK_PERCENTAGE);
    EXPECT_TRUE(std::any_of(
        percentages.begin(), percentages.end(),
        [=](int value) {
            return value > 0 && value < LAST_BLOCK_PERCENTAGE;
        }));
}

TEST(ExportStepTest, IncrementsFilenameWhenFileAlreadyExists) {
    ExportFixture fixture(CV_16UC3);
    FsNs::create_directories(fixture.outputDirectory);
    std::ofstream(fixture.outputDirectory / "mosaic.tif") << "old_output";

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    const StepsNs::ExportOutput& output = fixture.step.getOutput();
    EXPECT_EQ(output.imagePath, fixture.outputDirectory / "mosaic (1).tif");
    EXPECT_EQ(output.canvasSize, testCanvasSize());

    // Vérifie que l'ancien fichier est conservé et n'a pas été écrasé
    std::string oldContent;
    std::ifstream(fixture.outputDirectory / "mosaic.tif") >> oldContent;
    EXPECT_EQ(oldContent, "old_output");

    std::vector<std::string> names = fileNames(fixture.outputDirectory);
    std::sort(names.begin(), names.end());
    const std::vector<std::string> expectedNames = {"mosaic (1).tif", "mosaic (1)_preview.jpg", "mosaic.tif"};
    EXPECT_EQ(names, expectedNames);

    // Une exécution suivante incrémente vers (2)
    StepsNs::ExportStepClass secondStep;
    configureOutputDirectory(secondStep, fixture.outputDirectory);
    secondStep.setDataStore(fixture.dataStore);
    ASSERT_TRUE(secondStep.execute()) << secondStep.getResult().dump();
    EXPECT_EQ(secondStep.getOutput().imagePath, fixture.outputDirectory / "mosaic (2).tif");
}

// Un nouvel export suit le numéro le plus élevé présent, même si des copies intermédiaires ont été supprimées : le
// dernier export est toujours celui de rang maximal.
TEST(ExportStepTest, NewExportFollowsTheHighestExistingNumber) {
    ExportFixture fixture(CV_16UC3);
    FsNs::create_directories(fixture.outputDirectory);
    std::ofstream(fixture.outputDirectory / "mosaic.tif") << "old_output";
    std::ofstream(fixture.outputDirectory / "mosaic (3).tif") << "old_output";
    std::ofstream(fixture.outputDirectory / "mosaic (x).tif") << "not_a_copy";

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    EXPECT_EQ(fixture.step.getOutput().imagePath, fixture.outputDirectory / "mosaic (4).tif");
}

// Reprise d'un run : un step neuf, avant execute(), retrouve le dernier export sur le disque. Son empreinte égale celle
// enregistrée à la sauvegarde du checkpoint, qui reste donc valable (pas de copie de plus) ; si le fichier exporté a
// disparu, elle change et l'export est refait.
TEST(ExportStepTest, ResumedStepKeepsItsCheckpointWhileTheExportIsUnchanged) {
    ExportFixture fixture(CV_16UC3);
    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    const Json savedFingerprint = fixture.step.externalInputsFingerprint();

    StepsNs::ExportStepClass resumedStep;
    configureOutputDirectory(resumedStep, fixture.outputDirectory);
    EXPECT_EQ(resumedStep.externalInputsFingerprint(), savedFingerprint);

    FsNs::remove(fixture.step.getOutput().imagePath);
    EXPECT_NE(resumedStep.externalInputsFingerprint(), savedFingerprint);
}

TEST(ExportStepTest, SupportsCustomFilename) {
    ExportFixture fixture(CV_16UC3);
    configureOutput(fixture.step, fixture.outputDirectory, "custom_artwork.tif");

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    EXPECT_EQ(fixture.step.getOutput().imagePath, fixture.outputDirectory / "custom_artwork.tif");

    // En cas de ré-exécution avec le même nom personnalisé, il incrémente proprement
    StepsNs::ExportStepClass secondStep;
    configureOutput(secondStep, fixture.outputDirectory, "custom_artwork.tif");
    secondStep.setDataStore(fixture.dataStore);
    ASSERT_TRUE(secondStep.execute()) << secondStep.getResult().dump();
    EXPECT_EQ(secondStep.getOutput().imagePath, fixture.outputDirectory / "custom_artwork (1).tif");
}

TEST(ExportStepTest, RejectsAnImageThatDoesNotMatchTheCanvasSize) {
    ExportFixture fixture(CV_16UC3);
    DataNs::Mosaic mosaic = fixture.dataStore.get<DataNs::Mosaic>("mosaic");
    mosaic.canvasSize.width += 1;
    fixture.dataStore.replace("mosaic", mosaic);

    EXPECT_FALSE(fixture.step.execute());
    EXPECT_NE(fixture.step.getResult().value("error", "").find("canvas size"), std::string::npos);
    EXPECT_FALSE(FsNs::exists(fixture.outputDirectory / "mosaic.tif"));
}

// final-verification lit le fichier publié dans le DataStore ; après un échec, il n'y reste rien d'un run précédent.
TEST(ExportStepTest, PublishesTheExportedFileForLaterSteps) {
    ExportFixture fixture(CV_16UC3);
    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    const auto& exported = fixture.dataStore.get<DataNs::ExportedImage>(StepsNs::EXPORTED_IMAGE_KEY);
    EXPECT_EQ(exported.path, fixture.outputDirectory / "mosaic.tif");
    EXPECT_EQ(exported.format, "tiff");

    FsNs::remove(fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath);
    EXPECT_FALSE(fixture.step.execute());
    EXPECT_TRUE(fixture.dataStore.get<DataNs::ExportedImage>(StepsNs::EXPORTED_IMAGE_KEY).path.empty());
    // Un checkpoint d'export écrit sans exportedImage n'est pas repris : l'export est refait et le publie.
    EXPECT_EQ(fixture.step.checkpointFormatVersion(), 1);
}

TEST(ExportStepTest, RejectsAnImageThatIsNotRgb16) {
    ExportFixture fixture(CV_16UC1);

    EXPECT_FALSE(fixture.step.execute());
    EXPECT_NE(fixture.step.getResult().value("error", "").find("16-bit RGB"), std::string::npos);
    EXPECT_FALSE(FsNs::exists(fixture.outputDirectory / "mosaic.tif"));
}

TEST(ExportStepTest, ReportsAMissingMosaicImage) {
    ExportFixture fixture(CV_16UC3);
    FsNs::remove(fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath);

    EXPECT_FALSE(fixture.step.execute());
    EXPECT_NE(fixture.step.getResult().value("error", "").find("cannot open mosaic image"), std::string::npos);
}

TEST(ExportStepTest, ReportsAMissingMosaicInput) {
    StepsNs::ExportStepClass step;
    StepNs::DataStoreClass dataStore;
    step.setDataStore(dataStore);

    EXPECT_FALSE(step.execute());
    EXPECT_NE(step.getResult().value("error", "").find("mosaic"), std::string::npos);
}

// L'empreinte suit le fichier publié : le checkpoint de l'export se périme si ce fichier disparaît.
TEST(ExportStepTest, FingerprintFollowsThePublishedFile) {
    ExportFixture fixture(CV_16UC3);

    EXPECT_TRUE(fixture.step.externalInputsFingerprint().is_null());

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

    const auto fingerprint = fixture.step.externalInputsFingerprint();
    ASSERT_TRUE(fingerprint.is_object());
    EXPECT_TRUE(fingerprint.at("image").at("exists").get<bool>());
}

TEST(ExportStepTest, PublishesBaselineJpegWhenFilenameIsJpg) {
    ExportFixture fixture(CV_16UC3);
    FsNs::create_directories(fixture.outputDirectory);
    std::ofstream(fixture.outputDirectory / "mosaic_preview.jpg") << "existing preview";
    configureOutput(fixture.step, fixture.outputDirectory, "mosaic.jpg");

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    const StepsNs::ExportOutput& output = fixture.step.getOutput();
    EXPECT_EQ(output.imagePath, fixture.outputDirectory / "mosaic.jpg");
    EXPECT_EQ(output.canvasSize, testCanvasSize());
    EXPECT_FALSE(output.isBigTiff);

    const cv::Mat published = IONs::readImage(output.imagePath, cv::IMREAD_COLOR);
    ASSERT_FALSE(published.empty());
    EXPECT_EQ(published.type(), CV_8UC3);
    EXPECT_EQ(published.size(), testCanvasSize());

    expectNearRgbFrom16Bit(published.at<cv::Vec3b>(SAMPLE_OFFSET, SAMPLE_OFFSET), LEFT_VALUE);
    expectNearRgbFrom16Bit(published.at<cv::Vec3b>(SAMPLE_OFFSET, DataNs::BLOCK_SIZE + RIGHT_BLOCK_OFFSET),
                           RIGHT_VALUE);
}

namespace {

    void configureJpegCacheRemoval(StepsNs::ExportStepClass& step, const FsNs::path& directory,
                                   const std::string& filename, bool remove) {
        const Json config = {{"name", "export"},
                             {"parameters", Json::array({Json{{"valueType", "string"},
                                                               {"name", "outputDirectory"},
                                                               {"value", IONs::pathToUtf8(directory)}},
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

    std::vector<std::uint8_t> readFileBytes(const FsNs::path& path) {
        std::ifstream input(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

    void writeWideSplitTiff(const FsNs::path& path, const cv::Size& canvasSize, int splitX) {
        IONs::TiledTiffWriterClass writer;
        std::string errorMessage;
        ASSERT_TRUE(writer.open(path, canvasSize, CV_16UC3, errorMessage)) << errorMessage;
        const cv::Mat leftBlock(canvasSize.height, DataNs::BLOCK_SIZE, CV_16UC3,
                                cv::Scalar(LEFT_VALUE, 2 * LEFT_VALUE, 3 * LEFT_VALUE));
        const cv::Mat rightBlock(canvasSize.height, DataNs::BLOCK_SIZE, CV_16UC3,
                                 cv::Scalar(RIGHT_VALUE, 2 * RIGHT_VALUE, 3 * RIGHT_VALUE));
        for (int blockX = 0; blockX < canvasSize.width; blockX += DataNs::BLOCK_SIZE) {
            const int width = std::min(DataNs::BLOCK_SIZE, canvasSize.width - blockX);
            const cv::Mat& source = blockX < splitX ? leftBlock : rightBlock;
            ASSERT_TRUE(writer.writeBlock({blockX, 0}, source.colRange(0, width), errorMessage)) << errorMessage;
        }
        ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    }

}

TEST(ExportStepTest, ExportsCroppedRegionToBaselineJpeg) {
    ExportFixture fixture(CV_16UC3);
    const FsNs::path sourceTiff = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;
    const FsNs::path jpegPath = fixture.outputDirectory / "cropped_region.jpg";
    const cv::Rect cropRegion(CROP_X, CROP_Y, CROP_WIDTH, CROP_HEIGHT);
    std::string errorMessage;

    ASSERT_TRUE(StepsNs::exportTiffRegionToBaselineJpeg(sourceTiff, cropRegion, jpegPath, errorMessage))
        << errorMessage;

    const cv::Mat published = IONs::readImage(jpegPath, cv::IMREAD_COLOR);
    ASSERT_FALSE(published.empty());
    EXPECT_EQ(published.type(), CV_8UC3);
    EXPECT_EQ(published.size(), cropRegion.size());

    const cv::Vec3b& leftCropPixel = published.at<cv::Vec3b>(SAMPLE_OFFSET, SAMPLE_OFFSET);
    EXPECT_NEAR(leftCropPixel[2], static_cast<int>(std::round(LEFT_VALUE / SIXTEEN_TO_EIGHT_BIT_DIVISOR)),
                PIXEL_TOLERANCE);

    const cv::Vec3b& rightCropPixel = published.at<cv::Vec3b>(SAMPLE_OFFSET, cropRegion.width - SAMPLE_OFFSET);
    EXPECT_NEAR(rightCropPixel[2], static_cast<int>(std::round(RIGHT_VALUE / SIXTEEN_TO_EIGHT_BIT_DIVISOR)),
                PIXEL_TOLERANCE);
}

TEST(ExportStepTest, ExportsFullImageToEightBitTiffWithoutChangingTheSource) {
    TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path sourceTiff = temporaryDirectory.path / "source.tif";
    const FsNs::path outputTiff = temporaryDirectory.path / "export_8bit.tif";
    const cv::Mat sourceImage = makeReferenceImage(CV_16UC3);
    const std::vector<std::uint8_t> iccProfile = makeTestIccProfile();
    writeTiledImage(sourceTiff, sourceImage, iccProfile);

    std::string errorMessage;
    ASSERT_TRUE(StepsNs::exportTiffRegionToEightBitTiff(sourceTiff, {}, outputTiff, errorMessage)) << errorMessage;

    cv::Mat exportedImage;
    IONs::PyramidalTiffReaderClass exportedReader(outputTiff);
    ASSERT_TRUE(exportedReader.readRegion(0, cv::Rect({0, 0}, testCanvasSize()), exportedImage, errorMessage))
        << errorMessage;
    ASSERT_EQ(exportedImage.type(), CV_8UC3);
    EXPECT_EQ(exportedImage.size(), testCanvasSize());

    cv::Mat expectedExport;
    sourceImage.convertTo(expectedExport, CV_8UC3, 1.0 / SIXTEEN_TO_EIGHT_BIT_DIVISOR);
    EXPECT_EQ(cv::norm(exportedImage, expectedExport, cv::NORM_INF), 0.0);

    cv::Mat sourceAfterExport;
    ASSERT_TRUE(IONs::PyramidalTiffReaderClass(sourceTiff)
                    .readRegion(0, cv::Rect({0, 0}, testCanvasSize()), sourceAfterExport, errorMessage))
        << errorMessage;
    EXPECT_EQ(cv::norm(sourceAfterExport, sourceImage, cv::NORM_INF), 0.0);

    std::vector<std::uint8_t> exportedIccProfile;
    double scaleX = 1.0;
    double scaleY = 1.0;
    ASSERT_TRUE(exportedReader.readMetadata(exportedIccProfile, scaleX, scaleY, errorMessage)) << errorMessage;
    EXPECT_EQ(exportedIccProfile, iccProfile);
}

TEST(ExportStepTest, ExportsCroppedRegionToEightBitTiff) {
    ExportFixture fixture(CV_16UC3);
    const FsNs::path sourceTiff = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;
    const FsNs::path outputTiff = fixture.outputDirectory / "cropped_region_8bit.tif";
    const cv::Rect cropRegion(CROP_X, CROP_Y, CROP_WIDTH, CROP_HEIGHT);
    std::string errorMessage;

    ASSERT_TRUE(StepsNs::exportTiffRegionToEightBitTiff(sourceTiff, cropRegion, outputTiff, errorMessage))
        << errorMessage;

    cv::Mat exportedImage;
    ASSERT_TRUE(IONs::PyramidalTiffReaderClass(outputTiff)
                    .readRegion(0, cv::Rect({0, 0}, cropRegion.size()), exportedImage, errorMessage))
        << errorMessage;
    ASSERT_EQ(exportedImage.type(), CV_8UC3);
    EXPECT_EQ(exportedImage.size(), cropRegion.size());

    cv::Mat expectedExport;
    makeReferenceImage(CV_16UC3)(cropRegion).convertTo(
        expectedExport, CV_8UC3, 1.0 / SIXTEEN_TO_EIGHT_BIT_DIVISOR);
    EXPECT_EQ(cv::norm(exportedImage, expectedExport, cv::NORM_INF), 0.0);
}

TEST(ExportStepTest, RejectsEightBitTiffExportOverTheSource) {
    TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path sourceTiff = temporaryDirectory.path / "source.tif";
    const cv::Mat sourceImage = makeReferenceImage(CV_16UC3);
    writeTiledImage(sourceTiff, sourceImage, makeTestIccProfile());

    const FsNs::path aliasedOutput = temporaryDirectory.path / "." / "source.tif";
    std::string errorMessage;
    EXPECT_FALSE(StepsNs::exportTiffRegionToEightBitTiff(sourceTiff, {}, aliasedOutput, errorMessage));
    EXPECT_EQ(errorMessage, "output TIFF must not be the source TIFF");

    cv::Mat sourceAfterExport;
    ASSERT_TRUE(IONs::PyramidalTiffReaderClass(sourceTiff)
                    .readRegion(0, cv::Rect({0, 0}, testCanvasSize()), sourceAfterExport, errorMessage))
        << errorMessage;
    EXPECT_EQ(cv::norm(sourceAfterExport, sourceImage, cv::NORM_INF), 0.0);
}

TEST(ExportStepTest, KeepsTheMosaicCacheWhenExportingJpeg) {
    ExportFixture fixture(CV_16UC3);
    configureJpegCacheRemoval(fixture.step, fixture.outputDirectory, "mosaic.jpg", true);
    const FsNs::path mosaicImage = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

    EXPECT_FALSE(fixture.step.getResult().contains("removedMosaicCacheFiles"));
    EXPECT_TRUE(FsNs::exists(mosaicImage));
    EXPECT_TRUE(FsNs::exists(fixture.outputDirectory / "mosaic.jpg"));
}

TEST(ExportStepTest, PreservesIccProfileInBaselineJpeg) {
    TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path sourceTiff = temporaryDirectory.path / "with_icc.tif";
    const FsNs::path jpegPath = temporaryDirectory.path / "with_icc.jpg";
    const std::vector<std::uint8_t> iccProfile = makeTestIccProfile();

    IONs::TiledTiffWriterClass writer;
    writer.setIccProfile(iccProfile);
    std::string errorMessage;
    ASSERT_TRUE(writer.open(sourceTiff, testCanvasSize(), CV_16UC3, errorMessage)) << errorMessage;
    const cv::Mat reference = makeReferenceImage(CV_16UC3);
    for (int blockX = 0; blockX < CANVAS_WIDTH; blockX += DataNs::BLOCK_SIZE) {
        const cv::Rect rect(blockX, 0, std::min(DataNs::BLOCK_SIZE, CANVAS_WIDTH - blockX), CANVAS_HEIGHT);
        ASSERT_TRUE(writer.writeBlock(rect.tl(), reference(rect), errorMessage)) << errorMessage;
    }
    ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    ASSERT_TRUE(StepsNs::exportTiffRegionToBaselineJpeg(sourceTiff, {}, jpegPath, errorMessage)) << errorMessage;

    const std::vector<std::uint8_t> bytes = readFileBytes(jpegPath);
    const std::vector<std::uint8_t> expectedMarker = {'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0, 1, 1};
    ASSERT_EQ(expectedMarker.size(), static_cast<std::size_t>(ICC_HEADER_BYTES));
    const auto headerPos = std::search(bytes.begin(), bytes.end(), expectedMarker.begin(), expectedMarker.end());
    ASSERT_NE(headerPos, bytes.end());
    const auto payloadStart = headerPos + ICC_HEADER_BYTES;
    ASSERT_GE(std::distance(payloadStart, bytes.end()), static_cast<std::ptrdiff_t>(iccProfile.size()));
    EXPECT_TRUE(std::equal(iccProfile.begin(), iccProfile.end(), payloadStart));
}

TEST(ExportStepTest, DownscalesBaselineJpegAboveMaxSide) {
    TemporaryDirectoryClass temporaryDirectory;
    const FsNs::path sourceTiff = temporaryDirectory.path / "wide.tif";
    const FsNs::path jpegPath = temporaryDirectory.path / "wide.jpg";
    const int splitX = DataNs::BLOCK_SIZE * WIDE_SPLIT_BLOCK_INDEX;
    writeWideSplitTiff(sourceTiff, {WIDE_CANVAS_WIDTH, WIDE_CANVAS_HEIGHT}, splitX);

    std::string errorMessage;
    StepsNs::JpegExportGeometry geometry;
    ASSERT_TRUE(StepsNs::exportTiffRegionToBaselineJpeg(sourceTiff, {}, jpegPath, errorMessage,
        StepsNs::JPEG_BASELINE_MAXIMUM_SIDE, true, &geometry)) << errorMessage;

    const cv::Mat published = IONs::readImage(jpegPath, cv::IMREAD_COLOR);
    ASSERT_FALSE(published.empty());
    EXPECT_EQ(published.size(), geometry.writtenSize);
    EXPECT_DOUBLE_EQ(geometry.scale, static_cast<double>(JPEG_MAX_SIDE) / WIDE_CANVAS_WIDTH);
    EXPECT_EQ(published.cols, JPEG_MAX_SIDE);
    EXPECT_EQ(published.rows, WIDE_CANVAS_HEIGHT);

    const int scaledSplitX =
        static_cast<int>(std::round(splitX * (static_cast<double>(JPEG_MAX_SIDE) / WIDE_CANVAS_WIDTH)));
    expectNearRgbFrom16Bit(published.at<cv::Vec3b>(SAMPLE_OFFSET, SAMPLE_OFFSET), LEFT_VALUE);
    expectNearRgbFrom16Bit(published.at<cv::Vec3b>(SAMPLE_OFFSET, scaledSplitX - WIDE_JUNCTION_MARGIN), LEFT_VALUE);
    expectNearRgbFrom16Bit(published.at<cv::Vec3b>(SAMPLE_OFFSET, scaledSplitX + WIDE_JUNCTION_MARGIN), RIGHT_VALUE);
    expectNearRgbFrom16Bit(published.at<cv::Vec3b>(SAMPLE_OFFSET, JPEG_MAX_SIDE - SAMPLE_OFFSET), RIGHT_VALUE);
}

// Avec removeMosaicCache, le cache de la mosaïque part après la copie : l'image publiée en est une copie exacte, et
// `fusion` sait la refaire. Le dossier suit s'il ne reste rien dedans.
TEST(ExportStepTest, RemovesTheMosaicCacheWhenAsked) {
    ExportFixture fixture(CV_16UC3);
    configureCacheRemoval(fixture.step, fixture.outputDirectory, true);
    const FsNs::path mosaicImage = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;
    ASSERT_TRUE(FsNs::exists(mosaicImage));

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

    EXPECT_EQ(fixture.step.getResult().value("removedMosaicCacheFiles", -1), 1);
    EXPECT_FALSE(FsNs::exists(mosaicImage));
    EXPECT_FALSE(FsNs::exists(fixture.fusionDirectory));   // il ne restait que ce fichier
    // L'export, lui, est bien là : c'est tout l'intérêt.
    EXPECT_TRUE(FsNs::exists(fixture.step.getOutput().imagePath));
    std::vector<std::string> names = fileNames(fixture.outputDirectory);
    std::sort(names.begin(), names.end());
    EXPECT_EQ(names, (std::vector<std::string>{"mosaic.tif", "mosaic_preview.jpg"}));
}

namespace {

    // Une mosaïque sans le marqueur de fusion (checkpoint d'une version où fusion écrivait dans un dossier choisi
    // par l'utilisateur) n'est pas un cache : ce sont ses fichiers, et « libérer le cache » n'a pas à les effacer,
    // ni à supprimer leur dossier — quel que soit le nom de ce dossier.
    void expectMosaicKeptIn(const std::string& folderName) {
        TemporaryDirectoryClass temporaryDirectory;
        const FsNs::path chosenByTheUser = temporaryDirectory.path / folderName;
        const FsNs::path outputDirectory = temporaryDirectory.path / "output";
        StepNs::DataStoreClass dataStore;
        dataStore.replace("mosaic", makeMosaic(chosenByTheUser, CV_16UC3));
        StepsNs::ExportStepClass step;
        step.setDataStore(dataStore);
        configureCacheRemoval(step, outputDirectory, true);
        const FsNs::path mosaicImage = dataStore.get<DataNs::Mosaic>("mosaic").imagePath;
        ASSERT_TRUE(FsNs::exists(mosaicImage));

        ASSERT_TRUE(step.execute()) << step.getResult().dump();

        EXPECT_EQ(step.getResult().value("removedMosaicCacheFiles", -1), 0);
        EXPECT_TRUE(FsNs::exists(mosaicImage));
        EXPECT_TRUE(FsNs::exists(chosenByTheUser));
        EXPECT_TRUE(FsNs::exists(step.getOutput().imagePath));   // l'export, lui, a bien eu lieu
    }

}

TEST(ExportStepTest, DoesNotRemoveAMosaicThatLivesOutsideTheCache) {
    expectMosaicKeptIn("travail");
}

// Le nom du dossier ne suffit pas : un dossier de l'utilisateur nommé « mosaic » n'a pas le marqueur de fusion.
TEST(ExportStepTest, DoesNotRemoveAMosaicFromAFolderMerelyNamedMosaic) {
    expectMosaicKeptIn("mosaic");
}

// Par défaut, rien n'est supprimé et le résultat ne parle pas de suppression.
TEST(ExportStepTest, KeepsTheMosaicCacheByDefault) {
    ExportFixture fixture(CV_16UC3);
    const FsNs::path mosaicImage = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

    EXPECT_TRUE(FsNs::exists(mosaicImage));
    EXPECT_FALSE(fixture.step.getResult().contains("removedMosaicCacheFiles"));
}

// Le paramètre posé à faux explicitement se comporte comme le défaut.
TEST(ExportStepTest, KeepsTheMosaicCacheWhenTheParameterIsFalse) {
    ExportFixture fixture(CV_16UC3);
    configureCacheRemoval(fixture.step, fixture.outputDirectory, false);
    const FsNs::path mosaicImage = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

    // Le résultat ne porte la clé que lorsqu'une suppression a été demandée.
    EXPECT_FALSE(fixture.step.getResult().contains("removedMosaicCacheFiles"));
    EXPECT_TRUE(FsNs::exists(mosaicImage));
}

// ---- Export Photoshop (PSD / PSB) et choix du format ----

namespace {

    constexpr int LEFT_TILE_ID = 0;
    constexpr int RIGHT_TILE_ID = 1;
    constexpr int EMPTY_TILE_ID = 2;
    constexpr int MASK_VALID = 255;
    constexpr int PSB_SIDE = 65536;
    constexpr int PSB_ROWS_BELOW = 10922;   // 65536 x 10922 x 6 octets < 4 Gio
    constexpr int PSB_ROWS_ABOVE = 10923;   // 65536 x 10923 x 6 octets > 4 Gio

    void configureParameters(StepsNs::ExportStepClass& step, const FsNs::path& directory, const Json& parameters) {
        Json all = Json::array({Json{{"valueType", "string"}, {"name", "outputDirectory"}, {"value", IONs::pathToUtf8(directory)}}});
        for (const Json& parameter : parameters) all.push_back(parameter);
        step.importConfig(Json{{"name", "export"}, {"parameters", all}});
    }

    Json stringParameter(const std::string& name, const std::string& value) {
        return Json{{"valueType", "string"}, {"name", name}, {"value", value}};
    }

    Json boolParameter(const std::string& name, bool value) {
        return Json{{"valueType", "bool"}, {"name", name}, {"value", value}};
    }

    // Mosaïque complète, telle que `fusion` la laisse : image, provenance (le premier bloc vient de la tuile de gauche,
    // le bloc de bord de celle de droite), masque et liste des tuiles, dont une qui n'a gardé aucun pixel.
    struct PhotoshopFixture : ExportFixture {
        PhotoshopFixture() : ExportFixture(CV_16UC3) {
            DataNs::Mosaic mosaic = dataStore.get<DataNs::Mosaic>("mosaic");
            mosaic.provenancePath = fusionDirectory / "mosaic_provenance.tif";
            mosaic.maskPath = fusionDirectory / "mosaic_mask.tif";
            cv::Mat provenance(testCanvasSize(), CV_16UC1, cv::Scalar(LEFT_TILE_ID));
            provenance(cv::Rect(DataNs::BLOCK_SIZE, 0, CANVAS_WIDTH - DataNs::BLOCK_SIZE, CANVAS_HEIGHT))
                .setTo(cv::Scalar(RIGHT_TILE_ID));
            writeTiledImage(mosaic.provenancePath, provenance);
            writeTiledImage(mosaic.maskPath, cv::Mat(testCanvasSize(), CV_8UC1, cv::Scalar(MASK_VALID)));
            dataStore.replace("mosaic", mosaic);
            dataStore.replace("tiles", DataNs::TileList{
                std::make_shared<DataNs::TileClass>(LEFT_TILE_ID, "left.tif", "left-pyramid.tif", CANVAS_WIDTH,
                                                    CANVAS_HEIGHT, CV_16UC3),
                std::make_shared<DataNs::TileClass>(RIGHT_TILE_ID, "right.tif", "right-pyramid.tif", CANVAS_WIDTH,
                                                    CANVAS_HEIGHT, CV_16UC3),
                std::make_shared<DataNs::TileClass>(EMPTY_TILE_ID, "empty.tif", "empty-pyramid.tif", CANVAS_WIDTH,
                                                    CANVAS_HEIGHT, CV_16UC3)});
        }
    };

    PhotoshopTestNs::Document parsePhotoshop(const FsNs::path& path) {
        PhotoshopTestNs::Document document;
        std::string errorMessage;
        EXPECT_TRUE(PhotoshopTestNs::parse(PhotoshopTestNs::readFile(path), document, errorMessage)) << errorMessage;
        return document;
    }

    void expectReferenceComposite(const PhotoshopTestNs::Document& document) {
        EXPECT_EQ(document.width, static_cast<std::uint32_t>(CANVAS_WIDTH));
        EXPECT_EQ(document.height, static_cast<std::uint32_t>(CANVAS_HEIGHT));
        EXPECT_EQ(document.depth, 16);
        std::vector<cv::Mat> channels;
        cv::split(makeReferenceImage(CV_16UC3), channels);
        for (int channel = 0; channel < PhotoshopTestNs::RGB_CHANNEL_COUNT; ++channel) {
            const cv::Mat plane = channels[channel].clone();
            const std::vector<std::uint16_t> expected(plane.ptr<std::uint16_t>(0), plane.ptr<std::uint16_t>(0) + plane.total());
            EXPECT_TRUE(document.composite[channel] == expected) << "composite channel " << channel;
        }
    }

    // Un calque par tuile qui a gardé des pixels, dans l'ordre des tuiles, nommé d'après son fichier source.
    void expectTileLayers(const PhotoshopTestNs::Document& document) {
        ASSERT_EQ(document.layers.size(), 2U);
        EXPECT_EQ(document.layers[0].unicodeName, u"left.tif");
        EXPECT_EQ(document.layers[1].unicodeName, u"right.tif");
        EXPECT_EQ(document.layers[0].left, 0);
        EXPECT_EQ(document.layers[0].right, DataNs::BLOCK_SIZE);
        EXPECT_EQ(document.layers[1].left, DataNs::BLOCK_SIZE);
        EXPECT_EQ(document.layers[1].right, CANVAS_WIDTH);
        EXPECT_EQ(document.layers[1].bottom, CANVAS_HEIGHT);
    }

    std::string exportedName(ExportFixture& fixture, const Json& parameters) {
        StepsNs::ExportStepClass step;
        configureParameters(step, fixture.outputDirectory, parameters);
        step.setDataStore(fixture.dataStore);
        EXPECT_TRUE(step.execute()) << step.getResult().dump();
        return IONs::pathToUtf8(step.getOutput().imagePath.filename());
    }

}

TEST(ExportStepTest, WritesALayeredPsdWhenRequested) {
    PhotoshopFixture fixture;
    configureParameters(fixture.step, fixture.outputDirectory, Json::array({stringParameter("format", "psd")}));

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    EXPECT_EQ(fixture.step.getOutput().imagePath, fixture.outputDirectory / "mosaic.psd");
    EXPECT_FALSE(fixture.step.getOutput().isBigTiff);
    EXPECT_EQ(fixture.step.getResult().at("image").at("format"), "psd");

    const PhotoshopTestNs::Document document = parsePhotoshop(fixture.outputDirectory / "mosaic.psd");
    EXPECT_EQ(document.version, 1);
    expectReferenceComposite(document);
    expectTileLayers(document);
}

// Le nom de format ne tient pas compte de la casse.
TEST(ExportStepTest, WritesALayeredPsbWhenRequested) {
    PhotoshopFixture fixture;
    configureParameters(fixture.step, fixture.outputDirectory, Json::array({stringParameter("format", "PSB")}));

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    EXPECT_EQ(fixture.step.getOutput().imagePath, fixture.outputDirectory / "mosaic.psb");
    EXPECT_EQ(fixture.step.getResult().at("image").at("format"), "psb");

    const PhotoshopTestNs::Document document = parsePhotoshop(fixture.outputDirectory / "mosaic.psb");
    EXPECT_EQ(document.version, 2);
    expectReferenceComposite(document);
    expectTileLayers(document);
}

// Aplati, le document n'a besoin ni des tuiles ni des cartes de provenance et de masque.
TEST(ExportStepTest, WritesAFlattenedPsdWithoutTheTiles) {
    ExportFixture fixture(CV_16UC3);
    configureParameters(fixture.step, fixture.outputDirectory,
                        Json::array({stringParameter("format", "psd"), boolParameter("splitLayers", false)}));

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    const PhotoshopTestNs::Document document = parsePhotoshop(fixture.outputDirectory / "mosaic.psd");
    EXPECT_FALSE(document.hasLayerSection);
    expectReferenceComposite(document);
}

TEST(ExportStepTest, LayeredPhotoshopExportNeedsTheTiles) {
    ExportFixture fixture(CV_16UC3);
    configureParameters(fixture.step, fixture.outputDirectory, Json::array({stringParameter("format", "psb")}));

    EXPECT_FALSE(fixture.step.execute());
    EXPECT_NE(fixture.step.getResult().value("error", "").find("tiles"), std::string::npos)
        << fixture.step.getResult().dump();
    EXPECT_FALSE(FsNs::exists(fixture.outputDirectory / "mosaic.psb"));
}

// Un format inconnu est refusé avant de créer quoi que ce soit.
TEST(ExportStepTest, RejectsAnUnknownOutputFormat) {
    ExportFixture fixture(CV_16UC3);
    configureParameters(fixture.step, fixture.outputDirectory, Json::array({stringParameter("format", "webp")}));

    EXPECT_FALSE(fixture.step.execute());
    EXPECT_EQ(fixture.step.getResult().value("error", ""), "unsupported export format 'webp'");
    EXPECT_FALSE(FsNs::exists(fixture.outputDirectory));
}

// Issue 297 : "auto", le défaut, écrit un PSB au-delà de 4 Gio de pixels bruts et un TIFF en dessous.
TEST(ExportStepTest, AutomaticFormatWritesATiffBelowThePsbThreshold) {
    ExportFixture fixture(CV_16UC3);
    configureParameters(fixture.step, fixture.outputDirectory, Json::array({stringParameter("format", "auto")}));

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    EXPECT_EQ(fixture.step.getOutput().imagePath, fixture.outputDirectory / "mosaic.tif");
    EXPECT_EQ(fixture.step.getResult().at("image").at("format"), "tiff");
}

TEST(ExportStepTest, ChoosesPsbAboveFourGibibytesOfPixels) {
    EXPECT_FALSE(StepsNs::shouldExportAsPsb(testCanvasSize()));
    EXPECT_FALSE(StepsNs::shouldExportAsPsb({PSB_SIDE, PSB_ROWS_BELOW}));
    EXPECT_TRUE(StepsNs::shouldExportAsPsb({PSB_SIDE, PSB_ROWS_ABOVE}));
    EXPECT_FALSE(StepsNs::shouldExportAsPsb({0, 0}));
}

// "jpeg" se demande par le format comme par l'extension.
TEST(ExportStepTest, WritesAJpegWhenTheFormatIsJpeg) {
    ExportFixture fixture(CV_16UC3);
    configureParameters(fixture.step, fixture.outputDirectory, Json::array({stringParameter("format", "JPEG")}));

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    EXPECT_EQ(fixture.step.getResult().at("image").at("format"), "jpeg");
    EXPECT_FALSE(IONs::readImage(fixture.outputDirectory / "mosaic.jpg", cv::IMREAD_COLOR).empty());
}

// L'extension du fichier suit le format écrit : celle d'un autre format est remplacée, une variante du même format
// (.TIFF, .jpeg) est gardée, une extension inconnue reste dans le nom.
TEST(ExportStepTest, FilenameExtensionFollowsTheWrittenFormat) {
    PhotoshopFixture fixture;
    EXPECT_EQ(exportedName(fixture, Json::array({stringParameter("filename", "oeuvre.tif"),
                                                 stringParameter("format", "psd")})), "oeuvre.psd");
    EXPECT_EQ(exportedName(fixture, Json::array({stringParameter("filename", "oeuvre.v2"),
                                                 stringParameter("format", "psb")})), "oeuvre.v2.psb");
    EXPECT_EQ(exportedName(fixture, Json::array({stringParameter("filename", "oeuvre.TIFF"),
                                                 stringParameter("format", "tiff")})), "oeuvre.TIFF");
    EXPECT_EQ(exportedName(fixture, Json::array({stringParameter("filename", "oeuvre.jpeg")})), "oeuvre.jpeg");
    // Avec "auto", une extension qui désigne un format l'emporte sur la taille.
    EXPECT_EQ(exportedName(fixture, Json::array({stringParameter("filename", "choisi.psd")})), "choisi.psd");
}

// Un PSD garde tous les pixels 16 bits : le cache de la mosaïque peut partir comme après un TIFF.
TEST(ExportStepTest, RemovesTheMosaicCacheAfterAPhotoshopExport) {
    PhotoshopFixture fixture;
    configureParameters(fixture.step, fixture.outputDirectory,
                        Json::array({stringParameter("format", "psd"), boolParameter("removeMosaicCache", true)}));
    const FsNs::path mosaicImage = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    EXPECT_GE(fixture.step.getResult().value("removedMosaicCacheFiles", -1), 1);
    EXPECT_FALSE(FsNs::exists(mosaicImage));
    EXPECT_TRUE(FsNs::exists(fixture.outputDirectory / "mosaic.psd"));
}
