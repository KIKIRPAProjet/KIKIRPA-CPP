// tests/steps/test_fusion_step.cpp
#include "steps/fusion_step.h"

#include "algorithms/seamline/graph_cut/image_pretreatment.h"
#include "core/data/algorithm_types.h"
#include "core/data/mosaic_corners.h"
#include "core/data/tile.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/pyramidal_tiff_writer.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"
#include "core/pipeline/pipeline_builder.h"
#include "core/step/data_store.h"
#include "steps/export_step.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;
using Json = StepsNs::Json;

namespace {

    // Deux tuiles de 64 × 48 côte à côte, la seconde décalée de 40 pixels : la couture passe à x = 50.
    constexpr int SMALL_TILE_WIDTH = 64;
    constexpr int SMALL_TILE_HEIGHT = 48;
    constexpr int SMALL_TILE_SHIFT = 40;
    constexpr int SMALL_SEAM_X = 50;
    // Deux tuiles de 400 × 600, la seconde décalée de 300 : mosaïque de 700 × 600, soit 2 × 2 blocs dont des bords.
    constexpr int LARGE_TILE_WIDTH = 400;
    constexpr int LARGE_TILE_HEIGHT = 600;
    constexpr int LARGE_TILE_SHIFT = 300;
    constexpr int LARGE_SEAM_X = 350;
    constexpr int LARGE_BLOCK_COUNT = 4;
    // Identifiants volontairement différents des indices dans `tiles`.
    constexpr int LEFT_TILE_ID = 5;
    constexpr int RIGHT_TILE_ID = 9;
    constexpr int SEAM_REGRESSION_TILE_SIZE = 200;
    constexpr int SEAM_REGRESSION_BOUNDARY = SEAM_REGRESSION_TILE_SIZE / 2;
    constexpr int SEAM_REGRESSION_LUMINANCE_A = 10000;
    constexpr int SEAM_REGRESSION_LUMINANCE_B = 20000;
    constexpr int SEAM_REGRESSION_LUMINANCE_C = 30000;
    constexpr int NORMALIZATION_ROW_WITH_ZERO_WEIGHT = 123;
    constexpr int NORMALIZATION_ROW_AFTER_ZERO_WEIGHT = 124;
    // Valeurs des pixels d'une tuile : R = 1000 (id + 1), G = 10 y + 2, B = 10 x + 1. Le TIFF pyramidal les garde
    // dans cet ordre, celui qu'il déclare (core/io/pyramid_cache.h), et la mosaïque aussi.
    constexpr int COORDINATE_FACTOR = 10;
    constexpr int TILE_ID_FACTOR = 1000;
    constexpr int VALID_PIXEL = 255;
    constexpr double LEFT_GAIN = 2.0;
    constexpr int EIGHT_BIT_VALUE = 120;
    constexpr int EIGHT_TO_SIXTEEN_BIT_FACTOR = 257;
    // Translation commune qui rend toutes les positions négatives.
    constexpr double NEGATIVE_OFFSET_X = -1000.0;
    constexpr double NEGATIVE_OFFSET_Y = -20.0;
    // Origine fractionnaire et négative de l'audit (QW4) : floor(-12,005) = -13 laissait la colonne 0 vide.
    constexpr double FRACTIONAL_OFFSET_X = -12.005;
    constexpr double FRACTIONAL_OFFSET_Y = -20.4;

