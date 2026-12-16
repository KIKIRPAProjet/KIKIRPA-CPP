// tests/frontend/test_undo_redo.cpp
// Tests d'intégration de l'annulation et du rétablissement (Ctrl+Z / Ctrl+Y) sur l'ensemble des boutons,
// contrôles de grille, choix de chaîne, calques, renommage, recadrage d'image et placement manuel de points.
#include "alignment_tab.h"
#include "artworkcanvas.h"
#include "assembly_tab.h"
#include "grid_tab.h"
#include "mainwindow.h"
#include "pipeline_runner.h"
#include "masks_tab.h"
#include "pipeline_results.h"
#include "projectgrid.h"
#include "right_panel.h"
#include "top_toolbars.h"
#include "workspace_center.h"
#include "workspace_ui.h"

#include "core/io/unicode_path.h"

#include <gtest/gtest.h>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <nlohmann/json.hpp>

#include <QAbstractSpinBox>
#include <QAction>
#include <QApplication>
#include <QByteArray>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QEventLoop>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPointF>
#include <QPolygonF>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QStyle>
#include <QStyleOptionSpinBox>
#include <QThreadPool>
#include <QTimer>
#include <QUndoGroup>
#include <QUndoStack>
#include <QtGlobal>

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

constexpr int TILE_SIDE = 32;
constexpr int PAIR_WIDTH = 100;
constexpr int PAIR_HEIGHT = 80;

QString toQString(const fs::path &path)
{
    return QString::fromStdString(IONs::pathToUtf8(path));
}

} // namespace

class UndoRedoTestFixture : public ::testing::Test
{
protected:
    void SetUp() override
    {
        const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
        m_tempDir = fs::temp_directory_path() / ("kikirpa-undo-test-" + std::to_string(stamp));
        fs::create_directories(m_tempDir);
        qputenv("KIKIRPA_WORK_DIRECTORY", QByteArray::fromStdString(IONs::pathToUtf8(m_tempDir / "work")));

        QStringList tilePaths;
        for (int i = 0; i < 4; ++i) {
            const fs::path tilePath = m_tempDir / ("tile_" + std::to_string(i) + ".tif");
            const cv::Mat img(TILE_SIDE, TILE_SIDE, CV_8UC3, cv::Scalar(40 + i * 30, 80, 120));
            ASSERT_TRUE(IONs::writeImage(tilePath, img));
            tilePaths.append(toQString(tilePath));
        }
        m_tilePaths = tilePaths;

        m_window = std::make_unique<MainWindow>();
        m_window->m_invalidationConfirmer = [](const QString &) {
            return true;
        };
        m_window->resize(1000, 700);
        m_window->initializeNewProject(QStringLiteral("TestUndo"), toQString(m_tempDir), m_tilePaths);
        m_window->show();
        QThreadPool::globalInstance()->waitForDone();
        QApplication::processEvents();
    }

    void TearDown() override
    {
        m_window.reset();
        QThreadPool::globalInstance()->waitForDone();
        std::error_code err;
        fs::remove_all(m_tempDir, err);
    }

    ProjectGrid *grid() const { return m_window->projectGrid; }
    WorkspaceUI *ui() const { return m_window->workspaceUI; }
    ArtworkCanvas *canvas() const { return qobject_cast<ArtworkCanvas *>(ui()->canvas()); }
    GridTab *gridTab() const { return ui()->rightPanel()->gridTab(); }
    AlignmentTab *alignmentTab() const { return ui()->rightPanel()->alignmentTab(); }
    MasksTab *masksTab() const { return ui()->rightPanel()->masksTab(); }
    const QVector<FrontendUtils::PairAlignmentInfo> &pairs() const { return m_window->m_pairs; }
    QVector<FrontendUtils::PairAlignmentInfo> &mutablePairs() { return m_window->m_pairs; }
    const QString &projectName() const { return m_window->projectName; }
    QUndoStack *activeUndoStack() const { return m_window->m_undoGroup->activeStack(); }
    QUndoStack *projectUndoStack() const { return m_window->m_projectUndoStack; }
    QUndoStack *pickingUndoStack() const { return m_window->m_pickingUndoStack; }
    void setMode(int mode) { m_window->setMode(mode); }
    void validateFirstPair() { m_window->validatePair(0); }
    void suppressPipelineFailureDialog(PipelineRunnerClass *runner)
    {
        QObject::disconnect(runner, &PipelineRunnerClass::runFailed, m_window.get(), &MainWindow::showPipelineError);
    }
    void setInvalidationConfirmer(std::function<bool(const QString &)> confirmer)
    {
        m_window->m_invalidationConfirmer = std::move(confirmer);
    }
    bool hasResultTiles() const { return m_window->hasResultTiles; }
    QString assemblyReport() const { return m_window->m_assemblyReportJson; }
    void setAssemblyReport(const QString &report) { m_window->m_assemblyReportJson = report; }
    bool hasFinalMosaic() const { return m_window->hasFinalMosaic; }
    int validResultStepCount() const { return m_window->validResultStepCount; }
    void setValidResultStepCount(int count) { m_window->validResultStepCount = count; }
    void renameProject(const QString &name) { m_window->renameProject(name); }
    bool resultsNeedRecalculation() const { return m_window->resultsNeedRecalculation; }
    int currentMode() const { return m_window->currentMode; }
    const QString &mosaicFilePath() const { return m_window->mosaicFilePath; }
    const QString &exportedMosaicFilePath() const { return m_window->exportedMosaicFilePath; }
    const QString &exportedMosaicAssemblyId() const { return m_window->m_exportedMosaicAssemblyId; }
    void setCachedMosaicState(const QString &mosaicPath, const QString &exportedPath, const QString &assemblyId)
    {
        m_window->mosaicFilePath = mosaicPath;
        m_window->exportedMosaicFilePath = exportedPath;
        m_window->m_exportedMosaicAssemblyId = assemblyId;
    }
    void triggerProjectCacheCleared() { m_window->handleProjectCacheCleared(); }
    // Comme après un calcul réussi : les résultats affichés viennent des choix actuels.
    void recordResultsConfiguration()
    {
        m_window->resultsConfiguration = {nlohmann::json::object(), grid()->state().pipelineChoices};
        m_window->resultsNeedRecalculation = false;
    }
    void applyGridChange(const QString &label, const std::function<void()> &op)
    {
        m_window->applyGridChange(label, op);
    }
    void initializeNewProject(const QString &name)
    {
        m_window->projectModified = false;
        m_window->initializeNewProject(name, toQString(m_tempDir), m_tilePaths);
    }
    QRect mosaicDisplayedRect() const { return canvas()->mosaicDisplayedRect(); }
    QRect cropSelectionRect() const { return canvas()->m_cropSelectionRect; }
    void setCropSelectionRect(const QRect &rect) { canvas()->m_cropSelectionRect = rect; }

    void triggerUndo()
    {
        ASSERT_TRUE(m_window->undoAction()->isEnabled());
        m_window->undoAction()->trigger();
        QApplication::processEvents();
    }

    void triggerRedo()
    {
        ASSERT_TRUE(m_window->redoAction()->isEnabled());
        m_window->redoAction()->trigger();
        QApplication::processEvents();
    }

    void sendCtrlZShortcutOverrideTo(QWidget *widget)
    {
        widget->setFocus();
        QApplication::processEvents();
        QWidget *focus = QApplication::focusWidget();
        ASSERT_NE(focus, nullptr);

        QKeyEvent overrideEvent(QEvent::ShortcutOverride, Qt::Key_Z, Qt::ControlModifier);
        QApplication::sendEvent(focus, &overrideEvent);
        // Notre filtre sur les spinboxes ignore ShortcutOverride pour que QAction Ctrl+Z se déclenche.
        EXPECT_FALSE(overrideEvent.isAccepted());
        if (!overrideEvent.isAccepted() && m_window->undoAction()->isEnabled()) {
            m_window->undoAction()->trigger();
            QApplication::processEvents();
        }
    }

    PipelineResults makeSampleResults() const
    {
        PipelineResults results;
        FrontendUtils::PairAlignmentInfo pair;
        pair.pairIndex = 0;
        pair.tileIndexA = 0;
        pair.tileIndexB = 1;
        pair.tileA = QStringLiteral("tile_0");
        pair.tileB = QStringLiteral("tile_1");
        pair.direction = QStringLiteral("horizontal");
        pair.status = FrontendUtils::PairStatus::Dubious;
        pair.statusReason = QStringLiteral("peu de points");
        pair.dx = 80.0;
        pair.dy = 2.0;
        pair.totalMatches = 2;
        pair.inlierCount = 2;
        pair.shownInliers = 2;
        pair.imagePathA = m_tilePaths.at(0);
        pair.imagePathB = m_tilePaths.at(1);
        pair.tileSizeA = QSize(PAIR_WIDTH, PAIR_HEIGHT);
        pair.tileSizeB = QSize(PAIR_WIDTH, PAIR_HEIGHT);
        results.pairs.append(pair);
        results.tiles = {
            {0, QStringLiteral("tile_0"), m_tilePaths.at(0), QSize(PAIR_WIDTH, PAIR_HEIGHT), 0, 0},
            {1, QStringLiteral("tile_1"), m_tilePaths.at(1), QSize(PAIR_WIDTH, PAIR_HEIGHT), 0, 1}
        };
        return results;
    }

