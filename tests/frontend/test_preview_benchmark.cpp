// tests/frontend/test_preview_benchmark.cpp
#include "frontendutils.h"
#include "artworkcanvas.h"
#include "core/io/pyramid_cache.h"
#include "core/io/pyramidal_tiff_writer.h"
#include <opencv2/imgproc.hpp>
#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include <QElapsedTimer>
#include <QImageReader>
#include <QDir>
#include <QColor>
#include <QApplication>
#include <QMouseEvent>
#include <QPointingDevice>
#include <QScrollBar>
#include <QFutureWatcher>
#include <QEventLoop>
#include <QTemporaryDir>
#include <QThread>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr int BENCHMARK_WIDTH = 2400;
constexpr int BENCHMARK_HEIGHT = 1800;
constexpr int ITERATIONS = 5;
const QSize PREVIEW_SIZE(400, 300);

TEST(PreviewBenchmark, CompareRawTiffVsPyramidalTiff) {
    const fs::path tempDir = fs::temp_directory_path() / "kikirpa_preview_benchmark";
    fs::create_directories(tempDir);
    const fs::path rawTiffPath = tempDir / "bench_raw.tif";
    const fs::path pyramidDir = tempDir / ".cache" / "pyramids";
    fs::create_directories(pyramidDir);
    const fs::path pyramidTiffPath = pyramidDir / "0_bench_raw_pyramid.tif";

    // 1. Génère une image 16 bits de test réaliste
    cv::Mat testImage(BENCHMARK_HEIGHT, BENCHMARK_WIDTH, CV_16UC3);
    for (int y = 0; y < testImage.rows; ++y) {
        for (int x = 0; x < testImage.cols; ++x) {
            testImage.at<cv::Vec3w>(y, x) = cv::Vec3w(
                static_cast<uint16_t>((x * 37) % 65535),
                static_cast<uint16_t>((y * 43) % 65535),
                static_cast<uint16_t>(((x + y) * 29) % 65535)
            );
        }
    }

    // Les deux écritures n'ont pas la même convention : writeImage passe par cv::imwrite, qui échange les
    // canaux (il attend du BGR et écrit du RGB), tandis que createPyramidalTiledTiff écrit la matrice telle
    // quelle et la déclare RGB. Sans cette conversion, les deux fichiers portaient des pixels différents et
    // les deux aperçus n'étaient pas comparables — ce qui ôte son sens à un banc d'essai « même image, deux
    // méthodes ».
    cv::Mat bgrForImwrite;
    cv::cvtColor(testImage, bgrForImwrite, cv::COLOR_RGB2BGR);
    ASSERT_TRUE(IONs::writeImage(rawTiffPath, bgrForImwrite));

    std::string errorMessage;
    ASSERT_TRUE(IONs::createPyramidalTiledTiff(testImage, pyramidTiffPath, errorMessage)) << errorMessage;

    // 2. Mesure : Ancienne méthode (QImageReader direct sur TIFF brut, sans pyramide)
    const QString rawPathQt = QString::fromStdString(IONs::pathToUtf8(rawTiffPath));
    qint64 totalRawTimeMs = 0;
    QImage rawPreview;

    for (int i = 0; i < ITERATIONS; ++i) {
        QElapsedTimer timer;
        timer.start();
        QImageReader reader(rawPathQt);
        reader.setAutoTransform(true);
        rawPreview = reader.read();
        if (!rawPreview.isNull()) {
            rawPreview = rawPreview.scaled(PREVIEW_SIZE, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }
        totalRawTimeMs += timer.elapsed();
    }
    const double avgRawMs = static_cast<double>(totalRawTimeMs) / ITERATIONS;

    // 3. Mesure : Nouvelle méthode (Lecture via TIFF pyramidal)
    const QString pyramidPathQt = QString::fromStdString(IONs::pathToUtf8(pyramidTiffPath));
    qint64 totalPyramidTimeMs = 0;
    QImage pyramidPreview;

    for (int i = 0; i < ITERATIONS; ++i) {
        QElapsedTimer timer;
        timer.start();
        // Le chemin de la source est passé aussi : le lecteur de tuile y cherche le niveau 0 quand le cache ne
        // le contient pas. Ici la pyramide est écrite en entier, donc tout vient d'elle.
        pyramidPreview = FrontendUtils::readPyramidalPreview(rawPathQt, pyramidPathQt, PREVIEW_SIZE);
        totalPyramidTimeMs += timer.elapsed();
    }
    const double avgPyramidMs = static_cast<double>(totalPyramidTimeMs) / ITERATIONS;

    // 4. Vérification que les deux vignettes sont valides
    EXPECT_FALSE(rawPreview.isNull());
    EXPECT_FALSE(pyramidPreview.isNull());

    const double speedup = avgPyramidMs > 0 ? (avgRawMs / avgPyramidMs) : 1.0;

    std::cout << "\n===================================================================\n";
    std::cout << "           BENCHMARK DE RAPIDITE D'AFFICHAGE DES VIGNETTES          \n";
    std::cout << "  Image source : " << BENCHMARK_WIDTH << "x" << BENCHMARK_HEIGHT << " (16-bit RGB)\n";
    std::cout << "  Taille vignette cible : " << PREVIEW_SIZE.width() << "x" << PREVIEW_SIZE.height() << "\n";
    std::cout << "-------------------------------------------------------------------\n";
    std::cout << "  Ancienne méthode (QImageReader brut) : " << avgRawMs << " ms / image\n";
    std::cout << "  Nouvelle méthode (TIFF Pyramidal)    : " << avgPyramidMs << " ms / image\n";
    std::cout << "  --> ACCELERATION : " << speedup << "x plus rapide !\n";
    std::cout << "===================================================================\n\n";

    // Nettoyage des fichiers temporaires
    std::error_code ec;
    fs::remove_all(tempDir, ec);
}

// L'aperçu retrouve la pyramide d'une image par le cache du projet ouvert, partagé avec l'import
// (core/io/pyramid_cache.h) : photo.tif et photo.tiff ont chacune la leur, et une source remplacée n'utilise plus
// l'ancienne.
TEST(PreviewBenchmark, FindPyramidPathValidatesCacheAndAvoidsCollision) {
    const fs::path tempDir = fs::temp_directory_path() / "kikirpa_find_pyramid_test";
    std::error_code ec;
    fs::remove_all(tempDir, ec);
    fs::create_directories(tempDir);
    const fs::path sourceTif = tempDir / "photo.tif";
    const fs::path sourceTiff = tempDir / "photo.tiff";
    FrontendUtils::setProjectCacheDirectory(tempDir / "cache");
    const fs::path cacheDirectory = IONs::pyramidCacheDirectory(tempDir / "cache");

    const cv::Mat dummy(64, 64, CV_8UC3, cv::Scalar(10, 20, 30));
    ASSERT_TRUE(IONs::writeImage(sourceTif, dummy));
    ASSERT_TRUE(IONs::writeImage(sourceTiff, dummy));
    IONs::PyramidCacheEntry tifEntry;
    IONs::PyramidCacheEntry tiffEntry;
    std::string err;
    ASSERT_TRUE(IONs::preparePyramidCache(sourceTif, cacheDirectory, tifEntry, err)) << err;
    ASSERT_TRUE(IONs::preparePyramidCache(sourceTiff, cacheDirectory, tiffEntry, err)) << err;

    const auto toQt = [](const fs::path& path) { return QString::fromStdString(IONs::pathToUtf8(path)); };
    const auto found = [&](const fs::path& source) {
        return QDir::fromNativeSeparators(FrontendUtils::findPyramidPathForSource(toQt(source)));
    };

    // 1. Chaque source retrouve sa propre pyramide, quelle que soit sa case dans la grille
    EXPECT_EQ(found(sourceTif), QDir::fromNativeSeparators(toQt(tifEntry.pyramidPath)));
    EXPECT_EQ(found(sourceTiff), QDir::fromNativeSeparators(toQt(tiffEntry.pyramidPath)));
    EXPECT_NE(found(sourceTif), found(sourceTiff));

    // 2. Source remplacée (même par un fichier plus ancien) : le cache n'est plus utilisé
    fs::last_write_time(sourceTif, fs::last_write_time(tifEntry.pyramidPath) - std::chrono::hours(24));
    EXPECT_TRUE(FrontendUtils::findPyramidPathForSource(toQt(sourceTif)).isEmpty());

    FrontendUtils::setProjectCacheDirectory({});
    fs::remove_all(tempDir, ec);
}

std::unique_ptr<QApplication> ensureQApplication(int &argc, char **argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    return std::make_unique<QApplication>(argc, argv);
}

// Observe les véritables tâches de lecture, sans ajouter de compteur dans le code de production.
class ThumbnailProbeClass {
public:
    ThumbnailProbeClass() {
        canvas.resize(800, 600);
        canvas.setMode(FrontendUtils::kModeGrid);
        for (auto *candidate : canvas.findChildren<QFutureWatcherBase*>()) {
            if (auto *preview = dynamic_cast<QFutureWatcher<QImage>*>(candidate)) {
                watcher = preview;
                QObject::connect(watcher, &QFutureWatcherBase::finished, &canvas, [this]() {
                    ++readCount;
                    decoded = watcher->result();
                });
            }
            if (auto *viewport = dynamic_cast<QFutureWatcher<FrontendUtils::PyramidalViewport>*>(candidate)) {
                viewportWatcher = viewport;
                QObject::connect(viewportWatcher, &QFutureWatcherBase::finished, &canvas, [this]() {
                    ++viewportReadCount;
                    viewportImage = viewportWatcher->result().image;
                });
            }
        }
    }

    void setPath(const QString& path) {
        canvas.setImagePaths({path});
        canvas.setGridState(1, 1, {GridTile{path, false}}, 0);
    }

    void paint() {
        frame = QImage(canvas.size(), QImage::Format_ARGB32);
        canvas.render(&frame);
    }

    bool settle(int minimumReads = 1) {
        QElapsedTimer timeout;
        timeout.start();
        // Un seul rendu par actualisation : le banc mesure l'invalidation du cache,
        // sans remplacer une future terminée dont le signal attend encore dans Qt.
        QApplication::sendPostedEvents(watcher);
        paint();
        while (timeout.elapsed() < 5000) {
            QApplication::processEvents(QEventLoop::AllEvents, 10);
            if (!watcher->isRunning() && readCount >= minimumReads) {
                // La future peut être finie alors que son finished est encore en file dans Qt.
                watcher->future().waitForFinished();
                QApplication::sendPostedEvents(watcher);
                return readCount >= minimumReads;
            }
            QThread::msleep(1);
        }
        return false;
    }

    bool refresh(const QString& path, int minimumReads = 1) { setPath(path); return settle(minimumReads); }

    bool waitForViewport(int expectedReads) {
        QElapsedTimer timeout;
        timeout.start();
        while (timeout.elapsed() < 5000) {
            paint();
            QApplication::processEvents(QEventLoop::AllEvents, 10);
            if (viewportReadCount >= expectedReads && !viewportWatcher->isRunning() && !watcher->isRunning())
                return true;
            QThread::msleep(1);
        }
        return false;
    }

    ArtworkCanvas canvas;
    QFutureWatcher<QImage>* watcher = nullptr;
    int readCount = 0;
    QImage decoded;
    QImage frame;
    QFutureWatcher<FrontendUtils::PyramidalViewport>* viewportWatcher = nullptr;
    int viewportReadCount = 0;
    QImage viewportImage;
};

TEST(ThumbnailCacheTest, RepeatedGridRefreshesReuseGrayAndColorThumbnails) {
    const QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    for (const int channels : {1, 3}) {
        const QString path = directory.filePath(QStringLiteral("image_%1_pyramid.tif").arg(channels));
        cv::Mat source(BENCHMARK_HEIGHT, BENCHMARK_WIDTH, CV_MAKETYPE(CV_16U, channels));
        cv::RNG random(12345);
        random.fill(source, cv::RNG::UNIFORM, 2000, 60000);
        std::string error;
        ASSERT_TRUE(IONs::createPyramidalTiledTiff(source, IONs::pathFromUtf8(path.toStdString()), error)) << error;
        // Écarte l'initialisation des polices et du pool Qt de la comparaison avant/après.
        ThumbnailProbeClass warmup;
        ASSERT_NE(warmup.watcher, nullptr);
        ASSERT_TRUE(warmup.refresh(path));
        std::vector<double> durations;
        int reads = 0;
        for (int repeat = 0; repeat < ITERATIONS; ++repeat) {
            ThumbnailProbeClass probe;
            QElapsedTimer timer;
            timer.start();
            for (int refresh = 0; refresh < 4; ++refresh)
                ASSERT_TRUE(probe.refresh(path));
            ASSERT_FALSE(probe.decoded.isNull());
            durations.push_back(static_cast<double>(timer.nsecsElapsed()) / 1000000.0);
            reads += probe.readCount;
        }
        std::sort(durations.begin(), durations.end());
        std::cout << "THUMBNAIL_BENCH channels=" << channels << " refreshes=4 repeats=" << ITERATIONS
                  << " reads=" << reads << " median_ms=" << durations.at(durations.size() / 2) << '\n';
        EXPECT_EQ(reads, ITERATIONS);
    }
}

bool writeThumbnail(const QString& path, const cv::Scalar& color)
{
    std::string error;
    return IONs::createPyramidalTiledTiff(cv::Mat(600, 800, CV_16UC3, color),
                                        IONs::pathFromUtf8(path.toStdString()), error);
}

bool containsColor(const QImage& image, const QColor& color)
{
    for (int row = 0; row < image.height(); ++row)
        for (int column = 0; column < image.width(); ++column)
            if (image.pixelColor(column, row) == color) return true;
    return false;
}

TEST(ThumbnailCacheTest, SourceModificationAndDeletionNeverShowAnOldThumbnail) {
    const QTemporaryDir directory;
    const QString path = directory.filePath(QStringLiteral("œuvre_作品_pyramid.tif"));
    const fs::path file = IONs::pathFromUtf8(path.toStdString());
    ASSERT_TRUE(writeThumbnail(path, cv::Scalar(4096, 8192, 12288)));
    ThumbnailProbeClass probe;
    ASSERT_TRUE(probe.refresh(path));
    const auto modified = fs::last_write_time(file);
    const auto size = fs::file_size(file);
    fs::last_write_time(file, modified + std::chrono::seconds(1));
    ASSERT_TRUE(probe.refresh(path, 2));
    EXPECT_EQ(fs::file_size(file), size);
    EXPECT_EQ(probe.readCount, 2);   // même taille : la date suffit à périmer l'ancienne lecture
    ASSERT_TRUE(writeThumbnail(path, cv::Scalar(16384, 32768, 49152)));
    fs::last_write_time(file, modified + std::chrono::seconds(2));
    ASSERT_TRUE(probe.refresh(path, 3));
    EXPECT_EQ(probe.readCount, 3);
    const QColor updated(64, 128, 192);
    EXPECT_EQ(probe.decoded.pixelColor(0, 0), updated);
    probe.paint();   // finished a inséré l'image ; ce rendu vérifie les pixels réellement affichés
    EXPECT_TRUE(containsColor(probe.frame, updated));
    ASSERT_TRUE(fs::remove(file));
    ASSERT_TRUE(probe.refresh(path, 4));
    EXPECT_TRUE(probe.decoded.isNull());
    EXPECT_FALSE(containsColor(probe.frame, updated));
    ASSERT_TRUE(writeThumbnail(path, cv::Scalar(16384, 32768, 49152)));
    fs::last_write_time(file, modified + std::chrono::seconds(3));
    ASSERT_TRUE(probe.refresh(path, 5));
    EXPECT_EQ(probe.readCount, 5);
    EXPECT_EQ(probe.decoded.pixelColor(0, 0), updated);
}

TEST(ThumbnailCacheTest, LateResultDoesNotOverwriteTheNewSourceVersion) {
    const QTemporaryDir directory;
    const QString path = directory.filePath(QStringLiteral("late_pyramid.tif"));
    ASSERT_TRUE(writeThumbnail(path, cv::Scalar(4096, 8192, 12288)));
    ThumbnailProbeClass probe;
    probe.setPath(path);
    probe.paint();
    probe.watcher->future().waitForFinished();   // finished attend encore dans la file de l'interface
    EXPECT_EQ(probe.readCount, 0);
    const auto modified = fs::last_write_time(IONs::pathFromUtf8(path.toStdString()));
    ASSERT_TRUE(writeThumbnail(path, cv::Scalar(16384, 32768, 49152)));
    fs::last_write_time(IONs::pathFromUtf8(path.toStdString()), modified + std::chrono::seconds(1));
    probe.setPath(path);
    probe.paint();   // ne remplace pas la future dont le finished attend encore
    QApplication::processEvents(QEventLoop::AllEvents, 10);
    EXPECT_EQ(probe.readCount, 1);
    ASSERT_TRUE(probe.refresh(path, 2));
    EXPECT_EQ(probe.readCount, 2);
    EXPECT_EQ(probe.decoded.pixelColor(0, 0), QColor(64, 128, 192));
}

TEST(ThumbnailCacheTest, CacheNotificationRetriesAnEarlierFailureOnlyOnce) {
    const QTemporaryDir directory;
    const QString path = directory.filePath(QStringLiteral("invalid_pyramid.tif"));
    std::ofstream(IONs::pathFromUtf8(path.toStdString())) << "invalid TIFF";
    ThumbnailProbeClass probe;
    probe.setPath(path);
    probe.paint();
    probe.watcher->future().waitForFinished();
    EXPECT_EQ(probe.readCount, 0);
    probe.canvas.refreshPyramidCache();
    QApplication::processEvents(QEventLoop::AllEvents, 10);
    ASSERT_TRUE(probe.settle(2));
    EXPECT_EQ(probe.readCount, 2);
    EXPECT_TRUE(probe.decoded.isNull());
    ASSERT_TRUE(probe.settle());
    EXPECT_EQ(probe.readCount, 2);

    // La grille et l'indicateur de chargement ne modifient pas le cache disque.
    probe.canvas.setImagePaths({path});
    probe.canvas.setPyramidLoading(true);
    probe.canvas.setPyramidLoading(false);
    ASSERT_TRUE(probe.settle());
    EXPECT_EQ(probe.readCount, 2);
}

// Les clés en échec sont retenues dans un ensemble : avec une seule clé, la seconde image illisible chassait la
// première, qui repartait en lecture à chaque dessin.
TEST(ThumbnailCacheTest, TwoUnreadableSourcesAreBothRemembered) {
    const QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    QVector<GridTile> tiles;
    QStringList paths;
    for (int index = 0; index < 2; ++index) {
        const QString path = directory.filePath(QStringLiteral("invalid_%1.tif").arg(index));
        std::ofstream(IONs::pathFromUtf8(path.toStdString())) << "invalid TIFF";
        paths.append(path);
        tiles.append(GridTile{path, false});
    }
    ThumbnailProbeClass probe;
    ASSERT_NE(probe.watcher, nullptr);
    probe.canvas.setImagePaths(paths);
    probe.canvas.setGridState(1, 2, tiles, 0);

    // Le canevas ne lit qu'un aperçu à la fois : il faut redessiner pour que la seconde case soit demandée.
    QElapsedTimer timeout;
    timeout.start();
    while (probe.readCount < 2 && timeout.elapsed() < 5000) {
        probe.paint();
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
    ASSERT_EQ(probe.readCount, 2);   // une lecture par case, toutes deux en échec

    for (int repeat = 0; repeat < 5; ++repeat) {
        probe.paint();
        QApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    EXPECT_EQ(probe.readCount, 2);
}

TEST(ThumbnailCacheTest, PublishedPyramidKeepsTheSuccessfulThumbnail) {
    const QTemporaryDir directory;
    const QString path = directory.filePath(QStringLiteral("source.tif"));
    const auto previousCache = FrontendUtils::projectCacheDirectory();
    FrontendUtils::setProjectCacheDirectory(IONs::pathFromUtf8(directory.path().toStdString()) / "cache");
    EXPECT_TRUE(IONs::writeImage(IONs::pathFromUtf8(path.toStdString()), cv::Mat(600, 800, CV_16UC3, cv::Scalar(0, 0, 49152))));
    ThumbnailProbeClass probe;
    EXPECT_TRUE(probe.refresh(path));
    const QImage original = probe.decoded;
    IONs::PyramidCacheEntry entry;
    std::string error;
    EXPECT_TRUE(IONs::preparePyramidCache(IONs::pathFromUtf8(path.toStdString()),
        IONs::pyramidCacheDirectory(FrontendUtils::projectCacheDirectory()), entry, error)) << error;
    probe.canvas.refreshPyramidCache();
    EXPECT_TRUE(probe.refresh(path));
    EXPECT_EQ(probe.readCount, 1);
    EXPECT_EQ(probe.decoded, original);
    FrontendUtils::setProjectCacheDirectory(IONs::pathFromUtf8(directory.path().toStdString()) / "other_cache");
    EXPECT_TRUE(probe.refresh(path, 2));
    EXPECT_EQ(probe.readCount, 2);   // mêmes chemins, autre projet : ses métadonnées restent indépendantes
    FrontendUtils::setProjectCacheDirectory(previousCache);
}

TEST(ThumbnailCacheTest, ChangedPyramidalFileReloadsTheZoomedRegion) {
    const QTemporaryDir directory;
    const QString path = directory.filePath(QStringLiteral("mosaic_pyramid.tif"));
    const fs::path file = IONs::pathFromUtf8(path.toStdString());
    std::string error;
    const auto write = [&](const cv::Scalar& color) {
        return IONs::createPyramidalTiledTiff(cv::Mat(BENCHMARK_HEIGHT, BENCHMARK_WIDTH, CV_16UC3, color), file, error);
    };
    ASSERT_TRUE(write(cv::Scalar(4096, 8192, 12288))) << error;
    ThumbnailProbeClass probe;
    ASSERT_NE(probe.viewportWatcher, nullptr);
    probe.canvas.setMode(FrontendUtils::kModeExport);
    probe.canvas.setMosaicFilePath(path);
    probe.canvas.setZoom(100);
    ASSERT_TRUE(probe.waitForViewport(1));
    EXPECT_EQ(probe.viewportImage.pixelColor(0, 0), QColor(16, 32, 48));
    const auto modified = fs::last_write_time(file);
    ASSERT_TRUE(write(cv::Scalar(16384, 32768, 49152))) << error;
    fs::last_write_time(file, modified + std::chrono::seconds(1));
    ASSERT_TRUE(probe.waitForViewport(2));
    EXPECT_EQ(probe.viewportImage.pixelColor(0, 0), QColor(64, 128, 192));
}

void sendMouseEvent(QWidget &widget, QEvent::Type type, const QPointF &position,
                    Qt::MouseButton button, Qt::MouseButtons buttons)
{
    QMouseEvent event(type, position, position, widget.mapToGlobal(position.toPoint()),
                      button, buttons, Qt::NoModifier, QPointingDevice::primaryPointingDevice());
    QApplication::sendEvent(&widget, &event);
}

TEST(ArtworkCanvasZoomTest, ZoomInGridAndOneToOnePixel) {
    ArtworkCanvas canvas;
    canvas.resize(800, 600);

    // Le zoom manuel de la grille est limité à 70–200 %.
    canvas.setMode(FrontendUtils::kModeGrid);
    EXPECT_EQ(canvas.zoom(), 100);
    canvas.setZoom(150);
    EXPECT_EQ(canvas.zoom(), 150);
    canvas.setZoom(250);
    EXPECT_EQ(canvas.zoom(), 200);
    canvas.setZoom(33.25);
    EXPECT_EQ(canvas.zoom(), 70);
    canvas.setZoom(0);
    EXPECT_EQ(canvas.zoom(), 70);

    // 2. Mode Image finale : vérification du zoom 100% = 1 pixel image pour 1 pixel écran
    const QImage testMosaic(2000, 1000, QImage::Format_RGB888);
    canvas.setMosaicPreview(testMosaic);
    canvas.setMode(FrontendUtils::kModeExport);

    // Après fitToWindow(), le zoom s'adapte pour tenir dans la fenêtre de 800x600
    EXPECT_NEAR(canvas.zoom(), 37.6, 1e-10);
    EXPECT_LT(canvas.zoom(), 100);

    // Au zoom 100%, la taille de l'image correspond exactement à la taille réelle de l'image (1:1)
    canvas.setZoom(100);
    EXPECT_EQ(canvas.zoom(), 100);
    const QRect displayedRect = canvas.mosaicDisplayedRect();
    EXPECT_EQ(displayedRect.width(), testMosaic.width());
    EXPECT_EQ(displayedRect.height(), testMosaic.height());
}

TEST(ArtworkCanvasZoomTest, ZoomPercentageIsNotDrawnOverTheCanvasImage) {
    ArtworkCanvas canvas;
    canvas.resize(800, 600);
    canvas.setMode(FrontendUtils::kModeExport);

    QImage mosaic(2000, 1500, QImage::Format_RGB32);
    mosaic.fill(QColor(24, 28, 32));
    canvas.setMosaicPreview(mosaic);
    canvas.setZoom(200);
    canvas.show();
    QApplication::processEvents();

    const QImage rendered = canvas.grab().toImage();
    int brightPixels = 0;
    for (int y = 570; y < 590; ++y) {
        for (int x = 14; x < 174; ++x) {
            const QColor pixel = rendered.pixelColor(x, y);
            if (pixel.red() > 150 && pixel.green() > 150 && pixel.blue() > 150)
                ++brightPixels;
        }
    }
    EXPECT_EQ(brightPixels, 0);
}

TEST(ArtworkCanvasZoomTest, GridDragSwapsTilesAndBackgroundDragPans) {
    ArtworkCanvas canvas;
    canvas.resize(800, 600);
    canvas.setMode(FrontendUtils::kModeGrid);

    QVector<GridTile> tiles(12);
    tiles[0].path = QStringLiteral("dummy1.tif");
    tiles[1].path = QStringLiteral("dummy2.tif");
    canvas.setGridState(2, 6, tiles, 0);
    QScrollBar *horizontalScroll = nullptr;
    for (QScrollBar *bar : canvas.findChildren<QScrollBar *>()) {
        if (bar->orientation() == Qt::Horizontal)
            horizontalScroll = bar;
    }
    ASSERT_NE(horizontalScroll, nullptr);
    ASSERT_GE(horizontalScroll->maximum(), 100);
    ASSERT_EQ(horizontalScroll->value(), 0);
    int swappedFrom = -1;
    int swappedTo = -1;
    canvas.setGridCallbacks([](int) {}, [&](int a, int b) {
        swappedFrom = a;
        swappedTo = b;
        // Comme ProjectGrid, la permutation sélectionne la case d'arrivée avant d'invalider la mosaïque.
        qSwap(tiles[a], tiles[b]);
        canvas.setGridState(2, 6, tiles, b);
        canvas.setMosaicPreview(QImage());
        canvas.setMosaicFilePath(QString());
    });

    // À 100 %, les cadres font 240 px de large, avec une marge de 24 px et un espace de 18 px.
    const auto drag = [&](const QPointF &from, const QPointF &to, Qt::MouseButton button = Qt::LeftButton) {
        sendMouseEvent(canvas, QEvent::MouseButtonPress, from, button, button);
        sendMouseEvent(canvas, QEvent::MouseMove, to, Qt::NoButton, button);
        sendMouseEvent(canvas, QEvent::MouseButtonRelease, to, button, Qt::NoButton);
    };

    const QPointF firstCell(144, 175);
    const QPointF secondCell(402, 175);
    drag(firstCell, secondCell);
    EXPECT_EQ(swappedFrom, 0);
    EXPECT_EQ(swappedTo, 1);

    // Glisser dans la marge supérieure fait défiler la grille sans permuter de tuiles.
    swappedFrom = swappedTo = -1;
    drag(QPointF(300, 40), QPointF(200, 40));
    ASSERT_EQ(horizontalScroll->value(), 100);
    sendMouseEvent(canvas, QEvent::MouseMove, QPointF(80, 80), Qt::NoButton, Qt::NoButton);
    EXPECT_EQ(horizontalScroll->value(), 100);
    EXPECT_EQ(swappedFrom, -1);
    EXPECT_EQ(swappedTo, -1);

    // La molette enfoncée peut faire défiler la grille en partant d'une tuile.
    drag(QPointF(302, 175), QPointF(262, 175), Qt::MiddleButton);
    EXPECT_EQ(horizontalScroll->value(), 140);
    EXPECT_EQ(swappedFrom, -1);
    EXPECT_EQ(swappedTo, -1);

    // Le défilement décale les coordonnées à l'écran. Les mêmes cases doivent être échangées.
    const QPointF offset(horizontalScroll->value(), 0);
    drag(firstCell - offset, secondCell - offset);
    EXPECT_EQ(swappedFrom, 0);
    EXPECT_EQ(swappedTo, 1);
    EXPECT_EQ(canvas.zoom(), 100);
    EXPECT_EQ(horizontalScroll->value(), 140);

    // La quatrième case dépasse du bord droit. La sélection la ramène à l'écran sans dézoomer.
    swappedFrom = swappedTo = -1;
    drag(secondCell - offset, QPointF(700, 175));
    EXPECT_EQ(swappedFrom, 1);
    EXPECT_EQ(swappedTo, 3);
    EXPECT_EQ(canvas.zoom(), 100);
    EXPECT_GT(horizontalScroll->value(), 140);
}

TEST(PyramidalPreviewQuality, ZoomLevelSelectionScalesQuality) {
    const fs::path tempDir = fs::temp_directory_path() / "kikirpa_pyramid_quality_test";
    std::error_code ec;
    fs::remove_all(tempDir, ec);
    fs::create_directories(tempDir);
    const fs::path pyramidPath = tempDir / "test_pyramid.tif";

    // Crée une image source de 2000x1500
    cv::Mat testImage(1500, 2000, CV_8UC3, cv::Scalar(100, 150, 200));
    std::string err;
    ASSERT_TRUE(IONs::createPyramidalTiledTiff(testImage, pyramidPath, err)) << err;

    const QString pyramidPathQt = QString::fromStdString(IONs::pathToUtf8(pyramidPath));

    // Dézoom : vignette petite (128x96)
    const QImage lowRes = FrontendUtils::readPyramidalPreview(QString(), pyramidPathQt, QSize(128, 128));
    EXPECT_FALSE(lowRes.isNull());
    EXPECT_LE(lowRes.width(), 128);

    // Zoom avant : grande vignette (2000x1500)
    const QImage highRes = FrontendUtils::readPyramidalPreview(QString(), pyramidPathQt, QSize(2000, 2000));
    EXPECT_FALSE(highRes.isNull());
    EXPECT_EQ(highRes.width(), 2000);
    EXPECT_EQ(highRes.height(), 1500);

    // Lecture par viewport : à 100% de zoom, lit au niveau 0 pleine résolution
    const auto vp100 = FrontendUtils::readPyramidalViewport(pyramidPathQt, QPointF(100, 100), QSize(300, 200), 100.0);
    EXPECT_EQ(vp100.level, 0);
    EXPECT_FALSE(vp100.image.isNull());
    EXPECT_EQ(vp100.image.width(), 300);
    EXPECT_EQ(vp100.image.height(), 200);

    // Lecture par viewport : à 25% de zoom, choisit un niveau réduit
    const auto vp25 = FrontendUtils::readPyramidalViewport(pyramidPathQt, QPointF(0, 0), QSize(100, 75), 25.0);
    EXPECT_EQ(vp25.level, 2);
    EXPECT_FALSE(vp25.image.isNull());

    fs::remove_all(tempDir, ec);
}

}

// Hors de l'espace anonyme : ArtworkCanvas déclare cette classe amie pour lire son cache d'aperçus.
class ArtworkCanvasCacheTest : public ::testing::Test {
protected:
    static int cachedImageCount(const ArtworkCanvas &canvas) { return canvas.m_imageCache.size(); }

    // Dessine la grille jusqu'à ce que `expected` aperçus soient en cache : le canvas n'en lit qu'un à la fois.
    static bool paintUntilCached(ArtworkCanvas &canvas, int expected)
    {
        QElapsedTimer timer;
        timer.start();
        while (cachedImageCount(canvas) < expected && timer.elapsed() < 10000) {
            canvas.grab();
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QThread::msleep(1);
        }
        return cachedImageCount(canvas) >= expected;
    }
};

// Une mise à jour de la grille (sélection, permutation, annulation) repasse la même liste de tuiles : les aperçus
// déjà lus doivent rester en cache. Avec 9 × 9 tuiles, chaque déplacement relisait les 81 aperçus un par un.
TEST_F(ArtworkCanvasCacheTest, GridUpdateWithSamePathsKeepsPreviews) {
    const fs::path tempDir = fs::temp_directory_path() / "kikirpa_canvas_cache_test";
    std::error_code ec;
    fs::remove_all(tempDir, ec);
    fs::create_directories(tempDir);
    QStringList paths;
    for (int index = 0; index < 2; ++index) {
        const fs::path path = tempDir / ("tile_" + std::to_string(index) + ".tif");
        ASSERT_TRUE(IONs::writeImage(path, cv::Mat(48, 64, CV_8UC3, cv::Scalar(40 * index, 80, 120))));
        paths.append(QString::fromStdString(IONs::pathToUtf8(path)));
    }

    ArtworkCanvas canvas;
    canvas.resize(800, 600);
    canvas.setMode(FrontendUtils::kModeGrid);
    QVector<GridTile> tiles(2);
    tiles[0].path = paths.at(0);
    tiles[1].path = paths.at(1);
    canvas.setImagePaths(paths);
    canvas.setGridState(1, 2, tiles, 0);
    ASSERT_TRUE(paintUntilCached(canvas, 2));

    // Permutation : même liste de chemins, cases échangées. Le cache, indexé par chemin, reste valable.
    qSwap(tiles[0], tiles[1]);
    canvas.setImagePaths(paths);
    canvas.setGridState(1, 2, tiles, 1);
    EXPECT_EQ(cachedImageCount(canvas), 2);

    // Une autre liste de tuiles (nouveau projet, import) repart d'un cache vide.
    canvas.setImagePaths({paths.at(0)});
    EXPECT_EQ(cachedImageCount(canvas), 0);

    fs::remove_all(tempDir, ec);
}

int main(int argc, char **argv) {
    // Détruire Qt avant les objets statiques de la plateforme, notamment après les événements souris.
    const auto application = ensureQApplication(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
