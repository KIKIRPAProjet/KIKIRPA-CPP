// tests/frontend/test_right_panel.cpp
// Bornes de largeur du panneau latéral droit et état des boutons de l'onglet Grille (issue #339).
#include "grid_tab.h"
#include "mainwindow.h"
#include "projectgrid.h"
#include "pipeline_results.h"
#include "right_panel.h"
#include "verification_tab.h"
#include "frontendutils.h"

#include "core/data/quality_report.h"
#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>

#include <QApplication>
#include <QByteArray>
#include <QLabel>
#include <QPushButton>
#include <QString>
#include <QStringList>
#include <QThreadPool>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

constexpr int TILE_SIDE = 16;
constexpr int WINDOW_WIDTH = 1200;
constexpr int WINDOW_HEIGHT = 800;
// Largeur manifestement périmée, imposée à la main pour voir si un changement de contenu la recalcule.
constexpr int STALE_MINIMUM_WIDTH = 100;
constexpr int LONG_NAME_CHARACTERS = 120;

QString toQString(const fs::path &path)
{
    return QString::fromStdString(IONs::pathToUtf8(path));
}

class RightPanelLayoutTestClass : public ::testing::Test
{

    protected:
        void SetUp() override
        {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            m_directory = fs::temp_directory_path() / ("kikirpa-right-panel-test-" + std::to_string(stamp));
            fs::create_directories(m_directory);
            qputenv("POLYPTIK_WORK_DIRECTORY",
                    QByteArray::fromStdString(IONs::pathToUtf8(m_directory / "work")));

            // De vraies images : le canevas lit les tuiles de la grille, des chemins inventés le feraient échouer.
            for (int index = 0; index < 2; ++index) {
                const fs::path tilePath = m_directory / ("img_C0" + std::to_string(index) + "_R00.tif");
                const cv::Mat tile(TILE_SIDE, TILE_SIDE, CV_8UC3, cv::Scalar(60, 90, 120));
                ASSERT_TRUE(IONs::writeImage(tilePath, tile));
                m_tilePaths.append(toQString(tilePath));
            }

            m_window = std::make_unique<MainWindow>();
            m_window->resize(WINDOW_WIDTH, WINDOW_HEIGHT);
            m_window->show();
            QApplication::processEvents();
        }

        void TearDown() override
        {
            m_window.reset();
            QThreadPool::globalInstance()->waitForDone();
            std::error_code error;
            fs::remove_all(m_directory, error);
        }

        ProjectGrid *grid() const { return m_window->findChild<ProjectGrid *>(); }
        RightPanel *rightPanel() const { return m_window->findChild<RightPanel *>(); }
        QPushButton *button(const QString &objectName) const
        {
            return m_window->findChild<QPushButton *>(objectName);
        }
        QLabel *referenceLabel() const
        {
            return m_window->findChild<QLabel *>(QStringLiteral("referencePathLabel"));
        }

        // Grille 1 × 2 dont les deux cases portent une tuile, la première sélectionnée.
        ProjectGrid::State baseState() const
        {
            ProjectGrid::State state;
            state.tileDirectory = toQString(m_directory);
            state.tilePaths = m_tilePaths;
            state.gridRows = 1;
            state.gridColumns = 2;
            state.gridTiles = {GridTile{m_tilePaths.at(0), false}, GridTile{m_tilePaths.at(1), false}};
            state.selectedGridCell = 0;
            return state;
        }

        QString longReferencePath() const
        {
            return toQString(m_directory / (std::string(LONG_NAME_CHARACTERS, 'r') + ".tif"));
        }

        void apply(const ProjectGrid::State &state)
        {
            grid()->setState(state);
            QApplication::processEvents();
        }

        std::unique_ptr<MainWindow> m_window;
        QStringList m_tilePaths;
        fs::path m_directory;
};

