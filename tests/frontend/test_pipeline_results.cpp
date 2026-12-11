// tests/frontend/test_pipeline_results.cpp
// Conversion des résultats du backend pour l'interface : paires (vue Alignement) et lignes de couture (vue Ligne de
// couture). Données construites à la main : aucune image n'est lue.
#include "pipeline_results.h"

#include "core/data/algorithm_types.h"
#include "core/data/pair_residual.h"
#include "core/data/tile.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/types.hpp>

#include <QLineF>
#include <QPointF>
#include <QPolygonF>
#include <QRectF>
#include <QObject>
#include <QRect>
#include <QSize>

#include <memory>
#include <vector>

namespace {

using FrontendUtils::PairStatus;

constexpr int TILE_WIDTH = 400;
constexpr int TILE_HEIGHT = 300;
constexpr float SHIFT_X = 320.F;
constexpr int POINT_COUNT = 10;
constexpr double RESIDUAL = 1.25;

// Trois tuiles : 0 | 1 sur la première ligne, 2 sous la 0.
DataNs::TileList makeTiles() {
    DataNs::TileList tiles;
    for (int id = 0; id < 3; ++id)
        tiles.push_back(std::make_shared<DataNs::TileClass>(id, "photo_" + std::to_string(id) + ".tif",
                                                            "pyramide.tif", TILE_WIDTH, TILE_HEIGHT, CV_8UC3));
    tiles[0]->setNeighbours(nullptr, tiles[1].get(), nullptr, tiles[2].get());
    return tiles;
}

DataNs::PairMatches makePair(int idA, int idB, int pointCount) {
    DataNs::PairMatches pair{idA, idB, DataNs::Direction::Right, {}};
    for (int index = 0; index < pointCount; ++index) {
        const float y = 10.F * static_cast<float>(index);
        pair.featureMatches.pointsInA.emplace_back(SHIFT_X + 20.F, y);
        pair.featureMatches.pointsInB.emplace_back(20.F, y);
        pair.featureMatches.confidenceScores.push_back(1.F);
    }
    pair.featureMatches.translationX = SHIFT_X;
    return pair;
}

nlohmann::json phaseCorrelationResult(const char *state) {
    return {{"confidence", {{{"idA", 0}, {"idB", 1}, {"etat", state}, {"ncc", 0.9}}}},
            {"failures", {{{"idA", 0}, {"idB", 2}, {"reason", "tiles have different sizes"}}}}};
}

// Longueur totale des coutures : un tronçon tracé deux fois (aller-retour) la double.
double seamLength(const SeamLines &seams) {
    double length = 0.0;
    for (const QPolygonF &line : seams.lines)
        for (int index = 1; index < line.size(); ++index)
            length += QLineF(line.at(index - 1), line.at(index)).length();
    return length;
}

TEST(PipelineResultsTest, ReliablePairCarriesPointsSizesAndResidual) {
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, POINT_COUNT)},
                                                  {phaseCorrelationResult("fiable")}, {{0, 1, {1.0, 0.75}, RESIDUAL}});
    ASSERT_EQ(pairs.size(), 2);
    const auto &pair = pairs.at(0);
    EXPECT_EQ(pair.status, PairStatus::Reliable);
    EXPECT_EQ(pair.tileA, QStringLiteral("photo_0"));
    EXPECT_EQ(pair.tileIndexA, 0);
    EXPECT_EQ(pair.tileIndexB, 1);
    EXPECT_EQ(pair.pointsInA.size(), POINT_COUNT);
    EXPECT_EQ(pair.tileSizeA, QSize(TILE_WIDTH, TILE_HEIGHT));
    EXPECT_EQ(pair.imagePathB, QStringLiteral("photo_1.tif"));
    EXPECT_DOUBLE_EQ(pair.dx, SHIFT_X);
    // value_or plutôt que * : clang-tidy (bugprone-unchecked-optional-access) ne voit pas qu'ASSERT_TRUE arrête le test.
    ASSERT_TRUE(pair.optimizationErrorPx.has_value());
    EXPECT_DOUBLE_EQ(pair.optimizationErrorPx.value_or(0.0), RESIDUAL);
    ASSERT_TRUE(pair.nccScore.has_value());
    EXPECT_DOUBLE_EQ(pair.nccScore.value_or(0.0), 0.9);
}

