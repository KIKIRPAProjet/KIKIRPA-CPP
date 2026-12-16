#include "projectgrid.h"
#include "frontendutils.h"

#include "core/io/pyramid_cache.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>

#include <QFileInfo>
#include <QStringList>
#include <QTemporaryDir>

#include <tiffio.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace {

class ProjectGridTest : public ::testing::Test
{
protected:
    // Cache du projet dans le dossier du test : la grille y cherche (et y préparerait) les pyramides.
    void SetUp() override
    {
        ASSERT_TRUE(directory.isValid());
        FrontendUtils::setProjectCacheDirectory(IONs::pathFromUtf8(directory.path().toStdString()) / "cache");
    }

    void TearDown() override { FrontendUtils::setProjectCacheDirectory({}); }

    void createCachedTiff(QString &path)
    {
        path = directory.filePath(QStringLiteral("tile.tif"));
        // Chemin UTF-8 converti par IONs : cv::imwrite avec un std::string échoue sur un chemin non ASCII sous Windows.
        const std::filesystem::path source = IONs::pathFromUtf8(path.toStdString());
        ASSERT_TRUE(IONs::writeImage(source, cv::Mat(64, 64, CV_8UC3, cv::Scalar(10, 20, 30))));
        IONs::PyramidCacheEntry entry;
        std::string errorMessage;
        ASSERT_TRUE(IONs::preparePyramidCache(
            source, IONs::pyramidCacheDirectory(FrontendUtils::projectCacheDirectory()), entry, errorMessage))
            << errorMessage;
    }

    void createTiffWithMissingPixelData(QString &path)
    {
        constexpr uint32_t IMAGE_WIDTH = 32;
        constexpr uint32_t IMAGE_HEIGHT = 32;
        const std::filesystem::path source = IONs::pathFromUtf8(
            directory.filePath(QStringLiteral("truncated.tif")).toStdString());
        path = QString::fromStdString(IONs::pathToUtf8(source));

        using TiffHandle = std::unique_ptr<TIFF, decltype(&TIFFClose)>;
        TiffHandle writer(IONs::openTiff(source, "w"), TIFFClose);
        ASSERT_NE(writer, nullptr);
        ASSERT_EQ(TIFFSetField(writer.get(), TIFFTAG_IMAGEWIDTH, IMAGE_WIDTH), 1);
        ASSERT_EQ(TIFFSetField(writer.get(), TIFFTAG_IMAGELENGTH, IMAGE_HEIGHT), 1);
        ASSERT_EQ(TIFFSetField(writer.get(), TIFFTAG_SAMPLESPERPIXEL, 3), 1);
        ASSERT_EQ(TIFFSetField(writer.get(), TIFFTAG_BITSPERSAMPLE, 8), 1);
        ASSERT_EQ(TIFFSetField(writer.get(), TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT), 1);
        ASSERT_EQ(TIFFSetField(writer.get(), TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG), 1);
        ASSERT_EQ(TIFFSetField(writer.get(), TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB), 1);
        ASSERT_EQ(TIFFSetField(writer.get(), TIFFTAG_COMPRESSION, COMPRESSION_NONE), 1);
        ASSERT_EQ(TIFFSetField(writer.get(), TIFFTAG_ROWSPERSTRIP, IMAGE_HEIGHT), 1);
        std::vector<uint8_t> row(IMAGE_WIDTH * 3, 42);
        for (uint32_t y = 0; y < IMAGE_HEIGHT; ++y)
            ASSERT_EQ(TIFFWriteScanline(writer.get(), row.data(), y, 0), 1);
        writer.reset();

        std::ifstream input(source, std::ios::binary);
        ASSERT_TRUE(input.good());
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(input)),
                                   std::istreambuf_iterator<char>());
        ASSERT_GE(bytes.size(), 8U);
        const bool littleEndian = bytes[0] == 'I' && bytes[1] == 'I';
        ASSERT_TRUE(littleEndian || (bytes[0] == 'M' && bytes[1] == 'M'));
        const auto read16 = [&bytes, littleEndian](size_t offset) {
            return littleEndian
                ? static_cast<uint16_t>(bytes[offset] | (bytes[offset + 1] << 8))
                : static_cast<uint16_t>((bytes[offset] << 8) | bytes[offset + 1]);
        };
        const auto read32 = [&bytes, littleEndian](size_t offset) {
            uint32_t value = 0;
            for (size_t byte = 0; byte < 4; ++byte) {
                const size_t shift = littleEndian ? byte * 8 : (3 - byte) * 8;
                value |= static_cast<uint32_t>(bytes[offset + byte]) << shift;
            }
            return value;
        };
        const uint32_t directoryOffset = read32(4);
        ASSERT_LT(directoryOffset, bytes.size());
        const uint16_t entryCount = read16(directoryOffset);
        size_t stripOffsetsEntry = 0;
        for (uint16_t index = 0; index < entryCount; ++index) {
            const size_t entryOffset = directoryOffset + 2 + index * 12;
            ASSERT_LE(entryOffset + 12, bytes.size());
            if (read16(entryOffset) == TIFFTAG_STRIPOFFSETS) {
                stripOffsetsEntry = entryOffset;
                break;
            }
        }
        ASSERT_NE(stripOffsetsEntry, 0U);
        ASSERT_EQ(read16(stripOffsetsEntry + 2), TIFF_LONG);
        ASSERT_EQ(read32(stripOffsetsEntry + 4), 1U);
        const uint32_t invalidStripOffset = static_cast<uint32_t>(bytes.size() + 4096);
        for (size_t byte = 0; byte < 4; ++byte) {
            const size_t shift = littleEndian ? byte * 8 : (3 - byte) * 8;
            bytes[stripOffsetsEntry + 8 + byte] =
                static_cast<uint8_t>((invalidStripOffset >> shift) & 0xFF);
        }
        input.close();
        std::ofstream output(source, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(output.good());
        output.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        ASSERT_TRUE(output.good());
    }

    QTemporaryDir directory;
};