// Le libellé de la référence est en retour à la ligne et un nom de fichier n'a pas d'espaces : sa largeur
// minimale était donc celle du nom entier, et le plafond du panneau, qui ne descend jamais sous son minimum,
// sautait avec elle.
TEST_F(RightPanelLayoutTestClass, LongReferenceNameCannotWidenThePanel)
{
    ASSERT_NE(rightPanel(), nullptr);
    ProjectGrid::State state = baseState();
    state.referenceImagePath = longReferencePath();
    apply(state);

    EXPECT_LE(rightPanel()->minimumWidth(), RightPanel::kMaximumPanelWidthPx);
    EXPECT_LE(rightPanel()->maximumWidth(), RightPanel::kMaximumPanelWidthPx);
}

TEST_F(RightPanelLayoutTestClass, LongTileNameCannotWidenThePanelEither)
{
    ASSERT_NE(rightPanel(), nullptr);
    const fs::path longTile = m_directory / (std::string(LONG_NAME_CHARACTERS, 't') + ".tif");
    const cv::Mat tile(TILE_SIDE, TILE_SIDE, CV_8UC3, cv::Scalar(10, 20, 30));
    ASSERT_TRUE(IONs::writeImage(longTile, tile));

    ProjectGrid::State state = baseState();
    state.gridTiles[0] = GridTile{toQString(longTile), false};
    apply(state);

    EXPECT_LE(rightPanel()->minimumWidth(), RightPanel::kMaximumPanelWidthPx);
    EXPECT_LE(rightPanel()->maximumWidth(), RightPanel::kMaximumPanelWidthPx);
}

TEST_F(RightPanelLayoutTestClass, ReferenceLabelShortensTheNameAndKeepsThePathInTheTooltip)
{
    ASSERT_NE(referenceLabel(), nullptr);
    const QString path = longReferencePath();
    ProjectGrid::State state = baseState();
    state.referenceImagePath = path;
    apply(state);

    EXPECT_LT(referenceLabel()->text().size(), LONG_NAME_CHARACTERS);
    EXPECT_TRUE(referenceLabel()->text().contains(QStringLiteral("…")));
    EXPECT_EQ(referenceLabel()->toolTip(), path);
}

TEST_F(RightPanelLayoutTestClass, ViewControlsAreInTheRightPanelAndFollowTheActiveMode)
{
    RightPanel *panel = rightPanel();
    ASSERT_NE(panel, nullptr);
    const int controlsIndex = panel->canvasControlsTabIndex();
    ASSERT_GE(controlsIndex, 0);

    QWidget *controlsPage = panel->widget(controlsIndex);
    ASSERT_NE(controlsPage, nullptr);
    auto *overview = controlsPage->findChild<QPushButton *>(QStringLiteral("pairOverviewButton"));
    auto *provenance = controlsPage->findChild<QPushButton *>(QStringLiteral("tileProvenanceButton"));
    auto *seamLine = controlsPage->findChild<QPushButton *>(QStringLiteral("seamLineToggleButton"));
    ASSERT_NE(overview, nullptr);
    ASSERT_NE(provenance, nullptr);
    ASSERT_NE(seamLine, nullptr);

    QWidget *canvasControls = m_window->findChild<QWidget *>(QStringLiteral("canvasControls"));
    ASSERT_NE(canvasControls, nullptr);
    EXPECT_EQ(canvasControls->findChild<QPushButton *>(QStringLiteral("pairOverviewButton")), nullptr);
    EXPECT_EQ(canvasControls->findChild<QPushButton *>(QStringLiteral("tileProvenanceButton")), nullptr);
    EXPECT_EQ(canvasControls->findChild<QPushButton *>(QStringLiteral("seamLineToggleButton")), nullptr);

    panel->setCanvasControlsMode(FrontendUtils::kModeSeam);
    EXPECT_TRUE(overview->isHidden());
    EXPECT_FALSE(provenance->isHidden());
    EXPECT_FALSE(seamLine->isHidden());

    panel->setCanvasControlsMode(FrontendUtils::kModePair);
    EXPECT_FALSE(overview->isHidden());
    EXPECT_TRUE(provenance->isHidden());
    EXPECT_TRUE(seamLine->isHidden());
}

