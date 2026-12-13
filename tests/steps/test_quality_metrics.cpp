// tests/steps/test_quality_metrics.cpp
#include "algorithms/verification/quality_metrics.h"
#include "core/data/algorithm_types.h"
#include "core/data/pair_residual.h"
#include "core/data/quality_report.h"
#include "core/data/tile.h"
#include "core/io/tiled_tiff_writer.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>   // IWYU pragma: keep (json::parse, json::object, comparaison)
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {

    namespace fs = std::filesystem;

    // Canevas de 3 x 2 blocs : couture et trou peuvent tomber sur la grille des blocs.
    constexpr int CANVAS_WIDTH = 1100;
    constexpr int CANVAS_HEIGHT = 700;
    constexpr std::uint16_t BASE_VALUE = 30000;
    constexpr std::uint16_t BRIGHTER_VALUE = 36000;   // + 20 % d'intensité
    constexpr std::uint16_t SATURATED_VALUE = 65535;
    constexpr std::uint8_t VALID = 255;
    constexpr int SEAM_ON_BLOCK_EDGE_X = 512;   // tuile 0 à gauche, tuile 1 à droite : frontière sur la grille
    constexpr int SEAM_INSIDE_BLOCK_X = 600;
    constexpr int CORNER_SIZE = 50;             // vide relié au bord : hors de l'œuvre
    constexpr int CLIPPED_ROWS = 70;            // 10 % des lignes saturées
    constexpr double HOLE_CENTER_X = 514.5;
    constexpr double HOLE_CENTER_Y = 309.5;
    constexpr int TILE_SIZE = 100;
    constexpr double TILE_STEP = 90.0;
    constexpr double SMALL_RESIDUAL = 0.5;
    constexpr double TO_CHECK_RESIDUAL = 3.0;
    constexpr double FAILED_RESIDUAL = 6.0;
    constexpr double SEAM_TOLERANCE = 0.01;

    // Trou de 30 x 20 px à cheval sur la colonne de blocs x = 512.
    constexpr int BIG_HOLE_X = 500;
    constexpr int BIG_HOLE_Y = 300;
    constexpr int BIG_HOLE_WIDTH = 30;
    constexpr int BIG_HOLE_HEIGHT = 20;
    // Trou de 5 x 5 px : compté dans la couverture, pas listé.
    constexpr int SMALL_HOLE_X = 800;
    constexpr int SMALL_HOLE_Y = 200;
    constexpr int SMALL_HOLE_SIDE = 5;
    // Trou de 30 x 30 px à cheval sur la ligne et la colonne de blocs (512, 512).
    constexpr int CORNER_HOLE_ORIGIN = 500;
    constexpr int CORNER_HOLE_SIDE = 30;
    // Petites zones de la tuile 1 (périmètre < 20 frontières) au milieu de la tuile 0, à y = 300.
    constexpr int PATCH_Y = 300;
    constexpr int PATCH_HEIGHT = 3;
    constexpr int PATCH_HALF_WIDTH = 4;          // 4 colonnes de chaque côté de x = 512 : 11 + 11 frontières
    constexpr int SEPARATE_PATCH_LEFT_X = 500;   // 4 x 3 : 14 frontières, loin du bord de case
    constexpr int SEPARATE_PATCH_RIGHT_X = 520;
    constexpr int SEPARATE_PATCH_WIDTH = 4;

    cv::Rect bigHole() { return {BIG_HOLE_X, BIG_HOLE_Y, BIG_HOLE_WIDTH, BIG_HOLE_HEIGHT}; }

    cv::Rect smallHole() { return {SMALL_HOLE_X, SMALL_HOLE_Y, SMALL_HOLE_SIDE, SMALL_HOLE_SIDE}; }

    // Rapport attendu tel que qualityReportToJson l'écrit.
    constexpr const char* REPORT_JSON = R"({
        "status": "completed", "overallVerdict": "echec",
        "coverage": {"verdict": "echec", "measured": true, "validPercent": 99.5,
                     "holes": [{"x": 10.5, "y": 20.5, "box": [5, 15, 11, 11], "pixels": 121}]},
        "positioning": {"verdict": "a_verifier", "measured": true, "medianResidualPx": 0.5, "maxResidualPx": 3.0,
                        "rejectedPairs": [{"tileIdA": 2, "tileIdB": 3, "x": 95.0, "y": 140.0}],
                        "isolatedTiles": [{"tileId": 4, "x": -1.0, "y": -1.0}]},
        "seams": {"verdict": "a_verifier", "measured": false,
                  "problematicSeams": [{"tileIdA": 0, "tileIdB": 1, "x": 512.0, "y": 300.0,
                                        "meanIntensityDiff": 0.09, "gradientDiff": 0.01}]},
        "saturation": {"verdict": "ok", "measured": true, "clippedRate": 0.02}})";

    struct TemporaryDirectory {
        fs::path path;

        TemporaryDirectory() {
            static std::atomic_uint64_t nextId = 0;
            const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path = fs::temp_directory_path() / ("kikirpa_quality_metrics_test_" + std::to_string(timestamp) + "_" +
                                                std::to_string(nextId.fetch_add(1)));
            fs::create_directories(path);
        }

        ~TemporaryDirectory() {
            std::error_code errorCode;
            fs::remove_all(path, errorCode);
        }

        TemporaryDirectory(const TemporaryDirectory&) = delete;
        TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
        TemporaryDirectory(TemporaryDirectory&&) = delete;
        TemporaryDirectory& operator=(TemporaryDirectory&&) = delete;
    };

    // Écrit l'image bloc par bloc, comme fusion.
    void writeTiled(const fs::path& path, const cv::Mat& image) {
        IONs::TiledTiffWriterClass writer;
        std::string errorMessage;
        ASSERT_TRUE(writer.open(path, image.size(), image.type(), errorMessage)) << errorMessage;
        for (int blockY = 0; blockY < image.rows; blockY += DataNs::BLOCK_SIZE) {
            for (int blockX = 0; blockX < image.cols; blockX += DataNs::BLOCK_SIZE) {
                const cv::Rect block(blockX, blockY, std::min(DataNs::BLOCK_SIZE, image.cols - blockX),
                                     std::min(DataNs::BLOCK_SIZE, image.rows - blockY));
                ASSERT_TRUE(writer.writeBlock(block.tl(), image(block), errorMessage)) << errorMessage;
            }
        }
        ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    }

    // Mosaïque de deux tuiles (identifiants 0 et 1, frontière verticale en seamX). Les pixels invalides sont à 0
    // dans l'image, le masque et la provenance, comme dans les fichiers de fusion.
    struct SyntheticMosaic {
        cv::Mat image{CANVAS_HEIGHT, CANVAS_WIDTH, CV_16UC3, cv::Scalar::all(BASE_VALUE)};
        cv::Mat provenance{CANVAS_HEIGHT, CANVAS_WIDTH, CV_16UC1, cv::Scalar(0)};
        cv::Mat mask{CANVAS_HEIGHT, CANVAS_WIDTH, CV_8UC1, cv::Scalar(VALID)};

        cv::Rect right;

        explicit SyntheticMosaic(int seamX) : right(seamX, 0, CANVAS_WIDTH - seamX, CANVAS_HEIGHT) {
            provenance(right).setTo(cv::Scalar(1));
        }

        void setRightValue(std::uint16_t value) { image(right).setTo(cv::Scalar::all(value)); }

        void invalidate(const cv::Rect& area) {
            image(area).setTo(cv::Scalar::all(0));
            provenance(area).setTo(cv::Scalar(0));
            mask(area).setTo(cv::Scalar(0));
        }

        DataNs::Mosaic write(const fs::path& directory) const {
            DataNs::Mosaic mosaic{directory / "mosaic_image.tif", directory / "mosaic_provenance.tif",
                                  directory / "mosaic_mask.tif", image.size()};
            writeTiled(mosaic.imagePath, image);
            writeTiled(mosaic.provenancePath, provenance);
            writeTiled(mosaic.maskPath, mask);
            return mosaic;
        }
    };

    DataNs::TileList makeTiles(int count) {
        DataNs::TileList tiles;
        for (int tileId = 0; tileId < count; ++tileId)
            tiles.push_back(std::make_shared<DataNs::TileClass>(tileId, "tile.tif", "tile_cache.tif", TILE_SIZE,
                                                                TILE_SIZE, CV_16UC3));
        return tiles;
    }

    // Une seule tuile connue : le positionnement est mesuré et n'a rien à signaler ; seule la mosaïque compte.
    const DataNs::TileList& singleTile() {
        static const DataNs::TileList tiles = makeTiles(1);
        return tiles;
    }

    VerificationNs::QualityInputs inputsFor(const DataNs::Mosaic& mosaic) {
        VerificationNs::QualityInputs inputs;
        inputs.mosaic = mosaic;
        inputs.tiles = &singleTile();
        return inputs;
    }

    // Grille 2 x 2 : 0 1 / 2 3.
    void linkGrid(DataNs::TileList& tiles) {
        tiles[0]->setNeighbours(nullptr, tiles[1].get(), nullptr, tiles[2].get());
        tiles[1]->setNeighbours(tiles[0].get(), nullptr, nullptr, tiles[3].get());
        tiles[2]->setNeighbours(nullptr, tiles[3].get(), tiles[0].get(), nullptr);
        tiles[3]->setNeighbours(tiles[2].get(), nullptr, tiles[1].get(), nullptr);
    }

    std::vector<DataNs::TilePositionData> gridPositions() {
        return {{0, {0.0, 0.0}, 0.0}, {1, {TILE_STEP, 0.0}, 0.0}, {2, {0.0, TILE_STEP}, 0.0},
                {3, {TILE_STEP, TILE_STEP}, 0.0}};
    }

    DataNs::PairResidual residual(int tileIdA, int tileIdB, double norm) {
        return {tileIdA, tileIdB, {norm, 0.0}, norm};
    }

}