    class TemporaryDirectoryClass {
        public:
            TemporaryDirectoryClass() {
                const auto uniqueValue = std::chrono::steady_clock::now().time_since_epoch().count();
                path = fs::temp_directory_path() / ("kikirpa-fusion-test-" + std::to_string(uniqueValue));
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

    std::uint16_t toPixelValue(int value) { return static_cast<std::uint16_t>(value); }

    // Pixel attendu dans la mosaïque (RGB) pour le pixel (x, y) de la tuile `tileId`.
    cv::Vec3w expectedRgb(int tileId, int tileX, int tileY) {
        return {toPixelValue(TILE_ID_FACTOR * (tileId + 1)), toPixelValue(COORDINATE_FACTOR * tileY + 2),
                toPixelValue(COORDINATE_FACTOR * tileX + 1)};
    }

    // Contenu du TIFF pyramidal, donc déjà en RGB : c'est le cache d'import qui convertit l'ordre BGR de
    // cv::imread, une fois, à l'écriture. fusion n'a plus d'échange à faire et recopie ces valeurs telles quelles.
    cv::Mat makePatternImage(int tileId, cv::Size size) {
        cv::Mat image(size, CV_16UC3);
        for (int row = 0; row < size.height; ++row)
            for (int column = 0; column < size.width; ++column)
                image.at<cv::Vec3w>(row, column) = expectedRgb(tileId, column, row);
        return image;
    }

    // Nom d'import (_C<colonne>_R<ligne>) de la tuile de la ligne 0 ; son identifiant de position est "r00_c0N".
    std::string tileStem(int column) { return "tile_C0" + std::to_string(column) + "_R00"; }

    // Tuile comme après l'import : TIFF pyramidal écrit, fiche sans pixel. L'image source n'a pas besoin d'exister.
    std::shared_ptr<DataNs::TileClass> makeTile(const fs::path& directory, int tileId, int column, const cv::Mat& image) {
        const fs::path tiffPath = directory / (tileStem(column) + "_pyramid.tif");
        std::string errorMessage;
        if (!IONs::createPyramidalTiledTiff(image, tiffPath, errorMessage)) throw std::runtime_error(errorMessage);
        return std::make_shared<DataNs::TileClass>(tileId, directory / (tileStem(column) + ".tif"), tiffPath,
                                                   image.cols, image.rows, image.type());
    }

    // Territoire rectangulaire, avec le contour que donnerait findContours (sommets sur les pixels du bord).
    DataNs::TileTerritory makeRectangleTerritory(int tileIndex, const cv::Rect& rectangle) {
        const int right = rectangle.x + rectangle.width - 1;
        const int bottom = rectangle.y + rectangle.height - 1;
        return {tileIndex, {{{rectangle.x, rectangle.y}, {right, rectangle.y}, {right, bottom}, {rectangle.x, bottom}}}, {{}}};
    }

    struct TwoTileScene {
        cv::Size tileSize;
        int shift = 0;      // décalage de la tuile de droite
        int seamX = 0;      // première colonne de la tuile de droite dans la mosaïque
        cv::Point2d origin; // position de la tuile de gauche
    };

    TwoTileScene smallScene() { return {{SMALL_TILE_WIDTH, SMALL_TILE_HEIGHT}, SMALL_TILE_SHIFT, SMALL_SEAM_X, {0, 0}}; }

    // Remplit le DataStore comme le feraient import, absolute-pos et graphcut.
    void fillTwoTileStore(StepNs::DataStoreClass& dataStore, const fs::path& tileDirectory, const TwoTileScene& scene) {
        dataStore.replace("tiles", DataNs::TileList{
                                       makeTile(tileDirectory, LEFT_TILE_ID, 0, makePatternImage(LEFT_TILE_ID, scene.tileSize)),
                                       makeTile(tileDirectory, RIGHT_TILE_ID, 1, makePatternImage(RIGHT_TILE_ID, scene.tileSize))});
        dataStore.replace("positions", std::vector<DataNs::TilePositionData>{
                                           {LEFT_TILE_ID, scene.origin, 0.0},
                                           {RIGHT_TILE_ID, scene.origin + cv::Point2d(scene.shift, 0), 0.0}});
        const int mosaicWidth = scene.shift + scene.tileSize.width;
        dataStore.replace("territories", std::vector<DataNs::TileTerritory>{
                                             makeRectangleTerritory(0, {0, 0, scene.seamX, scene.tileSize.height}),
                                             makeRectangleTerritory(1, {scene.seamX, 0, mosaicWidth - scene.seamX,
                                                                        scene.tileSize.height})});
    }

    StepsNs::FusionStepClass makeFusionStep(const fs::path& cacheDirectory, StepNs::DataStoreClass& dataStore) {
        StepsNs::FusionStepClass step;
        step.importConfig({{"name", "fusion"},
                           {"parameters", Json::array({Json{{"valueType", "string"}, {"name", "cacheDirectory"},
                                                            {"value", IONs::pathToUtf8(cacheDirectory)}}})}});
        step.setDataStore(dataStore);
        return step;
    }

    cv::Mat readImage(const fs::path& path, cv::Size size) {
        cv::Mat image;
        std::string errorMessage;
        if (!IONs::PyramidalTiffReaderClass(path).readRegion(0, cv::Rect({0, 0}, size), image, errorMessage))
            throw std::runtime_error(errorMessage);
        return image;
    }

    struct MosaicImages {
        cv::Mat imageRgb;
        cv::Mat provenance;
        cv::Mat mask;
    };

    MosaicImages readMosaic(const DataNs::Mosaic& mosaic) {
        return {readImage(mosaic.imagePath, mosaic.canvasSize), readImage(mosaic.provenancePath, mosaic.canvasSize),
                readImage(mosaic.maskPath, mosaic.canvasSize)};
    }

    bool areEqual(const cv::Mat& first, const cv::Mat& second) {
        return first.size() == second.size() && first.type() == second.type() &&
               cv::norm(first, second, cv::NORM_INF) == 0.0;
    }

    // Exécute fusion sur une scène à deux tuiles et relit la mosaïque produite.
    MosaicImages runTwoTileFusion(const fs::path& directory, const TwoTileScene& scene) {
        StepNs::DataStoreClass dataStore;
        fillTwoTileStore(dataStore, directory / "tiles", scene);
        StepsNs::FusionStepClass step = makeFusionStep(directory / "fusion", dataStore);
        if (!step.execute()) throw std::runtime_error(step.getResult().dump());
        return readMosaic(dataStore.get<DataNs::Mosaic>("mosaic"));
    }

}

// Hors de la bande de fondu, les pixels viennent de la tuile du territoire ; la provenance reste celle-ci partout.
TEST(FusionStepTest, TakesEachPixelFromTheTileOfItsTerritory) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", smallScene());
    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const DataNs::Mosaic& mosaic = dataStore.get<DataNs::Mosaic>("mosaic");
    EXPECT_EQ(mosaic.canvasSize, cv::Size(SMALL_TILE_SHIFT + SMALL_TILE_WIDTH, SMALL_TILE_HEIGHT));
    const MosaicImages images = readMosaic(mosaic);
    constexpr int ROW = 7;
    EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(ROW, 4), expectedRgb(LEFT_TILE_ID, 4, ROW));
    EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(ROW, 90), expectedRgb(RIGHT_TILE_ID, 90 - SMALL_TILE_SHIFT, ROW));
    EXPECT_EQ(images.provenance.at<std::uint16_t>(ROW, SMALL_SEAM_X - 1), LEFT_TILE_ID);
    EXPECT_EQ(images.provenance.at<std::uint16_t>(ROW, SMALL_SEAM_X), RIGHT_TILE_ID);
    EXPECT_EQ(cv::countNonZero(images.mask != VALID_PIXEL), 0);
    EXPECT_EQ(step.getOutput().value.imagePath, mosaic.imagePath);
}

