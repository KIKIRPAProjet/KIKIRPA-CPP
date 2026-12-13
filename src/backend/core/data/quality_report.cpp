// src/backend/core/data/quality_report.cpp
#include "core/data/quality_report.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/types.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace DataNs {

    namespace {

        using Json = nlohmann::json;

        constexpr std::size_t BOX_VALUE_COUNT = 4;   // x, y, largeur, hauteur

        std::string statusToString(QualityStatus status) {
            switch (status) {
                case QualityStatus::Completed: return "completed";
                case QualityStatus::Failed: return "failed";
                case QualityStatus::NotComputed: break;
            }
            return "not_computed";
        }

        QualityStatus statusFromString(const std::string& text) {
            if (text == "completed") return QualityStatus::Completed;
            if (text == "failed") return QualityStatus::Failed;
            return QualityStatus::NotComputed;
        }

        cv::Point2d pointFromJson(const Json& json) {
            return {json.value("x", -1.0), json.value("y", -1.0)};
        }

        // Objet d'un critère : { verdict, measured } complété par l'appelant.
        Json criterionJson(QualityVerdict verdict, bool measured) {
            return {{"verdict", verdictToString(verdict)}, {"measured", measured}};
        }

        // Lit verdict et measured d'un critère ; un critère absent reste « à vérifier », non mesuré.
        const Json* readCriterion(const Json& json, const char* name, QualityVerdict& verdict, bool& measured) {
            if (!json.contains(name) || !json.at(name).is_object()) return nullptr;
            const Json& criterion = json.at(name);
            verdict = verdictFromString(criterion.value("verdict", std::string()));
            measured = criterion.value("measured", false);
            return &criterion;
        }

        Json holesToJson(const std::vector<HoleIssue>& holes) {
            Json array = Json::array();
            for (const HoleIssue& hole : holes) {
                array.push_back({{"x", hole.center.x}, {"y", hole.center.y},
                                 {"box", {hole.boundingBox.x, hole.boundingBox.y,
                                          hole.boundingBox.width, hole.boundingBox.height}},
                                 {"pixels", hole.pixelCount}});
            }
            return array;
        }

        Json seamsToJson(const std::vector<SeamIssue>& seams) {
            Json array = Json::array();
            for (const SeamIssue& seam : seams) {
                array.push_back({{"tileIdA", seam.tileIdA}, {"tileIdB", seam.tileIdB},
                                 {"x", seam.center.x}, {"y", seam.center.y},
                                 {"meanIntensityDiff", seam.meanIntensityDiff}, {"gradientDiff", seam.gradientDiff}});
            }
            return array;
        }

        Json positioningToJson(const QualityReport& report) {
            Json rejected = Json::array();
            for (const RejectedPairIssue& pair : report.rejectedPairs)
                rejected.push_back({{"tileIdA", pair.tileIdA}, {"tileIdB", pair.tileIdB},
                                    {"x", pair.center.x}, {"y", pair.center.y}});
            Json isolated = Json::array();
            for (const IsolatedTileIssue& tile : report.isolatedTiles)
                isolated.push_back({{"tileId", tile.tileId}, {"x", tile.center.x}, {"y", tile.center.y}});

            Json positioning = criterionJson(report.positioningVerdict, report.positioningMeasured);
            positioning["medianResidualPx"] = report.medianResidualPx;
            positioning["maxResidualPx"] = report.maxResidualPx;
            positioning["rejectedPairs"] = std::move(rejected);
            positioning["isolatedTiles"] = std::move(isolated);
            return positioning;
        }

        void readCoverage(const Json& json, QualityReport& report) {
            const Json* coverage = readCriterion(json, "coverage", report.coverageVerdict, report.coverageMeasured);
            if (coverage == nullptr) return;
            report.validCoveragePercent = coverage->value("validPercent", 0.0);
            if (!coverage->contains("holes") || !coverage->at("holes").is_array()) return;
            for (const Json& holeJson : coverage->at("holes")) {
                HoleIssue hole;
                hole.center = pointFromJson(holeJson);
                hole.pixelCount = holeJson.value("pixels", std::int64_t{0});
                if (holeJson.contains("box") && holeJson.at("box").is_array() &&
                    holeJson.at("box").size() == BOX_VALUE_COUNT) {
                    const Json& box = holeJson.at("box");
                    hole.boundingBox = {box.at(0).get<int>(), box.at(1).get<int>(), box.at(2).get<int>(),
                                        box.at(3).get<int>()};
                }
                report.holes.push_back(hole);
            }
        }

        void readPositioning(const Json& json, QualityReport& report) {
            const Json* positioning =
                readCriterion(json, "positioning", report.positioningVerdict, report.positioningMeasured);
            if (positioning == nullptr) return;
            report.medianResidualPx = positioning->value("medianResidualPx", 0.0);
            report.maxResidualPx = positioning->value("maxResidualPx", 0.0);
            if (positioning->contains("rejectedPairs") && positioning->at("rejectedPairs").is_array()) {
                for (const Json& pair : positioning->at("rejectedPairs"))
                    report.rejectedPairs.push_back({pair.value("tileIdA", 0), pair.value("tileIdB", 0),
                                                    pointFromJson(pair)});
            }
            if (positioning->contains("isolatedTiles") && positioning->at("isolatedTiles").is_array()) {
                for (const Json& tile : positioning->at("isolatedTiles"))
                    report.isolatedTiles.push_back({tile.value("tileId", 0), pointFromJson(tile)});
            }
        }

        void readSeams(const Json& json, QualityReport& report) {
            const Json* seams = readCriterion(json, "seams", report.seamVerdict, report.seamsMeasured);
            if (seams == nullptr || !seams->contains("problematicSeams") || !seams->at("problematicSeams").is_array())
                return;
            for (const Json& seam : seams->at("problematicSeams")) {
                report.problematicSeams.push_back({seam.value("tileIdA", 0), seam.value("tileIdB", 0),
                                                   pointFromJson(seam), seam.value("meanIntensityDiff", 0.0),
                                                   seam.value("gradientDiff", 0.0)});
            }
        }

    }

    QualityVerdict worstVerdict(QualityVerdict first, QualityVerdict second) {
        return static_cast<std::uint8_t>(first) >= static_cast<std::uint8_t>(second) ? first : second;
    }

    std::string verdictToString(QualityVerdict verdict) {
        switch (verdict) {
            case QualityVerdict::Ok: return "ok";
            case QualityVerdict::Failed: return "echec";
            case QualityVerdict::ToCheck: break;
        }
        return "a_verifier";
    }

    QualityVerdict verdictFromString(const std::string& text) {
        if (text == "ok") return QualityVerdict::Ok;
        if (text == "echec") return QualityVerdict::Failed;
        return QualityVerdict::ToCheck;
    }

    nlohmann::json qualityReportToJson(const QualityReport& report) {
        Json coverage = criterionJson(report.coverageVerdict, report.coverageMeasured);
        coverage["validPercent"] = report.validCoveragePercent;
        coverage["holes"] = holesToJson(report.holes);
        Json seams = criterionJson(report.seamVerdict, report.seamsMeasured);
        seams["problematicSeams"] = seamsToJson(report.problematicSeams);
        Json saturation = criterionJson(report.saturationVerdict, report.saturationMeasured);
        saturation["clippedRate"] = report.clippedPixelRate;
        return {{"status", statusToString(report.status)},
                {"overallVerdict", verdictToString(report.overallVerdict)},
                {"coverage", std::move(coverage)},
                {"positioning", positioningToJson(report)},
                {"seams", std::move(seams)},
                {"saturation", std::move(saturation)}};
    }

    QualityReport qualityReportFromJson(const nlohmann::json& json) {
        QualityReport report;
        if (!json.is_object()) return report;
        report.status = statusFromString(json.value("status", std::string()));
        report.overallVerdict = verdictFromString(json.value("overallVerdict", std::string()));
        readCoverage(json, report);
        readPositioning(json, report);
        readSeams(json, report);
        const Json* saturation =
            readCriterion(json, "saturation", report.saturationVerdict, report.saturationMeasured);
        if (saturation != nullptr) report.clippedPixelRate = saturation->value("clippedRate", 0.0);
        return report;
    }

}