TEST_F(ProjectGridTest, ImportingNamedTilesBuildsGridFromCoordinates)
{
    ASSERT_TRUE(directory.isValid());
    const QStringList fileNames = {
        QStringLiteral("img_C2_R1.tif"), QStringLiteral("img_C0_R0.tif"),
        QStringLiteral("img_C1_R1.tif"), QStringLiteral("img_C1_R0.tif"),
        QStringLiteral("img_C0_R1.tif"), QStringLiteral("img_C2_R0.tif")};
    for (const QString &fileName : fileNames) {
        const std::filesystem::path path = IONs::pathFromUtf8(
            directory.filePath(fileName).toStdString());
        ASSERT_TRUE(IONs::writeImage(path, cv::Mat(8, 8, CV_8UC3, cv::Scalar(10, 20, 30))));
    }

    ProjectGrid grid;
    grid.importTiles(directory.path());

    EXPECT_EQ(grid.state().gridRows, 2);
    EXPECT_EQ(grid.state().gridColumns, 3);
    for (int row = 0; row < 2; ++row) {
        for (int column = 0; column < 3; ++column) {
            const int cell = row * 3 + column;
            EXPECT_EQ(QFileInfo(grid.state().gridTiles.at(cell).path).completeBaseName(),
                      QStringLiteral("img_C%1_R%2").arg(column).arg(row));
        }
    }
}

TEST_F(ProjectGridTest, ImportingUnnamedTilesKeepsSequentialFallback)
{
    ASSERT_TRUE(directory.isValid());
    const QStringList fileNames = {QStringLiteral("first.tif"), QStringLiteral("second.tif")};
    for (const QString &fileName : fileNames) {
        const std::filesystem::path path = IONs::pathFromUtf8(
            directory.filePath(fileName).toStdString());
        ASSERT_TRUE(IONs::writeImage(path, cv::Mat(8, 8, CV_8UC3, cv::Scalar(10, 20, 30))));
    }

    ProjectGrid grid;
    grid.importTiles(directory.path());

    EXPECT_EQ(grid.state().gridRows, 3);
    EXPECT_EQ(grid.state().gridColumns, 2);
    EXPECT_EQ(QFileInfo(grid.state().gridTiles.at(0).path).completeBaseName(), QStringLiteral("first"));
    EXPECT_EQ(QFileInfo(grid.state().gridTiles.at(1).path).completeBaseName(), QStringLiteral("second"));
}

