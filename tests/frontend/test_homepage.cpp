// tests/frontend/test_homepage.cpp
#include "homepage.h"

#include "core/io/unicode_path.h"
#include "message_box_answerer.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGridLayout>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLayout>
#include <QLayoutItem>
#include <QMessageBox>
#include <QObject>
#include <QPushButton>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QToolButton>
#include <QWidget>

#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {

    constexpr int RECENT_PROJECT_LIMIT = 10;
    constexpr int HISTORY_TEST_COUNT = RECENT_PROJECT_LIMIT + 2;
    constexpr int REOPENED_PROJECT_INDEX = 5;

    QSettings recentSettings() {
        return QSettings(QSettings::IniFormat, QSettings::UserScope,
                         QStringLiteral("Polyptik"), QStringLiteral("Polyptik"));
    }

    std::vector<QPushButton*> recentCards(const HomePage& page) {
        const auto* container = page.findChild<QWidget*>(QStringLiteral("recentProjectsContainer"));
        EXPECT_NE(container, nullptr);
        if (container == nullptr) return {};
        const auto* layout = qobject_cast<QGridLayout*>(container->layout());
        EXPECT_NE(layout, nullptr);
        if (layout == nullptr) return {};
        std::vector<QPushButton*> cards;
        for (int itemIndex = 0; itemIndex < layout->count(); ++itemIndex) {
            auto* card = qobject_cast<QPushButton*>(layout->itemAt(itemIndex)->widget());
            EXPECT_NE(card, nullptr);
            if (card != nullptr) cards.push_back(card);
        }
        return cards;
    }

    QString cardName(const QPushButton& card) {
        const auto* name = qobject_cast<QLabel*>(card.layout()->itemAt(0)->widget());
        EXPECT_NE(name, nullptr);
        return name != nullptr ? name->text() : QString();
    }

    class HomePageRecentProjectsTestClass : public ::testing::Test {

        protected:
            void SetUp() override {
                ASSERT_TRUE(directory.isValid());
                // L'environnement commun des tests redirige les deux portées vers des dossiers temporaires.
                ASSERT_EQ(QSettings::defaultFormat(), QSettings::IniFormat);
                auto settings = recentSettings();
                settings.remove(QStringLiteral("recentProjects"));
                settings.sync();
                ASSERT_EQ(settings.status(), QSettings::NoError);
            }

            void TearDown() override {
                auto settings = recentSettings();
                settings.remove(QStringLiteral("recentProjects"));
                settings.sync();
            }

            QString createProject(const QString& relativePath, const QString& name = QStringLiteral("Projet")) const {
                const QString path = directory.filePath(relativePath);
                if (!QDir().mkpath(QFileInfo(path).absolutePath()))
                    throw std::runtime_error("cannot create the test project directory");
                writeJson(path, {{QStringLiteral("projectName"), name}, {QStringLiteral("tiles"), QJsonArray()}});
                return QFileInfo(path).canonicalFilePath();
            }

            static void writeJson(const QString& path, const QJsonObject& project) {
                QFile file(path);
                const auto bytes = QJsonDocument(project).toJson();
                if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
                    throw std::runtime_error("cannot write the test project");
            }

            static QStringList rememberedPaths() {
                auto settings = recentSettings();
                settings.sync();
                return settings.value(QStringLiteral("recentProjects")).toStringList();
            }

            QTemporaryDir directory;
    };

    TEST_F(HomePageRecentProjectsTestClass, RepeatedAndRelativePathsMoveOneEntryToTheFront) {
        const QString first = createProject(QStringLiteral("first.projPolyptik"));
        const QString second = createProject(QStringLiteral("second.projPolyptik"));
        const QString relativeFirst = QDir::current().relativeFilePath(first);
        HomePage page;
        page.rememberRecentProject(first);
        page.rememberRecentProject(second);
        page.rememberRecentProject(first);
        page.rememberRecentProject(relativeFirst);
        EXPECT_EQ(rememberedPaths(), (QStringList{first, second}));
        EXPECT_EQ(recentCards(page).size(), 2U);
    }

    TEST_F(HomePageRecentProjectsTestClass, PageRecreationPreservesThePersistedOrder) {
        const QString first = createProject(QStringLiteral("first.projPolyptik"));
        const QString second = createProject(QStringLiteral("second.projPolyptik"));
        {
            HomePage page;
            page.rememberRecentProject(first);
            page.rememberRecentProject(second);
        }
        auto settings = recentSettings();
        settings.sync();
        ASSERT_TRUE(QFileInfo::exists(settings.fileName()));
        HomePage reopened;
        const auto cards = recentCards(reopened);
        ASSERT_EQ(cards.size(), 2U);
        EXPECT_EQ(rememberedPaths(), (QStringList{second, first}));
        EXPECT_TRUE(cards.front()->toolTip().endsWith(second));
        EXPECT_TRUE(cards.back()->toolTip().endsWith(first));
    }

    TEST_F(HomePageRecentProjectsTestClass, HomonymsKeepTheirOwnPathsAndClickTargets) {
        const QString first = createProject(QStringLiteral("first/saved.projPolyptik"), QStringLiteral("Saved"));
        const QString second = createProject(QStringLiteral("second/saved.projPolyptik"), QStringLiteral("Saved"));
        HomePage page;
        page.rememberRecentProject(first);
        page.rememberRecentProject(second);
        const auto cards = recentCards(page);
        ASSERT_EQ(cards.size(), 2U);
        EXPECT_EQ(cardName(*cards.front()), QStringLiteral("Saved"));
        EXPECT_EQ(cardName(*cards.back()), QStringLiteral("Saved"));
        EXPECT_NE(cards.front()->toolTip(), cards.back()->toolTip());
        EXPECT_TRUE(cards.front()->toolTip().endsWith(second));
        EXPECT_TRUE(cards.back()->toolTip().endsWith(first));
        QStringList clickedPaths;
        QObject::connect(&page, &HomePage::projectLoaded, &page,
                         [&clickedPaths](const QString& path) { clickedPaths.append(path); });
        for (auto* card : cards) card->click();
        EXPECT_EQ(clickedPaths, (QStringList{second, first}));
    }

    QToolButton* deleteButton(const QPushButton& card) {
        return card.findChild<QToolButton*>(QStringLiteral("deleteRecentProjectButton"));
    }

    // L'accueil ne supprime rien lui-même : il confirme, puis passe la demande à la fenêtre principale
    // (test_project_deletion.cpp). Le bouton ne doit pas non plus ouvrir le projet de sa carte.
    TEST_F(HomePageRecentProjectsTestClass, DeleteButtonRequestsDeletionOnlyAfterConfirmation) {
        const QString projectPath = createProject(QStringLiteral("project.projPolyptik"), QStringLiteral("Retable"));
        HomePage page;
        page.rememberRecentProject(projectPath);
        const auto cards = recentCards(page);
        ASSERT_EQ(cards.size(), 1U);
        auto* button = deleteButton(*cards.front());
        ASSERT_NE(button, nullptr);
        QStringList requestedDeletions;
        QStringList openedProjects;
        QObject::connect(&page, &HomePage::recentProjectDeletionRequested, &page,
                         [&requestedDeletions](const QString& path) { requestedDeletions.append(path); });
        QObject::connect(&page, &HomePage::projectLoaded, &page,
                         [&openedProjects](const QString& path) { openedProjects.append(path); });

        {
            const MessageBoxAnswererClass answerer({QMessageBox::No});
            button->click();
            EXPECT_TRUE(answerer.allAnswered());
            EXPECT_EQ(answerer.unexpectedCount(), 0);
            ASSERT_EQ(answerer.texts().size(), 1);
            EXPECT_TRUE(answerer.texts().front().contains(QStringLiteral("Retable")));
            EXPECT_TRUE(answerer.texts().front().contains(QStringLiteral("cache")));
            EXPECT_TRUE(answerer.texts().front().contains(QStringLiteral("photos")));
            EXPECT_FALSE(answerer.texts().front().contains(QStringLiteral("est ouvert")));
        }
        EXPECT_TRUE(requestedDeletions.isEmpty());

        {
            const MessageBoxAnswererClass answerer({QMessageBox::Yes});
            button->click();
            EXPECT_TRUE(answerer.allAnswered());
            EXPECT_EQ(answerer.unexpectedCount(), 0);
        }
        EXPECT_EQ(requestedDeletions, QStringList{projectPath});
        EXPECT_TRUE(openedProjects.isEmpty());
        EXPECT_TRUE(QFileInfo::exists(projectPath));
        EXPECT_EQ(rememberedPaths(), QStringList{projectPath});
    }

    TEST_F(HomePageRecentProjectsTestClass, DeleteConfirmationWarnsThatTheOpenProjectWillBeClosed) {
        const QString projectPath = createProject(QStringLiteral("open.projPolyptik"), QStringLiteral("Ouvert"));
        HomePage page;
        page.rememberRecentProject(projectPath);
        // Chemin relatif : l'accueil compare les chemins canoniques, comme la liste des récents.
        page.setCurrentProjectInfo(true, QDir::current().relativeFilePath(projectPath), QStringLiteral("Ouvert"), 0);
        const auto cards = recentCards(page);
        ASSERT_EQ(cards.size(), 1U);
        auto* button = deleteButton(*cards.front());
        ASSERT_NE(button, nullptr);
        const MessageBoxAnswererClass answerer({QMessageBox::No});
        button->click();
        ASSERT_EQ(answerer.texts().size(), 1);
        EXPECT_TRUE(answerer.texts().front().contains(QStringLiteral("est ouvert")));
    }

    TEST_F(HomePageRecentProjectsTestClass, ForgetRecentProjectRemovesOnlyThatEntry) {
        const QString first = createProject(QStringLiteral("first.projPolyptik"));
        const QString second = createProject(QStringLiteral("second.projPolyptik"));
        HomePage page;
        page.rememberRecentProject(first);
        page.rememberRecentProject(second);
        page.forgetRecentProject(first);
        EXPECT_EQ(rememberedPaths(), QStringList{second});
        EXPECT_EQ(recentCards(page).size(), 1U);
        EXPECT_TRUE(QFileInfo::exists(first));
    }

    TEST_F(HomePageRecentProjectsTestClass, UnicodeNameAndPathSurvivePageRecreation) {
        const QString name = QStringLiteral("Œuvre de l’été — 作品");
        const QString path = createProject(QStringLiteral("œuvre_作品/été_測試.projPolyptik"), name);
        {
            HomePage page;
            page.rememberRecentProject(path);
        }
        HomePage reopened;
        const auto cards = recentCards(reopened);
        ASSERT_EQ(cards.size(), 1U);
        EXPECT_EQ(rememberedPaths(), QStringList{path});
        EXPECT_EQ(cardName(*cards.front()), name);
        EXPECT_TRUE(cards.front()->toolTip().contains(path));
        QString clickedPath;
        QObject::connect(&reopened, &HomePage::projectLoaded, &reopened,
                         [&clickedPath](const QString& value) { clickedPath = value; });
        cards.front()->click();
        EXPECT_EQ(clickedPath, path);
    }

    TEST_F(HomePageRecentProjectsTestClass, MissingAndMovedFilesDoNotRemoveOtherProjects) {
        const QString kept = createProject(QStringLiteral("kept.projPolyptik"));
        const QString removed = createProject(QStringLiteral("removed.projPolyptik"));
        const QString moved = createProject(QStringLiteral("moved.projPolyptik"));
        HomePage page;
        for (const QString& path : QStringList{kept, removed, moved}) page.rememberRecentProject(path);
        ASSERT_TRUE(QFile::remove(removed));
        const QString destination = directory.filePath(QStringLiteral("renamed.projPolyptik"));
        ASSERT_TRUE(QFile::rename(moved, destination));
        page.setCurrentProjectInfo(false, {}, {}, 0);
        EXPECT_EQ(rememberedPaths(), QStringList{kept});
        EXPECT_EQ(recentCards(page).size(), 1U);
        EXPECT_TRUE(QFileInfo::exists(kept));
        page.rememberRecentProject(destination);
        EXPECT_EQ(rememberedPaths(), (QStringList{QFileInfo(destination).canonicalFilePath(), kept}));
    }

    TEST_F(HomePageRecentProjectsTestClass, LegacyHistoryIsCanonicalizedFilteredAndBounded) {
        QStringList projects;
        for (int projectIndex = 0; projectIndex < HISTORY_TEST_COUNT; ++projectIndex)
            projects.append(createProject(QStringLiteral("old_%1.projPolyptik").arg(projectIndex)));
        writeJson(projects.front(), {{QStringLiteral("project_name"), QStringLiteral("Ancien projet")}});
        QStringList stored{QDir::current().relativeFilePath(projects.front()), projects.front(),
                           directory.path(), directory.filePath(QStringLiteral("absent.projPolyptik"))};
        for (int projectIndex = 1; projectIndex < projects.size(); ++projectIndex)
            stored.append(projects.at(projectIndex));
        auto settings = recentSettings();
        settings.setValue(QStringLiteral("recentProjects"), stored);
        settings.sync();
        HomePage page;
        EXPECT_EQ(rememberedPaths(), projects.first(RECENT_PROJECT_LIMIT));
        const auto cards = recentCards(page);
        ASSERT_EQ(cards.size(), static_cast<std::size_t>(RECENT_PROJECT_LIMIT));
        EXPECT_EQ(cardName(*cards.front()), QStringLiteral("Ancien projet"));
    }

    TEST_F(HomePageRecentProjectsTestClass, NewEntriesKeepOnlyTheTenMostRecentFiles) {
        QStringList projects;
        HomePage page;
        for (int projectIndex = 0; projectIndex < HISTORY_TEST_COUNT; ++projectIndex) {
            const QString path = createProject(QStringLiteral("project_%1.projPolyptik").arg(projectIndex));
            projects.prepend(path);
            page.rememberRecentProject(path);
        }
        EXPECT_EQ(rememberedPaths(), projects.first(RECENT_PROJECT_LIMIT));
        page.rememberRecentProject(projects.at(REOPENED_PROJECT_INDEX));
        QStringList expected = projects.first(RECENT_PROJECT_LIMIT);
        expected.move(REOPENED_PROJECT_INDEX, 0);
        EXPECT_EQ(rememberedPaths(), expected);
        EXPECT_EQ(recentCards(page).size(), static_cast<std::size_t>(RECENT_PROJECT_LIMIT));
    }

    TEST_F(HomePageRecentProjectsTestClass, SymlinkAndTargetShareOneRecentEntry) {
        const QString target = createProject(QStringLiteral("target.projPolyptik"));
        const QString alias = directory.filePath(QStringLiteral("alias.projPolyptik"));
        std::error_code error;
        std::filesystem::create_symlink(IONs::pathFromUtf8(target.toStdString()),
                                        IONs::pathFromUtf8(alias.toStdString()), error);
        if (error) GTEST_SKIP() << "The host cannot create symbolic links: " << error.message();
        HomePage page;
        page.rememberRecentProject(target);
        page.rememberRecentProject(alias);
        EXPECT_EQ(rememberedPaths(), QStringList{target});
        EXPECT_EQ(recentCards(page).size(), 1U);
    }

}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication application(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