// Le cas de l'issue 333 : un trou et une couture décalée de 20 % d'intensité doivent être signalés.
TEST(QualityMetricsTest, ReportsInteriorHoleAndBrighterSeam) {
    const TemporaryDirectory directory;
    SyntheticMosaic synthetic(SEAM_ON_BLOCK_EDGE_X);
    synthetic.setRightValue(BRIGHTER_VALUE);
    synthetic.invalidate(bigHole());
    const DataNs::Mosaic mosaic = synthetic.write(directory.path);

    const DataNs::QualityReport report = VerificationNs::computeQualityMetrics(inputsFor(mosaic));

    EXPECT_EQ(report.status, DataNs::QualityStatus::Completed);
    ASSERT_EQ(report.holes.size(), 1U);
    EXPECT_EQ(report.holes[0].pixelCount, bigHole().area());
    EXPECT_EQ(report.holes[0].boundingBox, bigHole());
    EXPECT_DOUBLE_EQ(report.holes[0].center.x, HOLE_CENTER_X);
    EXPECT_DOUBLE_EQ(report.holes[0].center.y, HOLE_CENTER_Y);
    EXPECT_EQ(report.coverageVerdict, DataNs::QualityVerdict::Failed);

    ASSERT_FALSE(report.problematicSeams.empty());
    for (const DataNs::SeamIssue& seam : report.problematicSeams) {
        EXPECT_EQ(seam.tileIdA, 0);   // la tuile 0 compte : le masque, pas l'identifiant, dit ce qui est valide
        EXPECT_EQ(seam.tileIdB, 1);
        EXPECT_NEAR(seam.meanIntensityDiff, (BRIGHTER_VALUE - BASE_VALUE) / 65535.0, SEAM_TOLERANCE);
        EXPECT_NEAR(seam.center.x, SEAM_ON_BLOCK_EDGE_X, 1.0);
    }
    EXPECT_EQ(report.seamVerdict, DataNs::QualityVerdict::ToCheck);
    EXPECT_EQ(report.overallVerdict, DataNs::QualityVerdict::Failed);
    EXPECT_FALSE(report.annotatedThumbnail.empty());
}

