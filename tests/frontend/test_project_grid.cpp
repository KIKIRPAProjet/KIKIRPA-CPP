// tests/frontend/test_project_grid.cpp
// Validation de la grille (#171) : posée par validateGrid, annulée par une modification ou par invalidateGrid.
#include "projectgrid.h"

#include <gtest/gtest.h>

#include <QtCore/QString>
#include <QtCore/QTemporaryDir>
#include <QtGui/QImage>

namespace {

    // Grille 1 x 1 avec une image lisible, déjà validée.
    class ProjectGridValidationTest : public ::testing::Test {
        protected:
            void SetUp() override {
                ASSERT_TRUE(directory.isValid());
                const QString path = directory.filePath(QStringLiteral("tile.png"));
                QImage image(8, 8, QImage::Format_RGB888);
                image.fill(Qt::gray);
                ASSERT_TRUE(image.save(path));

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

            QTemporaryDir directory;
            ProjectGrid grid;
    };

}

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

TEST_F(ProjectGridValidationTest, EmptyCellPreventsValidation) {
    grid.setGridColumns(2);   // deuxième case sans photo
    grid.validateGrid();
    EXPECT_FALSE(grid.state().gridValidated);
    grid.setGridColumns(1);
    grid.validateGrid();
    EXPECT_TRUE(grid.state().gridValidated);
}