// Second pic non contrôlé (marge du rail trop étroite) : « corrélation fiable » le dit.
TEST(PipelineResultsTest, SkippedAmbiguityTestIsMentioned) {
    nlohmann::json result = phaseCorrelationResult("fiable");
    result["confidence"][0]["ambiguityTestSkipped"] = true;
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, POINT_COUNT)}, {result}, {});
    EXPECT_TRUE(pairs.at(0).statusReason.contains(QStringLiteral("second pic non fait"))) << pairs.at(0).statusReason.toStdString();
    const auto checkedPairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, POINT_COUNT)},
                                                         {phaseCorrelationResult("fiable")}, {});
    EXPECT_FALSE(checkedPairs.at(0).statusReason.contains(QStringLiteral("second pic")));
}

// Sans verdict ni résidu (SIFT, LightGlue, reprise) : NCC et écart restent « non mesurés », pas 1,00 et 0,00 px.
TEST(PipelineResultsTest, MissingNccAndResidualStayUnmeasured) {
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, POINT_COUNT)}, {}, {});
    ASSERT_EQ(pairs.size(), 1);
    EXPECT_FALSE(pairs.at(0).nccScore.has_value());
    EXPECT_FALSE(pairs.at(0).optimizationErrorPx.has_value());
    EXPECT_TRUE(pairs.at(0).statusReason.contains(QStringLiteral("non mesuré"))) << "pas de corrélation annoncée";
    EXPECT_EQ(FrontendUtils::formatMeasure(pairs.at(0).optimizationErrorPx, 2, QStringLiteral(" px")),
              QObject::tr("non disponible"));
}

// Toutes les paires échouent : pas de `matches`, mais les raisons d'échec des steps donnent toutes les paires.
TEST(PipelineResultsTest, AllPairsFailedWithoutMatchesAreStillListed) {
    const nlohmann::json result = {{"failures", {{{"idA", 0}, {"idB", 1}, {"reason", "ambiguous correlation peak"}},
                                                 {{"idA", 0}, {"idB", 2}, {"reason", "tiles have different sizes"}}}}};
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {}, {result}, {});
    ASSERT_EQ(pairs.size(), 2);
    EXPECT_EQ(pairs.at(0).status, PairStatus::Failed);
    EXPECT_EQ(pairs.at(1).status, PairStatus::Failed);
    EXPECT_TRUE(pairs.at(0).statusReason.contains(QStringLiteral("ambiguous")));
}

// Une paire corrigée par manual-matches est validée, même si l'appariement l'avait jugée ambiguë.
TEST(PipelineResultsTest, ManuallyCorrectedPairIsValidated) {
    const nlohmann::json manualResult = {{"correctedPairs", {{{"idA", 0}, {"idB", 1}, {"added", false}}}}};
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, 1)},
                                                  {phaseCorrelationResult("ambigu"), manualResult}, {});
    EXPECT_EQ(pairs.at(0).status, PairStatus::Validated);
}

// Le point de la correction tombe au centre de la zone commune, et sa différence redonne le décalage saisi.
TEST(PipelineResultsTest, ManualCorrectionReproducesTheOffset) {
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, POINT_COUNT)}, {}, {});
    const FrontendNs::ManualCorrection correction = FrontendNs::manualCorrectionFor(pairs.at(0), 330.0, -6.0);
    EXPECT_EQ(correction.tileIdA, 0);
    EXPECT_EQ(correction.tileIdB, 1);
    ASSERT_EQ(correction.pointsInA.size(), 1U);
    ASSERT_EQ(correction.pointsInB.size(), 1U);
    EXPECT_DOUBLE_EQ(correction.pointsInA[0][0] - correction.pointsInB[0][0], 330.0);
    EXPECT_DOUBLE_EQ(correction.pointsInA[0][1] - correction.pointsInB[0][1], -6.0);
    EXPECT_DOUBLE_EQ(correction.pointsInA[0][0], (330.0 + TILE_WIDTH) / 2.0);   // milieu de x = 330..400
}