TEST(FusionStepTest, BlendsLowFrequencyLuminanceAndKeepsFineDetailsFromEachTerritory) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    const TwoTileScene scene{{LARGE_TILE_WIDTH, LARGE_TILE_HEIGHT}, LARGE_TILE_SHIFT, LARGE_SEAM_X, {0, 0}};
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", scene);

    constexpr int LEFT_LUMINANCE = 10000;
    constexpr int RIGHT_LUMINANCE = 20000;
    constexpr int DETAIL_ROW = 100;
    constexpr int LEFT_DETAIL = 6000;
    constexpr int RIGHT_DETAIL = 6000;
    constexpr int DETAIL_TOLERANCE = 1000;
    cv::Mat leftImage(LARGE_TILE_HEIGHT, LARGE_TILE_WIDTH, CV_16UC3, cv::Scalar::all(LEFT_LUMINANCE));
    cv::Mat rightImage(LARGE_TILE_HEIGHT, LARGE_TILE_WIDTH, CV_16UC3, cv::Scalar::all(RIGHT_LUMINANCE));
    leftImage.at<cv::Vec3w>(DETAIL_ROW, LARGE_SEAM_X - 1) =
        cv::Vec3w(LEFT_LUMINANCE + LEFT_DETAIL, LEFT_LUMINANCE + LEFT_DETAIL, LEFT_LUMINANCE + LEFT_DETAIL);
    rightImage.at<cv::Vec3w>(DETAIL_ROW, LARGE_SEAM_X - LARGE_TILE_SHIFT) =
        cv::Vec3w(RIGHT_LUMINANCE + RIGHT_DETAIL, RIGHT_LUMINANCE + RIGHT_DETAIL,
                  RIGHT_LUMINANCE + RIGHT_DETAIL);
    const fs::path tileDirectory = temporaryDirectory.path / "tiles_with_details";
    dataStore.replace("tiles", DataNs::TileList{makeTile(tileDirectory, LEFT_TILE_ID, 0, leftImage),
                                                makeTile(tileDirectory, RIGHT_TILE_ID, 1, rightImage)});

    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const MosaicImages images = readMosaic(dataStore.get<DataNs::Mosaic>("mosaic"));

    constexpr int SMOOTH_ROW = 200;
    const cv::Vec3w& leftSeamPixel = images.imageRgb.at<cv::Vec3w>(SMOOTH_ROW, LARGE_SEAM_X - 1);
    const cv::Vec3w& rightSeamPixel = images.imageRgb.at<cv::Vec3w>(SMOOTH_ROW, LARGE_SEAM_X);
    for (int channel = 0; channel < 3; ++channel) {
        EXPECT_NEAR(leftSeamPixel[channel], (LEFT_LUMINANCE + RIGHT_LUMINANCE) / 2.0, 2);
        EXPECT_NEAR(rightSeamPixel[channel], (LEFT_LUMINANCE + RIGHT_LUMINANCE) / 2.0, 2);
        EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(SMOOTH_ROW, 300)[channel], LEFT_LUMINANCE);
        EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(SMOOTH_ROW, 400)[channel], RIGHT_LUMINANCE);
    }

    EXPECT_GT(images.imageRgb.at<cv::Vec3w>(DETAIL_ROW, LARGE_SEAM_X - 1)[0],
              images.imageRgb.at<cv::Vec3w>(DETAIL_ROW, LARGE_SEAM_X - 2)[0] + LEFT_DETAIL - DETAIL_TOLERANCE);
    EXPECT_GT(images.imageRgb.at<cv::Vec3w>(DETAIL_ROW, LARGE_SEAM_X)[0],
              images.imageRgb.at<cv::Vec3w>(DETAIL_ROW, LARGE_SEAM_X + 1)[0] + RIGHT_DETAIL - DETAIL_TOLERANCE);
    EXPECT_EQ(images.provenance.at<std::uint16_t>(DETAIL_ROW, LARGE_SEAM_X - 1), LEFT_TILE_ID);
    EXPECT_EQ(images.provenance.at<std::uint16_t>(DETAIL_ROW, LARGE_SEAM_X), RIGHT_TILE_ID);
}

