#include "assembly_tab.h"
#include "mainwindow.h"
#include "project_onboarding_panel.h"
#include "projectgrid.h"
#include "right_panel.h"
#include "top_toolbars.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QComboBox>
#include <QProgressBar>
#include <QPushButton>
#include <QStackedWidget>
#include <QTabWidget>

TEST(ProjectOnboardingTest, ModeZeroShowsAssemblyTabAndTracksPyramidProgress) {
    MainWindow window;
    auto *mode0 = window.findChild<QPushButton *>(QStringLiteral("mode0"));
    auto *mode1 = window.findChild<QPushButton *>(QStringLiteral("mode1"));
    auto *toolbars = window.findChild<TopToolbars *>();
    auto *rightPanel = window.findChild<RightPanel *>();
    auto *onboarding = window.findChild<ProjectOnboardingPanel *>();
    auto *openGridBtn = window.findChild<QPushButton *>(QStringLiteral("onboardingOpenGridButton"));
    ASSERT_NE(mode0, nullptr);
    ASSERT_NE(mode1, nullptr);
    ASSERT_NE(toolbars, nullptr);
    ASSERT_NE(rightPanel, nullptr);
    ASSERT_NE(onboarding, nullptr);
    ASSERT_NE(openGridBtn, nullptr);

    // Simule l'ouverture du mode Projet (0) avec Tuiles (1) débloqué.
    toolbars->setModeEnabled(1, true);
    mode0->click();

    EXPECT_FALSE(rightPanel->isHidden());
    EXPECT_FALSE(rightPanel->isTabVisible(0));
    EXPECT_TRUE(rightPanel->isTabVisible(1));
    EXPECT_EQ(rightPanel->currentIndex(), 1);

    ProjectGrid::State state;
    state.tileDirectory = QStringLiteral("tiles");
    state.tilePaths = {QStringLiteral("tiles/a.tif"), QStringLiteral("tiles/b.tif")};
    state.gridRows = 1;
    state.gridColumns = 2;
    state.gridTiles = {{QStringLiteral("tiles/a.tif"), false},
                       {QStringLiteral("tiles/b.tif"), false}};
    onboarding->updateProjectState(state, true);

    onboarding->setPyramidProgress(QStringLiteral("1/2"), 50);
    auto *bar = onboarding->findChild<QProgressBar *>();
    ASSERT_NE(bar, nullptr);
    EXPECT_EQ(bar->value(), 50);
    EXPECT_TRUE(openGridBtn->isEnabled());

    onboarding->setPyramidProgress(QStringLiteral("2/2"), 100);
    EXPECT_EQ(bar->value(), 100);
    EXPECT_TRUE(openGridBtn->text().contains(QStringLiteral("2 Tuiles")));

    // Cliquer sur le bouton d'invitation bascule sur le mode 2 Tuiles.
    openGridBtn->click();
    EXPECT_TRUE(mode1->isChecked());
    EXPECT_TRUE(rightPanel->isTabVisible(0));
    EXPECT_TRUE(rightPanel->isTabVisible(1));
}

TEST(ProjectOnboardingTest, StageHighlightAndCarouselNavigationWork) {
    MainWindow window;
    auto *rightPanel = window.findChild<RightPanel *>();
    auto *onboarding = window.findChild<ProjectOnboardingPanel *>();
    ASSERT_NE(rightPanel, nullptr);
    ASSERT_NE(onboarding, nullptr);
    AssemblyTab *assembly = rightPanel->assemblyTab();
    ASSERT_NE(assembly, nullptr);

    emit onboarding->stageGuideHovered(AssemblyTab::StageMatching);
    const auto combos = assembly->findChildren<QComboBox *>();
    ASSERT_GE(combos.size(), 2);
    // Effacer la surbrillance doit réinitialiser les styles sans erreur.
    emit onboarding->stageGuideHovered(-1);
    for (QComboBox *combo : combos)
        EXPECT_TRUE(combo->styleSheet().isEmpty());

    auto *carousel = onboarding->findChild<QStackedWidget *>();
    ASSERT_NE(carousel, nullptr);
    EXPECT_EQ(carousel->count(), 3);
    EXPECT_EQ(carousel->currentIndex(), 0);
}

int main(int argc, char **argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
