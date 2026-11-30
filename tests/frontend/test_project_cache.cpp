// tests/frontend/test_project_cache.cpp
// Le cache des pyramides vu depuis l'interface : où un projet le range (une pyramide vit à côté de son image, donc
// un projet qui importe plusieurs dossiers a plusieurs caches), et quand ce cache est encore en train d'être écrit
// — y compris par une tâche annulée, qui finit toujours l'image commencée.
#include "frontendutils.h"
#include "projectgrid.h"

#include "core/io/pyramid_cache.h"
#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include <QtCore/QCoreApplication>
#include <QtCore/QDeadlineTimer>
#include <QtCore/QEventLoop>
#include <QtCore/QFuture>
#include <QtCore/QObject>
#include <QtCore/QSemaphore>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QThread>
#include <QtCore/QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>

namespace {

    namespace fs = std::filesystem;

    constexpr int TILE_SIZE = 64;
    constexpr double GREY_LEVEL = 128.0;

    struct TestDirectory {
        fs::path path;
        explicit TestDirectory(const std::string& suffix) {
            const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
            path = fs::temp_directory_path() / ("project-cache-test-" + suffix + "-" + std::to_string(stamp));
            fs::create_directories(path);
        }
        TestDirectory(const TestDirectory&) = delete;
        TestDirectory& operator=(const TestDirectory&) = delete;
        ~TestDirectory() {
            std::error_code error;
            fs::remove_all(path, error);
        }
    };

    QString toQString(const fs::path& path) { return QString::fromStdString(IONs::pathToUtf8(path)); }

    fs::path writeTile(const fs::path& directory, const std::string& fileName) {
        const fs::path path = directory / fileName;
        const cv::Mat image(TILE_SIZE, TILE_SIZE, CV_8UC3, cv::Scalar::all(GREY_LEVEL));
        EXPECT_TRUE(IONs::writeImage(path, image));
        return path;
    }

}

// Les tuiles d'un projet peuvent venir de plusieurs dossiers : `importTiles` ajoute aux tuiles déjà présentes et ne
// retient que le dernier dossier. Chaque pyramide étant écrite à côté de son image, il y a un cache par dossier, et
// n'en lister qu'un en laisserait les autres pleins — en annonçant à l'utilisateur une place qui n'est pas la bonne.
TEST(ProjectCacheTest, EveryImportedDirectoryHasItsCacheListed) {
    const QStringList tilePaths = {QStringLiteral("/premier/t1.tif"), QStringLiteral("/premier/t2.tif"),
                                   QStringLiteral("/second/t3.tif")};
    const std::vector<fs::path> directories =
        FrontendUtils::projectCacheDirectories(QStringLiteral("/second"), tilePaths);

    ASSERT_EQ(directories.size(), 2U);
    // Le dossier du projet d'abord, puis les autres dans l'ordre des tuiles ; un dossier ne compte qu'une fois.
    EXPECT_EQ(directories.at(0), IONs::pyramidCacheDirectory("/second").lexically_normal());
    EXPECT_EQ(directories.at(1), IONs::pyramidCacheDirectory("/premier").lexically_normal());
}

TEST(ProjectCacheTest, OneDirectoryStaysOneTarget) {
    const std::vector<fs::path> directories = FrontendUtils::projectCacheDirectories(
        QStringLiteral("/unique"), {QStringLiteral("/unique/t1.tif"), QStringLiteral("/unique/t2.tif")});
    ASSERT_EQ(directories.size(), 1U);
    EXPECT_EQ(directories.at(0), IONs::pyramidCacheDirectory("/unique").lexically_normal());
}

// Changer de grille annule la préparation en cours, mais `cancel()` ne fait que la demander : la tâche annulée finit
// l'image qu'elle avait commencée et en publie le fichier de cache. Comme `setFuture` cesse aussitôt de la
// surveiller, plus rien ne disait qu'elle écrivait encore : « Libérer l'espace » s'autorisait alors à supprimer
// pendant une écriture, ou voyait des fichiers réapparaître juste après son ménage. Chaque tâche écartée doit donc
// rester surveillée jusqu'à sa vraie fin — c'est cette fin, annoncée par personne auparavant, que le test compte.
TEST(ProjectCacheTest, ACanceledPyramidTaskIsWatchedUntilItReallyEnds) {
    // Le pool est réduit à un fil et occupé par une attente : les deux tâches de pyramides restent en file, donc la
    // première est à coup sûr inachevée au moment où la seconde la remplace. C'est le cas que le correctif visait,
    // et il est ici obtenu sans dépendre d'une durée.
    QThreadPool* pool = QThreadPool::globalInstance();
    const int previousMaximum = pool->maxThreadCount();
    pool->setMaxThreadCount(1);
    QSemaphore release;
    QFuture<void> blocker = QtConcurrent::run([&release] { release.acquire(); });

    const TestDirectory first("premier");
    const TestDirectory second("second");
    const fs::path firstTile = writeTile(first.path, "tuile_1_1.tif");
    writeTile(second.path, "tuile_1_2.tif");

    ProjectGrid grid;
    int generationChanges = 0;
    QObject::connect(&grid, &ProjectGrid::pyramidGenerationChanged, &grid,
                     [&generationChanges] { ++generationChanges; });

    grid.createNewProject(toQString(first.path), {toQString(firstTile)});
    ASSERT_EQ(generationChanges, 1);
    ASSERT_TRUE(grid.isGeneratingPyramids());

    grid.importTiles(toQString(second.path));   // annule la première tâche et en lance une autre
    ASSERT_EQ(generationChanges, 2);
    EXPECT_TRUE(grid.isGeneratingPyramids());

    release.release();   // le pool se vide : la tâche écartée d'abord, puis la nouvelle
    blocker.waitForFinished();
    // Attente bornée : processEvents rend la main tout de suite quand la file est vide, donc il faut laisser le
    // temps aux deux tâches de s'exécuter dans le pool. La boucle s'arrête dès que les quatre changements sont
    // arrivés — ce n'est donc pas une durée qui décide du résultat, seulement de la patience du test.
    constexpr int WAIT_MILLISECONDS = 10000;
    QDeadlineTimer deadline(WAIT_MILLISECONDS);
    while (generationChanges < 4 && !deadline.hasExpired()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        QThread::msleep(1);
    }

    EXPECT_FALSE(grid.isGeneratingPyramids());
    // Quatre : deux départs, puis la fin de la tâche écartée ET celle de la nouvelle. Sans surveillant pour la
    // tâche écartée, sa fin n'est annoncée par personne, et le compte s'arrête à trois.
    EXPECT_EQ(generationChanges, 4);

    pool->setMaxThreadCount(previousMaximum);
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);   // NOLINT(misc-include-cleaner) : QtConcurrent et les signaux en ont besoin
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