TEST(FusionStepTest, FadesCorrectionAtTheBoundaryOfANarrowOverlap) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", smallScene());

    constexpr int LEFT_LUMINANCE = 10000;
    constexpr int RIGHT_LUMINANCE = 20000;
    const fs::path flatTileDirectory = temporaryDirectory.path / "flat_tiles";
    dataStore.replace("tiles",
                      DataNs::TileList{makeTile(flatTileDirectory, LEFT_TILE_ID, 0,
                                                cv::Mat(SMALL_TILE_HEIGHT, SMALL_TILE_WIDTH, CV_16UC3,
                                                        cv::Scalar::all(LEFT_LUMINANCE))),
                                       makeTile(flatTileDirectory, RIGHT_TILE_ID, 1,
                                                cv::Mat(SMALL_TILE_HEIGHT, SMALL_TILE_WIDTH, CV_16UC3,
                                                        cv::Scalar::all(RIGHT_LUMINANCE)))});

    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const MosaicImages images = readMosaic(dataStore.get<DataNs::Mosaic>("mosaic"));

    constexpr int ROW = SMALL_TILE_HEIGHT / 2;
    for (int channel = 0; channel < 3; ++channel) {
        EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(ROW, SMALL_TILE_SHIFT - 1)[channel], LEFT_LUMINANCE);
        EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(ROW, SMALL_TILE_SHIFT)[channel], LEFT_LUMINANCE);
        EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(ROW, SMALL_TILE_WIDTH - 1)[channel], RIGHT_LUMINANCE);
        EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(ROW, SMALL_TILE_WIDTH)[channel], RIGHT_LUMINANCE);
    }
}

TEST(FusionStepTest, NormalizesOverlappingSeamsContinuously) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    const cv::Size tileSize(SEAM_REGRESSION_TILE_SIZE, SEAM_REGRESSION_TILE_SIZE);
    const fs::path tileDirectory = temporaryDirectory.path / "tiles";
    dataStore.replace("tiles",
                      DataNs::TileList{makeTile(tileDirectory, 0, 0,
                                                cv::Mat(tileSize, CV_16UC3,
                                                        cv::Scalar::all(SEAM_REGRESSION_LUMINANCE_A))),
                                       makeTile(tileDirectory, 1, 1,
                                                cv::Mat(tileSize, CV_16UC3,
                                                        cv::Scalar::all(SEAM_REGRESSION_LUMINANCE_B))),
                                       makeTile(tileDirectory, 2, 2,
                                                cv::Mat(tileSize, CV_16UC3,
                                                        cv::Scalar::all(SEAM_REGRESSION_LUMINANCE_C)))});
    dataStore.replace("positions", std::vector<DataNs::TilePositionData>{
                                       {0, {0, 0}, 0.0}, {1, {0, 0}, 0.0}, {2, {0, 0}, 0.0}});
    dataStore.replace("territories", std::vector<DataNs::TileTerritory>{
                                         makeRectangleTerritory(0, {0, 0, SEAM_REGRESSION_BOUNDARY,
                                                                     SEAM_REGRESSION_TILE_SIZE}),
                                         makeRectangleTerritory(1, {SEAM_REGRESSION_BOUNDARY, 0,
                                                                     SEAM_REGRESSION_BOUNDARY,
                                                                     SEAM_REGRESSION_BOUNDARY}),
                                         makeRectangleTerritory(2, {SEAM_REGRESSION_BOUNDARY,
                                                                     SEAM_REGRESSION_BOUNDARY,
                                                                     SEAM_REGRESSION_BOUNDARY,
                                                                     SEAM_REGRESSION_BOUNDARY})});

    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const MosaicImages images = readMosaic(dataStore.get<DataNs::Mosaic>("mosaic"));

    EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(NORMALIZATION_ROW_WITH_ZERO_WEIGHT, SEAM_REGRESSION_BOUNDARY - 1),
              cv::Vec3w(SEAM_REGRESSION_LUMINANCE_B, SEAM_REGRESSION_LUMINANCE_B,
                        SEAM_REGRESSION_LUMINANCE_B));
    EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(NORMALIZATION_ROW_AFTER_ZERO_WEIGHT, SEAM_REGRESSION_BOUNDARY - 1),
              cv::Vec3w(SEAM_REGRESSION_LUMINANCE_B, SEAM_REGRESSION_LUMINANCE_B,
                        SEAM_REGRESSION_LUMINANCE_B));
}

