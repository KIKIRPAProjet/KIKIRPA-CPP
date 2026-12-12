// tests/frontend/test_frontend_utils.cpp
#include "frontendutils.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QByteArray>
#include <QEvent>
#include <QFormLayout>
#include <QLineEdit>
#include <QScrollArea>
#include <QScrollBar>
#include <QSpinBox>
#include <QString>
#include <QWidget>
#include <QTemporaryDir>
#include <QtGlobal>

#include <filesystem>
#include <fstream>
#include <memory>
#include <system_error>

namespace {

constexpr int PANEL_FLOOR_WIDTH = 300;
constexpr int PANEL_CEILING_WIDTH = 480;
constexpr int MAX_NAME_CHARACTERS = 28;

TEST(FrontendUtilsTestClass, ZoomInStepProgression) {
    EXPECT_EQ(FrontendUtils::nextZoomIn(1), 2);
    EXPECT_EQ(FrontendUtils::nextZoomIn(2), 5);
    EXPECT_EQ(FrontendUtils::nextZoomIn(75), 100);
    EXPECT_EQ(FrontendUtils::nextZoomIn(100), 125);
    EXPECT_EQ(FrontendUtils::nextZoomIn(1400), 1600);
    EXPECT_EQ(FrontendUtils::nextZoomIn(1600), 1600);
}

TEST(FrontendUtilsTestClass, ZoomOutStepProgression) {
    EXPECT_EQ(FrontendUtils::nextZoomOut(1600), 1400);
    EXPECT_EQ(FrontendUtils::nextZoomOut(125), 100);
    EXPECT_EQ(FrontendUtils::nextZoomOut(100), 75);
    EXPECT_EQ(FrontendUtils::nextZoomOut(2), 1);
    EXPECT_EQ(FrontendUtils::nextZoomOut(1), 1);
}

TEST(FrontendUtilsTestClass, FormatsFractionalZoomWithoutLosingPrecision) {
    EXPECT_EQ(FrontendUtils::formatZoomPercent(75.25), QStringLiteral("75,3"));
    EXPECT_EQ(FrontendUtils::formatZoomPercent(100.0), QStringLiteral("100"));
}

TEST(FrontendUtilsTestClass, PanelWidthStaysBetweenItsFloorAndItsCeiling) {
    EXPECT_EQ(FrontendUtils::boundedPanelWidth(400, PANEL_FLOOR_WIDTH, PANEL_CEILING_WIDTH), 400);
    EXPECT_EQ(FrontendUtils::boundedPanelWidth(900, PANEL_FLOOR_WIDTH, PANEL_CEILING_WIDTH), PANEL_CEILING_WIDTH);
    EXPECT_EQ(FrontendUtils::boundedPanelWidth(120, PANEL_FLOOR_WIDTH, PANEL_CEILING_WIDTH), PANEL_FLOOR_WIDTH);
    // Police démesurée : le plancher passe devant le plafond, un panneau illisible serait pire que trop large.
    EXPECT_EQ(FrontendUtils::boundedPanelWidth(900, 520, PANEL_CEILING_WIDTH), 520);
}

TEST(FrontendUtilsTestClass, ElideMiddleShortensOnlyWhatExceedsTheBudget) {
    const QString shortName = QStringLiteral("tuile_C00_R00.tif");
    EXPECT_EQ(FrontendUtils::elideMiddle(shortName, MAX_NAME_CHARACTERS), shortName);

    const QString longName = QStringLiteral("Reference_Van_Eyck_panneau_central_IRR_2026_v3_final.tif");
    const QString elided = FrontendUtils::elideMiddle(longName, MAX_NAME_CHARACTERS);
    EXPECT_EQ(elided.size(), MAX_NAME_CHARACTERS);
    EXPECT_TRUE(elided.startsWith(QStringLiteral("Reference_Van_")));
    EXPECT_TRUE(elided.endsWith(QStringLiteral("v3_final.tif")));
    EXPECT_TRUE(elided.contains(QStringLiteral("…")));

    // Budget trop court pour les points de suspension : mieux vaut le texte entier qu'un nom illisible.
    EXPECT_EQ(FrontendUtils::elideMiddle(longName, 1), longName);
}

TEST(FrontendUtilsTestClass, PanelFormLayoutAlignsLabelsToTheLeft) {
    const std::unique_ptr<QFormLayout> form(FrontendUtils::makePanelFormLayout());
    ASSERT_NE(form, nullptr);
    EXPECT_TRUE(form->formAlignment().testFlag(Qt::AlignLeft));
    EXPECT_TRUE(form->labelAlignment().testFlag(Qt::AlignLeft));
    EXPECT_EQ(form->fieldGrowthPolicy(), QFormLayout::AllNonFixedFieldsGrow);
}

TEST(FrontendUtilsTestClass, SpinBoxTextMarginsKeepTheNumberOffTheBorder) {
    QSpinBox spinBox;
    FrontendUtils::applySpinBoxTextMargins(&spinBox);
    auto *edit = spinBox.findChild<QLineEdit *>();
    ASSERT_NE(edit, nullptr);
    EXPECT_GT(edit->textMargins().left(), 0);
    EXPECT_GT(edit->textMargins().right(), 0);

    FrontendUtils::applySpinBoxTextMargins(nullptr);   // ne doit pas planter
}

TEST(FrontendUtilsTestClass, AutoHideScrollBarsFollowTheHostHover) {
    QScrollArea area;
    area.setWidget(new QWidget(&area));
    FrontendUtils::installAutoHideScrollBars(&area);
    QScrollBar *scrollBar = area.verticalScrollBar();
    ASSERT_NE(scrollBar, nullptr);

    EXPECT_TRUE(scrollBar->property("autoHide").toBool());
    EXPECT_FALSE(scrollBar->property("hostHovered").toBool());

    QEvent enter(QEvent::Enter);
    QApplication::sendEvent(&area, &enter);
    EXPECT_TRUE(scrollBar->property("hostHovered").toBool());

    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(&area, &leave);
    EXPECT_FALSE(scrollBar->property("hostHovered").toBool());

    FrontendUtils::installAutoHideScrollBars(nullptr);   // ne doit pas planter
}

// Revue de la #397 : un lien à la place de <cache>/pyramids ne doit pas faire vider le dossier qu'il vise.
TEST(FrontendUtilsTestClass, ClearProjectCacheDoesNotFollowALinkedPyramidsDirectory)
{
    namespace fs = std::filesystem;
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());
    const fs::path base = fs::path(root.path().toStdWString());
    const fs::path outside = base / "dehors";
    const fs::path cache = base / "cache";
    fs::create_directories(outside);
    fs::create_directories(cache);
    std::ofstream(outside / "source_pyramid.tif") << "image";
    std::error_code linkError;
    fs::create_directory_symlink(outside, cache / "pyramids", linkError);
    if (linkError) GTEST_SKIP() << "The host cannot create symbolic links: " << linkError.message();

    bool failed = false;
    FrontendUtils::clearProjectCache(cache, &failed);

    EXPECT_FALSE(failed);
    EXPECT_TRUE(fs::exists(outside / "source_pyramid.tif"));
    EXPECT_FALSE(fs::exists(cache / "pyramids"));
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