    void setupSampleResults()
    {
        m_window->pipelineResultsStale = false;
        m_window->applyPipelineResults(makeSampleResults());
        ASSERT_EQ(pairs().size(), 1);
        QImage preview(200, 160, QImage::Format_RGB888);
        preview.fill(Qt::darkGray);
        canvas()->setMosaicPreview(preview);
        m_window->hasFinalMosaic = true;
        m_window->refreshResultNavigation();
        ui()->topToolbars()->setExportVisible(true);
        QApplication::processEvents();
    }

    static QSpinBox *findSpinByRange(QWidget *root, int maxVal)
    {
        for (QSpinBox *spin : root->findChildren<QSpinBox *>()) {
            if (spin->maximum() == maxVal)
                return spin;
        }
        return nullptr;
    }

    fs::path m_tempDir;
    QStringList m_tilePaths;
    std::unique_ptr<MainWindow> m_window;
};

TEST_F(UndoRedoTestFixture, GridRowsAndColumnsUndoRedoEvenWithSpinBoxFocus)
{
    setMode(1);
    setupSampleResults();
    ASSERT_EQ(pairs().size(), 1);
    ASSERT_FALSE(canvas()->mosaicPreview().isNull());

    const auto spins = gridTab()->findChildren<QSpinBox *>();
    // Ordre dans GridTab : Lignes (range 1..20), Colonnes (range 1..20), Recouvrement H, Recouvrement V.
    ASSERT_GE(spins.size(), 4);
    QSpinBox *rowsSpin = spins.at(0);
    QSpinBox *colsSpin = spins.at(1);

    const int initialRows = grid()->state().gridRows;
    const int initialCols = grid()->state().gridColumns;

    rowsSpin->setValue(initialRows + 1);
    QApplication::processEvents();
    EXPECT_EQ(grid()->state().gridRows, initialRows + 1);
    // La modification de grille invalide les résultats précédents.
    EXPECT_TRUE(pairs().isEmpty());
    EXPECT_TRUE(canvas()->mosaicPreview().isNull());

    colsSpin->setValue(initialCols + 1);
    QApplication::processEvents();
    EXPECT_EQ(grid()->state().gridColumns, initialCols + 1);

    // Ctrl+Z alors que la spinbox a le focus ne doit pas être avalé par son QLineEdit interne.
    sendCtrlZShortcutOverrideTo(colsSpin);
    EXPECT_EQ(grid()->state().gridColumns, initialCols);
    EXPECT_EQ(colsSpin->value(), initialCols);

    sendCtrlZShortcutOverrideTo(rowsSpin);
    EXPECT_EQ(grid()->state().gridRows, initialRows);
    EXPECT_EQ(rowsSpin->value(), initialRows);
    // L'annulation de la modification accidentelle restaure aussi les résultats de calcul précédents.
    EXPECT_EQ(pairs().size(), 1);
    EXPECT_FALSE(canvas()->mosaicPreview().isNull());

    triggerRedo();
    EXPECT_EQ(grid()->state().gridRows, initialRows + 1);
    triggerRedo();
    EXPECT_EQ(grid()->state().gridColumns, initialCols + 1);
}

TEST_F(UndoRedoTestFixture, TileRemovalAndSwapUndoRedo)
{
    setMode(FrontendUtils::kModeGrid);
    grid()->setSelectedGridCell(0);
    const QString removedPath = grid()->state().gridTiles.at(0).path;
    applyGridChange(QStringLiteral("Retirer la tuile"), [this]() { grid()->removeSelectedTile(); });
    EXPECT_TRUE(grid()->state().gridTiles.at(0).path.isEmpty());
    grid()->setSelectedGridCell(2);
    triggerUndo();
    EXPECT_EQ(grid()->state().gridTiles.at(0).path, removedPath);
    EXPECT_EQ(grid()->state().selectedGridCell, 0);

    // Permutation de deux tuiles
    const QString path0 = grid()->state().gridTiles.at(0).path;
    const QString path1 = grid()->state().gridTiles.at(1).path;
    applyGridChange(QStringLiteral("Permuter"), [this]() { grid()->swapGridTiles(0, 1); });
    EXPECT_EQ(grid()->state().gridTiles.at(0).path, path1);
    EXPECT_EQ(grid()->state().gridTiles.at(1).path, path0);

    triggerUndo();
    EXPECT_EQ(grid()->state().gridTiles.at(0).path, path0);
    EXPECT_EQ(grid()->state().gridTiles.at(1).path, path1);

    triggerRedo();
    EXPECT_EQ(grid()->state().gridTiles.at(0).path, path1);
    EXPECT_EQ(grid()->state().gridTiles.at(1).path, path0);
}

TEST_F(UndoRedoTestFixture, CompactTileRemovalRestoresDimensionsAndPositionsOnUndoRedo)
{
    setMode(FrontendUtils::kModeGrid);
    const ProjectGrid::State initial = grid()->state();
    ASSERT_GE(initial.gridTiles.size(), 2);

    grid()->setSelectedGridCell(0);
    applyGridChange(QStringLiteral("Retirer et décaler"), [this]() { grid()->removeSelectedTile(true); });
    EXPECT_EQ(grid()->state().gridTiles.at(0).path, initial.gridTiles.at(1).path);

    triggerUndo();
    EXPECT_EQ(grid()->state().gridRows, initial.gridRows);
    EXPECT_EQ(grid()->state().gridColumns, initial.gridColumns);
    EXPECT_EQ(grid()->state().gridTiles, initial.gridTiles);

    triggerRedo();
    EXPECT_EQ(grid()->state().gridTiles.at(0).path, initial.gridTiles.at(1).path);
}

TEST_F(UndoRedoTestFixture, RestoresExcludedMaskWhenUndoingTileSwap)
{
    setMode(FrontendUtils::kModeGrid);
    auto *maskCheck = masksTab()->findChild<QCheckBox *>(QStringLiteral("excludedMaskCheck"));
    ASSERT_NE(maskCheck, nullptr);

    QImage mask(TILE_SIDE, TILE_SIDE, QImage::Format_ARGB32);
    mask.fill(Qt::red);
    masksTab()->setExcludedMaskOverlay(mask);
    ASSERT_TRUE(maskCheck->isEnabledTo(masksTab()));
    maskCheck->setChecked(true);

    applyGridChange(QStringLiteral("Permuter"), [this]() { grid()->swapGridTiles(0, 1); });
    EXPECT_FALSE(maskCheck->isEnabledTo(masksTab()));

    triggerUndo();
    EXPECT_EQ(canvas()->excludedMaskOverlay(), mask);
    EXPECT_TRUE(maskCheck->isEnabledTo(masksTab()));
    EXPECT_TRUE(maskCheck->isChecked());

    triggerRedo();
    EXPECT_FALSE(canvas()->hasExcludedMaskOverlay());
    EXPECT_FALSE(maskCheck->isEnabledTo(masksTab()));
}

TEST_F(UndoRedoTestFixture, RestoresAssemblyReportWhenUndoingTileSwap)
{
    setMode(FrontendUtils::kModeGrid);
    setupSampleResults();
    const QString report = QStringLiteral(R"({"schemaVersion":1})");
    setAssemblyReport(report);

    applyGridChange(QStringLiteral("Permuter"), [this]() { grid()->swapGridTiles(0, 1); });
    EXPECT_FALSE(hasFinalMosaic());
    EXPECT_TRUE(assemblyReport().isEmpty());

    triggerUndo();
    EXPECT_TRUE(hasFinalMosaic());
    EXPECT_EQ(assemblyReport(), report);

    triggerRedo();
    EXPECT_FALSE(hasFinalMosaic());
    EXPECT_TRUE(assemblyReport().isEmpty());
}

TEST_F(UndoRedoTestFixture, OverlapAndUncertaintyControlsUndoRedo)
{
    setMode(1);
    const auto spins = gridTab()->findChildren<QSpinBox *>();
    QSpinBox *horizSpin = spins.at(2);
    QSpinBox *vertSpin = spins.at(3);
    const auto checks = gridTab()->findChildren<QCheckBox *>();
    ASSERT_GE(checks.size(), 2);
    QCheckBox *linkedCheck = checks.at(0);
    QCheckBox *autoCheck = checks.at(1);
    QDoubleSpinBox *uncertaintySpin = gridTab()->findChild<QDoubleSpinBox *>();
    ASSERT_NE(uncertaintySpin, nullptr);

    horizSpin->setValue(35);
    QApplication::processEvents();
    EXPECT_EQ(grid()->state().horizontalOverlap, 35);
    EXPECT_EQ(grid()->state().verticalOverlap, 35);

    linkedCheck->setChecked(false);
    QApplication::processEvents();
    EXPECT_FALSE(grid()->state().overlapsLinked);

    vertSpin->setValue(15);
    QApplication::processEvents();
    EXPECT_EQ(grid()->state().verticalOverlap, 15);
    EXPECT_EQ(grid()->state().horizontalOverlap, 35);

    autoCheck->setChecked(false);
    QApplication::processEvents();
    uncertaintySpin->setValue(42.5);
    QApplication::processEvents();
    EXPECT_DOUBLE_EQ(grid()->state().uncertaintyMargin, 42.5);

    triggerUndo();
    EXPECT_DOUBLE_EQ(grid()->state().uncertaintyMargin, 0.0);
    triggerUndo();
    EXPECT_TRUE(grid()->state().automaticUncertainty);
    triggerUndo();
    EXPECT_EQ(grid()->state().verticalOverlap, 35);
    triggerUndo();
    EXPECT_TRUE(grid()->state().overlapsLinked);
    triggerUndo();
    EXPECT_EQ(grid()->state().horizontalOverlap, 20);
    EXPECT_EQ(grid()->state().verticalOverlap, 20);
}