TEST(FusionStepTest, LeavesUncoveredPixelsUnchangedDuringSeamBlending) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    const cv::Size tileSize(SEAM_REGRESSION_TILE_SIZE, SEAM_REGRESSION_TILE_SIZE);
    const fs::path tileDirectory = temporaryDirectory.path / "tiles";
    dataStore.replace("tiles",
                      DataNs::TileList{makeTile(tileDirectory, 0, 0,
                                                cv::Mat(tileSize, CV_16UC3,
                                                        cv::Scalar::all(SEAM_REGRESSION_LUMINANCE_A))),
                                       makeTile(tileDirectory, 1, 1,
                                                cv::Mat(tileSize, CV_16UC3,
                                                        cv::Scalar::all(SEAM_REGRESSION_LUMINANCE_B)))});
    dataStore.replace("positions",
                      std::vector<DataNs::TilePositionData>{{0, {0, 0}, 0.0}, {1, {0, 0}, 0.0}});
    dataStore.replace("territories", std::vector<DataNs::TileTerritory>{
                                         makeRectangleTerritory(0, {0, 0, SEAM_REGRESSION_BOUNDARY,
                                                                     SEAM_REGRESSION_TILE_SIZE}),
                                         makeRectangleTerritory(1, {SEAM_REGRESSION_BOUNDARY, 0,
                                                                     SEAM_REGRESSION_BOUNDARY,
                                                                     SEAM_REGRESSION_BOUNDARY})});

    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const MosaicImages images = readMosaic(dataStore.get<DataNs::Mosaic>("mosaic"));

    EXPECT_EQ(images.mask.at<std::uint8_t>(SEAM_REGRESSION_BOUNDARY, SEAM_REGRESSION_BOUNDARY), 0);
    EXPECT_EQ(images.provenance.at<std::uint16_t>(SEAM_REGRESSION_BOUNDARY, SEAM_REGRESSION_BOUNDARY), 0);
    EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(SEAM_REGRESSION_BOUNDARY, SEAM_REGRESSION_BOUNDARY), cv::Vec3w(0, 0, 0));
}

// absolute-pos peut donner des positions négatives : une translation commune ne change pas la mosaïque.
TEST(FusionStepTest, NegativePositionsGiveTheSameMosaic) {
    const TemporaryDirectoryClass temporaryDirectory;
    TwoTileScene shiftedScene = smallScene();
    shiftedScene.origin = {NEGATIVE_OFFSET_X, NEGATIVE_OFFSET_Y};

    const MosaicImages reference = runTwoTileFusion(temporaryDirectory.path / "reference", smallScene());
    const MosaicImages shifted = runTwoTileFusion(temporaryDirectory.path / "shifted", shiftedScene);

    EXPECT_TRUE(areEqual(shifted.imageRgb, reference.imageRgb));
    EXPECT_TRUE(areEqual(shifted.provenance, reference.provenance));
    EXPECT_TRUE(areEqual(shifted.mask, reference.mask));
}

// QW4 : avec une origine fractionnaire et négative, la mosaïque n'a ni pixel de trop ni colonne (ou ligne) 0 vide.
TEST(FusionStepTest, FractionalNegativePositionsLeaveNoEmptyBorder) {
    const TemporaryDirectoryClass temporaryDirectory;
    TwoTileScene scene = smallScene();
    scene.origin = {FRACTIONAL_OFFSET_X, FRACTIONAL_OFFSET_Y};

    const MosaicImages images = runTwoTileFusion(temporaryDirectory.path, scene);

    EXPECT_EQ(images.mask.size(), cv::Size(SMALL_TILE_SHIFT + SMALL_TILE_WIDTH, SMALL_TILE_HEIGHT));
    EXPECT_EQ(cv::countNonZero(images.mask != VALID_PIXEL), 0);
    EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(0, 0), expectedRgb(LEFT_TILE_ID, 0, 0));
}