TEST(QualityMetricsTest, SeamInsideBlockIsReportedLikeOneOnTheBlockGrid) {
    const TemporaryDirectory directory;
    SyntheticMosaic synthetic(SEAM_INSIDE_BLOCK_X);
    synthetic.setRightValue(BRIGHTER_VALUE);
    const DataNs::Mosaic mosaic = synthetic.write(directory.path);

    const DataNs::QualityReport report = VerificationNs::computeQualityMetrics(inputsFor(mosaic));

    ASSERT_FALSE(report.problematicSeams.empty());
    for (const DataNs::SeamIssue& seam : report.problematicSeams) {
        EXPECT_NEAR(seam.meanIntensityDiff, (BRIGHTER_VALUE - BASE_VALUE) / 65535.0, SEAM_TOLERANCE);
        EXPECT_NEAR(seam.gradientDiff, 0.0, SEAM_TOLERANCE);   // bandes symétriques : même gradient des deux côtés
    }
}

TEST(QualityMetricsTest, EvenSeamAndBorderConnectedVoidPass) {
    const TemporaryDirectory directory;
    SyntheticMosaic synthetic(SEAM_ON_BLOCK_EDGE_X);
    synthetic.invalidate({0, 0, CORNER_SIZE, CORNER_SIZE});
    synthetic.invalidate(smallHole());
    const DataNs::Mosaic mosaic = synthetic.write(directory.path);

    const DataNs::QualityReport report = VerificationNs::computeQualityMetrics(inputsFor(mosaic));

    EXPECT_TRUE(report.holes.empty());
    EXPECT_TRUE(report.problematicSeams.empty());
    const double valid = CANVAS_WIDTH * CANVAS_HEIGHT - CORNER_SIZE * CORNER_SIZE - smallHole().area();
    EXPECT_DOUBLE_EQ(report.validCoveragePercent, 100.0 * valid / (valid + smallHole().area()));
    EXPECT_EQ(report.coverageVerdict, DataNs::QualityVerdict::Ok);
    EXPECT_EQ(report.seamVerdict, DataNs::QualityVerdict::Ok);
    EXPECT_EQ(report.saturationVerdict, DataNs::QualityVerdict::Ok);
    EXPECT_DOUBLE_EQ(report.clippedPixelRate, 0.0);   // les zones invalides (à 0) ne comptent pas
    EXPECT_EQ(report.overallVerdict, DataNs::QualityVerdict::Ok);
}