TEST_F(ProjectGridTest, AddingTileUpdatesGridAndInvalidatesPipelineState)
{
    ASSERT_TRUE(directory.isValid());
    QString path;
    createCachedTiff(path);

    ProjectGrid grid;
    ProjectGrid::State state;
    state.gridRows = 1;
    state.gridColumns = 2;
    state.selectedGridCell = 0;
    state.gridValidated = true;
    state.gridTiles.resize(2);
    state.pipelineChoices.manualCorrections = {{0, 1, {{10.0, 20.0}}, {{30.0, 40.0}}}};
    grid.setState(state);

    int gridUpdatedCount = 0;
    int gridChangedCount = 0;
    QObject::connect(&grid, &ProjectGrid::gridUpdated, [&gridUpdatedCount]() { ++gridUpdatedCount; });
    QObject::connect(&grid, &ProjectGrid::gridChanged, [&gridChangedCount]() { ++gridChangedCount; });

    grid.addTileToSelectedCell(path);

    ASSERT_EQ(grid.state().gridTiles.size(), 2);
    EXPECT_EQ(grid.state().gridTiles.at(0).path, QFileInfo(path).absoluteFilePath());
    EXPECT_EQ(grid.state().tilePaths, QStringList{QFileInfo(path).absoluteFilePath()});
    EXPECT_FALSE(grid.state().gridValidated);
    EXPECT_TRUE(grid.state().pipelineChoices.manualCorrections.empty());
    EXPECT_EQ(gridUpdatedCount, 1);
    EXPECT_EQ(gridChangedCount, 1);
}

TEST_F(ProjectGridTest, AddingDuplicateOrNonTiffTileIsRejected)
{
    ASSERT_TRUE(directory.isValid());
    QString path;
    createCachedTiff(path);

    ProjectGrid grid;
    ProjectGrid::State state;
    state.gridRows = 1;
    state.gridColumns = 2;
    state.selectedGridCell = 0;
    state.tilePaths.append(QFileInfo(path).absoluteFilePath());
    state.gridTiles.resize(2);
    state.gridTiles[1].path = QFileInfo(path).absoluteFilePath();
    grid.setState(state);

    int gridChangedCount = 0;
    int statusCount = 0;
    QObject::connect(&grid, &ProjectGrid::gridChanged, [&gridChangedCount]() { ++gridChangedCount; });
    QObject::connect(&grid, &ProjectGrid::statusRequested,
                     [&statusCount](const QString &) { ++statusCount; });

    grid.addTileToSelectedCell(path);
    grid.addTileToSelectedCell(directory.filePath(QStringLiteral("unsupported.png")));

    EXPECT_TRUE(grid.state().gridTiles.at(0).path.isEmpty());
    EXPECT_EQ(grid.state().gridTiles.at(1).path, QFileInfo(path).absoluteFilePath());
    EXPECT_EQ(grid.state().tilePaths.size(), 1);
    EXPECT_EQ(gridChangedCount, 0);
    EXPECT_EQ(statusCount, 2);
}

TEST_F(ProjectGridTest, RemovingTileInvalidatesPipelineState)
{
    ASSERT_TRUE(directory.isValid());
    QString path;
    createCachedTiff(path);

    ProjectGrid grid;
    ProjectGrid::State state;
    state.gridRows = 1;
    state.gridColumns = 1;
    state.selectedGridCell = 0;
    state.gridValidated = true;
    state.tilePaths.append(QFileInfo(path).absoluteFilePath());
    state.gridTiles.resize(1);
    state.gridTiles[0].path = QFileInfo(path).absoluteFilePath();
    state.pipelineChoices.manualCorrections = {{0, 1, {{10.0, 20.0}}, {{30.0, 40.0}}}};
    grid.setState(state);

    int gridUpdatedCount = 0;
    int gridChangedCount = 0;
    QObject::connect(&grid, &ProjectGrid::gridUpdated, [&gridUpdatedCount]() { ++gridUpdatedCount; });
    QObject::connect(&grid, &ProjectGrid::gridChanged, [&gridChangedCount]() { ++gridChangedCount; });

    grid.removeSelectedTile();

    EXPECT_TRUE(grid.state().gridTiles.at(0).path.isEmpty());
    EXPECT_TRUE(grid.state().tilePaths.isEmpty());
    EXPECT_FALSE(grid.state().gridValidated);
    EXPECT_TRUE(grid.state().pipelineChoices.manualCorrections.empty());
    EXPECT_EQ(gridUpdatedCount, 1);
    EXPECT_EQ(gridChangedCount, 1);
}