// Mosaïque de plus d'un bloc : grille complète depuis (0, 0), blocs de bord compris, chaque pixel à sa place.
TEST(FusionStepTest, CoversTheWholeBlockGridOfALargeMosaic) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    const TwoTileScene scene{{LARGE_TILE_WIDTH, LARGE_TILE_HEIGHT}, LARGE_TILE_SHIFT, LARGE_SEAM_X, {0, 0}};
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", scene);
    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    EXPECT_EQ(step.getResult().at("blockCount").get<int>(), LARGE_BLOCK_COUNT);
    const MosaicImages images = readMosaic(dataStore.get<DataNs::Mosaic>("mosaic"));
    const cv::Size canvasSize(LARGE_TILE_SHIFT + LARGE_TILE_WIDTH, LARGE_TILE_HEIGHT);
    ASSERT_EQ(images.imageRgb.size(), canvasSize);
    cv::Mat expectedProvenance(canvasSize, CV_16UC1);
    for (int row = 0; row < canvasSize.height; ++row)
        for (int column = 0; column < canvasSize.width; ++column) {
            const bool isLeft = column < LARGE_SEAM_X;
            expectedProvenance.at<std::uint16_t>(row, column) = toPixelValue(isLeft ? LEFT_TILE_ID : RIGHT_TILE_ID);
        }
    EXPECT_TRUE(areEqual(images.provenance, expectedProvenance));
    EXPECT_EQ(cv::countNonZero(images.mask != VALID_PIXEL), 0);
    EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(0, 0), expectedRgb(LEFT_TILE_ID, 0, 0));
    EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(0, 300), expectedRgb(LEFT_TILE_ID, 300, 0));
    EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(0, 400), expectedRgb(RIGHT_TILE_ID, 100, 0));
    EXPECT_EQ(images.imageRgb.at<cv::Vec3w>(0, 699), expectedRgb(RIGHT_TILE_ID, 399, 0));
}

// Règle de graphcut : le contour d'un trou appartient au territoire qui l'entoure, l'intérieur à l'autre tuile.
TEST(FusionStepTest, GivesTheHoleOutlineToTheSurroundingTerritory) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    TwoTileScene scene = smallScene();
    scene.shift = 0;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", scene);
    constexpr int HOLE_FIRST = 10;
    constexpr int HOLE_LAST = 20;
    DataNs::TileTerritory surrounding = makeRectangleTerritory(0, {0, 0, SMALL_TILE_WIDTH, SMALL_TILE_HEIGHT});
    surrounding.holes = {{{{HOLE_FIRST, HOLE_FIRST}, {HOLE_LAST, HOLE_FIRST}, {HOLE_LAST, HOLE_LAST}, {HOLE_FIRST, HOLE_LAST}}}};
    const DataNs::TileTerritory inside = makeRectangleTerritory(
        1, {HOLE_FIRST + 1, HOLE_FIRST + 1, HOLE_LAST - HOLE_FIRST - 1, HOLE_LAST - HOLE_FIRST - 1});
    dataStore.replace("territories", std::vector<DataNs::TileTerritory>{surrounding, inside});
    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const cv::Mat provenance = readMosaic(dataStore.get<DataNs::Mosaic>("mosaic")).provenance;
    constexpr int ROW = 15;
    EXPECT_EQ(provenance.at<std::uint16_t>(ROW, HOLE_FIRST), LEFT_TILE_ID);
    EXPECT_EQ(provenance.at<std::uint16_t>(ROW, HOLE_FIRST + 1), RIGHT_TILE_ID);
    EXPECT_EQ(provenance.at<std::uint16_t>(ROW, HOLE_LAST - 1), RIGHT_TILE_ID);
    EXPECT_EQ(provenance.at<std::uint16_t>(ROW, HOLE_LAST), LEFT_TILE_ID);
}

TEST(FusionStepTest, DividesPixelsByTheIntensityGain) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", smallScene());
    dataStore.replace("intensityCorrection", DataNs::IntensityCorrection{{LEFT_GAIN, 1.0}, 0.0, {}});
    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const cv::Mat image = readMosaic(dataStore.get<DataNs::Mosaic>("mosaic")).imageRgb;
    constexpr int ROW = 3;
    constexpr int COLUMN = 4;
    const cv::Vec3w uncorrected = expectedRgb(LEFT_TILE_ID, COLUMN, ROW);
    for (int channelIndex = 0; channelIndex < 3; ++channelIndex)
        EXPECT_EQ(image.at<cv::Vec3w>(ROW, COLUMN)[channelIndex], std::round(uncorrected[channelIndex] / LEFT_GAIN));
    EXPECT_EQ(image.at<cv::Vec3w>(ROW, 90), expectedRgb(RIGHT_TILE_ID, 90 - SMALL_TILE_SHIFT, ROW));
}

// Une tuile isolée (sans voisine exploitable pour intensity-correction) n'est pas corrigée.
TEST(FusionStepTest, LeavesIsolatedTilesUncorrected) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", smallScene());
    dataStore.replace("intensityCorrection", DataNs::IntensityCorrection{{LEFT_GAIN, 1.0}, 0.0, {0}});
    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const cv::Mat image = readMosaic(dataStore.get<DataNs::Mosaic>("mosaic")).imageRgb;
    EXPECT_EQ(image.at<cv::Vec3w>(1, 1), expectedRgb(LEFT_TILE_ID, 1, 1));
}

