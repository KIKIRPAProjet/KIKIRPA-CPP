// tests/steps/test_fusion_regressions.cpp
#include "algorithms/brightness_equalization/output.h"
#include "core/checkpoint/checkpoint_types.h"
#include "core/data/algorithm_types.h"
#include "core/data/artwork_mask.h"
#include "core/data/tile.h"
#include "core/io/cached_tiff_reader.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/pyramidal_tiff_writer.h"
#include "core/io/tiled_tiff_writer.h"
#include "core/io/unicode_path.h"
#include "core/step/data_store.h"
#include "steps/fusion_renderer.h"
#include "steps/fusion_step.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>
#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {

    namespace fs = std::filesystem;
    constexpr int BITS_PER_BYTE = 8;
    constexpr int GRID_WIDTH = 1024;
    constexpr int TILE_SPACING = 128;
    constexpr int TINY_CACHE_BYTES = 64;
    constexpr int REGION_SIDE = 16;
    constexpr int SMALL_SIDE = 8;
    constexpr int OWNER_VALUE = 1000;
    constexpr int NEIGHBOR_VALUE = 2000;
    constexpr int OWNER_ID = 10;
    constexpr int NEIGHBOR_ID = 20;
    constexpr int GAIN_ID_FACTOR = 10;
    constexpr unsigned char VALID_PIXEL = 255;
    constexpr int HORIZONTAL_DPI = 300;
    constexpr int VERTICAL_DPI = 240;

    constexpr std::size_t TILE_CACHE_BYTES = 2ULL * 1024 * 1024;

    class FusionRegressionTestClass : public ::testing::Test {
        protected:
            void SetUp() override {
                directory = fs::temp_directory_path() / ("fusion-331-" +
                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
                fs::create_directories(directory);
            }
            void TearDown() override { std::error_code error; fs::remove_all(directory, error); }
            fs::path directory;
    };

    struct StripOptions {
        std::uint16_t compression = COMPRESSION_ADOBE_DEFLATE;
        std::uint32_t rows = 4;
        std::uint16_t fillOrder = FILLORDER_MSB2LSB;
    };

    void writeStrips(const fs::path& path, const cv::Mat& image, const StripOptions& options = {}) {
        const std::unique_ptr<TIFF, decltype(&TIFFClose)> file(IONs::openTiff(path, "w"), &TIFFClose);
        ASSERT_NE(file, nullptr);
        TIFFSetField(file.get(), TIFFTAG_IMAGEWIDTH, image.cols);
        TIFFSetField(file.get(), TIFFTAG_IMAGELENGTH, image.rows);
        TIFFSetField(file.get(), TIFFTAG_BITSPERSAMPLE, static_cast<int>(image.elemSize1() * BITS_PER_BYTE));
        TIFFSetField(file.get(), TIFFTAG_SAMPLESPERPIXEL, image.channels());
        TIFFSetField(file.get(), TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT);
        TIFFSetField(file.get(), TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
        TIFFSetField(file.get(), TIFFTAG_PHOTOMETRIC, image.channels() == 1 ? PHOTOMETRIC_MINISBLACK : PHOTOMETRIC_RGB);
        TIFFSetField(file.get(), TIFFTAG_COMPRESSION, options.compression);
        TIFFSetField(file.get(), TIFFTAG_ROWSPERSTRIP, options.rows);
        TIFFSetField(file.get(), TIFFTAG_FILLORDER, options.fillOrder);
        for (int row = 0; row < image.rows; row += static_cast<int>(options.rows)) {
            const auto bytes = static_cast<tmsize_t>(std::min(static_cast<int>(options.rows), image.rows - row) * image.step);
            ASSERT_EQ(TIFFWriteEncodedStrip(file.get(), row / options.rows, const_cast<unsigned char*>(image.ptr(row)), bytes), bytes);
        }
    }

    std::shared_ptr<DataNs::TileClass> makeTile(const fs::path& directory, int id, const cv::Mat& pixels,
                                              const std::vector<std::uint8_t>& profile = {}) {
        const auto path = directory / ("tile_" + std::to_string(id) + "_pyramid.tif");
        std::string error;
        if (!IONs::createPyramidalTiledTiff(pixels, path, error, {profile, 0})) throw std::runtime_error(error);
        return std::make_shared<DataNs::TileClass>(id, fs::path{}, path, pixels.cols, pixels.rows, pixels.type());
    }

    StepsNs::TerritoryPolygon polygon(cv::Rect area) {
        const cv::Point last = area.br() - cv::Point(1, 1);
        return {{{area.x, area.y}, {last.x, area.y}, last, {area.x, last.y}}, {}, area};
    }

    StepsNs::PlacedTile place(const DataNs::TileClass& tile, cv::Point origin = {}) {
        StepsNs::PlacedTile placed;
        placed.tileId = tile.getId();
        placed.tiffPath = tile.getTiff();
        placed.mosaicRect = cv::Rect(origin, cv::Size(tile.getLevel(0).width, tile.getLevel(0).height));
        placed.territory.push_back(polygon(placed.mosaicRect));
        return placed;
    }

    // Un en-tête ICC réduit à ce que fusion en lit : l'espace de couleur (octets 16 à 19). `marker` distingue deux
    // profils du même espace.
    std::vector<std::uint8_t> makeProfile(const std::string& colorSpace, std::uint8_t marker) {
        constexpr std::size_t HEADER_BYTES = 128;
        constexpr std::size_t COLOR_SPACE_OFFSET = 16;
        std::vector<std::uint8_t> profile(HEADER_BYTES, marker);
        std::copy(colorSpace.begin(), colorSpace.end(), profile.begin() + COLOR_SPACE_OFFSET);
        return profile;
    }

    std::vector<std::uint8_t> readEmbeddedProfile(const fs::path& path) {
        std::vector<std::uint8_t> profile;
        double horizontal = 0, vertical = 0;
        std::string error;
        EXPECT_TRUE(IONs::PyramidalTiffReaderClass(path).readMetadata(profile, horizontal, vertical, error)) << error;
        return profile;
    }

    // Masque d'œuvre tel que graphcut le calcule : sur la tuile réduite au quart par moyenne (INTER_AREA).
    cv::Mat quarterArtworkMask(const cv::Mat& pixels) {
        constexpr double QUARTER = 0.25;
        cv::Mat reduced;
        cv::resize(pixels, reduced, cv::Size(), QUARTER, QUARTER, cv::INTER_AREA);
        return DataNs::computeArtworkMask(reduced);
    }

    void fillStore(StepNs::DataStoreClass& store, const DataNs::TileList& tiles) {
        store.replace("tiles", tiles);
        std::vector<DataNs::TilePositionData> positions;
        std::vector<DataNs::TileTerritory> territories;
        int left = 0;
        for (std::size_t index = 0; index < tiles.size(); ++index) {
            const auto& tile = *tiles[index];
            positions.push_back({tile.getId(), cv::Point2d(left, 0), 0.0});
            const auto outline = polygon(cv::Rect(left, 0, tile.getLevel(0).width, tile.getLevel(0).height));
            DataNs::TileTerritory territory;
            territory.tileIndex = static_cast<int>(index);
            territory.polygons.push_back(outline.outline);
            territory.holes.emplace_back();
            territories.push_back(territory);
            left += tile.getLevel(0).width;
        }
        store.replace("positions", positions);
        store.replace("territories", territories);
    }

    TEST_F(FusionRegressionTestClass, CompressedStripIsDecodedOnceAndCacheEvictsAtItsLimit) {
        const auto file = directory / IONs::pathFromUtf8("œuvre_作品.tif");
        const cv::Mat pixels(REGION_SIDE, 32, CV_16UC3, cv::Scalar(1234, 2345, 3456));
        writeStrips(file, pixels);
        const std::size_t stripBytes = std::size_t{32} * 4 * pixels.elemSize();
        IONs::CachedTiffReaderClass reader(file, stripBytes);
        cv::Mat region;
        std::string error;
        ASSERT_TRUE(reader.readRegion({0, 0, REGION_SIDE, 4}, region, error)) << error;
        ASSERT_TRUE(reader.readRegion({REGION_SIDE, 0, REGION_SIDE, 4}, region, error)) << error;
        EXPECT_EQ(reader.getStatistics().stripDecodeCount, 1);
        EXPECT_EQ(reader.getStatistics().cacheHitCount, 1);
        ASSERT_TRUE(reader.readRegion({0, 4, REGION_SIDE, 4}, region, error)) << error;
        ASSERT_TRUE(reader.readRegion({0, 0, REGION_SIDE, 4}, region, error)) << error;
        EXPECT_EQ(reader.getStatistics().stripDecodeCount, 3);
        EXPECT_EQ(reader.getStatistics().openCount, 1);
        EXPECT_LE(reader.getStatistics().peakCacheBytes, stripBytes);
        EXPECT_EQ(cv::norm(region, pixels(cv::Rect(0, 0, REGION_SIDE, 4)), cv::NORM_INF), 0);
    }

    TEST_F(FusionRegressionTestClass, RawSingleStripUsesOneHandleAndNoDecodedStripBuffer) {
        const auto file = directory / "raw.tif";
        const cv::Mat pixels(REGION_SIDE, 32, CV_16UC1, cv::Scalar(34567));
        writeStrips(file, pixels, {COMPRESSION_NONE, REGION_SIDE});
        IONs::CachedTiffReaderClass reader(file, TINY_CACHE_BYTES);
        cv::Mat region;
        std::string error;
        for (const int left : {0, REGION_SIDE}) {
            ASSERT_TRUE(reader.readRegion({left, 0, REGION_SIDE, REGION_SIDE}, region, error)) << error;
            EXPECT_EQ(cv::norm(region, pixels(cv::Rect(left, 0, REGION_SIDE, REGION_SIDE)), cv::NORM_INF), 0);
        }
        EXPECT_EQ(reader.getStatistics().openCount, 1);
        EXPECT_EQ(reader.getStatistics().stripDecodeCount, 0);
        EXPECT_EQ(reader.getStatistics().peakCacheBytes, 0);
    }

    TEST_F(FusionRegressionTestClass, TiledCachePreservesGray8AndRgb16AndRejectsOversizedChunks) {
        for (const int type : {CV_8UC1, CV_16UC3}) {
            const cv::Mat pixels(32, 32, type, cv::Scalar::all(123));
            const auto tile = makeTile(directory, type, pixels);
            IONs::CachedTiffReaderClass reader(tile->getTiff(), TILE_CACHE_BYTES);
            std::string error;
            cv::Mat region;
            ASSERT_TRUE(reader.readRegion({0, 0, REGION_SIDE, REGION_SIDE}, region, error)) << error;
            ASSERT_TRUE(reader.readRegion({REGION_SIDE, REGION_SIDE, REGION_SIDE, REGION_SIDE}, region, error)) << error;
            EXPECT_EQ(reader.getStatistics().tileDecodeCount, 1);
            EXPECT_EQ(region.type(), type);
            EXPECT_EQ(cv::norm(region, pixels(cv::Rect(REGION_SIDE, REGION_SIDE, REGION_SIDE, REGION_SIDE)), cv::NORM_INF), 0);
            IONs::CachedTiffReaderClass tiny(tile->getTiff(), TINY_CACHE_BYTES);
            EXPECT_FALSE(tiny.readRegion({0, 0, 1, 1}, region, error));
            EXPECT_NE(error.find("bounded"), std::string::npos);
        }
    }

    TEST_F(FusionRegressionTestClass, LeastSignificantBitFillOrderUsesTheDecoder) {
        const auto file = directory / "lsb.tif";
        const cv::Mat pixels(SMALL_SIDE, REGION_SIDE, CV_8UC1, cv::Scalar(1));
        writeStrips(file, pixels, {COMPRESSION_NONE, SMALL_SIDE, FILLORDER_LSB2MSB});
        IONs::CachedTiffReaderClass reader(file, TILE_CACHE_BYTES);
        cv::Mat result;
        std::string error;
        ASSERT_TRUE(reader.readRegion({0, 0, REGION_SIDE, SMALL_SIDE}, result, error)) << error;
        EXPECT_EQ(cv::countNonZero(cv::Mat(result != 1)), 0);
        EXPECT_EQ(reader.getStatistics().stripDecodeCount, 1);
    }

    TEST_F(FusionRegressionTestClass, ARepublishedReducedCacheOfTheSameSizeIsRejectedAfterLruReopen) {
        const cv::Mat pixels(REGION_SIDE, REGION_SIDE, CV_16UC3, cv::Scalar::all(OWNER_VALUE));
        const auto first = makeTile(directory, OWNER_ID, pixels);
        const auto second = makeTile(directory, NEIGHBOR_ID, pixels);
        StepsNs::FusionContext context;
        context.canvasSize = {3 * REGION_SIDE, REGION_SIDE};
        context.tiles = {place(*first), place(*second, {2 * REGION_SIDE, 0})};
        StepsNs::FusionRendererClass renderer(context, {1, TILE_CACHE_BYTES});
        renderer.render({0, 0, REGION_SIDE, REGION_SIDE});
        renderer.render({2 * REGION_SIDE, 0, REGION_SIDE, REGION_SIDE});
        std::string error;
        ASSERT_TRUE(IONs::createPyramidalTiledTiff(pixels, first->getTiff(), error, {{}, DataNs::LEVEL_COUNT - 1}));
        EXPECT_THROW(renderer.render({0, 0, REGION_SIDE, REGION_SIDE}), std::runtime_error);
    }

    TEST_F(FusionRegressionTestClass, ReaderLruEvictsHandlesAndSpatialIndexSkipsDistantTiles) {
        const cv::Mat pixels(SMALL_SIDE, SMALL_SIDE, CV_16UC3, cv::Scalar::all(1234));
        StepsNs::FusionContext context;
        context.canvasSize = {GRID_WIDTH, SMALL_SIDE};
        for (int index = 0; index < SMALL_SIDE; ++index)
            context.tiles.push_back(place(*makeTile(directory, index, pixels), {index * TILE_SPACING, 0}));
        StepsNs::FusionRendererClass renderer(context, {1, TILE_CACHE_BYTES});
        for (const int left : {0, TILE_SPACING, 0}) {
            const auto block = renderer.render({left, 0, SMALL_SIDE, SMALL_SIDE});
            EXPECT_EQ(block.imageRgb.at<cv::Vec3w>(0, 0), cv::Vec3w(1234, 1234, 1234));
        }
        EXPECT_EQ(renderer.getStatistics().openCount, 3);
        EXPECT_EQ(renderer.getStatistics().peakOpenReaders, 1);
        // L'index de bloc peut inclure plusieurs tuiles, mais jamais celles des autres blocs.
        EXPECT_LT(renderer.getStatistics().tileVisitCount, context.tiles.size() * 3);
        EXPECT_LE(renderer.getStatistics().peakCacheBytes, TILE_CACHE_BYTES);
    }

    TEST_F(FusionRegressionTestClass, OutsideOwnerUsesNeighborButInteriorBlackAndUnclaimedPixelsStayIntact) {
        cv::Mat pixels(SMALL_SIDE, SMALL_SIDE, CV_16UC3, cv::Scalar::all(OWNER_VALUE));
        pixels.row(0).setTo(0);
        pixels.at<cv::Vec3w>(3, 3) = {0, 0, 0};
        auto owner = place(*makeTile(directory, OWNER_ID, pixels));
        owner.artworkMask = DataNs::computeArtworkMask(pixels);
        owner.territory = {polygon({0, 0, SMALL_SIDE - 1, SMALL_SIDE})};
        auto neighbor = place(*makeTile(directory, NEIGHBOR_ID, cv::Mat(SMALL_SIDE, SMALL_SIDE, CV_16UC3, cv::Scalar::all(NEIGHBOR_VALUE))));
        neighbor.territory.clear();
        StepsNs::FusionContext context;
        context.canvasSize = pixels.size();
        context.tiles = {owner, neighbor};
        const auto block = StepsNs::renderBlock({0, 0, SMALL_SIDE, SMALL_SIDE}, context);
        EXPECT_EQ(block.provenance.at<std::uint16_t>(0, 0), NEIGHBOR_ID);
        EXPECT_EQ(block.imageRgb.at<cv::Vec3w>(0, 0), cv::Vec3w(NEIGHBOR_VALUE, NEIGHBOR_VALUE, NEIGHBOR_VALUE));
        EXPECT_EQ(block.provenance.at<std::uint16_t>(3, 3), OWNER_ID);
        EXPECT_EQ(block.imageRgb.at<cv::Vec3w>(3, 3), cv::Vec3w(0, 0, 0));
        EXPECT_EQ(block.mask.at<unsigned char>(3, 3), VALID_PIXEL);
        EXPECT_EQ(block.mask.at<unsigned char>(0, 7), 0);
        context.tiles.back().artworkMask = cv::Mat::zeros(pixels.size(), CV_8UC1);
        EXPECT_EQ(StepsNs::renderBlock({0, 0, SMALL_SIDE, SMALL_SIDE}, context).mask.at<unsigned char>(0, 0), 0);
    }

    TEST_F(FusionRegressionTestClass, ClippingCountsOnlySelectedColorPixelsAndLeavesDefaultCorrectionUnchanged) {
        for (const double gain : {0.5, 2.0}) {
            const cv::Mat pixels(SMALL_SIDE, SMALL_SIDE, CV_16UC3, cv::Scalar::all(40000));
            auto tile = place(*makeTile(directory, static_cast<int>(gain * GAIN_ID_FACTOR), pixels));
            tile.gain = gain;
            StepsNs::FusionContext context;
            context.canvasSize = pixels.size();
            context.tiles = {tile};
            StepsNs::FusionRendererClass renderer(context);
            const auto block = renderer.render({0, 0, SMALL_SIDE, SMALL_SIDE});
            EXPECT_EQ(cv::norm(block.imageRgb, BrightnessEqualizationNs::OutputClass::correctTile(pixels, gain, 0), cv::NORM_INF), 0);
            EXPECT_EQ(renderer.getStatistics().clippedPixelCount, gain < 1 ? TINY_CACHE_BYTES : 0);
            EXPECT_EQ(renderer.getStatistics().validPixelCount, TINY_CACHE_BYTES);
        }
        const cv::Mat rgba(1, 1, CV_16UC4, cv::Scalar(1, 2, 3, 65535));
        const auto corrected = BrightnessEqualizationNs::OutputClass::correctRegionWithClipping(rgba, {{0, 0}, {1, 1}}, 0.5, 0);
        EXPECT_EQ(cv::countNonZero(corrected.clippedMask), 0);
    }

    TEST_F(FusionRegressionTestClass, ReducedArtworkMaskUsesTileCoordinatesAcrossBlockBoundaries) {
        constexpr int WIDTH = 31, HEIGHT = 17, ORIGIN = 510;
        const cv::Mat pixels(HEIGHT, WIDTH, CV_16UC3, cv::Scalar::all(OWNER_VALUE));
        auto owner = place(*makeTile(directory, OWNER_ID, pixels), {ORIGIN, ORIGIN});
        unsigned char values[]{0, VALID_PIXEL, 0, VALID_PIXEL, 0, VALID_PIXEL};
        owner.artworkMask = cv::Mat(2, 3, CV_8UC1, values).clone();
        auto neighbor = place(*makeTile(directory, NEIGHBOR_ID, pixels), {ORIGIN, ORIGIN});
        neighbor.territory.clear();
        StepsNs::FusionContext context;
        context.canvasSize = {ORIGIN + WIDTH, ORIGIN + HEIGHT};
        context.tiles = {owner, neighbor};
        const auto block = StepsNs::renderBlock({ORIGIN, ORIGIN, WIDTH, HEIGHT}, context);
        for (int row = 0; row < HEIGHT; ++row)
            for (int column = 0; column < WIDTH; ++column)
                EXPECT_EQ(block.provenance.at<std::uint16_t>(row, column),
                          owner.artworkMask.at<unsigned char>(row * 2 / HEIGHT, column * 3 / WIDTH) ? OWNER_ID : NEIGHBOR_ID);
    }

    TEST_F(FusionRegressionTestClass, AReducedPyramidCanNeverMasqueradeAsFullResolution) {
        const cv::Mat pixels(REGION_SIDE, REGION_SIDE, CV_16UC3, cv::Scalar::all(OWNER_VALUE));
        const auto tile = makeTile(directory, OWNER_ID, pixels);
        std::string error;
        ASSERT_TRUE(IONs::createPyramidalTiledTiff(cv::Mat(SMALL_SIDE, SMALL_SIDE, CV_16UC3, cv::Scalar::all(OWNER_VALUE)),
                                                tile->getTiff(), error));
        StepsNs::FusionContext context;
        context.canvasSize = pixels.size();
        context.tiles = {place(*tile)};
        EXPECT_THROW(StepsNs::renderBlock({0, 0, REGION_SIDE, REGION_SIDE}, context), std::runtime_error);
    }

    TEST_F(FusionRegressionTestClass, ATileWithAnotherIccProfileIsReportedAndItsPixelsAreNotConverted) {
        const auto rare = makeProfile("RGB ", 1);
        const auto common = makeProfile("RGB ", 2);
        const cv::Mat pixels(SMALL_SIDE, SMALL_SIDE, CV_16UC3, cv::Scalar::all(16384));
        StepNs::DataStoreClass store;
        fillStore(store, {makeTile(directory, 0, pixels, rare), makeTile(directory, 1, pixels, common),
                          makeTile(directory, 2, pixels, common)});
        StepsNs::FusionStepClass fusion({IONs::pathToUtf8(directory / "cache")});
        fusion.setDataStore(store);
        ASSERT_TRUE(fusion.execute()) << fusion.getResult();
        const auto mosaicPath = fusion.getOutput().value.imagePath;
        EXPECT_EQ(readEmbeddedProfile(mosaicPath), common);
        cv::Mat result;
        std::string error;
        ASSERT_TRUE(IONs::PyramidalTiffReaderClass(mosaicPath).readRegion(0, {0, 0, 3 * SMALL_SIDE, SMALL_SIDE}, result, error)) << error;
        EXPECT_EQ(cv::countNonZero(result.reshape(1) != 16384), 0);
        const auto warnings = fusion.getResult().at("warnings");
        ASSERT_EQ(warnings.size(), 1U);
        // Le format lu par l'interface (extractStepWarnings) : un objet { file, reason }, pas une chaîne.
        EXPECT_NE(warnings[0].at("file").get<std::string>().find("tile_0"), std::string::npos);
        EXPECT_NE(warnings[0].at("reason").get<std::string>().find("not converted"), std::string::npos);
    }

    TEST_F(FusionRegressionTestClass, ATileWithoutIccProfileIsReportedWithoutStoppingTheFusion) {
        const cv::Mat pixels(SMALL_SIDE, SMALL_SIDE, CV_16UC3, cv::Scalar::all(OWNER_VALUE));
        const auto profile = makeProfile("RGB ", 1);
        StepNs::DataStoreClass store;
        fillStore(store, {makeTile(directory, 0, pixels), makeTile(directory, 1, pixels, profile)});
        StepsNs::FusionStepClass fusion({IONs::pathToUtf8(directory / "cache")});
        fusion.setDataStore(store);
        ASSERT_TRUE(fusion.execute()) << fusion.getResult();
        EXPECT_EQ(readEmbeddedProfile(fusion.getOutput().value.imagePath), profile);
        const auto warnings = fusion.getResult().at("warnings");
        ASSERT_EQ(warnings.size(), 1U);
        EXPECT_NE(warnings[0].at("file").get<std::string>().find("tile_0"), std::string::npos);
    }

    TEST_F(FusionRegressionTestClass, OnlyAnRgbIccProfileLabelsTheRgbMosaic) {
        const cv::Mat pixels(SMALL_SIDE, SMALL_SIDE, CV_16UC1, cv::Scalar(OWNER_VALUE));
        const std::vector<std::vector<std::uint8_t>> profiles{{}, makeProfile("GRAY", 1)};
        for (const auto& profile : profiles) {
            StepNs::DataStoreClass store;
            fillStore(store, {makeTile(directory, 0, pixels, profile), makeTile(directory, 1, pixels, profile)});
            StepsNs::FusionStepClass fusion({IONs::pathToUtf8(directory / "cache")});
            fusion.setDataStore(store);
            ASSERT_TRUE(fusion.execute()) << fusion.getResult();
            EXPECT_TRUE(readEmbeddedProfile(fusion.getOutput().value.imagePath).empty());
            EXPECT_EQ(fusion.getResult().at("warnings").size(), profile.empty() ? 0U : 1U);
        }
    }

    TEST_F(FusionRegressionTestClass, ClippedHighlightsAreReportedInTheFormatOfTheInterface) {
        const cv::Mat pixels(SMALL_SIDE, SMALL_SIDE, CV_16UC3, cv::Scalar::all(40000));
        StepNs::DataStoreClass store;
        fillStore(store, {makeTile(directory, 0, pixels), makeTile(directory, 1, pixels)});
        DataNs::IntensityCorrection correction;
        constexpr double CLIPPING_GAIN = 0.5, SAFE_GAIN = 2.0;   // la correction divise par le gain
        correction.tileGains = {CLIPPING_GAIN, SAFE_GAIN};
        store.replace("intensityCorrection", correction);
        StepsNs::FusionStepClass fusion({IONs::pathToUtf8(directory / "cache")});
        fusion.setDataStore(store);
        ASSERT_TRUE(fusion.execute()) << fusion.getResult();
        EXPECT_EQ(fusion.getResult().at("rendering").at("intensityClippedPixelRate").get<double>(), 0.5);
        const auto warnings = fusion.getResult().at("warnings");
        ASSERT_EQ(warnings.size(), 1U);
        EXPECT_NE(warnings[0].at("file").get<std::string>().find("mosaic_image.tif"), std::string::npos);
        EXPECT_NE(warnings[0].at("reason").get<std::string>().find("64 of 128 pixels"), std::string::npos);
    }

    TEST_F(FusionRegressionTestClass, TheOutlineOfTheArtworkLeavesNoBlackFringe) {
        constexpr int SIDE = 64;
        constexpr int INTERIOR_BLACK = 40;
        // 30 et 3 ne sont pas multiples de 4 : le dernier pixel réduit couvre à la fois du fond et de l'œuvre. Avec 3,
        // aucun pixel réduit n'est entièrement noir.
        for (const int backgroundWidth : {30, 3}) {
            cv::Mat pixels(SIDE, SIDE, CV_16UC3, cv::Scalar::all(OWNER_VALUE));
            pixels.colRange(0, backgroundWidth).setTo(0);
            pixels.at<cv::Vec3w>(INTERIOR_BLACK, INTERIOR_BLACK) = {0, 0, 0};
            auto owner = place(*makeTile(directory, OWNER_ID, pixels));
            owner.artworkMask = quarterArtworkMask(pixels);
            auto neighbor = place(*makeTile(directory, NEIGHBOR_ID, cv::Mat(SIDE, SIDE, CV_16UC3, cv::Scalar::all(NEIGHBOR_VALUE))));
            neighbor.territory.clear();
            StepsNs::FusionContext context;
            context.canvasSize = pixels.size();
            context.tiles = {owner, neighbor};
            const auto block = StepsNs::renderBlock({0, 0, SIDE, SIDE}, context);
            EXPECT_EQ(cv::countNonZero(block.provenance.colRange(0, backgroundWidth) != NEIGHBOR_ID), 0) << backgroundWidth;
            EXPECT_EQ(cv::countNonZero(block.provenance.colRange(backgroundWidth, SIDE) != OWNER_ID), 0) << backgroundWidth;
            EXPECT_EQ(block.imageRgb.at<cv::Vec3w>(INTERIOR_BLACK, INTERIOR_BLACK), cv::Vec3w(0, 0, 0));
        }
    }

    TEST_F(FusionRegressionTestClass, NoiseInTheBlackBackgroundDoesNotReplaceTheNeighbor) {
        constexpr int SIDE = 64, BACKGROUND_WIDTH = 32, NOISE_ROW = 20;
        cv::Mat pixels(SIDE, SIDE, CV_16UC3, cv::Scalar::all(OWNER_VALUE));
        pixels.colRange(0, BACKGROUND_WIDTH).setTo(0);
        // Presque noirs, loin du contour puis juste à côté : leur moyenne réduite vaut 0, ils restent du fond.
        for (const int column : {10, BACKGROUND_WIDTH - 2}) pixels.at<cv::Vec3w>(NOISE_ROW, column) = {1, 1, 1};
        auto owner = place(*makeTile(directory, OWNER_ID, pixels));
        owner.artworkMask = quarterArtworkMask(pixels);
        auto neighbor = place(*makeTile(directory, NEIGHBOR_ID, cv::Mat(SIDE, SIDE, CV_16UC3, cv::Scalar::all(NEIGHBOR_VALUE))));
        neighbor.territory.clear();
        StepsNs::FusionContext context;
        context.canvasSize = pixels.size();
        context.tiles = {owner, neighbor};
        const auto block = StepsNs::renderBlock({0, 0, SIDE, SIDE}, context);
        EXPECT_EQ(cv::countNonZero(block.provenance.colRange(0, BACKGROUND_WIDTH) != NEIGHBOR_ID), 0);
        EXPECT_EQ(cv::countNonZero(block.provenance.colRange(BACKGROUND_WIDTH, SIDE) != OWNER_ID), 0);
    }

    TEST_F(FusionRegressionTestClass, MaskedSeamHasNoDarkFringeAcrossBlocks) {
        constexpr int WIDTH = 160;
        constexpr int HEIGHT = DataNs::BLOCK_SIZE + 96;
        constexpr int SEAM = WIDTH / 2;
        constexpr int CONTOUR = DataNs::BLOCK_SIZE + 4;
        const cv::Size size(WIDTH, HEIGHT);
        cv::Mat ownerPixels(size, CV_16UC3, cv::Scalar::all(OWNER_VALUE));
        const cv::Mat neighborPixels(size, CV_16UC3, cv::Scalar::all(OWNER_VALUE));
        ownerPixels.rowRange(0, CONTOUR).setTo(0);
        auto owner = place(*makeTile(directory, OWNER_ID, ownerPixels));
        auto neighbor = place(*makeTile(directory, NEIGHBOR_ID, neighborPixels));
        owner.artworkMask = quarterArtworkMask(ownerPixels);
        owner.territory = {polygon({0, 0, SEAM, HEIGHT})};
        neighbor.territory = {polygon({SEAM, 0, WIDTH - SEAM, HEIGHT})};

        StepsNs::FusionContext context;
        context.canvasSize = size;
        context.tiles = {owner, neighbor};
        StepsNs::FusionRendererClass renderer(context);
        const auto upper = renderer.render({0, 0, WIDTH, DataNs::BLOCK_SIZE});
        const auto lower = renderer.render({0, DataNs::BLOCK_SIZE, WIDTH, HEIGHT - DataNs::BLOCK_SIZE});
        EXPECT_EQ(cv::norm(upper.imageRgb, neighborPixels.rowRange(0, DataNs::BLOCK_SIZE), cv::NORM_INF), 0);
        EXPECT_EQ(cv::norm(lower.imageRgb, neighborPixels.rowRange(DataNs::BLOCK_SIZE, HEIGHT), cv::NORM_INF), 0);
        EXPECT_EQ(lower.provenance.at<std::uint16_t>(0, SEAM - 1), NEIGHBOR_ID);
        EXPECT_EQ(lower.provenance.at<std::uint16_t>(CONTOUR - DataNs::BLOCK_SIZE, SEAM - 1), OWNER_ID);
    }

    TEST_F(FusionRegressionTestClass, AnOpaqueBlackBackgroundIsOutsideTheArtwork) {
        constexpr int OPAQUE_ALPHA = 65535;
        cv::Mat pixels(SMALL_SIDE, SMALL_SIDE, CV_16UC4, cv::Scalar(OWNER_VALUE, OWNER_VALUE, OWNER_VALUE, OPAQUE_ALPHA));
        pixels.row(0).setTo(cv::Scalar(0, 0, 0, OPAQUE_ALPHA));
        pixels.at<cv::Vec4w>(3, 3) = {0, 0, 0, OPAQUE_ALPHA};
        const cv::Mat mask = DataNs::computeArtworkMask(pixels);
        EXPECT_EQ(cv::countNonZero(mask.row(0)), 0);
        EXPECT_EQ(cv::countNonZero(mask.rowRange(1, SMALL_SIDE)), (SMALL_SIDE - 1) * SMALL_SIDE);
    }

    TEST_F(FusionRegressionTestClass, WideCompressedStripsAreDecodedOnceEvenWhenTheCacheIsTooSmall) {
        constexpr int WIDTH = 2048, HEIGHT = 1024, STRIP_ROWS = 256, STRIP_COUNT = 4, TOP = 100;
        const auto source = directory / "wide.tif";
        writeStrips(source, cv::Mat(HEIGHT, WIDTH, CV_8UC1, cv::Scalar(1)), {COMPRESSION_ADOBE_DEFLATE, STRIP_ROWS});
        StepsNs::PlacedTile tile;
        tile.sourcePath = source;
        tile.levelZeroInSource = true;
        tile.mosaicRect = {0, TOP, WIDTH, HEIGHT};   // décalée : une rangée de blocs touche trois bandes
        tile.territory.push_back(polygon(tile.mosaicRect));
        StepsNs::FusionContext context;
        context.canvasSize = {WIDTH, TOP + HEIGHT};
        context.tiles = {tile};
        StepsNs::FusionRendererClass renderer(context, {1, std::size_t{2} * WIDTH * STRIP_ROWS});   // deux bandes
        for (int top = 0; top < context.canvasSize.height; top += DataNs::BLOCK_SIZE)
            for (int left = 0; left < WIDTH; left += DataNs::BLOCK_SIZE)
                renderer.render(cv::Rect(left, top, DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE) & cv::Rect({0, 0}, context.canvasSize));
        EXPECT_EQ(renderer.getStatistics().stripDecodeCount, STRIP_COUNT);
        EXPECT_LE(renderer.getStatistics().peakCacheBytes, std::size_t{3} * WIDTH * STRIP_ROWS);
    }

    TEST_F(FusionRegressionTestClass, ArtworkMaskSurvivesCheckpointAndOldFilesRemainReadable) {
        DataNs::TileTerritory territory;
        unsigned char values[]{0, VALID_PIXEL, 0, VALID_PIXEL, 0, VALID_PIXEL};
        territory.artworkMask = cv::Mat(2, 3, CV_8UC1, values).clone();
        StepNs::DataStoreClass store;
        store.replace("territories", std::vector<DataNs::TileTerritory>{territory});
        const auto serializer = CheckpointNs::pipelineTypes().at("Territories");
        serializer.first(store, "territories", directory);
        StepNs::DataStoreClass restored;
        serializer.second(restored, "territories", directory);
        EXPECT_EQ(cv::norm(restored.get<std::vector<DataNs::TileTerritory>>("territories")[0].artworkMask,
                           territory.artworkMask, cv::NORM_INF), 0);
        std::ofstream(directory / "territories.json") << R"([{"tileIndex":0,"polygons":[],"holes":[]}])";
        serializer.second(restored, "territories", directory);
        EXPECT_TRUE(restored.get<std::vector<DataNs::TileTerritory>>("territories")[0].artworkMask.empty());
    }

    TEST_F(FusionRegressionTestClass, PhysicalResolutionAndIccSurviveTiffCropExport) {
        const auto source = directory / "mosaic.tif";
        const auto output = directory / "crop.tif";
        IONs::TiledTiffWriterClass writer;
        const auto profile = makeProfile("RGB ", 1);
        writer.setIccProfile(profile);
        writer.setResolution({HORIZONTAL_DPI, VERTICAL_DPI, RESUNIT_INCH});
        std::string error;
        ASSERT_TRUE(writer.open(source, {SMALL_SIDE, SMALL_SIDE}, CV_16UC3, error));
        ASSERT_TRUE(writer.writeBlock({0, 0}, cv::Mat(SMALL_SIDE, SMALL_SIDE, CV_16UC3, cv::Scalar::all(OWNER_VALUE)), error));
        ASSERT_TRUE(writer.close(error));
        ASSERT_TRUE(IONs::copyRegionToTiledTiff(source, {1, 1, 4, 4}, output, error)) << error;
        const auto resolution = IONs::readTiffResolution(output);
        EXPECT_EQ(resolution.horizontal, HORIZONTAL_DPI);
        EXPECT_EQ(resolution.vertical, VERTICAL_DPI);
        EXPECT_EQ(resolution.unit, RESUNIT_INCH);
        std::vector<std::uint8_t> embedded;
        double horizontal = 0, vertical = 0;
        ASSERT_TRUE(IONs::PyramidalTiffReaderClass(output).readMetadata(embedded, horizontal, vertical, error));
        EXPECT_EQ(embedded, profile);
    }

    TEST_F(FusionRegressionTestClass, FusionResolutionFollowsTheOrientedSourceRaster) {
        const auto source = directory / "oriented.tif";
        const cv::Mat pixels(REGION_SIDE, SMALL_SIDE, CV_16UC3, cv::Scalar::all(OWNER_VALUE));
        writeStrips(source, pixels);
        {
            const std::unique_ptr<TIFF, decltype(&TIFFClose)> file(IONs::openTiff(source, "r+"), &TIFFClose);
            ASSERT_NE(file, nullptr);
            TIFFSetField(file.get(), TIFFTAG_XRESOLUTION, static_cast<double>(HORIZONTAL_DPI));
            TIFFSetField(file.get(), TIFFTAG_YRESOLUTION, static_cast<double>(VERTICAL_DPI));
            TIFFSetField(file.get(), TIFFTAG_RESOLUTIONUNIT, RESUNIT_INCH);
            TIFFSetField(file.get(), TIFFTAG_ORIENTATION, ORIENTATION_RIGHTTOP);
            ASSERT_TRUE(TIFFRewriteDirectory(file.get()));
        }
        const auto cached = makeTile(directory, OWNER_ID, cv::Mat(SMALL_SIDE, REGION_SIDE, CV_16UC3, cv::Scalar::all(OWNER_VALUE)));
        auto tile = std::make_shared<DataNs::TileClass>(OWNER_ID, source, cached->getTiff(), REGION_SIDE, SMALL_SIDE, CV_16UC3);
        StepNs::DataStoreClass store;
        fillStore(store, {tile});
        StepsNs::FusionStepClass fusion({IONs::pathToUtf8(directory / "cache")});
        fusion.setDataStore(store);
        ASSERT_TRUE(fusion.execute()) << fusion.getResult();
        const auto resolution = IONs::readTiffResolution(fusion.getOutput().value.imagePath);
        EXPECT_EQ(resolution.horizontal, VERTICAL_DPI);
        EXPECT_EQ(resolution.vertical, HORIZONTAL_DPI);
    }

}