// Une nouvelle correction remplace celle de la même paire, saisie dans un sens ou dans l'autre.
TEST(PipelineResultsTest, NewCorrectionReplacesTheSamePair) {
    const FrontendNs::ManualCorrection first{0, 1, {{1.0, 1.0}}, {{0.0, 0.0}}};
    const FrontendNs::ManualCorrection other{0, 2, {{1.0, 1.0}}, {{0.0, 0.0}}};
    const FrontendNs::ManualCorrection reversed{1, 0, {{5.0, 5.0}}, {{0.0, 0.0}}};
    const auto corrections = FrontendNs::withCorrection({first, other}, reversed);
    ASSERT_EQ(corrections.size(), 2U);
    EXPECT_EQ(corrections.at(0), other);
    EXPECT_EQ(corrections.at(1), reversed);
}

TEST(PipelineResultsTest, WithoutCorrectionRemovesBothDirections) {
    const FrontendNs::ManualCorrection first{0, 1, {{1.0, 1.0}}, {{0.0, 0.0}}};
    const FrontendNs::ManualCorrection other{1, 2, {{2.0, 2.0}}, {{0.0, 0.0}}};
    const auto remaining = FrontendNs::withoutCorrection({first, other}, 1, 0);
    ASSERT_EQ(remaining.size(), 1U);
    EXPECT_EQ(remaining.at(0), other);
}

// Une paire citée dans `failures` mais absente de `matches` apparaît en échec, avec la raison du backend.
TEST(PipelineResultsTest, FailedPairIsListedWithItsReason) {
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, POINT_COUNT)},
                                                  {phaseCorrelationResult("fiable")}, {});
    ASSERT_EQ(pairs.size(), 2);
    const auto &failed = pairs.at(1);
    EXPECT_EQ(failed.pairIndex, 1);
    EXPECT_EQ(failed.status, PairStatus::Failed);
    EXPECT_TRUE(failed.statusReason.contains(QStringLiteral("different sizes")));
    EXPECT_EQ(failed.direction, QObject::tr("vertical"));
    EXPECT_TRUE(failed.pointsInA.isEmpty());
}

TEST(PipelineResultsTest, AmbiguousVerdictMakesThePairDubious) {
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, POINT_COUNT)},
                                                  {phaseCorrelationResult("ambigu")}, {});
    EXPECT_EQ(pairs.at(0).status, PairStatus::Dubious);
}

// Sans verdict (step repris d'un checkpoint, SIFT…), peu de points rend la paire douteuse, pas en échec : elle a servi
// au positionnement.
// Une paire retirée par absolute-pos (rejectedPairs) est à vérifier, avec son écart, même si l'appariement la jugeait fiable.
TEST(PipelineResultsTest, PairRejectedByPositioningIsDubious) {
    const nlohmann::json positioningResult = {{"rejectedPairs", {{{"idA", 0}, {"idB", 1}, {"residual", 200.26}}}}};
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, POINT_COUNT)},
                                                  {phaseCorrelationResult("fiable"), positioningResult}, {});
    EXPECT_EQ(pairs.at(0).status, PairStatus::Dubious);
    EXPECT_TRUE(pairs.at(0).statusReason.contains(QStringLiteral("200,3 px")));
    EXPECT_TRUE(FrontendNs::describePairForOperator(pairs.at(0)).explanation.contains(QStringLiteral("contredit")));
}

// Une correction manuelle contredite par une autre (manualPairsInConflict) reste utilisée mais passe « à vérifier »,
// avec son écart.
TEST(PipelineResultsTest, ManualPairInConflictIsDubiousWithItsResidual) {
    const nlohmann::json manualResult = {{"correctedPairs", {{{"idA", 0}, {"idB", 1}, {"added", false}}}}};
    const nlohmann::json positioningResult = {{"manualPairsInConflict", {{{"idA", 0}, {"idB", 1}, {"residual", 20.04}}}}};
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, 1)}, {manualResult, positioningResult}, {});
    ASSERT_EQ(pairs.size(), 1);
    EXPECT_EQ(pairs.at(0).status, PairStatus::Dubious);
    EXPECT_TRUE(pairs.at(0).statusReason.contains(QStringLiteral("20,0 px")));
    const PairOperatorText text = FrontendNs::describePairForOperator(pairs.at(0));
    EXPECT_EQ(text.state, QObject::tr("À vérifier"));
    EXPECT_TRUE(text.explanation.contains(QStringLiteral("contredit une autre correction manuelle")));
}