// Les tuiles 8 bits sont acceptées et passent en 16 bits (× 257).
TEST(FusionStepTest, ConvertsEightBitTilesToSixteenBits) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", smallScene());
    const cv::Mat eightBitImage(SMALL_TILE_HEIGHT, SMALL_TILE_WIDTH, CV_8UC3,
                                cv::Scalar(EIGHT_BIT_VALUE, EIGHT_BIT_VALUE, EIGHT_BIT_VALUE));
    const fs::path tileDirectory = temporaryDirectory.path / "tiles8";
    dataStore.replace("tiles", DataNs::TileList{makeTile(tileDirectory, LEFT_TILE_ID, 0, eightBitImage),
                                                makeTile(tileDirectory, RIGHT_TILE_ID, 1, eightBitImage)});
    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const cv::Mat image = readMosaic(dataStore.get<DataNs::Mosaic>("mosaic")).imageRgb;
    const auto sixteenBitValue = toPixelValue(EIGHT_BIT_VALUE * EIGHT_TO_SIXTEEN_BIT_FACTOR);
    EXPECT_EQ(image.at<cv::Vec3w>(0, 0), cv::Vec3w(sixteenBitValue, sixteenBitValue, sixteenBitValue));
}

TEST(FusionStepTest, FailsWithoutAPositionForEveryTileAndPublishesNoMosaic) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", smallScene());
    constexpr int UNKNOWN_TILE_ID = 44;
    dataStore.replace("positions", std::vector<DataNs::TilePositionData>{{LEFT_TILE_ID, {0, 0}, 0.0}, {UNKNOWN_TILE_ID, {0, 0}, 0.0}});
    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);

    EXPECT_FALSE(step.execute());
    EXPECT_NE(step.getResult().value("error", "").find("no position for tile " + std::to_string(RIGHT_TILE_ID)), std::string::npos);
    EXPECT_TRUE(dataStore.get<DataNs::Mosaic>("mosaic").imagePath.empty());
    EXPECT_FALSE(fs::exists(temporaryDirectory.path / "fusion" / "mosaic_image.tif"));
}

// Les positions sont associées aux tuiles par identifiant : le nom du fichier source n'est pas lu.
TEST(FusionStepTest, AcceptsAnyTileFileName) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", smallScene());
    const auto& tiles = dataStore.get<DataNs::TileList>("tiles");
    const DataNs::TileClass& left = *tiles[0];
    const auto renamed = std::make_shared<DataNs::TileClass>(left.getId(), temporaryDirectory.path / "image.tif",
                                                             left.getTiff(), SMALL_TILE_WIDTH, SMALL_TILE_HEIGHT, CV_16UC3);
    dataStore.replace("tiles", DataNs::TileList{renamed, tiles[1]});
    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);

    EXPECT_TRUE(step.execute()) << step.getResult().dump();
}

// graphcut place ses territoires dans le repère de DataNs::computeMosaicCorners, celui où fusion place les pixels.
TEST(FusionStepTest, GraphCutUsesTheSharedMosaicCorners) {
    const TemporaryDirectoryClass temporaryDirectory;
    const std::vector<cv::Point2d> positions{{-12.005, 2.5}, {10.2, -7.7}, {0.5, 0.49}, {-2.5, -7.5}};
    std::vector<DataNs::TilePositionData> namedPositions;
    std::vector<std::string> tilePaths;
    for (std::size_t tileIndex = 0; tileIndex < positions.size(); ++tileIndex) {
        const int column = static_cast<int>(tileIndex);
        tilePaths.push_back((temporaryDirectory.path / (tileStem(column) + ".tif")).string());
        cv::imwrite(tilePaths.back(), cv::Mat(SMALL_TILE_HEIGHT, SMALL_TILE_WIDTH, CV_8UC3, cv::Scalar::all(1)));
        namedPositions.push_back({column, positions[tileIndex], 0.0});
    }
    GraphCutNs::ImagePretreatmentClass pretreatment;
    GraphCutNs::PreprocessedTiles graphCutTiles;
    ASSERT_EQ(pretreatment.processImages(namedPositions, tilePaths, 1.0, graphCutTiles), 1)
        << pretreatment.getErrorMessage();

    EXPECT_EQ(DataNs::computeMosaicCorners(positions), graphCutTiles.originalCorners);
}

TEST(FusionStepTest, MosaicIsPublishedByExport) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", smallScene());
    StepsNs::FusionStepClass fusion = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);
    StepsNs::ExportStepClass exportStep(StepsNs::ExportInput{IONs::pathToUtf8(temporaryDirectory.path / "output")});
    exportStep.setDataStore(dataStore);

    ASSERT_TRUE(fusion.execute()) << fusion.getResult().dump();
    ASSERT_TRUE(exportStep.execute()) << exportStep.getResult().dump();

    const DataNs::Mosaic& mosaic = dataStore.get<DataNs::Mosaic>("mosaic");
    EXPECT_EQ(exportStep.getOutput().canvasSize, mosaic.canvasSize);
    EXPECT_TRUE(areEqual(readImage(exportStep.getOutput().imagePath, mosaic.canvasSize),
                         readImage(mosaic.imagePath, mosaic.canvasSize)));
}