TEST_F(ProjectGridTest, RemovingTileWithCompactionShiftsRemainingTilesAndShrinksRows)
{
    ASSERT_TRUE(directory.isValid());
    QStringList paths;
    for (int i = 0; i < 3; ++i) {
        const QString p = directory.filePath(QStringLiteral("tile_%1.tif").arg(i));
        QImage img(4, 4, QImage::Format_RGB888);
        img.fill(Qt::white);
        ASSERT_TRUE(img.save(p, "TIFF"));
        paths.append(QFileInfo(p).absoluteFilePath());
    }

    ProjectGrid grid;
    ProjectGrid::State state;
    state.gridRows = 2;
    state.gridColumns = 2;
    state.tilePaths = paths;
    state.gridTiles.resize(4);
    for (int i = 0; i < 3; ++i)
        state.gridTiles[i].path = paths.at(i);
    state.selectedGridCell = 0;
    grid.setState(state);

    grid.removeSelectedTile(true);

    EXPECT_EQ(grid.state().gridRows, 1);
    EXPECT_EQ(grid.state().gridTiles.size(), 2);
    EXPECT_EQ(grid.state().gridTiles.at(0).path, paths.at(1));
    EXPECT_EQ(grid.state().gridTiles.at(1).path, paths.at(2));
    EXPECT_EQ(grid.state().tilePaths.size(), 2);
}

TEST_F(ProjectGridTest, RemovingMiddleAndLastTileWithCompaction)
{
    ASSERT_TRUE(directory.isValid());
    QStringList paths;
    for (int i = 0; i < 4; ++i) {
        const QString p = directory.filePath(QStringLiteral("tile_ml_%1.tif").arg(i));
        QImage img(4, 4, QImage::Format_RGB888);
        img.fill(Qt::white);
        ASSERT_TRUE(img.save(p, "TIFF"));
        paths.append(QFileInfo(p).absoluteFilePath());
    }

    ProjectGrid grid;
    ProjectGrid::State state;
    state.gridRows = 2;
    state.gridColumns = 2;
    state.tilePaths = paths;
    state.gridTiles.resize(4);
    for (int i = 0; i < 4; ++i)
        state.gridTiles[i].path = paths.at(i);
    grid.setState(state);

    // Suppression au milieu (case 1) : décale 2 -> 1, 3 -> 2, case 3 vide
    grid.setSelectedGridCell(1);
    grid.removeSelectedTile(true);
    EXPECT_EQ(grid.state().gridRows, 2);
    EXPECT_EQ(grid.state().gridTiles.at(0).path, paths.at(0));
    EXPECT_EQ(grid.state().gridTiles.at(1).path, paths.at(2));
    EXPECT_EQ(grid.state().gridTiles.at(2).path, paths.at(3));
    EXPECT_TRUE(grid.state().gridTiles.at(3).path.isEmpty());

    // Suppression de la dernière tuile restante (case 2) : la 2e ligne devient vide et est supprimée
    grid.setSelectedGridCell(2);
    grid.removeSelectedTile(true);
    EXPECT_EQ(grid.state().gridRows, 1);
    EXPECT_EQ(grid.state().gridTiles.size(), 2);
    EXPECT_EQ(grid.state().gridTiles.at(0).path, paths.at(0));
    EXPECT_EQ(grid.state().gridTiles.at(1).path, paths.at(2));
}

TEST_F(ProjectGridTest, RemovingTileWithCompactionRespectsSerpentineOrder)
{
    ASSERT_TRUE(directory.isValid());
    QStringList paths;
    for (int i = 0; i < 4; ++i) {
        const QString p = directory.filePath(QStringLiteral("tile_s_%1.tif").arg(i));
        QImage img(4, 4, QImage::Format_RGB888);
        img.fill(Qt::white);
        ASSERT_TRUE(img.save(p, "TIFF"));
        paths.append(QFileInfo(p).absoluteFilePath());
    }

    // Grille 2x2 en serpentin horizontal (captureOrder = 3) : ordre [0, 1, 3, 2]
    ProjectGrid grid;
    ProjectGrid::State state;
    state.gridRows = 2;
    state.gridColumns = 2;
    state.captureOrder = 3;
    state.tilePaths = paths;
    state.gridTiles.resize(4);
    state.gridTiles[0].path = paths.at(0);
    state.gridTiles[1].path = paths.at(1);
    state.gridTiles[3].path = paths.at(2);
    state.gridTiles[2].path = paths.at(3);
    grid.setState(state);

    // Suppression de la case 1 (2e du serpentin) : 3 -> 1, 2 -> 3, 2 vide
    grid.setSelectedGridCell(1);
    grid.removeSelectedTile(true);

    EXPECT_EQ(grid.state().gridTiles.at(0).path, paths.at(0));
    EXPECT_EQ(grid.state().gridTiles.at(1).path, paths.at(2));
    EXPECT_EQ(grid.state().gridTiles.at(3).path, paths.at(3));
    EXPECT_TRUE(grid.state().gridTiles.at(2).path.isEmpty());
}

