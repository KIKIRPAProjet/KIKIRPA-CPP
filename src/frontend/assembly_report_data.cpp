#include "assembly_report.h"
#include "core/data/algorithm_types.h"
#include "core/data/mosaic_corners.h"
#include "core/data/tile.h"
#include "core/io/file_fingerprint.h"
#include "core/io/unicode_path.h"
#include "core/pipeline/pipeline.h"
#include "core/pipeline/pipeline_builder.h"
#include "core/pipeline/run_state.h"
#include "core/step/data_store.h"
#include "core/step/step.h"
#include <QDateTime>
#include <QString>
#include <QtCore/qnamespace.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <memory>
#include <nlohmann/json.hpp>

#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>
#include <string>
#include <vector>

namespace {
using Json = nlohmann::json; // NOLINT(misc-include-cleaner) -- Alias supplied by json.hpp.
Json collectTiles(const StepNs::DataStoreClass &store) {
    Json result = Json::array();
    if (store.has("tiles")) {
        const auto &tiles = store.get<DataNs::TileList>("tiles");

        for (const auto &tile : tiles) {
            const auto &level = tile->getLevel(0);
            result.push_back({{"id", tile->getId()},
                              {"source", IONs::pathToUtf8(tile->getSource())},
                              {"row", tile->getGridRow()},
                              {"column", tile->getGridColumn()},
                              {"width", level.width},
                              {"height", level.height}});
        }
    }
    return result;
}

Json collectPositions(const StepNs::DataStoreClass &store) {
    Json result = nullptr;
    if (store.has("positions")) {
        result = Json::array();

        const auto &positions = store.get<std::vector<DataNs::TilePositionData>>("positions");

        for (const auto &position : positions) {
            result.push_back({{"tileId", position.tileId},
                              {"x", position.position.x},
                              {"y", position.position.y},
                              {"rotationRadians", position.rotationRadians}});
        }
    }
    return result;
}

const char *directionName(DataNs::Direction direction) {
    switch (direction) {
    case DataNs::Direction::Right:
        return "Right";
    case DataNs::Direction::Bottom:
        return "Bottom";
    case DataNs::Direction::Left:
        return "Left";
    case DataNs::Direction::Top:
        return "Top";
    }
    return "unknown";
}

Json collectOverlaps(const StepNs::DataStoreClass &store) {
    if (!store.has("overlapEstimates"))
        return nullptr;
    Json result = Json::array();
    for (const auto &pair : store.get<DataNs::OverlapEstimates>("overlapEstimates")) {
        result.push_back({{"idA", pair.tileIdA},
                          {"idB", pair.tileIdB},
                          {"direction", directionName(pair.direction)},
                          {"percent", 100.0 * pair.estimate.overlapFraction},
                          {"dx", pair.estimate.translationBInA.x},
                          {"dy", pair.estimate.translationBInA.y},
                          {"peakRatio", pair.estimate.peakRatio}});
    }
    return result;
}

Json collectIntensity(const StepNs::DataStoreClass &store) {
    Json result = nullptr;
    if (store.has("intensityCorrection")) {
        const auto &correction = store.get<DataNs::IntensityCorrection>("intensityCorrection");

        result = {{"tileGains", correction.tileGains},
                  {"fieldStrength", correction.fieldStrength},
                  {"isolatedTileIndices", correction.isolatedTileIndices}};
    }
    return result;
}

Json collectMosaic(const StepNs::DataStoreClass &store) {
    Json result = nullptr;
    if (store.has("mosaic")) {
        const auto &mosaic = store.get<DataNs::Mosaic>("mosaic");

        result = {{"sourceFile", IONs::pathToUtf8(mosaic.imagePath)},
                  {"fingerprint", IONs::computeFileFingerprint(mosaic.imagePath)},
                  {"width", mosaic.canvasSize.width},
                  {"height", mosaic.canvasSize.height}};
    }
    return result;
}

Json contourJson(const std::vector<cv::Point> &contour) {
    Json points = Json::array();
    for (const auto &point : contour)
        points.push_back({point.x, point.y});
    return points;
}

double contourArea(const std::vector<cv::Point> &contour) {
    return contour.size() >= 3 ? std::abs(cv::contourArea(contour)) : 0.0;
}

Json territoryJson(const DataNs::TileTerritory &territory, int tileId) {
    Json contours = Json::array();
    double area = 0.0;
    std::size_t holeCount = 0;
    for (std::size_t index = 0; index < territory.polygons.size(); ++index) {
        const auto &polygon = territory.polygons[index];
        area += contourArea(polygon);
        Json holes = Json::array();
        if (index < territory.holes.size()) {
            for (const auto &hole : territory.holes[index]) {
                holes.push_back(contourJson(hole));
                ++holeCount;
                area -= contourArea(hole);
            }
        }
        contours.push_back({{"outer", contourJson(polygon)}, {"holes", holes}});
    }
    return {{"tileId", tileId},
            {"polygonCount", territory.polygons.size()},
            {"holeCount", holeCount},
            {"geometricArea", std::max(0.0, area)},
            {"contours", contours}};
}

Json collectTerritories(const StepNs::DataStoreClass &store) {
    if (!store.has("territories") || !store.has("tiles"))
        return nullptr;
    const auto &tiles = store.get<DataNs::TileList>("tiles");
    Json result = Json::array();
    for (const auto &territory : store.get<std::vector<DataNs::TileTerritory>>("territories")) {
        if (territory.tileIndex < 0 || static_cast<std::size_t>(territory.tileIndex) >= tiles.size())
            continue;
        result.push_back(territoryJson(territory, tiles.at(static_cast<std::size_t>(territory.tileIndex))->getId()));
    }
    return result;
}

Json collectPlacements(const StepNs::DataStoreClass &store) {
    if (!store.has("positions") || !store.has("mosaic"))
        return nullptr;
    const auto &positions = store.get<std::vector<DataNs::TilePositionData>>("positions");
    std::vector<cv::Point2d> raw;
    raw.reserve(positions.size());
    for (const auto &position : positions)
        raw.push_back(position.position);
    const auto corners = DataNs::computeMosaicCorners(raw);
    Json result = Json::array();
    for (std::size_t index = 0; index < positions.size(); ++index) {
        result.push_back({{"tileId", positions[index].tileId}, {"x", corners[index].x}, {"y", corners[index].y}});
    }
    return result;
}

Json collectSteps(const PipelineNs::PipelineClass &pipeline) {
    Json steps = Json::array();
    for (const auto &step : pipeline.getSteps()) {
        steps.push_back({{"configuration", step->getConfigJson()}, {"result", step->getResult()}});
    }
    return steps;
}
} // namespace

