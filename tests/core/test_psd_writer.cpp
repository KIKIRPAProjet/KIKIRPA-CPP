// tests/core/test_psd_writer.cpp
#include "core/io/psd_writer.h"

#include "core/data/tile.h"
#include "core/io/tiled_tiff_writer.h"
#include "photoshop_test_reader.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace {

    // Deux colonnes et trois rangées de blocs TIFF : les bandes de lecture franchissent des bords de blocs.
    constexpr int SCENE_WIDTH = 700;
    constexpr int SCENE_HEIGHT = 1100;
    // Identifiants non contigus, comme ceux d'une grille dont des cases sont vides.
    constexpr int LEFT_TILE_ID = 5;
    constexpr int RIGHT_TILE_ID = 9;
    constexpr int EMPTY_TILE_ID = 12;
    // Couture oblique : x < SEAM_START + y / SEAM_SLOPE appartient à la tuile de gauche.
    constexpr int SEAM_START = 300;
    constexpr int SEAM_SLOPE = 4;
    // Coin sans pixel valide (hors de l'œuvre), en haut à droite.
    constexpr int HOLE_X = 600;
    constexpr int HOLE_HEIGHT = 50;
    constexpr int MASK_VALID = 255;
    constexpr int SAMPLE_STEP_X = 37;
    constexpr int SAMPLE_STEP_Y = 11;
    constexpr int SAMPLE_MODULO = 60000;
    constexpr int BLUE_BASE = 1000;
    constexpr double ALPHA_SCALE = 257.0;   // 255 -> 65535
    constexpr std::size_t ODD_ICC_SIZE = 131;
    constexpr int CROP_X = 100;
    constexpr int CROP_Y = 400;
    constexpr int CROP_WIDTH = 450;
    constexpr int CROP_HEIGHT = 500;
    constexpr int OVERSIZED_PSD_SIDE = 30001;
    constexpr int PASSES_PER_LAYER = 4 * 2 + 3;   // 4 canaux x (provenance, masque) + 3 canaux x image
    constexpr int SCAN_AND_COMPOSITE_PASSES = 2 + 3;

    class TemporaryDirectoryClass {
        public:
            TemporaryDirectoryClass() {
                const auto uniqueValue = std::chrono::steady_clock::now().time_since_epoch().count();
                path = fs::temp_directory_path() / ("kikirpa-psd-" + std::to_string(uniqueValue));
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

    struct Scene {
        cv::Mat image;        // RGB 16 bits, une valeur différente par pixel et par canal
        cv::Mat provenance;   // identifiant de tuile, 16 bits
        cv::Mat mask;         // 255 : pixel valide
    };

    Scene makeScene() {
        Scene scene{cv::Mat(SCENE_HEIGHT, SCENE_WIDTH, CV_16UC3), cv::Mat(SCENE_HEIGHT, SCENE_WIDTH, CV_16UC1),
                    cv::Mat(SCENE_HEIGHT, SCENE_WIDTH, CV_8UC1, cv::Scalar(MASK_VALID))};
        for (int y = 0; y < SCENE_HEIGHT; ++y) {
            for (int x = 0; x < SCENE_WIDTH; ++x) {
                scene.image.at<cv::Vec3w>(y, x) = {static_cast<std::uint16_t>((x * SAMPLE_STEP_X + y) % SAMPLE_MODULO + 1),
                                                   static_cast<std::uint16_t>((x + y * SAMPLE_STEP_Y) % SAMPLE_MODULO + 1),
                                                   static_cast<std::uint16_t>(BLUE_BASE + x)};
                scene.provenance.at<std::uint16_t>(y, x) =
                    x < SEAM_START + y / SEAM_SLOPE ? LEFT_TILE_ID : RIGHT_TILE_ID;
            }
        }
        scene.mask(cv::Rect(HOLE_X, 0, SCENE_WIDTH - HOLE_X, HOLE_HEIGHT)).setTo(0);
        return scene;
    }

    // Écrit le TIFF comme `fusion` : bloc par bloc, avec le writer partagé.
    void writeTiled(const fs::path& path, const cv::Mat& image, const std::vector<std::uint8_t>& iccProfile = {}) {
        IONs::TiledTiffWriterClass writer;
        writer.setIccProfile(iccProfile);
        std::string errorMessage;
        ASSERT_TRUE(writer.open(path, image.size(), image.type(), errorMessage)) << errorMessage;
        for (int y = 0; y < image.rows; y += DataNs::BLOCK_SIZE) {
            for (int x = 0; x < image.cols; x += DataNs::BLOCK_SIZE) {
                const cv::Rect block(x, y, std::min(DataNs::BLOCK_SIZE, image.cols - x),
                                     std::min(DataNs::BLOCK_SIZE, image.rows - y));
                ASSERT_TRUE(writer.writeBlock(block.tl(), image(block), errorMessage)) << errorMessage;
            }
        }
        ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    }

    std::vector<std::uint8_t> makeIccProfile() {
        std::vector<std::uint8_t> profile(ODD_ICC_SIZE);
        for (std::size_t index = 0; index < profile.size(); ++index) profile[index] = static_cast<std::uint8_t>(index * 3);
        return profile;
    }

    struct PsdFixture {
        TemporaryDirectoryClass directory;
        Scene scene = makeScene();
        fs::path imagePath = directory.path / "mosaic_image.tif";
        fs::path provenancePath = directory.path / "mosaic_provenance.tif";
        fs::path maskPath = directory.path / "mosaic_mask.tif";

        explicit PsdFixture(const std::vector<std::uint8_t>& iccProfile = {}) {
            writeTiled(imagePath, scene.image, iccProfile);
            writeTiled(provenancePath, scene.provenance);
            writeTiled(maskPath, scene.mask);
        }

        IONs::PhotoshopExportRequest request(const std::string& fileName, bool isLargeDocument) const {
            IONs::PhotoshopExportRequest result;
            result.sourceTiffPath = imagePath;
            result.region = cv::Rect(0, 0, SCENE_WIDTH, SCENE_HEIGHT);
            result.provenanceTiffPath = provenancePath;
            result.maskTiffPath = maskPath;
            result.layers = {{LEFT_TILE_ID, "left.tif"}, {RIGHT_TILE_ID, "right.tif"}, {EMPTY_TILE_ID, "empty.tif"}};
            result.destinationPath = directory.path / fileName;
            result.isLargeDocument = isLargeDocument;
            return result;
        }
    };

    std::vector<std::uint16_t> planeOf(const cv::Mat& singleChannel) {
        const cv::Mat continuous = singleChannel.clone();
        return {continuous.ptr<std::uint16_t>(0), continuous.ptr<std::uint16_t>(0) + continuous.total()};
    }

    PhotoshopTestNs::Document writeAndParse(const IONs::PhotoshopExportRequest& request) {
        std::string errorMessage;
        EXPECT_TRUE(IONs::writePhotoshopDocument(request, errorMessage)) << errorMessage;
        PhotoshopTestNs::Document document;
        EXPECT_TRUE(PhotoshopTestNs::parse(PhotoshopTestNs::readFile(request.destinationPath), document, errorMessage))
            << errorMessage;
        return document;
    }

    void expectHeader(const PhotoshopTestNs::Document& document, const IONs::PhotoshopExportRequest& request) {
        EXPECT_EQ(document.version, request.isLargeDocument ? 2 : 1);
        EXPECT_EQ(document.width, static_cast<std::uint32_t>(request.region.width));
        EXPECT_EQ(document.height, static_cast<std::uint32_t>(request.region.height));
        EXPECT_EQ(document.channelCount, 3);
        EXPECT_EQ(document.depth, 16);
        EXPECT_EQ(document.colorMode, 3);   // RGB
    }

    void expectComposite(const PhotoshopTestNs::Document& document, const cv::Mat& image) {
        std::vector<cv::Mat> channels;
        cv::split(image, channels);
        for (int channel = 0; channel < PhotoshopTestNs::RGB_CHANNEL_COUNT; ++channel)
            EXPECT_TRUE(document.composite[channel] == planeOf(channels[channel])) << "composite channel " << channel;
    }

    // Un calque : la boîte englobante des pixels valides que la provenance donne à sa tuile, leurs couleurs exactes,
    // et une transparence totale partout ailleurs dans la boîte.
    void expectLayer(const PhotoshopTestNs::Layer& layer, const Scene& scene, const cv::Rect& region, int tileId) {
        const cv::Mat assigned = (scene.provenance(region) == tileId) & (scene.mask(region) != 0);
        std::vector<cv::Point> points;
        cv::findNonZero(assigned, points);
        const cv::Rect bounds = cv::boundingRect(points);
        EXPECT_EQ(cv::Rect(layer.left, layer.top, layer.right - layer.left, layer.bottom - layer.top), bounds);
        ASSERT_EQ(layer.channelIds, (std::vector<std::int16_t>{0, 1, 2, -1}));
        ASSERT_EQ(layer.channels.size(), 4U);
        std::vector<cv::Mat> channels;
        cv::split(scene.image(region)(bounds), channels);
        const cv::Mat outside = assigned(bounds) == 0;
        for (int channel = 0; channel < PhotoshopTestNs::RGB_CHANNEL_COUNT; ++channel) {
            channels[channel].setTo(0, outside);
            EXPECT_TRUE(layer.channels[channel] == planeOf(channels[channel])) << "layer channel " << channel;
        }
        cv::Mat alpha;
        assigned(bounds).convertTo(alpha, CV_16U, ALPHA_SCALE);
        EXPECT_TRUE(layer.channels[3] == planeOf(alpha)) << "layer alpha";
    }

    void expectLayeredDocument(const PsdFixture& fixture, const IONs::PhotoshopExportRequest& request) {
        const PhotoshopTestNs::Document document = writeAndParse(request);
        expectHeader(document, request);
        expectComposite(document, fixture.scene.image(request.region));
        // La tuile sans pixel retenu ne donne pas de calque.
        ASSERT_EQ(document.layers.size(), 2U);
        EXPECT_EQ(document.layers[0].unicodeName, u"left.tif");
        EXPECT_EQ(document.layers[1].unicodeName, u"right.tif");
        expectLayer(document.layers[0], fixture.scene, request.region, LEFT_TILE_ID);
        expectLayer(document.layers[1], fixture.scene, request.region, RIGHT_TILE_ID);
    }

    bool hasTemporaryFile(const fs::path& directory) {
        return std::any_of(fs::directory_iterator(directory), fs::directory_iterator(),
                           [](const fs::directory_entry& entry) { return entry.path().extension() == ".tmp"; });
    }

    void expectRejected(const IONs::PhotoshopExportRequest& request, const std::string& expectedError) {
        std::string errorMessage;
        EXPECT_FALSE(IONs::writePhotoshopDocument(request, errorMessage));
        EXPECT_NE(errorMessage.find(expectedError), std::string::npos) << errorMessage;
        EXPECT_FALSE(fs::exists(request.destinationPath));
        EXPECT_FALSE(hasTemporaryFile(request.destinationPath.parent_path()));
    }

}

TEST(PsdWriterTest, LayeredPsdKeepsEveryPixelAndFollowsTheSeams) {
    const PsdFixture fixture;
    expectLayeredDocument(fixture, fixture.request("mosaic.psd", false));
}

TEST(PsdWriterTest, LayeredPsbKeepsEveryPixelAndFollowsTheSeams) {
    const PsdFixture fixture;
    expectLayeredDocument(fixture, fixture.request("mosaic.psb", true));
}

// Région recadrée qui ne tombe pas sur la grille des blocs : boîtes des calques et composite dans son repère.
TEST(PsdWriterTest, ExportsACroppedRegion) {
    const PsdFixture fixture;
    IONs::PhotoshopExportRequest request = fixture.request("crop.psb", true);
    request.region = cv::Rect(CROP_X, CROP_Y, CROP_WIDTH, CROP_HEIGHT);
    expectLayeredDocument(fixture, request);
}

TEST(PsdWriterTest, FlattenedDocumentHasOnlyTheComposite) {
    const PsdFixture fixture;
    for (const bool isLarge : {false, true}) {
        IONs::PhotoshopExportRequest request = fixture.request(isLarge ? "flat.psb" : "flat.psd", isLarge);
        request.splitLayers = false;
        const PhotoshopTestNs::Document document = writeAndParse(request);
        expectHeader(document, request);
        EXPECT_FALSE(document.hasLayerSection);
        expectComposite(document, fixture.scene.image);
    }
}

// Profil de taille impaire : la ressource est complétée d'un octet, compté une seule fois dans la section.
TEST(PsdWriterTest, KeepsTheIccProfile) {
    const std::vector<std::uint8_t> iccProfile = makeIccProfile();
    const PsdFixture fixture(iccProfile);
    for (const bool isLarge : {false, true}) {
        const PhotoshopTestNs::Document document = writeAndParse(fixture.request(isLarge ? "icc.psb" : "icc.psd", isLarge));
        EXPECT_EQ(document.iccProfile, iccProfile);
        ASSERT_EQ(document.layers.size(), 2U);
    }
}

// Le nom Unicode garde les accents ; le nom Pascal de secours, lu par les logiciels qui ignorent le bloc `luni`, est
// en ASCII, un caractère par caractère d'origine.
TEST(PsdWriterTest, KeepsUnicodeLayerNamesAndWritesAsciiPascalNames) {
    const PsdFixture fixture;
    IONs::PhotoshopExportRequest request = fixture.request("names.psd", false);
    request.layers = {{LEFT_TILE_ID, "Fa\xc3\xa7" "ade \xc3\xa9t\xc3\xa9.tif"}, {RIGHT_TILE_ID, "\xf0\x9f\x96\xbc.tif"}};
    const PhotoshopTestNs::Document document = writeAndParse(request);
    ASSERT_EQ(document.layers.size(), 2U);
    EXPECT_EQ(document.layers[0].unicodeName, u"Façade été.tif");
    EXPECT_EQ(document.layers[0].pascalName, "Fa_ade _t_.tif");
    EXPECT_EQ(document.layers[1].unicodeName, u"\U0001F5BC.tif");   // paire de substitution UTF-16
    EXPECT_EQ(document.layers[1].pascalName, "_.tif");
}

// UTF-8 invalide : une demi-paire UTF-16 encodée (ED A0 80 = U+D800) ou un encodage trop long (C0 80) ne passe
// jamais dans `luni` ; chaque octet fautif devient un caractère de remplacement, et un `_` dans le nom Pascal.
TEST(PsdWriterTest, ReplacesInvalidUtf8InLayerNames) {
    const PsdFixture fixture;
    IONs::PhotoshopExportRequest request = fixture.request("invalid.psd", false);
    request.layers = {{LEFT_TILE_ID, "a\xED\xA0\x80" "b"}, {RIGHT_TILE_ID, "c\xC0\x80" "d"}};
    const PhotoshopTestNs::Document document = writeAndParse(request);
    ASSERT_EQ(document.layers.size(), 2U);
    EXPECT_EQ(document.layers[0].unicodeName, u"a\uFFFD\uFFFD\uFFFDb");
    EXPECT_EQ(document.layers[0].pascalName, "a___b");
    EXPECT_EQ(document.layers[1].unicodeName, u"c\uFFFD\uFFFDd");
    EXPECT_EQ(document.layers[1].pascalName, "c__d");
}

TEST(PsdWriterTest, RejectsAProvenanceWithAnUnknownTileId) {
    const PsdFixture fixture;
    IONs::PhotoshopExportRequest request = fixture.request("unknown.psd", false);
    request.layers = {{LEFT_TILE_ID, "left.tif"}};
    expectRejected(request, "unknown tile ID 9");
}

TEST(PsdWriterTest, RejectsLayerMapsOfAnotherSize) {
    const PsdFixture fixture;
    const fs::path smallMask = fixture.directory.path / "small_mask.tif";
    writeTiled(smallMask, fixture.scene.mask(cv::Rect(0, 0, SCENE_WIDTH, DataNs::BLOCK_SIZE)));
    IONs::PhotoshopExportRequest request = fixture.request("small.psd", false);
    request.maskTiffPath = smallMask;
    expectRejected(request, "dimensions must match");
}

TEST(PsdWriterTest, RejectsAPsdLargerThanTheFormatAllows) {
    const PsdFixture fixture;
    IONs::PhotoshopExportRequest request = fixture.request("large.psd", false);
    request.region = cv::Rect(0, 0, OVERSIZED_PSD_SIDE, 1);
    expectRejected(request, "cannot exceed 30000 pixels");
}

// Chaque bloc TIFF n'est décodé qu'un nombre fixe de fois par passe, quelle que soit la hauteur de l'image : une
// passe pour les boîtes englobantes, 4 canaux par calque, 3 plans pour le composite.
TEST(PsdWriterTest, DecodesEachSourceBlockABoundedNumberOfTimes) {
    const PsdFixture fixture;
    std::string errorMessage;
    IONs::PhotoshopWriteStatistics statistics;
    ASSERT_TRUE(IONs::writePhotoshopDocument(fixture.request("count.psb", true), errorMessage, &statistics))
        << errorMessage;
    const int blocksPerImage = ((SCENE_WIDTH - 1) / DataNs::BLOCK_SIZE + 1) * ((SCENE_HEIGHT - 1) / DataNs::BLOCK_SIZE + 1);
    const int layerCount = 2;
    EXPECT_GT(statistics.tileDecodeCount, 0U);
    EXPECT_LE(statistics.tileDecodeCount,
              static_cast<std::uint64_t>(blocksPerImage * (SCAN_AND_COMPOSITE_PASSES + layerCount * PASSES_PER_LAYER)));
}

// La fenêtre d'export choisit un nom libre, puis demande de ne rien écraser : un fichier apparu entre-temps reste.
TEST(PsdWriterTest, DoesNotReplaceAnExistingDestinationWhenAsked) {
    const PsdFixture fixture;
    IONs::PhotoshopExportRequest request = fixture.request("taken.psd", false);
    std::ofstream(request.destinationPath, std::ios::binary) << "already here";
    request.replaceExisting = false;
    std::string errorMessage;
    EXPECT_FALSE(IONs::writePhotoshopDocument(request, errorMessage));
    EXPECT_NE(errorMessage.find("already exists"), std::string::npos) << errorMessage;
    EXPECT_EQ(PhotoshopTestNs::readFile(request.destinationPath).size(), std::string("already here").size());
    EXPECT_FALSE(hasTemporaryFile(fixture.directory.path));

    request.replaceExisting = true;
    ASSERT_TRUE(IONs::writePhotoshopDocument(request, errorMessage)) << errorMessage;
    PhotoshopTestNs::Document document;
    EXPECT_TRUE(PhotoshopTestNs::parse(PhotoshopTestNs::readFile(request.destinationPath), document, errorMessage))
        << errorMessage;
}