TEST_F(ProjectGridTest, RemovingTileWithCompactionPreservesPriorEmptyCells)
{
    ASSERT_TRUE(directory.isValid());
    QStringList paths;
    for (int i = 0; i < 6; ++i) {
        const QString p = directory.filePath(QStringLiteral("tile_e_%1.tif").arg(i));
        QImage img(4, 4, QImage::Format_RGB888);
        img.fill(Qt::white);
        ASSERT_TRUE(img.save(p, "TIFF"));
        paths.append(QFileInfo(p).absoluteFilePath());
    }

    ProjectGrid grid;
    ProjectGrid::State state;
    state.gridRows = 3;
    state.gridColumns = 2;
    state.tilePaths = paths;
    state.gridTiles.resize(6);
    for (int i = 0; i < 6; ++i)
        state.gridTiles[i].path = paths.at(i);
    grid.setState(state);

    // Deux cases volontairement laissées vides (1 et 3)
    grid.setSelectedGridCell(1);
    grid.removeSelectedTile(false);
    grid.setSelectedGridCell(3);
    grid.removeSelectedTile(false);

    // Suppression avec décalage de la case 4 : les cases 1 et 3 doivent rester vides
    grid.setSelectedGridCell(4);
    grid.removeSelectedTile(true);

    EXPECT_EQ(grid.state().gridRows, 3);
    EXPECT_EQ(grid.state().gridTiles.at(0).path, paths.at(0));
    EXPECT_TRUE(grid.state().gridTiles.at(1).path.isEmpty());
    EXPECT_EQ(grid.state().gridTiles.at(2).path, paths.at(2));
    EXPECT_TRUE(grid.state().gridTiles.at(3).path.isEmpty());
    EXPECT_EQ(grid.state().gridTiles.at(4).path, paths.at(5));
    EXPECT_TRUE(grid.state().gridTiles.at(5).path.isEmpty());
}

TEST_F(ProjectGridTest, ResizingAfterCompactRemovalKeepsCompactedOrderForNamedTiles)
{
    ASSERT_TRUE(directory.isValid());
    const QStringList names = {
        QStringLiteral("img_C0_R0.tif"),
        QStringLiteral("img_C1_R0.tif"),
        QStringLiteral("img_C0_R1.tif")
    };
    QStringList paths;
    for (const QString &name : names) {
        const QString p = directory.filePath(name);
        QImage img(4, 4, QImage::Format_RGB888);
        img.fill(Qt::white);
        ASSERT_TRUE(img.save(p, "TIFF"));
        paths.append(QFileInfo(p).absoluteFilePath());
    }

    ProjectGrid grid;
    ProjectGrid::State state;
    state.gridRows = 2;
    state.gridColumns = 2;
    state.tilePaths = paths;
    state.gridTiles.resize(4);
    state.gridTiles[0].path = paths.at(0);
    state.gridTiles[1].path = paths.at(1);
    state.gridTiles[2].path = paths.at(2);
    grid.setState(state);

    // Suppression compacte de A : laisse [B, C] en 1x2
    grid.setSelectedGridCell(0);
    grid.removeSelectedTile(true);
    ASSERT_EQ(grid.state().gridRows, 1);
    ASSERT_EQ(grid.state().gridTiles.at(0).path, paths.at(1));
    ASSERT_EQ(grid.state().gridTiles.at(1).path, paths.at(2));

    // Passer à 2 lignes puis revenir à 1 ligne ne doit pas inverser [B, C] en [C, B]
    grid.setGridRows(2);
    grid.setGridRows(1);

    EXPECT_EQ(grid.state().gridRows, 1);
    EXPECT_EQ(grid.state().gridTiles.at(0).path, paths.at(1));
    EXPECT_EQ(grid.state().gridTiles.at(1).path, paths.at(2));
}

