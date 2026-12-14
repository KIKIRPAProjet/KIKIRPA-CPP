// tests/frontend/test_project_deletion.cpp
// Suppression d'un projet depuis l'accueil (#383), telle que la fait la fenêtre principale après la confirmation de
// HomePage : le .projetpolyptik, son entrée récente et son cache de calcul partent ; les photos et les exports restent.
#include "frontendutils.h"
#include "homepage.h"
#include "mainwindow.h"
#include "message_box_answerer.h"
#include "project_serializer.h"
#include "projectgrid.h"

#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QByteArray>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QGridLayout>
#include <QIODevice>
#include <QMetaObject>
#include <QPushButton>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <QWidget>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {

    namespace fs = std::filesystem;

    const QString PROJECT_NAME = QStringLiteral("Retable");
    const QString CACHE_KEY = QStringLiteral("Retable_0123abcd");
    const QString OTHER_CACHE_KEY = QStringLiteral("Autre_89abcdef");

    fs::path toPath(const QString& path) { return IONs::pathFromUtf8(path.toStdString()); }
    QString fromPath(const fs::path& path) { return QString::fromStdString(IONs::pathToUtf8(path)); }

    void writeFile(const QString& path, const QByteArray& bytes) {
        ASSERT_TRUE(QDir().mkpath(QFileInfo(path).absolutePath()));
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(bytes), bytes.size());
    }

    QSettings recentSettings() {
        return QSettings(QSettings::IniFormat, QSettings::UserScope,
                         QStringLiteral("Polyptik"), QStringLiteral("Polyptik"));
    }

    QStringList rememberedPaths() {
        auto settings = recentSettings();
        settings.sync();
        return settings.value(QStringLiteral("recentProjects")).toStringList();
    }

    // Cartes de l'accueil, carte « Projet courant » comprise.
    int homeCardCount(const MainWindow& window) {
        const auto* container = window.findChild<QWidget*>(QStringLiteral("recentProjectsContainer"));
        return container != nullptr && container->layout() != nullptr ? container->layout()->count() : -1;
    }

    void deleteFromHome(MainWindow& window, const QString& path) {
        ASSERT_TRUE(QMetaObject::invokeMethod(&window, "deleteRecentProject", Qt::DirectConnection,
                                              Q_ARG(QString, path)));
    }

    // Ouvre `path` par le bouton « Ouvrir » du dialogue d'ouverture. Toute autre fenêtre modale (une erreur de
    // lecture, par exemple) est refusée : le test échoue au lieu de bloquer.
    void openProject(MainWindow& window, const QString& path) {
        QTimer chooseOpen;
        QObject::connect(&chooseOpen, &QTimer::timeout, [&chooseOpen]() {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (dialog == nullptr) return;
            for (auto* button : dialog->findChildren<QPushButton*>()) {
                if (button->text() != QStringLiteral("Ouvrir")) continue;
                chooseOpen.stop();
                button->click();
                return;
            }
            dialog->reject();
        });
        chooseOpen.start(10);
        ASSERT_TRUE(QMetaObject::invokeMethod(&window, "applyLoadedProject", Qt::DirectConnection,
                                              Q_ARG(QString, path)));
        ASSERT_TRUE(window.windowTitle().startsWith(PROJECT_NAME)) << window.windowTitle().toStdString();
    }

    // Empêche la suppression des fichiers d'un dossier, pour éprouver l'échec de QFile::remove. Sous Windows, un
    // descripteur ouvert suffit (Qt n'ouvre pas les fichiers en partage de suppression) ; ailleurs, le dossier passe
    // en lecture seule. Le fichier témoin `probe` dit si le système respecte le verrou (root l'ignore).
    class RemovalLockClass {

        public:
            RemovalLockClass(const QString& lockedFile, const QString& probe) : directory(QFileInfo(lockedFile).absolutePath()) {
#ifdef Q_OS_WIN
                for (const QString& path : {lockedFile, probe}) {
                    handles.push_back(std::make_unique<QFile>(path));
                    if (!handles.back()->open(QIODevice::ReadOnly)) return;   // verrou non posé : test ignoré
                }
#else
                QFile::setPermissions(directory, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
#endif
                effective = !QFile::remove(probe);
            }

            ~RemovalLockClass() {
                handles.clear();
#ifndef Q_OS_WIN
                QFile::setPermissions(directory, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
#endif
            }

            RemovalLockClass(const RemovalLockClass&) = delete;
            RemovalLockClass& operator=(const RemovalLockClass&) = delete;

            bool isEffective() const { return effective; }

        private:
            QString directory;
            std::vector<std::unique_ptr<QFile>> handles;
            bool effective = false;
    };

    class ProjectDeletionTestClass : public ::testing::Test {

        protected:
            void SetUp() override {
                ASSERT_TRUE(root.isValid());
                // Le dossier de travail des tests, jamais les Documents de l'utilisateur, même lancé hors de ctest.
                previousWorkDirectory = qgetenv("POLYPTIK_WORK_DIRECTORY");
                qputenv("POLYPTIK_WORK_DIRECTORY", root.filePath(QStringLiteral("travail")).toUtf8());
                auto settings = recentSettings();
                settings.remove(QStringLiteral("recentProjects"));
                settings.sync();

                photoPath = root.filePath(QStringLiteral("photos/img_C00_R00.tif"));
                exportedPath = root.filePath(QStringLiteral("exports/mosaic.tif"));
                projectPath = root.filePath(QStringLiteral("projets/retable.projetpolyptik"));
                cacheDirectory = fromPath(IONs::cacheDirectoryForKey(CACHE_KEY.toStdString()));
                otherCacheDirectory = fromPath(IONs::cacheDirectoryForKey(OTHER_CACHE_KEY.toStdString()));

                writeFile(photoPath, "photo originale");
                writeFile(exportedPath, "mosaïque exportée");
                writeFile(cacheDirectory + QStringLiteral("/pyramids/img_C00_R00_pyramid.tif"), "pyramide");
                writeFile(cacheDirectory + QStringLiteral("/checkpoints/run.json"), "{}");
                writeFile(otherCacheDirectory + QStringLiteral("/pyramids/autre_pyramid.tif"), "autre pyramide");
                ASSERT_TRUE(QDir().mkpath(QFileInfo(projectPath).absolutePath()));

                // Le format réel du .projetpolyptik : clé de cache, dossier des tuiles et dernier dossier d'export.
                ProjectGrid::State grid;
                grid.tileDirectory = QFileInfo(photoPath).absolutePath();
                grid.tilePaths = {photoPath};
                QString error;
                ASSERT_TRUE(ProjectSerializer::saveToFile(projectPath, PROJECT_NAME, CACHE_KEY,
                                                          QFileInfo(exportedPath).absolutePath(), 0, grid, &error))
                    << error.toStdString();
                projectPath = QFileInfo(projectPath).canonicalFilePath();
            }

            void TearDown() override {
                auto settings = recentSettings();
                settings.remove(QStringLiteral("recentProjects"));
                settings.sync();
                if (previousWorkDirectory.isNull()) qunsetenv("POLYPTIK_WORK_DIRECTORY");
                else qputenv("POLYPTIK_WORK_DIRECTORY", previousWorkDirectory);
            }

            void expectPhotosExportsAndOtherCachesKept() const {
                EXPECT_TRUE(QFileInfo::exists(photoPath));
                EXPECT_TRUE(QFileInfo::exists(exportedPath));
                EXPECT_TRUE(QFileInfo::exists(otherCacheDirectory + QStringLiteral("/pyramids/autre_pyramid.tif")));
            }

            QTemporaryDir root;
            QByteArray previousWorkDirectory;
            QString photoPath;
            QString exportedPath;
            QString projectPath;
            QString cacheDirectory;
            QString otherCacheDirectory;
    };

}

TEST_F(ProjectDeletionTestClass, ClosedProjectLosesItsFileItsEntryAndItsCacheOnly) {
    MainWindow window;
    auto* home = window.findChild<HomePage*>();
    ASSERT_NE(home, nullptr);
    home->rememberRecentProject(projectPath);
    ASSERT_EQ(rememberedPaths(), QStringList{projectPath});

    const MessageBoxAnswererClass noBoxExpected;
    deleteFromHome(window, projectPath);

    EXPECT_EQ(noBoxExpected.unexpectedCount(), 0) << noBoxExpected.texts().join(QStringLiteral(" | ")).toStdString();
    EXPECT_FALSE(QFileInfo::exists(projectPath));
    EXPECT_TRUE(rememberedPaths().isEmpty());
    EXPECT_EQ(homeCardCount(window), 0);
    EXPECT_FALSE(QFileInfo::exists(cacheDirectory));
    expectPhotosExportsAndOtherCachesKept();
}

// Le projet ouvert derrière l'accueil est fermé : sinon un Ctrl+S recréerait le fichier sans rien dire, et
// l'accueil n'aurait plus de carte pour y revenir.
TEST_F(ProjectDeletionTestClass, OpenProjectIsClosedBeforeItsCacheIsCleared) {
    MainWindow window;
    openProject(window, projectPath);
    ASSERT_EQ(rememberedPaths(), QStringList{projectPath});

    const MessageBoxAnswererClass noBoxExpected;
    deleteFromHome(window, projectPath);
    // Une préparation de pyramides qui écrirait encore ferait réapparaître le cache après coup.
    QApplication::processEvents();

    EXPECT_EQ(noBoxExpected.unexpectedCount(), 0) << noBoxExpected.texts().join(QStringLiteral(" | ")).toStdString();
    EXPECT_EQ(window.windowTitle(), QStringLiteral("Polyptik[*]"));
    EXPECT_FALSE(window.isWindowModified());
    EXPECT_EQ(homeCardCount(window), 0);   // ni carte récente, ni carte « Projet courant »
    EXPECT_FALSE(QFileInfo::exists(projectPath));
    EXPECT_TRUE(rememberedPaths().isEmpty());
    EXPECT_FALSE(QFileInfo::exists(cacheDirectory));
    expectPhotosExportsAndOtherCachesKept();
}

// Revue de la #397 : un projet ancien (sans clé) reçoit une clé à l'ouverture. Supprimé sans avoir été enregistré,
// c'est le cache de cette clé active qui est vidé, même si le fichier ne la contient pas.
TEST_F(ProjectDeletionTestClass, OpenLegacyProjectClearsItsActiveCache) {
    ProjectGrid::State grid;
    grid.tileDirectory = QFileInfo(photoPath).absolutePath();
    grid.tilePaths = {photoPath};
    ASSERT_TRUE(ProjectSerializer::saveToFile(projectPath, PROJECT_NAME, QString(), QString(), 0, grid));
    MainWindow window;
    openProject(window, projectPath);
    const QString activeCache = fromPath(FrontendUtils::projectCacheDirectory());
    ASSERT_NE(activeCache, cacheDirectory);
    writeFile(activeCache + QStringLiteral("/checkpoints/run.json"), "{}");

    const MessageBoxAnswererClass noBoxExpected;
    deleteFromHome(window, projectPath);

    EXPECT_EQ(noBoxExpected.unexpectedCount(), 0) << noBoxExpected.texts().join(QStringLiteral(" | ")).toStdString();
    EXPECT_FALSE(QFileInfo::exists(projectPath));
    EXPECT_FALSE(QFileInfo::exists(activeCache));
    expectPhotosExportsAndOtherCachesKept();
}

// Un .projetpolyptik copié garde la clé de l'original : supprimer la copie ne vide pas le cache du projet ouvert.
TEST_F(ProjectDeletionTestClass, CopyOfTheOpenProjectKeepsTheSharedCache) {
    MainWindow window;
    openProject(window, projectPath);
    const QString copyPath = QFileInfo(projectPath).absolutePath() + QStringLiteral("/copie.projetpolyptik");
    ASSERT_TRUE(QFile::copy(projectPath, copyPath));

    const MessageBoxAnswererClass noBoxExpected;
    deleteFromHome(window, QFileInfo(copyPath).canonicalFilePath());

    EXPECT_EQ(noBoxExpected.unexpectedCount(), 0);
    EXPECT_FALSE(QFileInfo::exists(copyPath));
    EXPECT_TRUE(QFileInfo::exists(projectPath));
    EXPECT_TRUE(window.windowTitle().startsWith(PROJECT_NAME));
    EXPECT_TRUE(QFileInfo::exists(cacheDirectory + QStringLiteral("/checkpoints/run.json")));
}

// Si le fichier résiste, rien d'autre ne change : la liste des récents, le projet ouvert et le cache restent.
TEST_F(ProjectDeletionTestClass, FileThatCannotBeRemovedLeavesEverythingInPlace) {
    MainWindow window;
    openProject(window, projectPath);
    const QString probe = QFileInfo(projectPath).absolutePath() + QStringLiteral("/temoin.txt");
    writeFile(probe, "témoin");
    const RemovalLockClass lock(projectPath, probe);
    if (!lock.isEffective()) GTEST_SKIP() << "This host removes files despite the lock (root?)";

    const MessageBoxAnswererClass answerer({QMessageBox::Ok});
    deleteFromHome(window, projectPath);

    EXPECT_TRUE(answerer.allAnswered());
    EXPECT_EQ(answerer.unexpectedCount(), 0);
    ASSERT_EQ(answerer.texts().size(), 1);
    EXPECT_TRUE(answerer.texts().front().contains(QStringLiteral("n'a pas pu être supprimé")));
    EXPECT_TRUE(QFileInfo::exists(projectPath));
    EXPECT_EQ(rememberedPaths(), QStringList{projectPath});
    EXPECT_TRUE(window.windowTitle().startsWith(PROJECT_NAME));
    EXPECT_TRUE(QFileInfo::exists(cacheDirectory + QStringLiteral("/checkpoints/run.json")));
    expectPhotosExportsAndOtherCachesKept();
}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication application(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