// Tuile 2 isolée (isolatedTiles) : sa paire en échec le dit, et sa paire avec la tuile 3, citée nulle part, est
// ajoutée en échec pour pouvoir être corrigée. La paire 0-1, qui ne la touche pas, ne change pas.
TEST(PipelineResultsTest, PairsOfAnIsolatedTileExplainItsNominalPlacement) {
    DataNs::TileList tiles = makeTiles();
    tiles.push_back(std::make_shared<DataNs::TileClass>(3, "photo_3.tif", "pyramide.tif", TILE_WIDTH, TILE_HEIGHT, CV_8UC3));
    tiles[1]->setNeighbours(tiles[0].get(), nullptr, nullptr, tiles[3].get());
    tiles[2]->setNeighbours(nullptr, tiles[3].get(), tiles[0].get(), nullptr);
    tiles[3]->setNeighbours(tiles[2].get(), nullptr, tiles[1].get(), nullptr);
    const nlohmann::json positioningResult = {{"isolatedTiles", {2}}};
    const auto pairs = FrontendNs::buildPairInfos(tiles, {makePair(0, 1, POINT_COUNT), makePair(1, 3, POINT_COUNT)},
                                                  {phaseCorrelationResult("fiable"), positioningResult}, {});
    ASSERT_EQ(pairs.size(), 4);
    EXPECT_EQ(pairs.at(0).status, PairStatus::Reliable);
    const auto &failed = pairs.at(2);
    EXPECT_EQ(failed.tileIndexB, 2);
    EXPECT_EQ(failed.status, PairStatus::Failed);
    EXPECT_TRUE(failed.statusReason.contains(QStringLiteral("different sizes")));
    EXPECT_TRUE(failed.statusReason.contains(QStringLiteral("photo_2 placée à sa position nominale")));
    const auto &added = pairs.at(3);
    EXPECT_EQ(added.tileIndexA, 2);
    EXPECT_EQ(added.tileIndexB, 3);
    EXPECT_EQ(added.status, PairStatus::Failed);
    const PairOperatorText text = FrontendNs::describePairForOperator(added);
    EXPECT_TRUE(text.explanation.contains(QStringLiteral("position nominale")));
    EXPECT_TRUE(text.explanation.contains(QStringLiteral("correspondances manuelles")));
}

// Une paire de matches entre deux tuiles d'un groupe isolé a servi, mais le groupe entier est posé sur la grille :
// elle est à vérifier.
TEST(PipelineResultsTest, MatchedPairInsideAnIsolatedGroupIsDubious) {
    const nlohmann::json positioningResult = {{"isolatedTiles", {0, 1}}};
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, POINT_COUNT)},
                                                  {phaseCorrelationResult("fiable"), positioningResult}, {});
    EXPECT_EQ(pairs.at(0).status, PairStatus::Dubious);
    EXPECT_EQ(FrontendNs::describePairForOperator(pairs.at(0)).state, QObject::tr("À vérifier"));
}

TEST(PipelineResultsTest, FewPointsWithoutVerdictIsDubiousNotFailed) {
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, 2)}, {}, {});
    ASSERT_EQ(pairs.size(), 1);
    EXPECT_EQ(pairs.at(0).status, PairStatus::Dubious);
}

// Deux territoires côte à côte (0 : x < 100, 1 : x >= 100), aperçu réduit de moitié : la couture tombe vers x = 50.
TEST(PipelineResultsTest, SeamLinesFollowOnlyTheBoundaryBetweenTiles) {
    const std::vector<DataNs::TileTerritory> territories = {
        {0, {{{0, 0}, {99, 0}, {99, 99}, {0, 99}}}, {{}}},
        {1, {{{100, 0}, {199, 0}, {199, 99}, {100, 99}}}, {{}}}};
    const SeamLines seams = FrontendNs::buildSeamLines(territories, QSize(100, 50), 0.5);
    ASSERT_FALSE(seams.isEmpty());
    EXPECT_EQ(seams.frame, QSize(100, 50));
    QRectF extent;
    for (const QPolygonF &line : seams.lines) {
        extent |= line.boundingRect();
        for (const QPointF &point : line)
            EXPECT_NEAR(point.x(), 50.0, 1.0) << "ni à l'intérieur d'une tuile, ni au bord extérieur de la mosaïque";
    }
    EXPECT_LT(extent.top(), 2.0) << "la couture traverse toute la hauteur";
    EXPECT_GT(extent.bottom(), 47.0);
}