// La référence ne sert qu'à la comparaison : l'importer après un calcul ne doit pas effacer la mosaïque (#288).
TEST_F(ProjectGridTest, ImportingReferenceKeepsValidationAndPipelineState)
{
    ASSERT_TRUE(directory.isValid());
    QString path;
    createCachedTiff(path);

    ProjectGrid grid;
    ProjectGrid::State state;
    state.gridValidated = true;
    state.pipelineChoices.manualCorrections = {{0, 1, {{10.0, 20.0}}, {{30.0, 40.0}}}};
    grid.setState(state);

    int gridUpdatedCount = 0;
    int gridChangedCount = 0;
    QStringList loadedPaths;
    QObject::connect(&grid, &ProjectGrid::gridUpdated, [&gridUpdatedCount]() { ++gridUpdatedCount; });
    QObject::connect(&grid, &ProjectGrid::gridChanged, [&gridChangedCount]() { ++gridChangedCount; });
    QObject::connect(&grid, &ProjectGrid::referenceImageLoaded,
                     [&loadedPaths](const QString &loadedPath) { loadedPaths.append(loadedPath); });

    grid.setReferenceOffset(QPointF(5, 5));
    grid.setReferenceScale(2.0);
    grid.importReferenceImage(path);
    // Le calage d'une ancienne référence ne vaut pas pour la nouvelle.
    EXPECT_TRUE(grid.state().referenceOffset.isNull());
    EXPECT_EQ(grid.state().referenceScale, 1.0);

    EXPECT_EQ(grid.state().referenceImagePath, QFileInfo(path).absoluteFilePath());
    EXPECT_TRUE(grid.state().gridValidated);
    EXPECT_EQ(grid.state().pipelineChoices.manualCorrections.size(), 1U);
    EXPECT_EQ(loadedPaths, QStringList{QFileInfo(path).absoluteFilePath()});
    EXPECT_EQ(gridUpdatedCount, 0);
    EXPECT_EQ(gridChangedCount, 0);
}

class ProjectGridValidationTest : public ProjectGridTest
{
protected:
    void SetUp() override
    {
        ProjectGridTest::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        QString path;
        createCachedTiff(path);
        ASSERT_FALSE(HasFatalFailure());

        GridTile tile;
        tile.path = path;
        ProjectGrid::State state;
        state.gridRows = 1;
        state.gridColumns = 1;
        state.tilePaths = {path};
        state.gridTiles = {tile};
        grid.setState(state);
        ASSERT_FALSE(grid.state().gridValidated);
        grid.validateGrid();
        ASSERT_TRUE(grid.state().gridValidated);
    }

    ProjectGrid grid;
};

TEST_F(ProjectGridValidationTest, EditingTheGridCancelsValidation) {
    grid.setHorizontalOverlap(30);
    EXPECT_FALSE(grid.state().gridValidated);
}

TEST_F(ProjectGridValidationTest, InvalidateGridCancelsValidationAndNotifies) {
    int notifications = 0;
    QObject::connect(&grid, &ProjectGrid::gridValidated, &grid, [&notifications](bool valid) {
        EXPECT_FALSE(valid);
        ++notifications;
    });
    grid.invalidateGrid();
    EXPECT_FALSE(grid.state().gridValidated);
    EXPECT_EQ(notifications, 1);
}

TEST_F(ProjectGridValidationTest, EmptyActionOnlyRestoresAnExistingTile)
{
    grid.toggleSelectedCellEmpty();
    EXPECT_FALSE(grid.state().gridTiles.at(0).empty);
    EXPECT_TRUE(grid.state().gridValidated);

    auto savedGrid = grid.state();
    savedGrid.gridTiles[0].empty = true;
    savedGrid.gridValidated = false;
    grid.setState(savedGrid);
    grid.toggleSelectedCellEmpty();
    EXPECT_FALSE(grid.state().gridTiles.at(0).empty);
    grid.validateGrid();
    EXPECT_TRUE(grid.state().gridValidated);
}

TEST_F(ProjectGridValidationTest, EmptyCellPreventsValidation) {
    grid.setGridColumns(2);   // deuxième case sans photo
    grid.validateGrid();
    EXPECT_FALSE(grid.state().gridValidated);
    grid.setGridColumns(1);
    grid.validateGrid();
    EXPECT_TRUE(grid.state().gridValidated);
}

