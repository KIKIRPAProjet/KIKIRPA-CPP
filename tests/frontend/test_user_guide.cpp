#include "dialog_helpers.h"
#include "menubar_manager.h"

#include <gtest/gtest.h>

#include <QAction>
#include <QApplication>
#include <QByteArray>
#include <QDialog>
#include <QMenu>
#include <QMenuBar>
#include <QTextBrowser>
#include <QTimer>

TEST(UserGuideTest, HelpMenuActionRequestsTheGuide)
{
    QMenuBar menuBar;
    MenuBarManager manager;
    bool guideRequested = false;
    QObject::connect(&manager, &MenuBarManager::userGuideRequested, [&guideRequested]() {
        guideRequested = true;
    });

    manager.setupMenus(&menuBar);

    QMenu *helpMenu = nullptr;
    for (QAction *action : menuBar.actions()) {
        if (action->text() == QStringLiteral("Aide"))
            helpMenu = action->menu();
    }
    ASSERT_NE(helpMenu, nullptr);

    QAction *guideAction = helpMenu->findChild<QAction *>(QStringLiteral("userGuideAction"));
    ASSERT_NE(guideAction, nullptr);
    guideAction->trigger();
    EXPECT_TRUE(guideRequested);
}

TEST(UserGuideTest, DisplaysTheEmbeddedMarkdown)
{
    QString displayedText;
    QTimer::singleShot(0, [&displayedText]() {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        if (auto *browser = dialog->findChild<QTextBrowser *>(QStringLiteral("userGuideBrowser")))
            displayedText = browser->toPlainText();
        dialog->accept();
    });

    DialogHelpers::showUserGuideDialog(nullptr);

    EXPECT_TRUE(displayedText.contains(QStringLiteral("Liste de contrôle rapide")));
    EXPECT_TRUE(displayedText.contains(QStringLiteral("Corrélation de phase")));
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    QApplication application(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
