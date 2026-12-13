// tests/steps/test_fusion_benchmark.cpp
#include "core/data/algorithm_types.h"
#include "core/data/tile.h"
#include "core/io/pyramid_cache.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"
#include "core/step/data_store.h"
#include "core/step/step.h"
#include "steps/fusion_step.h"

#include <gtest/gtest.h>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/types.hpp>
#include <tiff.h>
#include <tiffio.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <ratio>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {

    namespace fs = std::filesystem;
    constexpr int WIDTH = 8192;
    constexpr int HEIGHT = 1024;
    constexpr int STRIP_HEIGHT = 256;
    constexpr int TILE_COUNT = 2;
    constexpr int REPEATS = 3;
    constexpr int BITS_PER_SAMPLE = 16;
    constexpr int MINIMUM_VALUE = 10000;
    constexpr int TILE_VALUE_OFFSET = 1000;
    constexpr int CHANNEL_VALUE_OFFSET = 5000;
    constexpr int COLUMN_PERIOD = 97;
    constexpr int ROW_PERIOD = 53;
    constexpr std::uint64_t HASH_OFFSET = 14695981039346656037ULL;
    constexpr std::uint64_t HASH_PRIME = 1099511628211ULL;
    constexpr std::uint64_t BASELINE_GRAY_HASH = 14980131873303733189ULL;
    constexpr std::uint64_t BASELINE_RGB_HASH = 13679422735785858801ULL;

    void writeSource(const fs::path& path, const cv::Mat& image) {
        const std::unique_ptr<TIFF, decltype(&TIFFClose)> file(IONs::openTiff(path, "w"), &TIFFClose);
        ASSERT_NE(file, nullptr);
        TIFFSetField(file.get(), TIFFTAG_IMAGEWIDTH, image.cols);
        TIFFSetField(file.get(), TIFFTAG_IMAGELENGTH, image.rows);
        TIFFSetField(file.get(), TIFFTAG_BITSPERSAMPLE, BITS_PER_SAMPLE);
        TIFFSetField(file.get(), TIFFTAG_SAMPLESPERPIXEL, image.channels());
        TIFFSetField(file.get(), TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
        TIFFSetField(file.get(), TIFFTAG_PHOTOMETRIC, image.channels() == 1 ? PHOTOMETRIC_MINISBLACK : PHOTOMETRIC_RGB);
        TIFFSetField(file.get(), TIFFTAG_COMPRESSION, COMPRESSION_ADOBE_DEFLATE);
        TIFFSetField(file.get(), TIFFTAG_ROWSPERSTRIP, STRIP_HEIGHT);
        for (int row = 0; row < image.rows; row += STRIP_HEIGHT) {
            const auto bytes = static_cast<tmsize_t>(STRIP_HEIGHT) * static_cast<tmsize_t>(image.step);
            ASSERT_EQ(TIFFWriteEncodedStrip(file.get(), row / STRIP_HEIGHT, const_cast<unsigned char*>(image.ptr(row)), bytes), bytes);
        }
    }

    cv::Mat makeSourcePixels(int channels, int index) {
        cv::Mat pixels(HEIGHT, WIDTH, CV_MAKETYPE(CV_16U, channels));
        for (int row = 0; row < pixels.rows; ++row)
            for (int column = 0; column < pixels.cols; ++column)
                for (int channel = 0; channel < channels; ++channel)
                    pixels.ptr<std::uint16_t>(row)[column * channels + channel] =
                        static_cast<std::uint16_t>(MINIMUM_VALUE + index * TILE_VALUE_OFFSET + channel * CHANNEL_VALUE_OFFSET +
                                                  column % COLUMN_PERIOD + row % ROW_PERIOD);
        return pixels;
    }

    void prepareScene(const fs::path& directory, int channels, StepNs::DataStoreClass& store) {
        DataNs::TileList tiles;
        std::vector<DataNs::TilePositionData> positions;
        std::vector<DataNs::TileTerritory> territories;
        for (int index = 0; index < TILE_COUNT; ++index) {
            const auto pixels = makeSourcePixels(channels, index);
            const auto source = directory / ("source_" + std::to_string(index) + ".tif");
            writeSource(source, pixels);
            IONs::PyramidCacheEntry entry;
            std::string error;
            ASSERT_TRUE(IONs::preparePyramidCache(source, directory / "pyramids", entry, error)) << error;
            ASSERT_TRUE(entry.levelZeroInSource);   // vérifier explicitement le cas cache sans pleine résolution
            tiles.push_back(std::make_shared<DataNs::TileClass>(index, source, entry.pyramidPath, WIDTH, HEIGHT, pixels.type()));
            const int left = index * (WIDTH - DataNs::BLOCK_SIZE);
            positions.push_back({index, cv::Point2d(left, 0), 0.0});
            DataNs::TileTerritory territory;
            territory.tileIndex = index;
            const int first = index ? WIDTH - DataNs::BLOCK_SIZE / 2 : 0;
            const int last = index ? 2 * WIDTH - DataNs::BLOCK_SIZE : WIDTH - DataNs::BLOCK_SIZE / 2;
            territory.polygons = {{{first, 0}, {last - 1, 0}, {last - 1, HEIGHT - 1}, {first, HEIGHT - 1}}};
            territory.holes.resize(1);
            territories.push_back(territory);
        }
        store.replace("tiles", tiles);
        store.replace("positions", positions);
        store.replace("territories", territories);
    }

    // Rétablit les pixels de référence dans la seule bande où le fondu peut les modifier.
    void restoreBenchmarkSeam(cv::Mat& block, cv::Point origin, int sourceChannels) {
        constexpr int BLEND_RADIUS = 24;
        constexpr int SEAM = WIDTH - DataNs::BLOCK_SIZE / 2;
        const int start = std::max(origin.x, SEAM - BLEND_RADIUS);
        const int end = std::min(origin.x + block.cols, SEAM + BLEND_RADIUS);
        for (int row = 0; row < block.rows; ++row)
            for (int column = start; column < end; ++column) {
                const int tile = column < SEAM ? 0 : 1;
                const int sourceX = column - tile * (WIDTH - DataNs::BLOCK_SIZE);
                auto& pixel = block.at<cv::Vec3w>(row, column - origin.x);
                for (int channel = 0; channel < pixel.channels; ++channel) {
                    const int sourceChannel = sourceChannels == 1 ? 0 : channel;
                    pixel[channel] = static_cast<std::uint16_t>(MINIMUM_VALUE + tile * TILE_VALUE_OFFSET +
                        sourceChannel * CHANNEL_VALUE_OFFSET + sourceX % COLUMN_PERIOD +
                        (origin.y + row) % ROW_PERIOD);
                }
            }
    }

    std::uint64_t hashMosaic(const DataNs::Mosaic& mosaic, int referenceChannels = 0) {
        IONs::PyramidalTiffReaderClass reader(mosaic.imagePath);
        std::uint64_t hash = HASH_OFFSET;
        for (int row = 0; row < HEIGHT; row += DataNs::BLOCK_SIZE)
            for (int column = 0; column < mosaic.canvasSize.width; column += DataNs::BLOCK_SIZE) {
                cv::Mat block;
                std::string error;
                if (!reader.readRegion(0, {column, row, DataNs::BLOCK_SIZE, DataNs::BLOCK_SIZE}, block, error))
                    throw std::runtime_error(error);
                if (referenceChannels != 0) restoreBenchmarkSeam(block, {column, row}, referenceChannels);
                for (std::size_t offset = 0; offset < block.total() * block.elemSize(); ++offset) {
                    hash ^= block.data[offset];
                    hash *= HASH_PRIME;
                }
            }
        return hash;
    }

    struct FusionSample {
        double milliseconds;
        std::uint64_t hash;
        std::uint64_t referenceHash;
        StepNs::Json report;
    };

    FusionSample measureFusion(const fs::path& scene, StepNs::DataStoreClass& store, int channels) {
        StepsNs::FusionStepClass fusion({IONs::pathToUtf8(scene / "cache")});
        fusion.setDataStore(store);
        const auto started = std::chrono::steady_clock::now();
        if (!fusion.execute()) throw std::runtime_error(fusion.getResult().dump());
        const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        const auto& mosaic = fusion.getOutput().value;
        return {elapsed, hashMosaic(mosaic), hashMosaic(mosaic, channels), fusion.getResult()};
    }

    // Le gain visé par #331 : un fichier ouvert une fois par tuile, une bande décodée une fois, quel que soit le
    // nombre de blocs.
    void expectEachStripIsDecodedOnce(const StepNs::Json& rendering) {
        EXPECT_EQ(rendering.at("openCount").get<int>(), TILE_COUNT);
        EXPECT_EQ(rendering.at("stripDecodeCount").get<int>(), TILE_COUNT * HEIGHT / STRIP_HEIGHT);
        EXPECT_EQ(rendering.at("tileDecodeCount").get<int>(), 0);
    }

    void benchmarkScene(const fs::path& scene, int channels) {
        fs::create_directories(scene);
        StepNs::DataStoreClass store;
        prepareScene(scene, channels, store);
        const auto warmup = measureFusion(scene, store, channels);
        EXPECT_EQ(warmup.referenceHash, channels == 1 ? BASELINE_GRAY_HASH : BASELINE_RGB_HASH);
        std::vector<double> durations;
        for (int repeat = 0; repeat < REPEATS; ++repeat) {
            const auto sample = measureFusion(scene, store, channels);
            EXPECT_EQ(sample.hash, warmup.hash);
            durations.push_back(sample.milliseconds);
            std::cout << "FUSION_SAMPLE channels=" << channels << " ms=" << sample.milliseconds << " hash=" << sample.hash;
            std::cout << '\n';
            expectEachStripIsDecodedOnce(sample.report.at("rendering"));
            if (repeat == REPEATS - 1) std::cout << "FUSION_REPORT " << sample.report.dump() << '\n';
        }
        std::sort(durations.begin(), durations.end());
        std::cout << "FUSION_MEDIAN channels=" << channels << " milliseconds=" << durations[durations.size() / 2] << '\n';
    }

    TEST(FusionBenchmark, FullResolutionStripsGrayAndRgb) {
        const auto directory = fs::temp_directory_path() / ("fusion-benchmark-331-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(directory);
        for (const int channels : {1, 3}) benchmarkScene(directory / std::to_string(channels), channels);
        std::error_code error;
        fs::remove_all(directory, error);
    }

}