// Le minimum se déduit du contenu des onglets : il ne se recalculait qu'à la construction et au
// redimensionnement de la fenêtre, donc une grille validée restait rognée jusqu'au prochain glissement du bord.
TEST_F(RightPanelLayoutTestClass, GridStateChangeRefreshesTheWidthWithoutResizingTheWindow)
{
    apply(baseState());
    const int computedWidth = rightPanel()->minimumWidth();

    rightPanel()->setMinimumWidth(STALE_MINIMUM_WIDTH);
    ASSERT_EQ(rightPanel()->minimumWidth(), STALE_MINIMUM_WIDTH);

    ProjectGrid::State state = baseState();
    state.gridColumns = 3;   // le contenu change, la fenêtre ne bouge pas
    apply(state);

    EXPECT_EQ(rightPanel()->minimumWidth(), computedWidth);
}

TEST_F(RightPanelLayoutTestClass, CompareButtonNeedsBothAReferenceAndAnActiveTile)
{
    auto *compare = button(QStringLiteral("compareReferenceButton"));
    ASSERT_NE(compare, nullptr);

    apply(baseState());   // une tuile sélectionnée, mais aucune référence
    EXPECT_FALSE(compare->isEnabled());
    EXPECT_TRUE(compare->toolTip().contains(QStringLiteral("Importez")));

    ProjectGrid::State emptyCell = baseState();
    emptyCell.referenceImagePath = longReferencePath();
    emptyCell.gridTiles[0] = GridTile{QString(), false};   // référence, mais case sans tuile
    apply(emptyCell);
    EXPECT_FALSE(compare->isEnabled());
    EXPECT_TRUE(compare->toolTip().contains(QStringLiteral("Sélectionnez")));

    ProjectGrid::State ready = baseState();
    ready.referenceImagePath = longReferencePath();
    apply(ready);
    EXPECT_TRUE(compare->isEnabled());
}

} // namespace

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    QApplication application(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

// Onglet Vérification : un message tant que le contrôle qualité n'a pas tourné, puis les verdicts et une ligne par
// zone à regarder (trous, coutures, paires non reliées, tuiles isolées).
TEST_F(RightPanelLayoutTestClass, VerificationTabListsEveryIssue)
{
    VerificationTab *tab = rightPanel()->verificationTab();
    ASSERT_NE(tab, nullptr);
    PipelineResults results;
    tab->setResults(results);
    EXPECT_TRUE(tab->summaryText().contains(QStringLiteral("Contrôle qualité")));
    EXPECT_EQ(tab->issueCount(), 0);

    results.hasVerification = true;
    results.mosaicCanvasSize = QSize(1000, 800);
    DataNs::QualityReport &report = results.verificationQuality;
    report.status = DataNs::QualityStatus::Completed;
    report.overallVerdict = DataNs::QualityVerdict::ToCheck;
    report.holes.push_back({{100.0, 200.0}, {90, 190, 20, 20}, 400});
    report.problematicSeams.push_back({0, 1, {512.0, 300.0}, 0.09, 0.0});
    report.rejectedPairs.push_back({2, 3, {-1.0, -1.0}});
    report.isolatedTiles.push_back({4, {700.0, 600.0}});
    tab->setResults(results);
    EXPECT_EQ(tab->summaryText(), QStringLiteral("Verdict global : À vérifier"));
    EXPECT_EQ(tab->issueCount(), 4);

    report.status = DataNs::QualityStatus::Failed;
    tab->setResults(results);
    EXPECT_TRUE(tab->summaryText().contains(QStringLiteral("échec")));
    EXPECT_EQ(tab->issueCount(), 0);
}