// Jonction en T (0 à gauche, 1 en haut à droite, 2 en bas à droite) : chaque couture est tracée une seule fois,
// sur la limite entre les pixels (x = 10 ou y = 10), sans le demi-pixel de décalage de l'ancien tracé.
TEST(PipelineResultsTest, SeamLinesTraceEachBoundaryOnceOnPixelEdges) {
    constexpr int SIDE = 20;
    constexpr int HALF = 10;
    constexpr int LAST = SIDE - 1;
    const std::vector<DataNs::TileTerritory> territories = {
        {0, {{{0, 0}, {HALF - 1, 0}, {HALF - 1, LAST}, {0, LAST}}}, {{}}},
        {1, {{{HALF, 0}, {LAST, 0}, {LAST, HALF - 1}, {HALF, HALF - 1}}}, {{}}},
        {2, {{{HALF, HALF}, {LAST, HALF}, {LAST, LAST}, {HALF, LAST}}}, {{}}}};
    const SeamLines seams = FrontendNs::buildSeamLines(territories, QSize(SIDE, SIDE), 1.0);
    ASSERT_FALSE(seams.isEmpty());
    for (const QPolygonF &line : seams.lines)
        for (const QPointF &point : line)
            EXPECT_TRUE(point.x() == HALF || point.y() == HALF) << point.x() << ", " << point.y();
    // Verticale sur toute la hauteur (20) et horizontale sur la moitié droite (10).
    EXPECT_DOUBLE_EQ(seamLength(seams), SIDE + HALF);
}

// Frontière en escalier (diagonale) : l'ancien tracé faisait le tour d'une bande de deux pixels, vue comme une couture
// double. Tracée une fois, elle mesure entre la diagonale (~1,41 × SIDE) et l'escalier (2 × SIDE).
TEST(PipelineResultsTest, DiagonalSeamIsNotTracedTwice) {
    constexpr int SIDE = 100;
    constexpr int LAST = SIDE - 1;
    constexpr double STAIRCASE_LENGTH = 2.0 * SIDE;
    const std::vector<DataNs::TileTerritory> territories = {
        {0, {{{0, 0}, {LAST, LAST}, {0, LAST}}}, {{}}},
        {1, {{{1, 0}, {LAST, 0}, {LAST, LAST - 1}}}, {{}}}};
    const SeamLines seams = FrontendNs::buildSeamLines(territories, QSize(SIDE, SIDE), 1.0);
    ASSERT_FALSE(seams.isEmpty());
    EXPECT_GT(seamLength(seams), SIDE);
    EXPECT_LE(seamLength(seams), STAIRCASE_LENGTH);
}

// Frontière avec créneau à petite échelle d'aperçu : la couture garde la géométrie exacte sans raccourci diagonal.
TEST(PipelineResultsTest, SeamLinesPreserveNotchesAtReducedPreviewScale) {
    constexpr double SCALE = 0.1;
    const std::vector<DataNs::TileTerritory> territories = {
        {0, {{{0, 0}, {99, 0}, {99, 39}, {109, 39}, {109, 59}, {99, 59}, {99, 99}, {0, 99}}}, {{}}},
        {1, {{{100, 0}, {199, 0}, {199, 99}, {100, 99}, {100, 60}, {110, 60}, {110, 40}, {100, 40}}}, {{}}}};
    const SeamLines seams = FrontendNs::buildSeamLines(territories, QSize(20, 10), SCALE);
    ASSERT_EQ(seams.lines.size(), 1);
    EXPECT_EQ(seams.lines.at(0).size(), 6);
    EXPECT_NEAR(seamLength(seams), (100.0 + 20.0) * SCALE, 1e-6);
}

