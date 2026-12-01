#include "mainwindow.h"
#include "projectgrid.h"

#include <gtest/gtest.h>

#include <QtCore/QTimer>
#include <QtGui/QAction>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QStackedWidget>

namespace {

QAction *findHomeAction(MainWindow &window)
{
    for (QAction *action : window.findChildren<QAction *>()) {
        if (action->text() == QStringLiteral("Retour à l’accueil"))
            return action;
    }
    return nullptr;
}

void scheduleConfirmationResponse(const QString &buttonText, bool &confirmationShown)
{
    QTimer::singleShot(0, [buttonText, &confirmationShown]() {
        auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!dialog)
            return;

        confirmationShown =
            dialog->text() == QStringLiteral("Le projet contient des modifications non enregistrées.");
        for (QAbstractButton *button : dialog->buttons()) {
            if (button->text() == buttonText) {
                button->click();
                return;
            }
        }
        dialog->reject();
    });
}

bool markProjectModified(MainWindow &window)
{
    auto *projectGrid = window.findChild<ProjectGrid *>();
    if (!projectGrid)
        return false;
    projectGrid->gridUpdated();
    return window.isWindowModified();
}

} // namespace

TEST(HomeNavigation, CancelKeepsTheWorkspaceOpen)
{
    MainWindow window;
    auto *pages = qobject_cast<QStackedWidget *>(window.centralWidget());
    ASSERT_NE(pages, nullptr);
    QAction *homeAction = findHomeAction(window);
    ASSERT_NE(homeAction, nullptr);
    ASSERT_TRUE(markProjectModified(window));

    QWidget *workspace = pages->widget(1);
    ASSERT_NE(workspace, nullptr);
    pages->setCurrentWidget(workspace);
    bool confirmationShown = false;
    scheduleConfirmationResponse(QStringLiteral("Annuler"), confirmationShown);

    homeAction->trigger();
    QApplication::processEvents();

    EXPECT_TRUE(confirmationShown);
    EXPECT_EQ(pages->currentWidget(), workspace);
}

TEST(HomeNavigation, DiscardReturnsToHome)
{
    MainWindow window;
    auto *pages = qobject_cast<QStackedWidget *>(window.centralWidget());
    ASSERT_NE(pages, nullptr);
    QAction *homeAction = findHomeAction(window);
    ASSERT_NE(homeAction, nullptr);
    ASSERT_TRUE(markProjectModified(window));

    QWidget *workspace = pages->widget(1);
    ASSERT_NE(workspace, nullptr);
    pages->setCurrentWidget(workspace);
    bool confirmationShown = false;
    scheduleConfirmationResponse(QStringLiteral("Ne pas enregistrer"), confirmationShown);

    homeAction->trigger();
    QApplication::processEvents();

    EXPECT_TRUE(confirmationShown);
    EXPECT_EQ(pages->currentWidget(), pages->widget(0));
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