// Un fichier produit qui disparaît change l'empreinte : le checkpoint de fusion est alors périmé.
TEST(FusionStepTest, FingerprintFollowsTheProducedFiles) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", smallScene());
    StepsNs::FusionStepClass step = makeFusionStep(temporaryDirectory.path / "fusion", dataStore);
    ASSERT_TRUE(step.execute()) << step.getResult().dump();
    const Json fingerprint = step.externalInputsFingerprint();

    fs::remove(dataStore.get<DataNs::Mosaic>("mosaic").maskPath);

    EXPECT_NE(step.externalInputsFingerprint(), fingerprint);
}

// Les trois TIFF vont dans <cacheDirectory>/mosaic, à côté des pyramides du même cache.
TEST(FusionStepTest, WritesInTheMosaicFolderOfTheCacheDirectory) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", smallScene());
    const fs::path cacheDirectory = temporaryDirectory.path / "cache";
    StepsNs::FusionStepClass step = makeFusionStep(cacheDirectory, dataStore);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    const DataNs::Mosaic& mosaic = dataStore.get<DataNs::Mosaic>("mosaic");
    EXPECT_EQ(mosaic.imagePath, cacheDirectory / "mosaic" / "mosaic_image.tif");
    EXPECT_EQ(mosaic.provenancePath, cacheDirectory / "mosaic" / "mosaic_provenance.tif");
    EXPECT_EQ(mosaic.maskPath, cacheDirectory / "mosaic" / "mosaic_mask.tif");
    EXPECT_TRUE(fs::exists(mosaic.imagePath));
    // Le marqueur qui permet à export (removeMosaicCache) de reconnaître ce dossier comme un cache.
    EXPECT_TRUE(fs::is_regular_file(cacheDirectory / "mosaic" / DataNs::MOSAIC_CACHE_MARKER));
}

// Sans cacheDirectory, fusion n'écrit pas à côté des images (issue #204) : elle prend le cache par défaut du dossier
// de travail (POLYPTIK_WORK_DIRECTORY sous CTest, voir cmake/tests_runner.cmake).
TEST(FusionStepTest, WithoutCacheDirectoryWritesInTheWorkDirectory) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    const fs::path imageDirectory = temporaryDirectory.path / "tiles";
    fillTwoTileStore(dataStore, imageDirectory, smallScene());
    StepsNs::FusionStepClass step = makeFusionStep(fs::path(), dataStore);

    ASSERT_TRUE(step.execute()) << step.getResult().dump();

    const DataNs::Mosaic& mosaic = dataStore.get<DataNs::Mosaic>("mosaic");
    EXPECT_EQ(mosaic.imagePath.parent_path(), IONs::defaultCacheDirectory() / "mosaic");
    EXPECT_FALSE(fs::exists(imageDirectory / ".cache"));
}

// Le dossier ne dépend que de la configuration : l'empreinte est connue avant le premier execute(), donc une reprise
// dans un nouveau processus peut sauter fusion si les trois fichiers n'ont pas changé.
TEST(FusionStepTest, FingerprintIsKnownBeforeExecute) {
    const TemporaryDirectoryClass temporaryDirectory;
    StepNs::DataStoreClass dataStore;
    fillTwoTileStore(dataStore, temporaryDirectory.path / "tiles", smallScene());
    const fs::path cacheDirectory = temporaryDirectory.path / "cache";
    StepsNs::FusionStepClass first = makeFusionStep(cacheDirectory, dataStore);
    ASSERT_TRUE(first.execute()) << first.getResult().dump();

    const StepsNs::FusionStepClass resumed = makeFusionStep(cacheDirectory, dataStore);   // jamais exécuté

    EXPECT_FALSE(resumed.externalInputsFingerprint().is_null());
    EXPECT_EQ(resumed.externalInputsFingerprint(), first.externalInputsFingerprint());
}

// Chaînage : fusion a besoin des territoires de graphcut, et export de la mosaïque de fusion.
TEST(FusionStepTest, IsChainedBetweenGraphCutAndExport) {
    const Json chained = {{"pipeline", {{"steps", {{{"name", "import"}}, {{"name", "phase-correlation"}},
                                                   {{"name", "absolute-pos"}}, {{"name", "graphcut"}},
                                                   {{"name", "fusion"}}, {{"name", "export"}}}}}}};
    const Json withoutGraphCut = {{"pipeline", {{"steps", {{{"name", "import"}}, {{"name", "phase-correlation"}},
                                                           {{"name", "absolute-pos"}}, {{"name", "fusion"}}}}}}};

    EXPECT_NO_THROW(PipelineNs::buildPipeline(chained));
    EXPECT_THROW(PipelineNs::buildPipeline(withoutGraphCut), std::invalid_argument);
}