TEST_F(ProjectGridTest, GridValidationChecksTiffHeaderWithoutDecodingPixels)
{
    QString path;
    createTiffWithMissingPixelData(path);
    ASSERT_TRUE(IONs::readImage(IONs::pathFromUtf8(path.toStdString()), 1).empty());
    IONs::TileHeader header;
    std::string headerError;
    ASSERT_TRUE(IONs::PyramidalTiffReaderClass(IONs::pathFromUtf8(path.toStdString()))
                    .readHeader(header, headerError))
        << headerError;

    ProjectGrid::State state;
    state.gridRows = 1;
    state.gridColumns = 1;
    state.tilePaths = {path};
    state.gridTiles = {GridTile{path, false}};
    ProjectGrid grid;
    grid.setState(state);
    grid.validateGrid();

    EXPECT_TRUE(grid.state().gridValidated);
}

TEST_F(ProjectGridTest, ShrinkingAndGrowingRestoresTilesForEveryCaptureOrder)
{
    constexpr int CAPTURE_ORDER_COUNT = 6;

    for (int captureOrder = 0;
        captureOrder < CAPTURE_ORDER_COUNT; ++captureOrder) {
        SCOPED_TRACE(captureOrder);

        for (const bool resizeRows : {true, false}) {
            SCOPED_TRACE(resizeRows);

            ProjectGrid::State initialState;
            initialState.gridRows = 2;
            initialState.gridColumns = 3;
            initialState.captureOrder = captureOrder;
            initialState.gridTiles.resize(
                initialState.gridRows * initialState.gridColumns);

            for (qsizetype index = 0;
                index < initialState.gridTiles.size(); ++index) {
                const QString path =
                    QStringLiteral("tile_%1.tif").arg(index);
                initialState.gridTiles[index].path = path;
                initialState.tilePaths.append(path);
            }

            // Vérifie aussi que les attributs des tuiles sont conservés.
            initialState.gridTiles[1].empty = true;

            ProjectGrid grid;
            grid.setState(initialState);
            const QVector<GridTile> expectedTiles = grid.state().gridTiles;

            if (resizeRows)
                grid.setGridRows(1);
            else
                grid.setGridColumns(1);

            // Aucune image perdue pendant la réduction.
            EXPECT_EQ(
                grid.state().gridTiles.size(), expectedTiles.size());

            if (resizeRows)
                grid.setGridRows(initialState.gridRows);
            else
                grid.setGridColumns(initialState.gridColumns);

            ASSERT_EQ(
                grid.state().gridTiles.size(), expectedTiles.size());

            for (qsizetype index = 0;
                index < expectedTiles.size(); ++index) {
                EXPECT_EQ(
                    grid.state().gridTiles.at(index),
                    expectedTiles.at(index));
            }
        }
    }
}

TEST_F(ProjectGridTest, ResizingEmptyGridDoesNotAccumulateOverflow)
{
    constexpr int RESIZE_CYCLE_COUNT = 10;
    constexpr int CAPTURE_ORDER_COUNT = 6;

    for (int captureOrder = 0;
        captureOrder < CAPTURE_ORDER_COUNT; ++captureOrder) {
        SCOPED_TRACE(captureOrder);

        ProjectGrid::State initialState;
        initialState.gridRows = 2;
        initialState.gridColumns = 3;
        initialState.captureOrder = captureOrder;
        initialState.gridTiles.resize(
            initialState.gridRows * initialState.gridColumns);

        ProjectGrid grid;
        grid.setState(initialState);

        for (int cycle = 0; cycle < RESIZE_CYCLE_COUNT; ++cycle) {
            grid.setGridRows(1);
            EXPECT_EQ(grid.state().gridTiles.size(), 3);

            grid.setGridColumns(1);
            EXPECT_EQ(grid.state().gridTiles.size(), 1);

            grid.setGridRows(2);
            EXPECT_EQ(grid.state().gridTiles.size(), 2);

            grid.setGridColumns(3);
            EXPECT_EQ(
                grid.state().gridTiles.size(),
                initialState.gridRows * initialState.gridColumns);
        }
    }
}