TEST(QualityMetricsTest, ClippedPixelsAboveThresholdNeedCheck) {
    const TemporaryDirectory directory;
    SyntheticMosaic synthetic(SEAM_ON_BLOCK_EDGE_X);
    synthetic.image(cv::Rect(0, 0, CANVAS_WIDTH, CLIPPED_ROWS)).setTo(cv::Scalar::all(SATURATED_VALUE));
    const DataNs::Mosaic mosaic = synthetic.write(directory.path);

    const DataNs::QualityReport report = VerificationNs::computeQualityMetrics(inputsFor(mosaic));

    EXPECT_DOUBLE_EQ(report.clippedPixelRate, static_cast<double>(CLIPPED_ROWS) / CANVAS_HEIGHT);
    EXPECT_EQ(report.saturationVerdict, DataNs::QualityVerdict::ToCheck);
}

// removeMosaicCache : l'export a supprimé les fichiers de fusion. Rien n'échoue ; ce qui n'est pas mesuré est
// « à vérifier ».
TEST(QualityMetricsTest, MissingMosaicFilesAreNotMeasured) {
    const TemporaryDirectory directory;
    SyntheticMosaic synthetic(SEAM_ON_BLOCK_EDGE_X);
    synthetic.setRightValue(BRIGHTER_VALUE);
    const DataNs::Mosaic mosaic = synthetic.write(directory.path);
    fs::remove(mosaic.maskPath);

    DataNs::QualityReport report = VerificationNs::computeQualityMetrics(inputsFor(mosaic));
    EXPECT_EQ(report.status, DataNs::QualityStatus::Completed);
    EXPECT_FALSE(report.coverageMeasured);
    EXPECT_FALSE(report.seamsMeasured);   // sans masque, l'identifiant 0 ne distingue pas la tuile 0 du vide
    EXPECT_FALSE(report.saturationMeasured);
    EXPECT_EQ(report.seamVerdict, DataNs::QualityVerdict::ToCheck);
    EXPECT_FALSE(report.annotatedThumbnail.empty());

    fs::remove(mosaic.imagePath);
    fs::remove(mosaic.provenancePath);
    report = VerificationNs::computeQualityMetrics(inputsFor(mosaic));
    EXPECT_EQ(report.status, DataNs::QualityStatus::Completed);
    EXPECT_TRUE(report.positioningMeasured);
    EXPECT_EQ(report.coverageVerdict, DataNs::QualityVerdict::ToCheck);
    EXPECT_EQ(report.overallVerdict, DataNs::QualityVerdict::ToCheck);
    EXPECT_TRUE(report.annotatedThumbnail.empty());
}