TEST_F(UndoRedoTestFixture, AssemblyMethodCombosUndoRedo)
{
    auto *assemblyTab = ui()->rightPanel()->findChild<AssemblyTab *>();
    ASSERT_NE(assemblyTab, nullptr);
    const auto combos = assemblyTab->findChildren<QComboBox *>();
    ASSERT_GE(combos.size(), 4);

    QComboBox *overlapCombo = combos.at(0);
    QComboBox *matchingCombo = combos.at(1);
    QComboBox *intensityCombo = combos.at(2);
    QComboBox *seamCombo = combos.at(3);

    const int fixedOverlap = overlapCombo->findData(QStringLiteral(""));
    ASSERT_GE(fixedOverlap, 0);
    overlapCombo->setCurrentIndex(fixedOverlap);
    matchingCombo->setCurrentIndex(1); // SIFT
    intensityCombo->setCurrentIndex(1);
    seamCombo->setCurrentIndex(1);
    QApplication::processEvents();

    EXPECT_FALSE(grid()->state().pipelineChoices.estimateOverlap);
    EXPECT_EQ(grid()->state().pipelineChoices.matchingStep, "sift");
    EXPECT_EQ(grid()->state().pipelineChoices.intensityMethod, "gain");
    EXPECT_EQ(grid()->state().pipelineChoices.seamStep, "dynamic-programming-dijkstra");

    triggerUndo();
    EXPECT_EQ(grid()->state().pipelineChoices.seamStep, "graphcut");
    triggerUndo();
    EXPECT_EQ(grid()->state().pipelineChoices.intensityMethod, "gain-and-field");
    triggerUndo();
    EXPECT_EQ(grid()->state().pipelineChoices.matchingStep, "phase-correlation");
    triggerUndo();
    EXPECT_TRUE(grid()->state().pipelineChoices.estimateOverlap);

    triggerRedo();
    EXPECT_FALSE(grid()->state().pipelineChoices.estimateOverlap);
}

TEST_F(UndoRedoTestFixture, ProjectRenameUndoRedo)
{
    setMode(0);
    QLineEdit *nameEdit = ui()->centerArea()->findChild<QLineEdit *>(QStringLiteral("projectNameEdit"));
    ASSERT_NE(nameEdit, nullptr);

    QPushButton *renameBtn = nullptr;
    for (QPushButton *btn : ui()->centerArea()->findChildren<QPushButton *>()) {
        if (btn->text() == QObject::tr("Renommer")) {
            renameBtn = btn;
            break;
        }
    }
    ASSERT_NE(renameBtn, nullptr);

    nameEdit->setText(QStringLiteral("NouveauNom"));
    QApplication::processEvents();
    renameBtn->click();
    QApplication::processEvents();
    EXPECT_EQ(projectName(), QStringLiteral("NouveauNom"));

    triggerUndo();
    EXPECT_EQ(projectName(), QStringLiteral("TestUndo"));
    EXPECT_EQ(nameEdit->text(), QStringLiteral("TestUndo"));

    triggerRedo();
    EXPECT_EQ(projectName(), QStringLiteral("NouveauNom"));
    EXPECT_EQ(nameEdit->text(), QStringLiteral("NouveauNom"));
}

TEST_F(UndoRedoTestFixture, ManualPointPickingAndPairValidationUndoRedo)
{
    // D'abord une modification de grille pour vérifier l'isolation pendant la saisie de points.
    applyGridChange(QStringLiteral("Recouvrement"), [this]() { grid()->setHorizontalOverlap(25); });
    ASSERT_EQ(grid()->state().horizontalOverlap, 25);

    setupSampleResults();
    setMode(FrontendUtils::kModePair);

    auto findPairButton = [this](const QString &text) -> QPushButton * {
        for (QPushButton *btn : alignmentTab()->findChildren<QPushButton *>()) {
            if (btn->text() == text)
                return btn;
        }
        return nullptr;
    };

    QPushButton *validateBtn = findPairButton(QObject::tr("Valider"));
    QPushButton *correctBtn = findPairButton(QObject::tr("Corriger…"));
    QPushButton *undoPointBtn = findPairButton(QObject::tr("Retirer"));
    QPushButton *cancelPickingBtn = findPairButton(QObject::tr("Annuler"));
    QPushButton *applyPointsBtn = findPairButton(QObject::tr("Terminer"));
    ASSERT_NE(validateBtn, nullptr);
    ASSERT_NE(correctBtn, nullptr);
    ASSERT_NE(undoPointBtn, nullptr);
    ASSERT_NE(cancelPickingBtn, nullptr);
    ASSERT_NE(applyPointsBtn, nullptr);

    // 1. Validation de paire + Ctrl+Z / Ctrl+Y
    validateBtn->click();
    QApplication::processEvents();
    EXPECT_EQ(pairs().at(0).status, FrontendUtils::PairStatus::Validated);
    triggerUndo();
    EXPECT_EQ(pairs().at(0).status, FrontendUtils::PairStatus::Dubious);
    triggerRedo();
    EXPECT_EQ(pairs().at(0).status, FrontendUtils::PairStatus::Validated);
    triggerUndo();
    EXPECT_EQ(pairs().at(0).status, FrontendUtils::PairStatus::Dubious);

    // 2. Placement manuel de points d'intérêt
    correctBtn->click();
    QApplication::processEvents();
    ASSERT_TRUE(canvas()->isPickingPoints());
    EXPECT_EQ(activeUndoStack(), pickingUndoStack());

    // Simule l'ajout d'un point dans A puis d'un point dans B via l'édition de l'état de picking.
    const ArtworkCanvas::PointPickingState s0 = canvas()->pointPickingState();
    ArtworkCanvas::PointPickingState s1 = s0;
    s1.pendingPointInA = QPointF(10.0, 20.0);
    canvas()->setPointPickingState(s1);
    emit canvas()->pointPickingEdited(QStringLiteral("Placer un point dans A"), s0, s1);

    ArtworkCanvas::PointPickingState s2;
    s2.pointsInA = {QPointF(10.0, 20.0)};
    s2.pointsInB = {QPointF(5.0, 18.0)};
    canvas()->setPointPickingState(s2);
    emit canvas()->pointPickingEdited(QStringLiteral("Placer un point dans B"), s1, s2);
    QApplication::processEvents();

    EXPECT_EQ(canvas()->pickedPointsInA().size(), 1);
    EXPECT_FALSE(canvas()->hasPendingPointInA());

    // Ctrl+Z retire le point B et laisse A en attente
    triggerUndo();
    EXPECT_TRUE(canvas()->pickedPointsInA().isEmpty());
    EXPECT_TRUE(canvas()->hasPendingPointInA());
    EXPECT_TRUE(grid()->state().pipelineChoices.manualCorrections.empty());

    // Ctrl+Z retire le point A en attente
    triggerUndo();
    EXPECT_FALSE(canvas()->hasPendingPointInA());
    // La pile de picking est vide : Ctrl+Z est désactivé et ne touche pas au recouvrement de grille !
    EXPECT_FALSE(m_window->undoAction()->isEnabled());
    EXPECT_EQ(grid()->state().horizontalOverlap, 25);

    // Ctrl+Y rétablit les deux points
    triggerRedo();
    triggerRedo();
    EXPECT_EQ(canvas()->pickedPointsInA().size(), 1);

    // Sans sélection, « Retirer » est désactivé ; sélectionner la paire puis cliquer sur « Retirer » la supprime, et Ctrl+Z la restaure
    EXPECT_FALSE(undoPointBtn->isEnabled());
    canvas()->selectPickedPoint(0);
    QApplication::processEvents();
    EXPECT_TRUE(undoPointBtn->isEnabled());
    undoPointBtn->click();
    QApplication::processEvents();
    EXPECT_TRUE(canvas()->pickedPointsInA().isEmpty());
    triggerUndo();
    EXPECT_EQ(canvas()->pickedPointsInA().size(), 1);

    auto movedPoint = canvas()->pointPickingState();
    movedPoint.pointsInA[0] = QPointF(12.0, 20.0);
    canvas()->setPointPickingState(movedPoint);
    ASSERT_EQ(grid()->state().pipelineChoices.manualCorrections.size(), 1U);
    EXPECT_EQ(grid()->state().pipelineChoices.manualCorrections.front().pointsInA.front()[0], 12.0);

    // Cliquer sur « Annuler » puis Ctrl+Z doit rouvrir la saisie avec le point conservé
    cancelPickingBtn->click();
    QApplication::processEvents();
    EXPECT_FALSE(canvas()->isPickingPoints());
    EXPECT_EQ(activeUndoStack(), projectUndoStack());

    triggerUndo();
    EXPECT_TRUE(canvas()->isPickingPoints());
    EXPECT_EQ(canvas()->pickedPointsInA().size(), 1);

    ASSERT_EQ(grid()->state().pipelineChoices.manualCorrections.size(), 1U);

    triggerRedo();
    EXPECT_FALSE(canvas()->isPickingPoints());
    EXPECT_TRUE(grid()->state().pipelineChoices.manualCorrections.empty());

    triggerUndo();
    ASSERT_TRUE(canvas()->isPickingPoints());
    ASSERT_EQ(grid()->state().pipelineChoices.manualCorrections.size(), 1U);

    setMode(FrontendUtils::kModeGrid);
    EXPECT_FALSE(canvas()->isPickingPoints());
    // Simule une correction auto-enregistrée sur une autre paire sans commande dans l'historique du projet.
    const FrontendNs::ManualCorrection otherPair{1, 2, {{12.0, 20.0}}, {{5.0, 18.0}}};
    auto choices = grid()->state().pipelineChoices;
    choices.manualCorrections.push_back(otherPair);
    grid()->setPipelineChoices(choices);
    triggerRedo();
    const auto &remaining = grid()->state().pipelineChoices.manualCorrections;
    ASSERT_EQ(remaining.size(), 1U);
    EXPECT_EQ(remaining.front(), otherPair);

    choices = grid()->state().pipelineChoices;
    choices.manualCorrections.clear();
    grid()->setPipelineChoices(choices);
    triggerUndo();
    ASSERT_TRUE(canvas()->isPickingPoints());
    ASSERT_EQ(grid()->state().pipelineChoices.manualCorrections.size(), 1U);

    // Termine la saisie auto-enregistrée et vérifie son annulation dans l'historique du projet.
    applyPointsBtn->click();
    QApplication::processEvents();
    EXPECT_FALSE(canvas()->isPickingPoints());
    ASSERT_EQ(grid()->state().pipelineChoices.manualCorrections.size(), 1U);

    triggerUndo();
    EXPECT_TRUE(grid()->state().pipelineChoices.manualCorrections.empty());
    ASSERT_EQ(pairs().size(), 1);
    EXPECT_EQ(pairs().at(0).status, FrontendUtils::PairStatus::Dubious);
    triggerRedo();

    correctBtn->click();
    ASSERT_EQ(canvas()->pickedPointsInA().size(), 1);
    canvas()->selectPickedPoint(0);
    QApplication::processEvents();
    undoPointBtn->click();
    ASSERT_TRUE(canvas()->pickedPointsInA().isEmpty());
    ASSERT_TRUE(grid()->state().pipelineChoices.manualCorrections.empty());
    cancelPickingBtn->click();
    ASSERT_EQ(grid()->state().pipelineChoices.manualCorrections.size(), 1U);

    triggerUndo();
    ASSERT_TRUE(canvas()->isPickingPoints());
    EXPECT_TRUE(canvas()->pickedPointsInA().isEmpty());
    EXPECT_TRUE(grid()->state().pipelineChoices.manualCorrections.empty());
    triggerRedo();
    EXPECT_FALSE(canvas()->isPickingPoints());
    ASSERT_EQ(grid()->state().pipelineChoices.manualCorrections.size(), 1U);
}