namespace FrontendNs {
QString captureAssemblyReport(const PipelineNs::PipelineClass &pipeline) {
    const auto &store = pipeline.getDataStore();
    const Json report = {{"schemaVersion", 1},
                         {"capturedAtUtc", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs).toStdString()},
                         {"configuration", pipeline.exportConfig()},
                         {"completedSteps", pipeline.getRunState().completedSteps},
                         {"steps", collectSteps(pipeline)},
                         {"tiles", collectTiles(store)},
                         {"positions", collectPositions(store)},
                         {"mosaicPlacements", collectPlacements(store)},
                         {"overlapEstimates", collectOverlaps(store)},
                         {"intensityCorrection", collectIntensity(store)},
                         {"mosaic", collectMosaic(store)},
                         {"territories", collectTerritories(store)}};
    return QString::fromStdString(report.dump());
}

AssemblyReportMatch matchAssemblyReport(const QString& snapshotJson, const QString& mosaicPath,
                                        const QString& scriptJson) {
    if (snapshotJson.isEmpty() || mosaicPath.isEmpty()) return AssemblyReportMatch::Unverified;
    try {
        const Json report = Json::parse(snapshotJson.toStdString());
        if (!report.is_object() || report.value("schemaVersion", 0) != 1) return AssemblyReportMatch::Unverified;
        const auto fingerprint = IONs::computeFileFingerprint(IONs::pathFromUtf8(mosaicPath.toStdString()));
        if (!fingerprint.value("exists", false)) return AssemblyReportMatch::Unverified;
        if (report.at("mosaic").at("fingerprint") != fingerprint) return AssemblyReportMatch::Mismatch;
        if (!scriptJson.isEmpty()) {
            const auto pipeline = PipelineNs::buildPipeline(Json::parse(scriptJson.toStdString()));
            if (report.at("configuration") != pipeline.exportConfig()) return AssemblyReportMatch::Mismatch;
        }
        return AssemblyReportMatch::Match;
    } catch (const std::exception&) {
        return AssemblyReportMatch::Unverified;
    }
}
} // namespace FrontendNs