TEST(QualityMetricsTest, PositioningListsUnlinkedPairsWithTheirLocation) {
    DataNs::TileList tiles = makeTiles(4);
    linkGrid(tiles);
    const std::vector<DataNs::TilePositionData> positions = gridPositions();
    const std::vector<DataNs::PairResidual> residuals{residual(0, 1, SMALL_RESIDUAL), residual(0, 2, SMALL_RESIDUAL),
                                                      residual(1, 3, TO_CHECK_RESIDUAL)};
    VerificationNs::QualityInputs inputs;
    inputs.tiles = &tiles;
    inputs.positions = &positions;
    inputs.pairResiduals = &residuals;

    const DataNs::QualityReport report = VerificationNs::computeQualityMetrics(inputs);

    EXPECT_TRUE(report.positioningMeasured);
    EXPECT_DOUBLE_EQ(report.maxResidualPx, TO_CHECK_RESIDUAL);
    EXPECT_DOUBLE_EQ(report.medianResidualPx, SMALL_RESIDUAL);
    ASSERT_EQ(report.rejectedPairs.size(), 1U);
    EXPECT_EQ(report.rejectedPairs[0].tileIdA, 2);
    EXPECT_EQ(report.rejectedPairs[0].tileIdB, 3);
    EXPECT_EQ(report.rejectedPairs[0].center, cv::Point2d(TILE_STEP / 2 + TILE_SIZE / 2.0, TILE_STEP + TILE_SIZE / 2.0));
    EXPECT_TRUE(report.isolatedTiles.empty());
    EXPECT_EQ(report.positioningVerdict, DataNs::QualityVerdict::ToCheck);
}