TEST_F(UndoRedoTestFixture, ReferenceDragZoomAndResetUndoRedo)
{
    setupSampleResults();
    setMode(FrontendUtils::kModeExport);
    QApplication::processEvents();

    QImage mosaic(120, 120, QImage::Format_RGB32);
    mosaic.fill(Qt::black);
    QPainter(&mosaic).fillRect(27, 57, 6, 6, Qt::green);
    QImage reference(mosaic.size(), QImage::Format_ARGB32);
    reference.fill(Qt::transparent);
    QPainter(&reference).fillRect(57, 57, 6, 6, Qt::red);
    canvas()->setMosaicPreview(mosaic);
    canvas()->setReferenceImage(reference);
    canvas()->setReferenceVisible(true);
    canvas()->setZoom(200);

    auto *move = masksTab()->findChild<QCheckBox *>(QStringLiteral("moveReferenceCheck"));
    auto *reset = masksTab()->findChild<QPushButton *>(QStringLiteral("resetReferenceButton"));
    ASSERT_NE(move, nullptr);
    ASSERT_NE(reset, nullptr);
    const QPoint center(canvas()->width() / 2, canvas()->height() / 2);
    const auto drag = [&](Qt::MouseButton button, QPoint delta, bool releaseButton = true) {
        const QPoint end = center + delta;
        QMouseEvent press(QEvent::MouseButtonPress, center, center, button, button, Qt::NoModifier);
        QMouseEvent motion(QEvent::MouseMove, end, end, Qt::NoButton, button, Qt::NoModifier);
        QMouseEvent release(QEvent::MouseButtonRelease, end, end, button, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(canvas(), &press);
        QApplication::sendEvent(canvas(), &motion);
        if (releaseButton)
            QApplication::sendEvent(canvas(), &release);
    };
    const auto checkMarkers = [&](QPoint red, QPoint green) {
        QImage frame(canvas()->size(), QImage::Format_RGB32);
        canvas()->render(&frame);
        EXPECT_GT(frame.pixelColor(center + red).red(), 80);
        EXPECT_GT(frame.pixelColor(center + green).green(), 200);
        if (!red.isNull())
            EXPECT_EQ(frame.pixelColor(center).red(), 0);
    };

    checkMarkers({}, {-60, 0});
    move->click();
    drag(Qt::LeftButton, {20, 0});
    EXPECT_EQ(grid()->state().referenceOffset, QPointF(10, 0));
    checkMarkers({20, 0}, {-60, 0});
    drag(Qt::MiddleButton, {0, 30});
    drag(Qt::LeftButton, {0, -20});
    checkMarkers({20, 10}, {-60, 30});
    canvas()->fitToWindow();
    canvas()->setZoom(100);
    checkMarkers({10, -10}, {-30, 0});
    drag(Qt::LeftButton, {15, 0});
    checkMarkers({25, -10}, {-30, 0});

    // Un changement de vue interrompt le geste sans valider le déplacement en cours.
    drag(Qt::LeftButton, {10, 0}, false);
    checkMarkers({35, -10}, {-30, 0});
    canvas()->setMode(FrontendUtils::kModeSeam);
    canvas()->setMode(FrontendUtils::kModeExport);
    canvas()->setZoom(100);
    checkMarkers({25, -10}, {-30, 0});
    reset->click();
    checkMarkers({}, {-30, 0});
    EXPECT_TRUE(grid()->state().referenceOffset.isNull());
    triggerUndo();
    checkMarkers({25, -10}, {-30, 0});
    triggerRedo();
    checkMarkers({}, {-30, 0});
    move->click();
    drag(Qt::LeftButton, {0, 20});
    checkMarkers({0, 20}, {-30, 20});
}

// Une référence de taille différente se met à l'échelle de la mosaïque, avant comme après un recadrage.
TEST_F(UndoRedoTestFixture, ReferenceScaleResizesReferenceWithUndoRedo)
{
    setupSampleResults();
    setMode(FrontendUtils::kModeExport);
    QImage mosaic(200, 200, QImage::Format_RGB32);
    mosaic.fill(Qt::black);
    canvas()->setMosaicPreview(mosaic);
    QImage reference(50, 50, QImage::Format_RGB32);
    reference.fill(Qt::red);
    canvas()->setReferenceImage(reference);
    canvas()->setZoom(100);

    auto *scale = masksTab()->findChild<QDoubleSpinBox *>(QStringLiteral("referenceScaleSpin"));
    ASSERT_NE(scale, nullptr);
    EXPECT_TRUE(scale->parentWidget()->isHidden());
    canvas()->setReferenceVisible(true);
    EXPECT_FALSE(scale->parentWidget()->isHidden());
    EXPECT_EQ(scale->value(), 100.0);

    const auto isReferenceAt = [&](int offsetX) {
        const QImage frame = canvas()->grab().toImage();
        const QColor color = frame.pixelColor(frame.width() / 2 + offsetX, frame.height() / 2);
        return color.red() > color.green() + 50;
    };
    // À 100 %, la référence remplit la mosaïque (demi-côté de 100 px).
    EXPECT_TRUE(isReferenceAt(95));
    EXPECT_FALSE(isReferenceAt(105));

    const int historySize = projectUndoStack()->count();
    scale->setValue(80.0);
    scale->setValue(50.0);
    EXPECT_EQ(grid()->state().referenceScale, 0.5);
    EXPECT_EQ(projectUndoStack()->count(), historySize + 1);   // réglages successifs fusionnés
    EXPECT_TRUE(isReferenceAt(45));
    EXPECT_FALSE(isReferenceAt(55));

    // Le déplacement reste en pixels de la mosaïque, quelle que soit l'échelle.
    canvas()->setReferenceOffset(QPointF(40, 0));
    EXPECT_TRUE(isReferenceAt(85));
    EXPECT_FALSE(isReferenceAt(95));
    canvas()->setReferenceOffset({});

    triggerUndo();
    EXPECT_EQ(scale->value(), 100.0);
    EXPECT_EQ(grid()->state().referenceScale, 1.0);
    EXPECT_TRUE(isReferenceAt(95));
    triggerRedo();
    EXPECT_EQ(scale->value(), 50.0);
    EXPECT_FALSE(isReferenceAt(55));

    // Recadrage sur la moitié droite : la référence garde sa place sur l'œuvre, son bord droit à 50 px du centre de
    // la mosaïque, donc au centre de la zone gardée.
    canvas()->setCropToolActive(true);
    setCropSelectionRect(mosaicDisplayedRect().adjusted(100, 0, 0, 0));
    canvas()->applyCrop();
    canvas()->setZoom(100);
    ASSERT_EQ(mosaicDisplayedRect().size(), QSize(100, 200));
    EXPECT_TRUE(isReferenceAt(-5));
    EXPECT_FALSE(isReferenceAt(5));
    scale->setValue(80.0);
    EXPECT_TRUE(isReferenceAt(25));
    EXPECT_FALSE(isReferenceAt(35));
}

TEST_F(UndoRedoTestFixture, PreloadedAutoPointsUndoRestoresAutomaticPair)
{
    setupSampleResults();
    setMode(FrontendUtils::kModePair);

    // Ajoute des points automatiques inliers sur la paire avant d'ouvrir la correction.
    ASSERT_FALSE(mutablePairs().isEmpty());
    mutablePairs()[0].pointsInA = {QPointF(10.0, 20.0), QPointF(30.0, 40.0)};
    mutablePairs()[0].pointsInB = {QPointF(5.0, 18.0), QPointF(25.0, 38.0)};
    mutablePairs()[0].isInlier = {true, true};
    mutablePairs()[0].totalMatches = 2;
    mutablePairs()[0].inlierCount = 2;
    mutablePairs()[0].status = FrontendUtils::PairStatus::Dubious;
    alignmentTab()->setPairs(pairs(), 0);
    QApplication::processEvents();

    auto findPairButton = [this](const QString &text) -> QPushButton * {
        for (QPushButton *btn : alignmentTab()->findChildren<QPushButton *>()) {
            if (btn->text() == text)
                return btn;
        }
        return nullptr;
    };
    QPushButton *correctBtn = findPairButton(QObject::tr("Corriger…"));
    QPushButton *applyPointsBtn = findPairButton(QObject::tr("Terminer"));
    ASSERT_NE(correctBtn, nullptr);
    ASSERT_NE(applyPointsBtn, nullptr);

    correctBtn->click();
    QApplication::processEvents();
    ASSERT_TRUE(canvas()->isPickingPoints());
    ASSERT_EQ(canvas()->pickedPointsInA().size(), 2);
    EXPECT_TRUE(grid()->state().pipelineChoices.manualCorrections.empty());

    // Déplace un point dans B : une correction manuelle est enregistrée et la paire passe en Validated.
    const ArtworkCanvas::PointPickingState baseline = canvas()->pointPickingState();
    ArtworkCanvas::PointPickingState edited = baseline;
    edited.pointsInB[0] = QPointF(7.0, 19.0);
    canvas()->setPointPickingState(edited);
    emit canvas()->pointPickingEdited(QStringLiteral("Déplacer un point dans B"), baseline, edited);
    QApplication::processEvents();

    ASSERT_EQ(grid()->state().pipelineChoices.manualCorrections.size(), 1U);
    EXPECT_EQ(pairs().at(0).status, FrontendUtils::PairStatus::Validated);

    // Ctrl+Z revient au pré-chargement automatique : la correction manuelle et le statut Validated doivent disparaître.
    triggerUndo();
    QApplication::processEvents();
    EXPECT_EQ(canvas()->pickedPointsInA(), baseline.pointsInA);
    EXPECT_EQ(canvas()->pickedPointsInB(), baseline.pointsInB);
    EXPECT_TRUE(grid()->state().pipelineChoices.manualCorrections.empty());
    EXPECT_EQ(pairs().at(0).status, FrontendUtils::PairStatus::Dubious);

    // Cliquer « Terminer » ne réintroduit pas de correction manuelle.
    applyPointsBtn->click();
    QApplication::processEvents();
    EXPECT_FALSE(canvas()->isPickingPoints());
    EXPECT_TRUE(grid()->state().pipelineChoices.manualCorrections.empty());
    EXPECT_EQ(pairs().at(0).status, FrontendUtils::PairStatus::Dubious);
}

TEST_F(UndoRedoTestFixture, FinalImageCropAndResetUndoRedo)
{
    setupSampleResults();
    setMode(FrontendUtils::kModeExport);
    QApplication::processEvents();
    auto* cropBtn = ui()->centerArea()->findChild<QPushButton*>(
        QStringLiteral("cropButton"));

    ASSERT_NE(cropBtn, nullptr);
    EXPECT_TRUE(cropBtn->isCheckable());

    cropBtn->click();

    EXPECT_TRUE(cropBtn->isChecked());
    EXPECT_TRUE(canvas()->isCropToolActive());

    QPushButton *applyCropBtn = ui()->centerArea()->findChild<QPushButton *>(QStringLiteral("applyCropButton"));
    QPushButton *resetCropBtn = ui()->centerArea()->findChild<QPushButton *>(QStringLiteral("resetCropButton"));
    ASSERT_NE(applyCropBtn, nullptr);
    ASSERT_NE(resetCropBtn, nullptr);

    const QRect displayed = mosaicDisplayedRect();
    ASSERT_FALSE(displayed.isEmpty());
    const QRect cropRect = displayed.adjusted(20, 20, -20, -20);

    const ArtworkCanvas::MosaicCropState beforeSelection = canvas()->mosaicCropState();
    setCropSelectionRect(cropRect);
    emit canvas()->cropStateEdited(QStringLiteral("Sélection de recadrage"),
                                   beforeSelection, canvas()->mosaicCropState());

    const QSize originalPreviewSize = canvas()->mosaicPreview().size();
    applyCropBtn->click();
    QApplication::processEvents();
    EXPECT_FALSE(cropBtn->isChecked());
    EXPECT_FALSE(canvas()->isCropToolActive());
    EXPECT_TRUE(canvas()->isCropped());
    const QSize croppedSize = canvas()->mosaicPreview().size();
    EXPECT_LT(croppedSize.width(), originalPreviewSize.width());
    const QRect croppedDisplay = canvas()->mosaicDisplayedRect();

    EXPECT_EQ(croppedDisplay.size(), cropRect.size());
    EXPECT_LT(croppedDisplay.width(), displayed.width());
    EXPECT_LT(croppedDisplay.height(), displayed.height());

    resetCropBtn->click();
    QApplication::processEvents();
    EXPECT_FALSE(canvas()->isCropped());
    EXPECT_EQ(canvas()->mosaicPreview().size(), originalPreviewSize);
    EXPECT_EQ(canvas()->mosaicDisplayedRect(), displayed);

    // Annule la réinitialisation -> image de nouveau recadrée
    triggerUndo();
    EXPECT_TRUE(canvas()->isCropped());
    EXPECT_EQ(canvas()->mosaicPreview().size(), croppedSize);
    EXPECT_EQ(canvas()->mosaicDisplayedRect(), croppedDisplay);

    // Annule le recadrage -> image complète + cadre de sélection restauré
    triggerUndo();
    EXPECT_FALSE(canvas()->isCropped());
    EXPECT_EQ(canvas()->mosaicPreview().size(), originalPreviewSize);
    EXPECT_EQ(cropSelectionRect(), cropRect);
    EXPECT_TRUE(canvas()->hasActiveCropSelection());
    EXPECT_TRUE(canvas()->isCropToolActive());
    EXPECT_TRUE(canvas()->canApplyCrop());
    EXPECT_TRUE(cropBtn->isChecked());

    // Annule la sélection
    triggerUndo();
    EXPECT_TRUE(cropSelectionRect().isEmpty());
    EXPECT_FALSE(canvas()->isCropToolActive());
    EXPECT_FALSE(canvas()->canApplyCrop());
    EXPECT_FALSE(cropBtn->isChecked());

    // Rétablit la sélection et le recadrage
    triggerRedo();
    triggerRedo();
    EXPECT_TRUE(canvas()->isCropped());
    EXPECT_EQ(canvas()->mosaicDisplayedRect(), croppedDisplay);
    EXPECT_FALSE(canvas()->isCropToolActive());
    EXPECT_FALSE(canvas()->canApplyCrop());
    EXPECT_FALSE(cropBtn->isChecked());
}

TEST_F(UndoRedoTestFixture, EnterCannotApplyCropOutsideFinalImage)
{
    setupSampleResults();

    ui()->topToolbars()->setModeEnabled(
        FrontendUtils::kModeSeam, true);

    ASSERT_TRUE(ui()->topToolbars()->isModeEnabled(
        FrontendUtils::kModeSeam));

    setMode(FrontendUtils::kModeExport);    QApplication::processEvents();

    const QRect displayed = mosaicDisplayedRect();
    ASSERT_FALSE(displayed.isEmpty());

    constexpr int CROP_MARGIN = 20;
    const QRect selection = displayed.adjusted(
        CROP_MARGIN, CROP_MARGIN, -CROP_MARGIN, -CROP_MARGIN);

    canvas()->setCropToolActive(true);
    setCropSelectionRect(selection);
    ASSERT_TRUE(canvas()->canApplyCrop());

    setMode(FrontendUtils::kModeSeam);
    QApplication::processEvents();

    EXPECT_FALSE(canvas()->isCropToolActive());
    EXPECT_FALSE(canvas()->canApplyCrop());

    QKeyEvent enterEvent(
        QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(m_window.get(), &enterEvent);

    EXPECT_FALSE(canvas()->isCropped());
    EXPECT_EQ(cropSelectionRect(), selection);

    setMode(FrontendUtils::kModeExport);
    QApplication::processEvents();

    EXPECT_TRUE(canvas()->isCropToolActive());
    EXPECT_TRUE(canvas()->canApplyCrop());
    EXPECT_EQ(cropSelectionRect(), selection);
}

TEST_F(UndoRedoTestFixture, HiddenSelectionCannotBeApplied)
{
    setupSampleResults();
    setMode(FrontendUtils::kModeExport);
    QApplication::processEvents();

    constexpr int CROP_MARGIN = 20;
    const QRect selection = mosaicDisplayedRect().adjusted(
        CROP_MARGIN, CROP_MARGIN, -CROP_MARGIN, -CROP_MARGIN);

    canvas()->setCropToolActive(true);
    setCropSelectionRect(selection);

    ASSERT_TRUE(canvas()->canApplyCrop());

    canvas()->setCropToolActive(false);

    EXPECT_TRUE(canvas()->hasActiveCropSelection());
    EXPECT_FALSE(canvas()->canApplyCrop());

    canvas()->applyCrop();

    EXPECT_FALSE(canvas()->isCropped());
    EXPECT_EQ(cropSelectionRect(), selection);
}

// Les cases de visibilité des calques sont de simples bascules d'affichage et ne polluent pas la pile Ctrl+Z.
TEST_F(UndoRedoTestFixture, LayerVisibilityCheckboxesDoNotPolluteUndoStack)
{
    QCheckBox *seamCheck = masksTab()->findChild<QCheckBox *>(QStringLiteral("seamLinesCheck"));
    QCheckBox *alignCheck = alignmentTab()->findChild<QCheckBox *>(QStringLiteral("alignmentErrorCheck"));
    ASSERT_NE(seamCheck, nullptr);
    ASSERT_NE(alignCheck, nullptr);

    EXPECT_FALSE(canvas()->isSeamVisible());
    EXPECT_FALSE(seamCheck->isChecked());
    EXPECT_TRUE(canvas()->isAlignmentErrorVisible());
    EXPECT_TRUE(alignCheck->isChecked());
    ASSERT_EQ(projectUndoStack()->count(), 0);

    seamCheck->setChecked(true);
    alignCheck->setChecked(false);
    QApplication::processEvents();

    EXPECT_TRUE(canvas()->isSeamVisible());
    EXPECT_FALSE(canvas()->isAlignmentErrorVisible());
    EXPECT_EQ(projectUndoStack()->count(), 0);
    EXPECT_FALSE(m_window->undoAction()->isEnabled());
}

// U1 : quitter la saisie de points en changeant de mode (sans cliquer Terminer) doit enregistrer la correction
// dans la pile Ctrl+Z afin qu'elle reste annulable.
TEST_F(UndoRedoTestFixture, LeavingPointPickingWithoutFinishCommitsUndoCommand)
{
    setupSampleResults();
    setMode(FrontendUtils::kModePair);

    QPushButton *correctBtn = nullptr;
    for (QPushButton *btn : alignmentTab()->findChildren<QPushButton *>()) {
        if (btn->text() == QObject::tr("Corriger…")) {
            correctBtn = btn;
            break;
        }
    }
    ASSERT_NE(correctBtn, nullptr);
    correctBtn->click();
    QApplication::processEvents();
    ASSERT_TRUE(canvas()->isPickingPoints());

    const ArtworkCanvas::PointPickingState s0 = canvas()->pointPickingState();
    ArtworkCanvas::PointPickingState s1;
    s1.pointsInA = {QPointF(15.0, 22.0)};
    s1.pointsInB = {QPointF(10.0, 20.0)};
    canvas()->setPointPickingState(s1);
    emit canvas()->pointPickingEdited(QStringLiteral("Placer une paire"), s0, s1);
    QApplication::processEvents();
    ASSERT_EQ(grid()->state().pipelineChoices.manualCorrections.size(), 1U);

    // Quitter vers le mode Tuiles sans cliquer Terminer : la commande doit être poussée sur m_projectUndoStack.
    setMode(FrontendUtils::kModeGrid);
    QApplication::processEvents();
    EXPECT_FALSE(canvas()->isPickingPoints());
    EXPECT_EQ(activeUndoStack(), projectUndoStack());
    ASSERT_TRUE(m_window->undoAction()->isEnabled());

    triggerUndo();
    EXPECT_TRUE(grid()->state().pipelineChoices.manualCorrections.empty());
    triggerRedo();
    EXPECT_EQ(grid()->state().pipelineChoices.manualCorrections.size(), 1U);
}

// U3 : plusieurs incréments consécutifs sur la même spinbox fusionnent en une seule action Ctrl+Z.
TEST_F(UndoRedoTestFixture, RepeatedSpinBoxIncrementsMergeIntoOneUndoStep)
{
    setMode(FrontendUtils::kModeGrid);
    const auto spins = gridTab()->findChildren<QSpinBox *>();
    ASSERT_GE(spins.size(), 4);
    QSpinBox *horizSpin = spins.at(2);
    const int initial = grid()->state().horizontalOverlap;

    horizSpin->setValue(initial + 1);
    horizSpin->setValue(initial + 2);
    horizSpin->setValue(initial + 3);
    QApplication::processEvents();
    EXPECT_EQ(grid()->state().horizontalOverlap, initial + 3);
    EXPECT_EQ(projectUndoStack()->count(), 1);

    triggerUndo();
    EXPECT_EQ(grid()->state().horizontalOverlap, initial);
    triggerRedo();
    EXPECT_EQ(grid()->state().horizontalOverlap, initial + 3);
}

// U6 : revenir par Ctrl+Z à l'état propre efface l'indicateur de modification (*).
TEST_F(UndoRedoTestFixture, UndoingBackToCleanStateClearsWindowModified)
{
    setMode(FrontendUtils::kModeGrid);
    ASSERT_FALSE(m_window->isWindowModified());

    applyGridChange(QStringLiteral("Recouvrement"), [this]() { grid()->setHorizontalOverlap(30); });
    EXPECT_TRUE(m_window->isWindowModified());

    triggerUndo();
    EXPECT_FALSE(m_window->isWindowModified());

    triggerRedo();
    EXPECT_TRUE(m_window->isWindowModified());
}

// U2 : l'annulation d'une modification de grille restaure aussi validResultStepCount et les calques imageLayers.
TEST_F(UndoRedoTestFixture, UndoingGridChangeRestoresValidStepCountAndImageLayers)
{
    setMode(FrontendUtils::kModeGrid);
    setupSampleResults();
    setValidResultStepCount(6);
    QImage layerImg(32, 32, QImage::Format_RGB32);
    layerImg.fill(Qt::blue);
    ImageLayer layer;
    layer.id = QStringLiteral("tile_0");
    layer.name = QStringLiteral("tile_0");
    layer.image = layerImg;
    layer.worldRect = QRectF(0, 0, 32, 32);
    canvas()->setImageLayers({layer}, QRectF(0, 0, 32, 32));

    applyGridChange(QStringLiteral("Permuter"), [this]() { grid()->swapGridTiles(0, 1); });
    EXPECT_EQ(validResultStepCount(), 0);
    EXPECT_TRUE(canvas()->imageLayersList().isEmpty());

    triggerUndo();
    EXPECT_EQ(validResultStepCount(), 6);
    ASSERT_EQ(canvas()->imageLayersList().size(), 1);
    EXPECT_EQ(canvas()->imageLayersList().first().id, QStringLiteral("tile_0"));
}

// Piège de focus : après un renommage via projectNameEdit, Ctrl+Z doit fonctionner même si le champ reprend le focus.
TEST_F(UndoRedoTestFixture, CtrlZWorksWithProjectNameEditFocusWhenNotTyping)
{
    setMode(0);
    QLineEdit *nameEdit = ui()->centerArea()->findChild<QLineEdit *>(QStringLiteral("projectNameEdit"));
    ASSERT_NE(nameEdit, nullptr);

    renameProject(QStringLiteral("RenommeTest"));
    QApplication::processEvents();
    ASSERT_EQ(projectName(), QStringLiteral("RenommeTest"));
    EXPECT_FALSE(nameEdit->isModified());

    sendCtrlZShortcutOverrideTo(nameEdit);
    EXPECT_EQ(projectName(), QStringLiteral("TestUndo"));
}

TEST_F(UndoRedoTestFixture, DispatchingNewCalculationClearsPreviousResultsHistory)
{
    setupSampleResults();
    applyGridChange(QStringLiteral("Recouvrement"), [this]() { grid()->setHorizontalOverlap(25); });
    ASSERT_TRUE(m_window->undoAction()->isEnabled());

    auto *runner = m_window->findChild<PipelineRunnerClass *>();
    ASSERT_NE(runner, nullptr);
    emit runner->runDispatched();

    EXPECT_EQ(projectUndoStack()->count(), 0);
    EXPECT_FALSE(m_window->undoAction()->isEnabled());
    EXPECT_FALSE(m_window->redoAction()->isEnabled());
}

TEST_F(UndoRedoTestFixture, PairValidationIsBlockedWhileCalculationIsBusy)
{
    setupSampleResults();
    auto *runner = m_window->findChild<PipelineRunnerClass *>();
    ASSERT_NE(runner, nullptr);
    suppressPipelineFailureDialog(runner);
    QEventLoop completion;
    QObject::connect(runner, &PipelineRunnerClass::runFinished, &completion, &QEventLoop::quit);
    QTimer::singleShot(5000, &completion, &QEventLoop::quit);
    runner->setScriptJson(QStringLiteral("{ invalid"));
    runner->startRun();
    EXPECT_TRUE(runner->isBusy());

    validateFirstPair();
    EXPECT_EQ(pairs().size(), 1);
    if (!pairs().isEmpty())
        EXPECT_EQ(pairs().at(0).status, FrontendUtils::PairStatus::Dubious);
    EXPECT_EQ(projectUndoStack()->count(), 0);

    completion.exec();
    EXPECT_FALSE(runner->isBusy());
}

TEST_F(UndoRedoTestFixture, NewProjectClearsUndoHistory)
{
    applyGridChange(QStringLiteral("Colonnes"), [this]() { grid()->setGridColumns(4); });
    EXPECT_TRUE(m_window->undoAction()->isEnabled());

    initializeNewProject(QStringLiteral("AutreProjet"));
    QApplication::processEvents();

    EXPECT_FALSE(m_window->undoAction()->isEnabled());
    EXPECT_FALSE(m_window->redoAction()->isEnabled());
}

TEST_F(UndoRedoTestFixture, CancellingGridParameterChangePreservesPipelineResults)
{
    setupSampleResults();
    ASSERT_TRUE(hasResultTiles());
    ASSERT_TRUE(hasFinalMosaic());
    const int initialOverlap = grid()->state().horizontalOverlap;

    int promptCount = 0;
    setInvalidationConfirmer([&](const QString &) {
        ++promptCount;
        return false;
    });

    const auto spinBoxes = gridTab()->findChildren<QSpinBox *>();
    ASSERT_GE(spinBoxes.size(), 4);
    QSpinBox *horizontalOverlapSpin = spinBoxes.at(2);
    horizontalOverlapSpin->setValue(initialOverlap + 5);
    QApplication::processEvents();

    EXPECT_EQ(promptCount, 1);
    EXPECT_EQ(grid()->state().horizontalOverlap, initialOverlap);
    EXPECT_EQ(horizontalOverlapSpin->value(), initialOverlap);
    EXPECT_TRUE(hasResultTiles());
    EXPECT_TRUE(hasFinalMosaic());
    EXPECT_EQ(pairs().size(), 1);
    EXPECT_EQ(projectUndoStack()->count(), 0);
}

TEST_F(UndoRedoTestFixture, ConfirmingGridParameterChangeInvalidatesPipelineResults)
{
    setupSampleResults();
    ASSERT_TRUE(hasResultTiles());
    const int initialOverlap = grid()->state().horizontalOverlap;

    int promptCount = 0;
    setInvalidationConfirmer([&](const QString &) {
        ++promptCount;
        return true;
    });

    const auto spinBoxes = gridTab()->findChildren<QSpinBox *>();
    ASSERT_GE(spinBoxes.size(), 4);
    QSpinBox *horizontalOverlapSpin = spinBoxes.at(2);
    horizontalOverlapSpin->setValue(initialOverlap + 5);
    QApplication::processEvents();

    EXPECT_EQ(promptCount, 1);
    EXPECT_EQ(grid()->state().horizontalOverlap, initialOverlap + 5);
    EXPECT_FALSE(hasResultTiles());
    EXPECT_FALSE(hasFinalMosaic());
    EXPECT_TRUE(pairs().isEmpty());
}

// Un clic sur une flèche ouvre la confirmation avant le relâchement de la souris, que le champ ne reçoit donc pas :
// il ne doit pas continuer à défiler (ni redemander) une fois la question fermée.
TEST_F(UndoRedoTestFixture, SpinBoxArrowStopsRepeatingAfterInvalidationPrompt)
{
    setMode(1);
    setupSampleResults();
    const int initialOverlap = grid()->state().horizontalOverlap;
    int promptCount = 0;
    setInvalidationConfirmer([&promptCount](const QString &) {
        ++promptCount;
        return false;
    });

    QSpinBox *overlapSpin = gridTab()->findChildren<QSpinBox *>().at(2);
    QStyleOptionSpinBox option;
    option.initFrom(overlapSpin);
    option.subControls = QStyle::SC_All;
    option.stepEnabled = QAbstractSpinBox::StepUpEnabled | QAbstractSpinBox::StepDownEnabled;
    const QPointF arrow = overlapSpin->style()
        ->subControlRect(QStyle::CC_SpinBox, &option, QStyle::SC_SpinBoxUp, overlapSpin).center();
    QMouseEvent press(QEvent::MouseButtonPress, arrow, overlapSpin->mapToGlobal(arrow), Qt::LeftButton,
                      Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(overlapSpin, &press);
    ASSERT_EQ(promptCount, 1);

    QEventLoop loop;
    QTimer::singleShot(2 * overlapSpin->style()->styleHint(QStyle::SH_SpinBox_ClickAutoRepeatThreshold),
                       &loop, &QEventLoop::quit);
    loop.exec();

    EXPECT_EQ(promptCount, 1);
    EXPECT_EQ(grid()->state().horizontalOverlap, initialOverlap);
    EXPECT_TRUE(hasFinalMosaic());
}

// Un changement de méthode garde les résultats (#404) : pas de confirmation. Revenir à la méthode de l'image affichée
// ne laisse rien à recalculer (#289).
TEST_F(UndoRedoTestFixture, ReturningToTheMethodOfTheFinalMosaicLeavesNothingToRecalculate)
{
    setupSampleResults();
    recordResultsConfiguration();
    int promptCount = 0;
    setInvalidationConfirmer([&promptCount](const QString &) {
        ++promptCount;
        return false;
    });

    auto *assemblyTab = ui()->rightPanel()->findChild<AssemblyTab *>();
    ASSERT_NE(assemblyTab, nullptr);
    const auto combos = assemblyTab->findChildren<QComboBox *>();
    ASSERT_GE(combos.size(), 4);
    QComboBox *overlapCombo = combos.at(0);
    const int initialIndex = overlapCombo->currentIndex();
    const bool initialEstimate = grid()->state().pipelineChoices.estimateOverlap;

    overlapCombo->setCurrentIndex(initialIndex == 0 ? 1 : 0);
    QApplication::processEvents();
    EXPECT_NE(grid()->state().pipelineChoices.estimateOverlap, initialEstimate);
    EXPECT_TRUE(resultsNeedRecalculation());
    EXPECT_TRUE(hasFinalMosaic());

    overlapCombo->setCurrentIndex(initialIndex);
    QApplication::processEvents();
    EXPECT_EQ(grid()->state().pipelineChoices.estimateOverlap, initialEstimate);
    EXPECT_FALSE(resultsNeedRecalculation());
    EXPECT_TRUE(hasFinalMosaic());
    EXPECT_FALSE(canvas()->mosaicPreview().isNull());
    EXPECT_EQ(promptCount, 0);
}

// Sans image finale (aucun calcul terminé), des choix identiques ne prouvent rien : le calcul reste à faire.
TEST_F(UndoRedoTestFixture, MethodChangeWithoutFinalMosaicStillNeedsACalculation)
{
    recordResultsConfiguration();
    ASSERT_FALSE(hasFinalMosaic());
    auto *assemblyTab = ui()->rightPanel()->findChild<AssemblyTab *>();
    ASSERT_NE(assemblyTab, nullptr);
    QComboBox *overlapCombo = assemblyTab->findChildren<QComboBox *>().at(0);
    const int initialIndex = overlapCombo->currentIndex();

    overlapCombo->setCurrentIndex(initialIndex == 0 ? 1 : 0);
    overlapCombo->setCurrentIndex(initialIndex);
    EXPECT_TRUE(resultsNeedRecalculation());
}

// Lot 4 : le recadrage appliqué doit être effectivement rendu en mode Image finale (et pas masqué par l'original).
TEST_F(UndoRedoTestFixture, AppliedCropRendersCroppedPixelsInExportMode)
{
    setupSampleResults();
    QImage splitMosaic(200, 100, QImage::Format_RGB32);
    splitMosaic.fill(Qt::red);
    for (int y = 0; y < splitMosaic.height(); ++y) {
        for (int x = splitMosaic.width() / 2; x < splitMosaic.width(); ++x)
            splitMosaic.setPixelColor(x, y, Qt::blue);
    }
    canvas()->setMosaicPreview(splitMosaic);
    setMode(FrontendUtils::kModeExport);
    canvas()->setZoom(100.0);
    QApplication::processEvents();

    const QRect displayed = mosaicDisplayedRect();
    ASSERT_FALSE(displayed.isEmpty());
    // Sélectionne uniquement la moitié droite (bleue).
    const QRect rightHalf(displayed.center().x() + 5, displayed.top() + 5,
                          displayed.width() / 2 - 10, displayed.height() - 10);
    canvas()->setCropToolActive(true);
    setCropSelectionRect(rightHalf);
    canvas()->applyCrop();
    QApplication::processEvents();

    ASSERT_TRUE(canvas()->isCropped());
    const QImage rendered = canvas()->grab().toImage();
    const QColor centerColor = rendered.pixelColor(rendered.rect().center());
    EXPECT_GT(centerColor.blue(), 200);
    EXPECT_LT(centerColor.red(), 50);
}

// Les réglages de l'onglet Calques (opacité, coutures, luminosité) agissent aussi sur l'image recadrée, et les
// calques y restent à leur place : le recadrage garde la moitié centrale, la limite des deux tuiles au milieu.
TEST_F(UndoRedoTestFixture, LayerControlsStillWorkAfterCrop)
{
    setupSampleResults();
    setMode(FrontendUtils::kModeExport);
    QImage mosaic(200, 100, QImage::Format_RGB32);
    mosaic.fill(Qt::black);
    canvas()->setMosaicPreview(mosaic);

    const auto makeLayer = [](const QString &id, const QColor &color, qreal left) {
        ImageLayer layer;
        layer.id = id;
        layer.name = id;
        layer.image = QImage(100, 100, QImage::Format_RGB32);
        layer.image.fill(color);
        layer.correctedImage = QImage(100, 100, QImage::Format_RGB32);
        layer.correctedImage.fill(Qt::white);
        layer.worldRect = QRectF(left, 0, 100, 100);
        return layer;
    };
    masksTab()->setImageLayers({makeLayer(QStringLiteral("left"), Qt::red, 0),
                                makeLayer(QStringLiteral("right"), Qt::blue, 100)},
                               QRectF(0, 0, 200, 100));
    SeamLines seams;
    seams.frame = QSize(200, 100);
    seams.lines = {QPolygonF({QPointF(100, 0), QPointF(100, 100)})};
    canvas()->setSeamLines(seams);

    auto *fused = masksTab()->findChild<QCheckBox *>(QStringLiteral("fusedMosaicCheck"));
    auto *opacity = masksTab()->findChild<QSlider *>(QStringLiteral("globalOpacitySlider"));
    auto *brightness = masksTab()->findChild<QCheckBox *>(QStringLiteral("brightnessCorrectionCheck"));
    auto *seamCheck = masksTab()->findChild<QCheckBox *>(QStringLiteral("seamLinesCheck"));
    ASSERT_NE(fused, nullptr);
    ASSERT_NE(opacity, nullptr);
    ASSERT_NE(brightness, nullptr);
    ASSERT_NE(seamCheck, nullptr);
    seamCheck->setChecked(false);
    fused->setChecked(false);

    const auto colorAt = [&](int offsetX) {
        const QImage frame = canvas()->grab().toImage();
        return frame.pixelColor(frame.width() / 2 + offsetX, frame.height() / 2);
    };

    // Dès le tracé de la sélection, la vue reste celle des calques.
    canvas()->setZoom(100);
    const QRect displayed = mosaicDisplayedRect();
    canvas()->setCropToolActive(true);
    setCropSelectionRect(displayed.adjusted(50, 0, -50, 0));
    EXPECT_EQ(colorAt(-25), QColor(Qt::red));
    EXPECT_EQ(colorAt(25), QColor(Qt::blue));

    canvas()->applyCrop();
    canvas()->setZoom(100);
    ASSERT_TRUE(canvas()->isCropped());
    ASSERT_EQ(mosaicDisplayedRect().size(), QSize(100, 100));
    EXPECT_EQ(colorAt(-25), QColor(Qt::red));
    EXPECT_EQ(colorAt(25), QColor(Qt::blue));
    // Rien ne déborde de la zone recadrée.
    const QColor background = colorAt(-canvas()->width() / 2 + 5);
    EXPECT_EQ(colorAt(-60), background);
    EXPECT_EQ(colorAt(60), background);

    opacity->setValue(50);
    EXPECT_NEAR(colorAt(-25).red(), (255 + background.red()) / 2.0, 2);
    opacity->setValue(100);

    brightness->setChecked(true);
    EXPECT_EQ(colorAt(-25), QColor(Qt::white));
    brightness->setChecked(false);

    const QColor withoutSeam = colorAt(0);
    seamCheck->setChecked(true);
    EXPECT_NE(colorAt(0), withoutSeam);

    // Coutures aussi sur la mosaïque fusionnée recadrée.
    fused->setChecked(true);
    EXPECT_NE(colorAt(0), QColor(Qt::black));
    EXPECT_EQ(colorAt(-25), QColor(Qt::black));
    seamCheck->setChecked(false);
    EXPECT_EQ(colorAt(0), QColor(Qt::black));
}

// Lot 4 : un redimensionnement du canevas ne doit pas faire dériver le rectangle de sélection de recadrage.
TEST_F(UndoRedoTestFixture, CropSelectionStaysAnchoredAfterCanvasResize)
{
    setupSampleResults();
    setMode(FrontendUtils::kModeExport);
    QApplication::processEvents();

    const QRect beforeDisplayed = mosaicDisplayedRect();
    ASSERT_FALSE(beforeDisplayed.isEmpty());
    const QRect initialSelection = beforeDisplayed.adjusted(15, 10, -15, -10);
    setCropSelectionRect(initialSelection);
    const QPoint offsetBefore = cropSelectionRect().topLeft() - beforeDisplayed.topLeft();

    m_window->resize(1241, 833);
    QApplication::processEvents();

    const QRect afterDisplayed = mosaicDisplayedRect();
    const QPoint offsetAfter = cropSelectionRect().topLeft() - afterDisplayed.topLeft();
    EXPECT_EQ(offsetAfter, offsetBefore);
    EXPECT_EQ(cropSelectionRect().size(), initialSelection.size());
}

// Lot 4 : une paire au statut Dubious (même avec totalMatches > 0) doit apparaître dans « À vérifier ».
TEST_F(UndoRedoTestFixture, DubiousPairIsCountedAndReachableWithNextToCheck)
{
    setupSampleResults();
    setMode(FrontendUtils::kModePair);
    QApplication::processEvents();
    ASSERT_EQ(pairs().at(0).status, FrontendUtils::PairStatus::Dubious);
    ASSERT_GT(pairs().at(0).totalMatches, 0);

    bool foundSummary = false;
    for (QLabel *label : alignmentTab()->findChildren<QLabel *>()) {
        if (label->text().contains(QStringLiteral("1 à vérifier"))) {
            foundSummary = true;
            break;
        }
    }
    EXPECT_TRUE(foundSummary);

    QPushButton *nextBtn = nullptr;
    for (QPushButton *btn : alignmentTab()->findChildren<QPushButton *>()) {
        if (btn->text().contains(QStringLiteral("Suivante"))) {
            nextBtn = btn;
            break;
        }
    }
    ASSERT_NE(nextBtn, nullptr);
    EXPECT_TRUE(nextBtn->isEnabled());
}

// Vider le cache après un assemblage réussi doit désactiver l'onglet Export et réinitialiser l'état associé.
TEST_F(UndoRedoTestFixture, ClearingProjectCacheDisablesExportAndResetsFinalMosaic)
{
    setupSampleResults();
    setValidResultStepCount(6);
    recordResultsConfiguration();
    setCachedMosaicState(toQString(m_tempDir / "mosaic_image.tif"),
                         toQString(m_tempDir / "mosaic.tif"),
                         QStringLiteral("assembly-id-123"));
    setMode(FrontendUtils::kModeExport);
    QApplication::processEvents();

    ASSERT_TRUE(hasFinalMosaic());
    ASSERT_TRUE(ui()->topToolbars()->isModeEnabled(FrontendUtils::kModeExport));
    ASSERT_TRUE(ui()->topToolbars()->isExportVisible());
    ASSERT_EQ(currentMode(), FrontendUtils::kModeExport);

    triggerProjectCacheCleared();
    QApplication::processEvents();

    EXPECT_FALSE(hasFinalMosaic());
    EXPECT_FALSE(ui()->topToolbars()->isModeEnabled(FrontendUtils::kModeExport));
    EXPECT_FALSE(ui()->topToolbars()->isExportVisible());
    EXPECT_NE(currentMode(), FrontendUtils::kModeExport);
    EXPECT_TRUE(mosaicFilePath().isEmpty());
    EXPECT_TRUE(exportedMosaicFilePath().isEmpty());
    EXPECT_TRUE(exportedMosaicAssemblyId().isEmpty());
    EXPECT_EQ(validResultStepCount(), 0);
    EXPECT_TRUE(canvas()->mosaicPreview().isNull());
    EXPECT_EQ(projectUndoStack()->count(), 0);
}

TEST_F(UndoRedoTestFixture, ManualPointRefinementStatusSurvivesCorrectionSubmission)
{
    setupSampleResults();
    setMode(FrontendUtils::kModePair);
    QApplication::processEvents();

    auto *correctBtn = alignmentTab()->findChild<QPushButton *>(QStringLiteral("correctPairButton"));
    if (!correctBtn) {
        for (QPushButton *btn : alignmentTab()->findChildren<QPushButton *>()) {
            if (btn->text().contains(QStringLiteral("Corriger"))) {
                correctBtn = btn;
                break;
            }
        }
    }
    ASSERT_NE(correctBtn, nullptr);
    correctBtn->click();
    QApplication::processEvents();
    ASSERT_TRUE(canvas()->isPickingPoints());

    auto *refineLabel = alignmentTab()->findChild<QLabel *>(QStringLiteral("refineStatusLabel"));
    ASSERT_NE(refineLabel, nullptr);
    EXPECT_FALSE(refineLabel->isVisible());

    ArtworkCanvas::PointPickingState placed;
    placed.pointsInA = {QPointF(10.0, 20.0)};
    placed.pointsInB = {QPointF(12.0, 21.0)};
    canvas()->setPointPickingState(placed);
    emit canvas()->manualPointRefined(true, 1.5, -0.5, 0.92);
    QApplication::processEvents();

    EXPECT_TRUE(refineLabel->isVisible());
    EXPECT_TRUE(refineLabel->text().contains(QStringLiteral("Point recalé automatiquement")));
    EXPECT_TRUE(ui()->statusLabel()->text().contains(QStringLiteral("Point recalé automatiquement")));

    emit canvas()->manualPointRefined(false, 0.0, 0.0, 0.2);
    QApplication::processEvents();
    EXPECT_TRUE(refineLabel->isVisible());
    EXPECT_TRUE(refineLabel->text().contains(QStringLiteral("Recalage automatique incertain")));
    EXPECT_TRUE(ui()->statusLabel()->text().contains(QStringLiteral("Recalage automatique incertain")));

    emit canvas()->manualPointRefined(false, 0.0, 0.0, -1.0);
    QApplication::processEvents();
    EXPECT_TRUE(refineLabel->isVisible());
    EXPECT_TRUE(refineLabel->text().contains(QStringLiteral("cache pyramidal indisponible")));
    EXPECT_TRUE(ui()->statusLabel()->text().contains(QStringLiteral("cache pyramidal indisponible")));
}

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    QApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
