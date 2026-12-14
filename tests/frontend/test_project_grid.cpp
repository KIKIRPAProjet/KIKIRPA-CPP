#include "projectgrid.h"
#include "frontendutils.h"

#include "core/io/pyramid_cache.h"
#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>

#include <QFileInfo>
#include <QStringList>
#include <QTemporaryDir>

#include <filesystem>
#include <string>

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

    grid.importReferenceImage(path);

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