// Frontières de blocs de 512 px (Dijkstra) : deux blocs d'une même tuile ne créent pas de couture interne,
// tandis qu'une couture exactement sur x = 512 ou y = 512 entre deux tuiles différentes est bien détectée.
TEST(PipelineResultsTest, SeamLinesCrossBlockBoundaryWithoutSplittingSameTile) {
    constexpr int BLOCK = DataNs::BLOCK_SIZE;
    constexpr int DOUBLE_BLOCK = 2 * BLOCK;
    const std::vector<DataNs::TileTerritory> territories = {
        {0,
         {{{0, 0}, {BLOCK - 1, 0}, {BLOCK - 1, BLOCK - 1}, {0, BLOCK - 1}},
          {{BLOCK, 0}, {DOUBLE_BLOCK - 1, 0}, {DOUBLE_BLOCK - 1, BLOCK - 1}, {BLOCK, BLOCK - 1}}},
         {{}, {}}},
        {1, {{{0, BLOCK}, {BLOCK - 1, BLOCK}, {BLOCK - 1, DOUBLE_BLOCK - 1}, {0, DOUBLE_BLOCK - 1}}}, {{}}},
        {2, {{{BLOCK, BLOCK}, {DOUBLE_BLOCK - 1, BLOCK}, {DOUBLE_BLOCK - 1, DOUBLE_BLOCK - 1}, {BLOCK, DOUBLE_BLOCK - 1}}}, {{}}}};
    const SeamLines seams = FrontendNs::buildSeamLines(territories, QSize(DOUBLE_BLOCK, DOUBLE_BLOCK), 1.0);
    ASSERT_FALSE(seams.isEmpty());
    for (const QPolygonF &line : seams.lines)
        for (const QPointF &point : line)
            EXPECT_GE(point.y(), static_cast<double>(BLOCK)) << "aucune couture interne entre deux blocs de la tuile 0";
    EXPECT_DOUBLE_EQ(seamLength(seams), static_cast<double>(DOUBLE_BLOCK + BLOCK));
}

// Toutes les tuiles, avec leur case de grille : la vue Alignement les place toutes.
TEST(PipelineResultsTest, ResultTilesKeepIdsSizesAndGridCells) {
    DataNs::TileList tiles = makeTiles();
    tiles[2]->setGridPosition(1, 0);
    const auto resultTiles = FrontendNs::buildResultTiles(tiles);
    ASSERT_EQ(resultTiles.size(), 3);
    EXPECT_EQ(resultTiles.at(2).id, 2);
    EXPECT_EQ(resultTiles.at(2).row, 1);
    EXPECT_EQ(resultTiles.at(2).column, 0);
    EXPECT_EQ(resultTiles.at(2).size, QSize(TILE_WIDTH, TILE_HEIGHT));
    EXPECT_EQ(resultTiles.at(2).name, QStringLiteral("photo_2"));
}

// Les positions absolues et territoires sont ramenés dans le repère de l'aperçu, trous compris.
TEST(PipelineResultsTest, AttachMosaicPositionsAndTerritoriesMapsTilesToPreviewFrame) {
    constexpr double PREVIEW_SCALE = 0.5;
    constexpr double NEGATIVE_X = -100.0;
    constexpr double POSITIVE_X = 220.0;
    constexpr double POSITIVE_Y = 40.0;
    constexpr int OUTER_SIZE = 200;
    constexpr int HOLE_MIN = 60;
    constexpr int HOLE_MAX = 140;
    constexpr double INSIDE_X = 20.0;
    constexpr double HOLE_CENTER_X = 50.0;

    auto resultTiles = FrontendNs::buildResultTiles(makeTiles());
    const std::vector<DataNs::TilePositionData> positions = {
        {0, {NEGATIVE_X, 0.0}, 0.0},
        {1, {POSITIVE_X, POSITIVE_Y}, 0.0},
        {2, {0.0, 0.0}, 0.0},
    };
    FrontendNs::attachMosaicPositions(resultTiles, positions, PREVIEW_SCALE);
    EXPECT_DOUBLE_EQ(resultTiles.at(0).mosaicRect.left(), 0.0);
    EXPECT_DOUBLE_EQ(resultTiles.at(0).mosaicRect.width(), TILE_WIDTH * PREVIEW_SCALE);
    EXPECT_DOUBLE_EQ(resultTiles.at(1).mosaicRect.left(), (POSITIVE_X - NEGATIVE_X) * PREVIEW_SCALE);
    EXPECT_DOUBLE_EQ(resultTiles.at(1).mosaicRect.top(), POSITIVE_Y * PREVIEW_SCALE);

    const std::vector<DataNs::TileTerritory> territories = {
        {0,
         {{{0, 0}, {OUTER_SIZE, 0}, {OUTER_SIZE, OUTER_SIZE}, {0, OUTER_SIZE}}},
         {{{{HOLE_MIN, HOLE_MIN}, {HOLE_MAX, HOLE_MIN}, {HOLE_MAX, HOLE_MAX}, {HOLE_MIN, HOLE_MAX}}}}}};
    FrontendNs::attachTileTerritories(resultTiles, territories, PREVIEW_SCALE);
    EXPECT_TRUE(resultTiles.at(0).hasTerritory);
    EXPECT_TRUE(resultTiles.at(0).territoryClip.contains(QPointF(INSIDE_X, INSIDE_X)));
    EXPECT_FALSE(resultTiles.at(0).territoryClip.contains(QPointF(HOLE_CENTER_X, HOLE_CENTER_X)));
    EXPECT_TRUE(resultTiles.at(1).hasTerritory);
    EXPECT_TRUE(resultTiles.at(1).territoryClip.isEmpty());
}