TEST_F(ProjectGridTest, GrowingGridRestoresOverflowAndDropsEmptyEntries)
{
    ProjectGrid::State initialState;
    initialState.gridRows = 1;
    initialState.gridColumns = 2;
    initialState.captureOrder = 0;
    initialState.gridTiles.resize(4);

    initialState.gridTiles[0].path = QStringLiteral("A.tif");
    // Case 1 libre ; une ancienne entrée hors grille est également vide.
    initialState.gridTiles[2].path = QStringLiteral("B.tif");
    initialState.gridTiles[2].empty = true;
    initialState.tilePaths = {
        QStringLiteral("A.tif"), QStringLiteral("B.tif") };

    ProjectGrid grid;
    grid.setState(initialState);
    grid.setGridColumns(3);

    ASSERT_EQ(grid.state().gridTiles.size(), 3);
    EXPECT_EQ(
        grid.state().gridTiles.at(0).path, QStringLiteral("A.tif"));
    EXPECT_EQ(
        grid.state().gridTiles.at(1).path, QStringLiteral("B.tif"));
    EXPECT_TRUE(grid.state().gridTiles.at(1).empty);
    EXPECT_TRUE(grid.state().gridTiles.at(2).path.isEmpty());
}

TEST_F(ProjectGridTest, ImportingTilesWithAnyPrefixUsesCoordinates)
{
    ASSERT_TRUE(directory.isValid());
    const QStringList fileNames = {QStringLiteral("Bles_C1_R0.tif"), QStringLiteral("Bles_C0_R0.tif")};
    for (const QString &fileName : fileNames) {
        const std::filesystem::path path = IONs::pathFromUtf8(
            directory.filePath(fileName).toStdString());
        ASSERT_TRUE(IONs::writeImage(path, cv::Mat(8, 8, CV_8UC3, cv::Scalar(10, 20, 30))));
    }

    ProjectGrid grid;
    grid.importTiles(directory.path());

    EXPECT_EQ(grid.state().gridRows, 1);
    EXPECT_EQ(grid.state().gridColumns, 2);
    EXPECT_EQ(QFileInfo(grid.state().gridTiles.at(0).path).completeBaseName(), QStringLiteral("Bles_C0_R0"));
    EXPECT_EQ(QFileInfo(grid.state().gridTiles.at(1).path).completeBaseName(), QStringLiteral("Bles_C1_R0"));
}

// Ordre de capture par colonnes : ajouter une ligne ne doit déplacer aucune tuile.
TEST_F(ProjectGridTest, GrowingGridKeepsEachTileInItsCell)
{
    ProjectGrid::State initialState;
    initialState.gridRows = 2;
    initialState.gridColumns = 3;
    initialState.captureOrder = 1;
    initialState.gridTiles.resize(6);
    for (int cell = 0; cell < 6; ++cell) {
        initialState.gridTiles[cell].path = QStringLiteral("img_C%1_R%2.tif").arg(cell % 3).arg(cell / 3);
        initialState.tilePaths.append(initialState.gridTiles[cell].path);
    }

    ProjectGrid grid;
    grid.setState(initialState);
    grid.setGridRows(3);

    ASSERT_EQ(grid.state().gridTiles.size(), 9);
    for (int cell = 0; cell < 6; ++cell)
        EXPECT_EQ(grid.state().gridTiles.at(cell).path, initialState.gridTiles.at(cell).path);
    for (int cell = 6; cell < 9; ++cell)
        EXPECT_TRUE(grid.state().gridTiles.at(cell).path.isEmpty());
}

TEST_F(ProjectGridTest, ResizingGridRestoresNamedCoordinateOrder)
{
    ProjectGrid::State initialState;
    initialState.gridRows = 2;
    initialState.gridColumns = 5;
    initialState.gridTiles.resize(initialState.gridRows * initialState.gridColumns);

    int currentCell = 0;
    for (int column = 0; column < 3; ++column) {
        for (int row = 0; row < 3; ++row) {
            const QString path = QStringLiteral("tile_C%1_R%2.tif").arg(column).arg(row);
            initialState.tilePaths.append(path);
            initialState.gridTiles[currentCell++].path = path;
        }
    }

    ProjectGrid grid;
    grid.setState(initialState);
    grid.setGridRows(3);
    grid.setGridColumns(3);

    ASSERT_EQ(grid.state().gridTiles.size(), 9);
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            const int cell = row * 3 + column;
            EXPECT_EQ(grid.state().gridTiles.at(cell).path,
                      QStringLiteral("tile_C%1_R%2.tif").arg(column).arg(row));
        }
    }
}

}
