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

namespace fs = std::filesystem;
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

    cv::Size testCanvasSize() { return {CANVAS_WIDTH, CANVAS_HEIGHT}; }

    class TemporaryDirectoryClass {
        public:
            TemporaryDirectoryClass() {
                const auto uniqueValue = std::chrono::steady_clock::now().time_since_epoch().count();
                path = fs::temp_directory_path() / ("kikirpa-export-" + std::to_string(uniqueValue));
                fs::create_directories(path);
            }

            ~TemporaryDirectoryClass() {
                std::error_code errorCode;
                fs::remove_all(path, errorCode);
            }

            TemporaryDirectoryClass(const TemporaryDirectoryClass&) = delete;
            TemporaryDirectoryClass& operator=(const TemporaryDirectoryClass&) = delete;

            fs::path path;
    };

    // Image de référence : le premier bloc d'une couleur, le bloc de bord d'une autre.
    cv::Mat makeReferenceImage(int type) {
        // Canaux différents : une inversion RGB / BGR se verrait.
        cv::Mat image(testCanvasSize(), type, cv::Scalar(LEFT_VALUE, 2 * LEFT_VALUE, 3 * LEFT_VALUE));
        image(cv::Rect(DataNs::BLOCK_SIZE, 0, CANVAS_WIDTH - DataNs::BLOCK_SIZE, CANVAS_HEIGHT))
            .setTo(cv::Scalar(RIGHT_VALUE, 2 * RIGHT_VALUE, 3 * RIGHT_VALUE));
        return image;
    }

    // Écrit l'image comme le ferait l'assemblage : bloc par bloc, avec le writer partagé.
    void writeTiledImage(const fs::path& path, const cv::Mat& image,
                         const std::vector<std::uint8_t>& iccProfile = {}) {
        IONs::TiledTiffWriterClass writer;
        writer.setIccProfile(iccProfile);
        std::string errorMessage;
        ASSERT_TRUE(writer.open(path, image.size(), image.type(), errorMessage)) << errorMessage;
        for (int blockX = 0; blockX < image.cols; blockX += DataNs::BLOCK_SIZE) {
            const cv::Rect blockRect(blockX, 0, std::min(DataNs::BLOCK_SIZE, image.cols - blockX), image.rows);
            ASSERT_TRUE(writer.writeBlock(blockRect.tl(), image(blockRect), errorMessage)) << errorMessage;
        }
        ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    }

    DataNs::Mosaic makeMosaic(const fs::path& directory, int imageType) {
        DataNs::Mosaic mosaic;
        mosaic.imagePath = directory / "mosaic_image.tif";
        mosaic.canvasSize = testCanvasSize();
        writeTiledImage(mosaic.imagePath, makeReferenceImage(imageType));
        return mosaic;
    }

    void configureOutputDirectory(StepsNs::ExportStepClass& step, const fs::path& directory) {
        const Json config = {{"name", "export"},
                             {"parameters", Json::array({Json{{"valueType", "string"},
                                                               {"name", "outputDirectory"},
                                                               {"value", directory.u8string()}}})}};
        step.importConfig(config);
    }

    void configureOutput(StepsNs::ExportStepClass& step, const fs::path& directory, const std::string& filename) {
        Json parameters = Json::array({Json{{"valueType", "string"},
                                            {"name", "outputDirectory"},
                                            {"value", directory.u8string()}}});
        if (!filename.empty()) {
            parameters.push_back(Json{{"valueType", "string"},
                                      {"name", "filename"},
                                      {"value", filename}});
        }
        const Json config = {{"name", "export"}, {"parameters", parameters}};
        step.importConfig(config);
    }

    std::vector<std::string> fileNames(const fs::path& directory) {
        std::vector<std::string> names;
        for (const fs::directory_entry& entry : fs::directory_iterator(directory))
            names.push_back(entry.path().filename().string());
        return names;
    }

    void configureCacheRemoval(StepsNs::ExportStepClass& step, const fs::path& directory, bool remove) {
        const Json config = {{"name", "export"},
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
        // `fusion` écrit dans <cacheDirectory>/mosaic et y dépose DataNs::MOSAIC_CACHE_MARKER, et removeMosaicCache
        // ne reconnaît un cache qu’à ce marqueur : la fixture doit donc le reproduire, sinon elle testerait autre
        // chose.
        fs::path fusionDirectory = temporaryDirectory.path / "cache" / "mosaic";
        fs::path outputDirectory = temporaryDirectory.path / "output";
        StepNs::DataStoreClass dataStore;
        StepsNs::ExportStepClass step;

        explicit ExportFixture(int imageType) {
            dataStore.replace("mosaic", makeMosaic(fusionDirectory, imageType));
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

TEST(ExportStepTest, PublishesOnlyTheMosaicImage) {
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
    EXPECT_EQ(fileNames(fixture.outputDirectory), std::vector<std::string>{"mosaic.tif"});
    // La sortie de l'assemblage reste en place : l'export peut être refait sans refaire l'assemblage.
    EXPECT_TRUE(fs::exists(fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath));
}

TEST(ExportStepTest, IncrementsFilenameWhenFileAlreadyExists) {
    ExportFixture fixture(CV_16UC3);
    fs::create_directories(fixture.outputDirectory);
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
    const std::vector<std::string> expectedNames = {"mosaic (1).tif", "mosaic.tif"};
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
    fs::create_directories(fixture.outputDirectory);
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

    fs::remove(fixture.step.getOutput().imagePath);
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
    EXPECT_FALSE(fs::exists(fixture.outputDirectory / "mosaic.tif"));
}

// final-verification lit le fichier publié dans le DataStore ; après un échec, il n'y reste rien d'un run précédent.
TEST(ExportStepTest, PublishesTheExportedFileForLaterSteps) {
    ExportFixture fixture(CV_16UC3);
    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    const auto& exported = fixture.dataStore.get<DataNs::ExportedImage>(StepsNs::EXPORTED_IMAGE_KEY);
    EXPECT_EQ(exported.path, fixture.outputDirectory / "mosaic.tif");
    EXPECT_EQ(exported.format, "tiff");

    fs::remove(fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath);
    EXPECT_FALSE(fixture.step.execute());
    EXPECT_TRUE(fixture.dataStore.get<DataNs::ExportedImage>(StepsNs::EXPORTED_IMAGE_KEY).path.empty());
}

TEST(ExportStepTest, RejectsAnImageThatIsNotRgb16) {
    ExportFixture fixture(CV_16UC1);

    EXPECT_FALSE(fixture.step.execute());
    EXPECT_NE(fixture.step.getResult().value("error", "").find("16-bit RGB"), std::string::npos);
    EXPECT_FALSE(fs::exists(fixture.outputDirectory / "mosaic.tif"));
}

TEST(ExportStepTest, ReportsAMissingMosaicImage) {
    ExportFixture fixture(CV_16UC3);
    fs::remove(fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath);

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
    EXPECT_TRUE(fingerprint.at("exists").get<bool>());
}

TEST(ExportStepTest, PublishesBaselineJpegWhenFilenameIsJpg) {
    ExportFixture fixture(CV_16UC3);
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

    void configureJpegCacheRemoval(StepsNs::ExportStepClass& step, const fs::path& directory,
                                   const std::string& filename, bool remove) {
        const Json config = {{"name", "export"},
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

    std::vector<std::uint8_t> readFileBytes(const fs::path& path) {
        std::ifstream input(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

    void writeWideSplitTiff(const fs::path& path, const cv::Size& canvasSize, int splitX) {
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
    const fs::path sourceTiff = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;
    const fs::path jpegPath = fixture.outputDirectory / "cropped_region.jpg";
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
    const fs::path sourceTiff = temporaryDirectory.path / "source.tif";
    const fs::path outputTiff = temporaryDirectory.path / "export_8bit.tif";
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
    const fs::path sourceTiff = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;
    const fs::path outputTiff = fixture.outputDirectory / "cropped_region_8bit.tif";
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
    const fs::path sourceTiff = temporaryDirectory.path / "source.tif";
    const cv::Mat sourceImage = makeReferenceImage(CV_16UC3);
    writeTiledImage(sourceTiff, sourceImage, makeTestIccProfile());

    const fs::path aliasedOutput = temporaryDirectory.path / "." / "source.tif";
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
    const fs::path mosaicImage = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

    EXPECT_FALSE(fixture.step.getResult().contains("removedMosaicCacheFiles"));
    EXPECT_TRUE(fs::exists(mosaicImage));
    EXPECT_TRUE(fs::exists(fixture.outputDirectory / "mosaic.jpg"));
}

TEST(ExportStepTest, PreservesIccProfileInBaselineJpeg) {
    TemporaryDirectoryClass temporaryDirectory;
    const fs::path sourceTiff = temporaryDirectory.path / "with_icc.tif";
    const fs::path jpegPath = temporaryDirectory.path / "with_icc.jpg";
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
    const fs::path sourceTiff = temporaryDirectory.path / "wide.tif";
    const fs::path jpegPath = temporaryDirectory.path / "wide.jpg";
    const int splitX = DataNs::BLOCK_SIZE * WIDE_SPLIT_BLOCK_INDEX;
    writeWideSplitTiff(sourceTiff, {WIDE_CANVAS_WIDTH, WIDE_CANVAS_HEIGHT}, splitX);

    std::string errorMessage;
    ASSERT_TRUE(StepsNs::exportTiffRegionToBaselineJpeg(sourceTiff, {}, jpegPath, errorMessage)) << errorMessage;

    const cv::Mat published = IONs::readImage(jpegPath, cv::IMREAD_COLOR);
    ASSERT_FALSE(published.empty());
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
    const fs::path mosaicImage = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;
    ASSERT_TRUE(fs::exists(mosaicImage));

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

    EXPECT_EQ(fixture.step.getResult().value("removedMosaicCacheFiles", -1), 1);
    EXPECT_FALSE(fs::exists(mosaicImage));
    EXPECT_FALSE(fs::exists(fixture.fusionDirectory));   // il ne restait que ce fichier
    // L'export, lui, est bien là : c'est tout l'intérêt.
    EXPECT_TRUE(fs::exists(fixture.step.getOutput().imagePath));
    EXPECT_EQ(fileNames(fixture.outputDirectory), std::vector<std::string>{"mosaic.tif"});
}

namespace {

    // Une mosaïque sans le marqueur de fusion (checkpoint d'une version où fusion écrivait dans un dossier choisi
    // par l'utilisateur) n'est pas un cache : ce sont ses fichiers, et « libérer le cache » n'a pas à les effacer,
    // ni à supprimer leur dossier — quel que soit le nom de ce dossier.
    void expectMosaicKeptIn(const std::string& folderName) {
        TemporaryDirectoryClass temporaryDirectory;
        const fs::path chosenByTheUser = temporaryDirectory.path / folderName;
        const fs::path outputDirectory = temporaryDirectory.path / "output";
        StepNs::DataStoreClass dataStore;
        dataStore.replace("mosaic", makeMosaic(chosenByTheUser, CV_16UC3));
        StepsNs::ExportStepClass step;
        step.setDataStore(dataStore);
        configureCacheRemoval(step, outputDirectory, true);
        const fs::path mosaicImage = dataStore.get<DataNs::Mosaic>("mosaic").imagePath;
        ASSERT_TRUE(fs::exists(mosaicImage));

        ASSERT_TRUE(step.execute()) << step.getResult().dump();

        EXPECT_EQ(step.getResult().value("removedMosaicCacheFiles", -1), 0);
        EXPECT_TRUE(fs::exists(mosaicImage));
        EXPECT_TRUE(fs::exists(chosenByTheUser));
        EXPECT_TRUE(fs::exists(step.getOutput().imagePath));   // l'export, lui, a bien eu lieu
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
    const fs::path mosaicImage = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

    EXPECT_TRUE(fs::exists(mosaicImage));
    EXPECT_FALSE(fixture.step.getResult().contains("removedMosaicCacheFiles"));
}

// Le paramètre posé à faux explicitement se comporte comme le défaut.
TEST(ExportStepTest, KeepsTheMosaicCacheWhenTheParameterIsFalse) {
    ExportFixture fixture(CV_16UC3);
    configureCacheRemoval(fixture.step, fixture.outputDirectory, false);
    const fs::path mosaicImage = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();

    // Le résultat ne porte la clé que lorsqu'une suppression a été demandée.
    EXPECT_FALSE(fixture.step.getResult().contains("removedMosaicCacheFiles"));
    EXPECT_TRUE(fs::exists(mosaicImage));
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

    void configureParameters(StepsNs::ExportStepClass& step, const fs::path& directory, const Json& parameters) {
        Json all = Json::array({Json{{"valueType", "string"}, {"name", "outputDirectory"}, {"value", directory.u8string()}}});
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

    PhotoshopTestNs::Document parsePhotoshop(const fs::path& path) {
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
        return step.getOutput().imagePath.filename().u8string();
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
    EXPECT_FALSE(fs::exists(fixture.outputDirectory / "mosaic.psb"));
}

// Un format inconnu est refusé avant de créer quoi que ce soit.
TEST(ExportStepTest, RejectsAnUnknownOutputFormat) {
    ExportFixture fixture(CV_16UC3);
    configureParameters(fixture.step, fixture.outputDirectory, Json::array({stringParameter("format", "webp")}));

    EXPECT_FALSE(fixture.step.execute());
    EXPECT_EQ(fixture.step.getResult().value("error", ""), "unsupported export format 'webp'");
    EXPECT_FALSE(fs::exists(fixture.outputDirectory));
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
    const fs::path mosaicImage = fixture.dataStore.get<DataNs::Mosaic>("mosaic").imagePath;

    ASSERT_TRUE(fixture.step.execute()) << fixture.step.getResult().dump();
    EXPECT_GE(fixture.step.getResult().value("removedMosaicCacheFiles", -1), 1);
    EXPECT_FALSE(fs::exists(mosaicImage));
    EXPECT_TRUE(fs::exists(fixture.outputDirectory / "mosaic.psd"));
}