TEST(QualityMetricsTest, IsolatedTileOrLargeResidualFailsPositioning) {
    DataNs::TileList tiles = makeTiles(4);
    linkGrid(tiles);
    const std::vector<DataNs::TilePositionData> positions = gridPositions();
    std::vector<DataNs::PairResidual> residuals{residual(0, 1, SMALL_RESIDUAL), residual(0, 2, SMALL_RESIDUAL)};
    VerificationNs::QualityInputs inputs;
    inputs.tiles = &tiles;
    inputs.positions = &positions;
    inputs.pairResiduals = &residuals;

    DataNs::QualityReport report = VerificationNs::computeQualityMetrics(inputs);
    ASSERT_EQ(report.isolatedTiles.size(), 1U);
    EXPECT_EQ(report.isolatedTiles[0].tileId, 3);
    EXPECT_EQ(report.isolatedTiles[0].center, cv::Point2d(TILE_STEP + TILE_SIZE / 2.0, TILE_STEP + TILE_SIZE / 2.0));
    EXPECT_EQ(report.positioningVerdict, DataNs::QualityVerdict::Failed);

    residuals.push_back(residual(1, 3, FAILED_RESIDUAL));
    residuals.push_back(residual(2, 3, SMALL_RESIDUAL));
    report = VerificationNs::computeQualityMetrics(inputs);
    EXPECT_TRUE(report.isolatedTiles.empty());
    EXPECT_EQ(report.positioningVerdict, DataNs::QualityVerdict::Failed);
}

// Un trou à cheval sur deux rangées de blocs reste un seul trou après la fin de la première rangée.
TEST(QualityMetricsTest, HoleAcrossBlockRowsIsOneHole) {
    const TemporaryDirectory directory;
    SyntheticMosaic synthetic(SEAM_ON_BLOCK_EDGE_X);
    const cv::Rect hole(CORNER_HOLE_ORIGIN, CORNER_HOLE_ORIGIN, CORNER_HOLE_SIDE, CORNER_HOLE_SIDE);
    synthetic.invalidate(hole);
    synthetic.invalidate(smallHole());
    const DataNs::Mosaic mosaic = synthetic.write(directory.path);

    const DataNs::QualityReport report = VerificationNs::computeQualityMetrics(inputsFor(mosaic));

    ASSERT_EQ(report.holes.size(), 1U);
    EXPECT_EQ(report.holes[0].boundingBox, hole);
    EXPECT_EQ(report.holes[0].pixelCount, hole.area());
    const double valid = CANVAS_WIDTH * CANVAS_HEIGHT - hole.area() - smallHole().area();
    EXPECT_DOUBLE_EQ(report.validCoveragePercent, 100.0 * valid / (valid + hole.area() + smallHole().area()));
}

// Une couture courte coupée par la grille des blocs est recollée et mesurée ; deux tronçons courts de la même
// paire qui ne se touchent pas ne le sont pas.
TEST(QualityMetricsTest, ShortSeamPiecesAreJoinedOnlyWhenConnected) {
    const TemporaryDirectory directory;
    SyntheticMosaic connected(SEAM_ON_BLOCK_EDGE_X);
    connected.provenance.setTo(cv::Scalar(0));
    const cv::Rect straddling(SEAM_ON_BLOCK_EDGE_X - PATCH_HALF_WIDTH, PATCH_Y, 2 * PATCH_HALF_WIDTH, PATCH_HEIGHT);
    connected.provenance(straddling).setTo(cv::Scalar(1));
    connected.image(straddling).setTo(cv::Scalar::all(BRIGHTER_VALUE));
    DataNs::QualityReport report =
        VerificationNs::computeQualityMetrics(inputsFor(connected.write(directory.path / "connected")));
    EXPECT_EQ(report.problematicSeams.size(), 1U);

    SyntheticMosaic separate(SEAM_ON_BLOCK_EDGE_X);
    separate.provenance.setTo(cv::Scalar(0));
    for (const int left : {SEPARATE_PATCH_LEFT_X, SEPARATE_PATCH_RIGHT_X}) {
        const cv::Rect patch(left, PATCH_Y, SEPARATE_PATCH_WIDTH, PATCH_HEIGHT);
        separate.provenance(patch).setTo(cv::Scalar(1));
        separate.image(patch).setTo(cv::Scalar::all(BRIGHTER_VALUE));
    }
    report = VerificationNs::computeQualityMetrics(inputsFor(separate.write(directory.path / "separate")));
    EXPECT_TRUE(report.problematicSeams.empty());
}