// La zone estimée par overlap-estimation est recopiée dans la paire, même en échec : on voit où elle a été cherchée.
TEST(PipelineResultsTest, OverlapEstimateIsAttachedToItsPair) {
    auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, POINT_COUNT)},
                                            {phaseCorrelationResult("fiable")}, {});
    DataNs::PairOverlapEstimate estimate;
    estimate.tileIdA = 0;
    estimate.tileIdB = 2;
    estimate.commonAreaInA = cv::Rect(0, 240, TILE_WIDTH, 60);
    estimate.commonAreaInB = cv::Rect(0, 0, TILE_WIDTH, 60);
    estimate.estimate.translationBInA = cv::Point2d(0.0, 240.0);
    FrontendNs::attachOverlapEstimates(pairs, {estimate});
    EXPECT_TRUE(pairs.at(0).overlapInA.isNull());
    EXPECT_EQ(pairs.at(1).overlapInA, QRect(0, 240, TILE_WIDTH, 60));
    EXPECT_EQ(pairs.at(1).overlapInB, QRect(0, 0, TILE_WIDTH, 60));
    EXPECT_DOUBLE_EQ(pairs.at(1).dy, 240.0) << "point de départ de la correction manuelle d'une paire en échec";
}

// Texte de l'onglet Paire : état en un mot, raison du calcul reformulée en clair avec l'action attendue, détails
// techniques (raison brute, NCC) pour l'infobulle.
TEST(PipelineResultsTest, OperatorTextExplainsAFailedPairInPlainFrench) {
    FrontendUtils::PairAlignmentInfo pair;
    pair.status = PairStatus::Failed;
    pair.statusReason = QStringLiteral("ambiguous correlation peak within the rail margin (peak / second peak ratio 1.43)");
    const PairOperatorText text = FrontendNs::describePairForOperator(pair);
    EXPECT_EQ(text.state, QObject::tr("Échec"));
    EXPECT_TRUE(text.explanation.contains(QStringLiteral("peu texturée")));
    EXPECT_TRUE(text.explanation.contains(QStringLiteral("Corriger")));
    EXPECT_TRUE(text.details.contains(QStringLiteral("ambiguous correlation peak"))) << "raison brute en infobulle";
}

TEST(PipelineResultsTest, OperatorTextAsksToCheckADubiousPair) {
    const auto pairs = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, 2)}, {}, {});
    const PairOperatorText text = FrontendNs::describePairForOperator(pairs.at(0));
    EXPECT_EQ(text.state, QObject::tr("À vérifier"));
    EXPECT_TRUE(text.explanation.contains(QStringLiteral("Peu de points")));
    EXPECT_TRUE(text.details.contains(QStringLiteral("NCC")));
}

TEST(PipelineResultsTest, OperatorTextForReliableAndCorrectedPairs) {
    const auto reliable = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, POINT_COUNT)},
                                                     {phaseCorrelationResult("fiable")}, {});
    EXPECT_EQ(FrontendNs::describePairForOperator(reliable.at(0)).state, QObject::tr("Fiable"));
    const nlohmann::json manualResult = {{"correctedPairs", {{{"idA", 0}, {"idB", 1}, {"added", false}}}}};
    const auto corrected = FrontendNs::buildPairInfos(makeTiles(), {makePair(0, 1, 1)}, {manualResult}, {});
    const PairOperatorText text = FrontendNs::describePairForOperator(corrected.at(0));
    EXPECT_EQ(text.state, QObject::tr("Validée"));
    EXPECT_TRUE(text.explanation.contains(QStringLiteral("à la main")));
}

TEST(PipelineResultsTest, NoTerritoryGivesNoOverlay) {
    EXPECT_TRUE(FrontendNs::buildSeamLines({}, QSize(100, 50), 0.5).isEmpty());
}

}   // namespace