// La provenance doit être en 16 bits (identifiants de tuile) : un autre type est refusé, avec le fichier en cause.
TEST(QualityMetricsTest, RejectsProvenanceWithAnotherPixelType) {
    const TemporaryDirectory directory;
    const DataNs::Mosaic mosaic = SyntheticMosaic(SEAM_ON_BLOCK_EDGE_X).write(directory.path);
    writeTiled(mosaic.provenancePath, cv::Mat(CANVAS_HEIGHT, CANVAS_WIDTH, CV_8UC1, cv::Scalar(0)));

    EXPECT_THROW(static_cast<void>(VerificationNs::computeQualityMetrics(inputsFor(mosaic))), std::runtime_error);
}

// Sans masque, la provenance ne sert à rien : elle n'est pas lue, même illisible.
TEST(QualityMetricsTest, IgnoresProvenanceWithoutMask) {
    const TemporaryDirectory directory;
    const DataNs::Mosaic mosaic = SyntheticMosaic(SEAM_ON_BLOCK_EDGE_X).write(directory.path);
    fs::remove(mosaic.maskPath);
    std::ofstream(mosaic.provenancePath, std::ios::binary) << "not a tiff";

    const DataNs::QualityReport report = VerificationNs::computeQualityMetrics(inputsFor(mosaic));
    EXPECT_EQ(report.status, DataNs::QualityStatus::Completed);
    EXPECT_FALSE(report.seamsMeasured);
}

TEST(QualityMetricsTest, PositioningWithoutTileListIsNotMeasured) {
    const VerificationNs::QualityInputs inputs;

    const DataNs::QualityReport report = VerificationNs::computeQualityMetrics(inputs);

    EXPECT_FALSE(report.positioningMeasured);
    EXPECT_EQ(report.positioningVerdict, DataNs::QualityVerdict::ToCheck);
}

TEST(QualityMetricsTest, SeveralTilesWithoutResidualsAreNotMeasured) {
    const DataNs::TileList tiles = makeTiles(2);
    VerificationNs::QualityInputs inputs;
    inputs.tiles = &tiles;

    const DataNs::QualityReport report = VerificationNs::computeQualityMetrics(inputs);

    EXPECT_FALSE(report.positioningMeasured);
    EXPECT_EQ(report.positioningVerdict, DataNs::QualityVerdict::ToCheck);
}

TEST(QualityReportJsonTest, RoundTripKeepsEveryField) {
    const nlohmann::json json = nlohmann::json::parse(REPORT_JSON);
    const DataNs::QualityReport report = DataNs::qualityReportFromJson(json);

    EXPECT_EQ(DataNs::qualityReportToJson(report), json);
    EXPECT_EQ(report.status, DataNs::QualityStatus::Completed);
    EXPECT_EQ(report.holes.at(0).boundingBox, cv::Rect(5, 15, 11, 11));
    EXPECT_EQ(report.isolatedTiles.at(0).tileId, 4);
    EXPECT_EQ(report.seamVerdict, DataNs::QualityVerdict::ToCheck);
    EXPECT_FALSE(report.seamsMeasured);
}

TEST(QualityReportJsonTest, UnknownVerdictIsToCheck) {
    EXPECT_EQ(DataNs::verdictFromString("ok"), DataNs::QualityVerdict::Ok);
    EXPECT_EQ(DataNs::verdictFromString("echec"), DataNs::QualityVerdict::Failed);
    EXPECT_EQ(DataNs::verdictFromString("?"), DataNs::QualityVerdict::ToCheck);
    EXPECT_EQ(DataNs::qualityReportFromJson(nlohmann::json::object()).overallVerdict, DataNs::QualityVerdict::ToCheck);
}
