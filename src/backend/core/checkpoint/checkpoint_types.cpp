// src/backend/core/checkpoint/checkpoint_types.cpp
#include "core/checkpoint/checkpoint_types.h"

#include "core/checkpoint/checkpoint.h"
#include "core/data/algorithm_types.h"
#include "core/data/exported_image.h"
#include "core/data/tile.h"
#include "core/io/file_replacement.h"
#include "core/io/unicode_path.h"
#include "core/step/data_store.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace CheckpointNs {

    using Json = nlohmann::json;
    namespace fs = std::filesystem;

    namespace {

        // Supprime le temporaire en sortie de portée (y compris sur exception) tant que le remplacement n'a pas réussi.
        struct TemporaryFileGuard {
            fs::path path;
            bool committed = false;

            ~TemporaryFileGuard() {
                if (!committed && !path.empty()) {
                    std::error_code removeError;
                    fs::remove(path, removeError);
                }
            }
        };

        // Écrit `value` dans <directory>/<key>.json : une sortie du DataStoreClass = un fichier, nommé d'après sa clé.
        // Écriture en flux direct dans un temporaire puis remplacement atomique (évite un dump() géant en RAM et les
        // fichiers tronqués).
        void writeJson(const fs::path& directory, const std::string& key, const Json& value) {
            const fs::path targetPath = directory / (key + ".json");
            TemporaryFileGuard temporaryFile{IONs::makeTemporaryPath(targetPath)};
            {
                std::ofstream output(temporaryFile.path, std::ios::binary);
                output << value;
                output.close();
                if (!output) throw std::runtime_error("cannot write " + IONs::pathToUtf8(targetPath));
            }
            std::string replaceError;
            if (!IONs::replaceFile(temporaryFile.path, targetPath, replaceError))
                throw std::runtime_error("cannot write " + IONs::pathToUtf8(targetPath) + ": " + replaceError);
            temporaryFile.committed = true;
        }

        // Lit <directory>/<key>.json. Lève std::runtime_error s'il est absent.
        Json readJson(const fs::path& directory, const std::string& key) {
            std::ifstream input(directory / (key + ".json"), std::ios::binary);
            if (!input) throw std::runtime_error("missing " + IONs::pathToUtf8(directory / (key + ".json")));
            return Json::parse(input);
        }

        // Un point devient le tableau JSON [x, y].
        Json point(const cv::Point2f& coordinates) { return {coordinates.x, coordinates.y}; }
        Json point(const cv::Point2d& coordinates) { return {coordinates.x, coordinates.y}; }
        Json point(const cv::Point& coordinates) { return {coordinates.x, coordinates.y}; }

        // Une ligne brisée devient un tableau de points.
        Json polyline(const std::vector<cv::Point>& vertices) {
            Json verticesJson = Json::array();
            for (const auto& vertex : vertices) verticesJson.push_back(point(vertex));
            return verticesJson;
        }

        // Inverse de polyline.
        std::vector<cv::Point> readPolyline(const Json& verticesJson) {
            std::vector<cv::Point> vertices;
            for (const Json& vertexJson : verticesJson) vertices.emplace_back(vertexJson.at(0).get<int>(), vertexJson.at(1).get<int>());
            return vertices;
        }

        // Direction -> texte du JSON.
        const char* directionName(DataNs::Direction direction) {
            switch (direction) {
            case DataNs::Direction::Top: return "top";
            case DataNs::Direction::Bottom: return "bottom";
            case DataNs::Direction::Left: return "left";
            case DataNs::Direction::Right: return "right";
            }
            return "right";
        }

        // Texte du JSON -> Direction. Lève std::runtime_error pour un texte inconnu.
        DataNs::Direction readDirection(const std::string& name) {
            if (name == "top") return DataNs::Direction::Top;
            if (name == "bottom") return DataNs::Direction::Bottom;
            if (name == "left") return DataNs::Direction::Left;
            if (name == "right") return DataNs::Direction::Right;
            throw std::runtime_error("unknown direction '" + name + "'");
        }

        // Identifiant d'une voisine pour le JSON, ou -1 si elle n'existe pas.
        int neighbourId(const DataNs::TileClass* neighbour) { return neighbour ? neighbour->getId() : -1; }

        // Sauvegarde du type "Tiles" (TileList), une entrée par tuile :
        // { id, source, row, column, tiff, width, height, type, left, right, top, bottom }.
        // Seules les fiches sont écrites, jamais les pixels. width/height sont ceux de la pleine résolution (les autres
        // niveaux se recalculent au chargement) ; row/column = case dans la grille ; les voisines sont écrites par identifiant.
        void saveTiles(const StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            Json tilesJson = Json::array();
            for (const auto& tile : dataStore.get<DataNs::TileList>(key)) {
                const DataNs::Level& fullResolutionLevel = tile->getLevel(0);
                tilesJson.push_back({{"id", tile->getId()}, {"source", IONs::pathToUtf8(tile->getSource())},
                                    {"row", tile->getGridRow()}, {"column", tile->getGridColumn()}, {"tiff", IONs::pathToUtf8(tile->getTiff())},
                                    {"width", fullResolutionLevel.width}, {"height", fullResolutionLevel.height}, {"type", tile->getType()},
                                    {"left", neighbourId(tile->getLeft())}, {"right", neighbourId(tile->getRight())},
                                    {"top", neighbourId(tile->getTop())}, {"bottom", neighbourId(tile->getBottom())},{"observedMaximum", tile->getObservedMaximum()},
                                    {"effectiveBitDepth", tile->getEffectiveBitDepth()}});
            }
            writeJson(directory, key, tilesJson);
        }

        // Chargement du type "Tiles". Deux passes : création de toutes les tuiles, puis liaison des voisines (qui peuvent venir
        // après dans la liste).
        void loadTiles(StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            const Json tilesJson = readJson(directory, key);
            DataNs::TileList tiles;
            std::map<int, DataNs::TileClass*> tileById;
            for (const Json& tileJson : tilesJson) {
                const fs::path tiffPath = fs::u8path(tileJson.at("tiff").get<std::string>());
                // Les pixels ne sont pas recopiés dans le checkpoint : le TIFF pyramidal doit toujours exister.
                if (!tiffPath.empty() && !fs::exists(tiffPath)) throw std::runtime_error("missing pyramidal TIFF " + IONs::pathToUtf8(tiffPath));
                tiles.push_back(std::make_shared<DataNs::TileClass>(tileJson.at("id").get<int>(), fs::u8path(tileJson.at("source").get<std::string>()),
                                                                    tiffPath, tileJson.at("width").get<int>(), tileJson.at("height").get<int>(),
                                                                    tileJson.at("type").get<int>()));
                tiles.back()->setGridPosition(tileJson.at("row").get<int>(), tileJson.at("column").get<int>());
                tiles.back()->setIntensityMetadata(
                    tileJson.value("observedMaximum", -1.0),
                    tileJson.value("effectiveBitDepth", 0));
                tileById[tiles.back()->getId()] = tiles.back().get();
            }
            // Deuxième passe : identifiant JSON -> pointeur vers la tuile (-1 ou inconnu -> pas de voisine).
            const auto findTile = [&](const Json& tileIdJson) -> DataNs::TileClass* {
                const auto entry = tileById.find(tileIdJson.get<int>());
                return entry == tileById.end() ? nullptr : entry->second;
            };
            for (size_t index = 0; index < tiles.size(); ++index) {
                const Json& tileJson = tilesJson.at(index);
                tiles[index]->setNeighbours(findTile(tileJson.at("left")), findTile(tileJson.at("right")), findTile(tileJson.at("top")), findTile(tileJson.at("bottom")));
            }
            dataStore.replace(key, std::move(tiles));
        }

        // Sauvegarde du type "PairMatches" (std::vector<PairMatches>), une entrée par paire : identifiants des tuiles, direction,
        // points appariés (pointsInA[i] <-> pointsInB[i]), scores de confiance, translation estimée et origine
        // ("source" : "automatic" ou "manual").
        void savePairMatches(const StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            Json pairsJson = Json::array();
            for (const DataNs::PairMatches& pair : dataStore.get<std::vector<DataNs::PairMatches>>(key)) {
                Json pointsInAJson = Json::array(), pointsInBJson = Json::array();
                for (const auto& matchPoint : pair.featureMatches.pointsInA) pointsInAJson.push_back(point(matchPoint));
                for (const auto& matchPoint : pair.featureMatches.pointsInB) pointsInBJson.push_back(point(matchPoint));
                pairsJson.push_back({{"tileIdA", pair.tileIdA}, {"tileIdB", pair.tileIdB}, {"direction", directionName(pair.direction)},
                                    {"pointsInA", std::move(pointsInAJson)}, {"pointsInB", std::move(pointsInBJson)}, {"confidenceScores", pair.featureMatches.confidenceScores},
                                    {"translationX", pair.featureMatches.translationX}, {"translationY", pair.featureMatches.translationY},
                                    {"confidence", pair.confidence},
                                    {"source", pair.source == DataNs::MatchSource::Manual ? "manual" : "automatic"}});
            }
            writeJson(directory, key, pairsJson);
        }

        // Chargement du type "PairMatches" : relit les champs écrits par savePairMatches. Un checkpoint écrit avant #327 n'a
        // pas de "source" : la paire est automatique.
        void loadPairMatches(StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            std::vector<DataNs::PairMatches> pairs;
            for (const Json& pairJson : readJson(directory, key)) {
                DataNs::PairMatches pair;
                pair.tileIdA = pairJson.at("tileIdA").get<int>();
                pair.tileIdB = pairJson.at("tileIdB").get<int>();
                pair.direction = readDirection(pairJson.at("direction").get<std::string>());
                for (const Json& pointJson : pairJson.at("pointsInA")) pair.featureMatches.pointsInA.emplace_back(pointJson.at(0).get<float>(), pointJson.at(1).get<float>());
                for (const Json& pointJson : pairJson.at("pointsInB")) pair.featureMatches.pointsInB.emplace_back(pointJson.at(0).get<float>(), pointJson.at(1).get<float>());
                pair.featureMatches.confidenceScores = pairJson.at("confidenceScores").get<std::vector<float>>();
                pair.featureMatches.translationX = pairJson.at("translationX").get<float>();
                pair.featureMatches.translationY = pairJson.at("translationY").get<float>();
                pair.confidence = pairJson.value("confidence", 1.0f);
                const std::string source = pairJson.value("source", std::string("automatic"));
                if (source != "automatic" && source != "manual") throw std::runtime_error("unknown pair source '" + source + "'");
                pair.source = source == "manual" ? DataNs::MatchSource::Manual : DataNs::MatchSource::Automatic;
                pairs.push_back(std::move(pair));
            }
            dataStore.replace(key, std::move(pairs));
        }

        // Sauvegarde du type "Positions" (std::vector<TilePositionData>), une entrée par tuile placée : { tileId, position: [x, y], rotationRadians },
        // tileId étant TileClass::getId().
        void savePositions(const StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            Json positionsJson = Json::array();
            for (const DataNs::TilePositionData& tilePosition : dataStore.get<std::vector<DataNs::TilePositionData>>(key))
                positionsJson.push_back({{"tileId", tilePosition.tileId}, {"position", point(tilePosition.position)}, {"rotationRadians", tilePosition.rotationRadians}});
            writeJson(directory, key, positionsJson);
        }

        // Chargement du type "Positions" : relit les champs écrits par savePositions.
        void loadPositions(StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            std::vector<DataNs::TilePositionData> positions;
            for (const Json& positionJson : readJson(directory, key))
                positions.push_back({positionJson.at("tileId").get<int>(),
                                    cv::Point2d(positionJson.at("position").at(0).get<double>(), positionJson.at("position").at(1).get<double>()),
                                    positionJson.at("rotationRadians").get<double>()});
            dataStore.replace(key, std::move(positions));
        }

        // Sauvegarde des chemins de couture dans le repère de la mosaïque.
        void saveSeamlines(const StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            Json seamlinesJson = Json::array();
            for (const DataNs::Seamline& seamline : dataStore.get<DataNs::Seamlines>(key)) {
                Json pointsJson = Json::array();
                for (const cv::Point2d& seamPoint : seamline.points) pointsJson.push_back(point(seamPoint));
                seamlinesJson.push_back({{"tileIdA", seamline.tileIdA}, {"tileIdB", seamline.tileIdB},
                                         {"direction", directionName(seamline.direction)}, {"points", std::move(pointsJson)}});
            }
            writeJson(directory, key, seamlinesJson);
        }

        void loadSeamlines(StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            DataNs::Seamlines seamlines;
            for (const Json& seamlineJson : readJson(directory, key)) {
                DataNs::Seamline seamline;
                seamline.tileIdA = seamlineJson.at("tileIdA").get<int>();
                seamline.tileIdB = seamlineJson.at("tileIdB").get<int>();
                seamline.direction = readDirection(seamlineJson.at("direction").get<std::string>());
                for (const Json& pointJson : seamlineJson.at("points"))
                    seamline.points.emplace_back(pointJson.at(0).get<double>(), pointJson.at(1).get<double>());
                seamlines.push_back(std::move(seamline));
            }
            dataStore.replace(key, std::move(seamlines));
        }

        std::string saveArtworkMask(const DataNs::TileTerritory& territory, const fs::path& directory,
                                    const std::string& key) {
            if (territory.artworkMask.empty()) return {};
            const std::string name = key + "_" + std::to_string(territory.tileIndex) + "_artwork.png";
            if (!IONs::writeImage(directory / name, territory.artworkMask))
                throw std::runtime_error("cannot save artwork mask: " + name);
            return name;
        }

        cv::Mat loadArtworkMask(const Json& territoryJson, const fs::path& directory) {
            const auto name = territoryJson.value("artworkMask", std::string{});
            if (name.empty()) return {};
            const auto path = IONs::pathFromUtf8(name);
            if (path.has_parent_path() || path.is_absolute()) throw std::runtime_error("invalid artwork mask path");
            cv::Mat mask = IONs::readImage(directory / path, cv::IMREAD_UNCHANGED);
            if (mask.empty() || mask.type() != CV_8UC1) throw std::runtime_error("invalid artwork mask: " + name);
            return mask;
        }

        // Sauvegarde du type "Territories" (std::vector<TileTerritory>), une entrée par tuile : { tileIndex, polygons, holes }.
        // polygons est une liste de lignes brisées ; holes[i] liste les trous du polygone i (même indexation que TileTerritory).
        void saveTerritories(const StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            Json territoriesJson = Json::array();
            for (const DataNs::TileTerritory& territory : dataStore.get<std::vector<DataNs::TileTerritory>>(key)) {
                Json polygonsJson = Json::array(), holesJson = Json::array();
                for (const auto& polygon : territory.polygons) polygonsJson.push_back(polyline(polygon));
                for (const auto& polygonHoles : territory.holes) {
                    Json polygonHolesJson = Json::array();
                    for (const auto& hole : polygonHoles) polygonHolesJson.push_back(polyline(hole));
                    holesJson.push_back(std::move(polygonHolesJson));
                }
                territoriesJson.push_back({{"tileIndex", territory.tileIndex}, {"polygons", std::move(polygonsJson)}, {"holes", std::move(holesJson)},
                                           {"artworkMask", saveArtworkMask(territory, directory, key)}});
            }
            writeJson(directory, key, territoriesJson);
        }

        // Chargement du type "Territories" : relit les champs écrits par saveTerritories.
        void loadTerritories(StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            std::vector<DataNs::TileTerritory> territories;
            for (const Json& territoryJson : readJson(directory, key)) {
                DataNs::TileTerritory territory;
                territory.tileIndex = territoryJson.at("tileIndex").get<int>();
                territory.artworkMask = loadArtworkMask(territoryJson, directory);
                for (const Json& polygonJson : territoryJson.at("polygons")) territory.polygons.push_back(readPolyline(polygonJson));
                for (const Json& polygonHolesJson : territoryJson.at("holes")) {
                    std::vector<std::vector<cv::Point>> polygonHoles;
                    for (const Json& holeJson : polygonHolesJson) polygonHoles.push_back(readPolyline(holeJson));
                    territory.holes.push_back(std::move(polygonHoles));
                }
                territories.push_back(std::move(territory));
            }
            dataStore.replace(key, std::move(territories));
        }

        void saveOverlapEstimates(const StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            Json estimatesJson = Json::array();
            for (const DataNs::PairOverlapEstimate& entry : dataStore.get<DataNs::OverlapEstimates>(key)) {
                estimatesJson.push_back({
                    {"tileIdA", entry.tileIdA}, {"tileIdB", entry.tileIdB}, {"direction", directionName(entry.direction)},
                    {"translationX", entry.estimate.translationBInA.x}, {"translationY", entry.estimate.translationBInA.y},
                    {"overlapFraction", entry.estimate.overlapFraction}, {"peakRatio", entry.estimate.peakRatio},
                    {"commonAreaInA", {entry.commonAreaInA.x, entry.commonAreaInA.y,
                                        entry.commonAreaInA.width, entry.commonAreaInA.height}},
                    {"commonAreaInB", {entry.commonAreaInB.x, entry.commonAreaInB.y,
                                        entry.commonAreaInB.width, entry.commonAreaInB.height}}
                });
            }
            writeJson(directory, key, estimatesJson);
        }

        void loadOverlapEstimates(StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            DataNs::OverlapEstimates estimates;
            for (const Json& entryJson : readJson(directory, key)) {
                DataNs::PairOverlapEstimate entry;
                entry.tileIdA = entryJson.at("tileIdA").get<int>();
                entry.tileIdB = entryJson.at("tileIdB").get<int>();
                entry.direction = readDirection(entryJson.at("direction").get<std::string>());
                entry.estimate.translationBInA = {entryJson.at("translationX").get<double>(),
                                                  entryJson.at("translationY").get<double>()};
                entry.estimate.overlapFraction = entryJson.at("overlapFraction").get<float>();
                // Rapport infini (test du second pic non fait) : nlohmann::json l'écrit null
                const Json& peakRatio = entryJson.at("peakRatio");
                entry.estimate.peakRatio =
                    peakRatio.is_null() ? std::numeric_limits<double>::infinity() : peakRatio.get<double>();
                const auto& areaA = entryJson.at("commonAreaInA");
                entry.commonAreaInA = {areaA.at(0).get<int>(), areaA.at(1).get<int>(),
                                       areaA.at(2).get<int>(), areaA.at(3).get<int>()};
                const auto& areaB = entryJson.at("commonAreaInB");
                entry.commonAreaInB = {areaB.at(0).get<int>(), areaB.at(1).get<int>(),
                                       areaB.at(2).get<int>(), areaB.at(3).get<int>()};
                estimates.push_back(entry);
            }
            dataStore.replace(key, std::move(estimates));
        }

        // Sauvegarde du type "IntensityCorrection" : { tileGains, fieldStrength, isolatedTileIndices,
        // disconnectedComponents }.
        void saveIntensityCorrection(const StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            const auto& correction = dataStore.get<DataNs::IntensityCorrection>(key);
            writeJson(directory, key, { {"tileGains", correction.tileGains}, {"fieldStrength", correction.fieldStrength},
                                       {"isolatedTileIndices", correction.isolatedTileIndices},
                                       {"disconnectedComponents", correction.disconnectedComponents} });
        }

        // Chargement du type "IntensityCorrection" : relit les champs écrits par saveIntensityCorrection.
        void loadIntensityCorrection(StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            const Json correctionJson = readJson(directory, key);
            DataNs::IntensityCorrection correction;
            correction.tileGains = correctionJson.at("tileGains").get<std::vector<double>>();
            correction.fieldStrength = correctionJson.at("fieldStrength").get<double>();
            correction.isolatedTileIndices = correctionJson.at("isolatedTileIndices").get<std::vector<int>>();
            if (correctionJson.contains("disconnectedComponents"))
                correction.disconnectedComponents = correctionJson.at("disconnectedComponents").get<std::vector<std::vector<int>>>();
            dataStore.replace(key, std::move(correction));
        }

        // Sauvegarde du type "Mosaic" : { imagePath, provenancePath, maskPath, canvasSize: [largeur, hauteur] }.
        // Seuls les chemins sont écrits ; les TIFF restent où l'assemblage les a écrits.
        void saveMosaic(const StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            const auto& mosaic = dataStore.get<DataNs::Mosaic>(key);
            writeJson(directory, key, {{"imagePath", IONs::pathToUtf8(mosaic.imagePath)},
                                       {"provenancePath", IONs::pathToUtf8(mosaic.provenancePath)},
                                       {"maskPath", IONs::pathToUtf8(mosaic.maskPath)},
                                       {"canvasSize", {mosaic.canvasSize.width, mosaic.canvasSize.height}}});
        }

        // Chargement du type "Mosaic" : relit les champs écrits par saveMosaic. L'existence des fichiers n'est pas
        // vérifiée ici : l'empreinte du step producteur (externalInputsFingerprint) périme déjà son checkpoint.
        void loadMosaic(StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            const Json mosaicJson = readJson(directory, key);
            DataNs::Mosaic mosaic;
            mosaic.imagePath = fs::u8path(mosaicJson.at("imagePath").get<std::string>());
            mosaic.provenancePath = fs::u8path(mosaicJson.at("provenancePath").get<std::string>());
            mosaic.maskPath = fs::u8path(mosaicJson.at("maskPath").get<std::string>());
            mosaic.canvasSize = {mosaicJson.at("canvasSize").at(0).get<int>(), mosaicJson.at("canvasSize").at(1).get<int>()};
            dataStore.replace(key, std::move(mosaic));
        }

        // Sauvegarde du type "ExportedImage" : { path, format, sourceFingerprint }. Le fichier lui-même reste où l'export
        // l'a écrit ; l'empreinte de l'export périme son checkpoint s'il disparaît ou change.
        void saveExportedImage(const StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            const auto& exported = dataStore.get<DataNs::ExportedImage>(key);
            writeJson(directory, key,
                      {{"path", IONs::pathToUtf8(exported.path)},
                       {"format", exported.format},
                       {"sourceFingerprint", exported.sourceFingerprint}});
        }

        void loadExportedImage(StepNs::DataStoreClass& dataStore, const std::string& key, const fs::path& directory) {
            const Json exportedJson = readJson(directory, key);
            DataNs::ExportedImage exported;
            exported.path = IONs::pathFromUtf8(exportedJson.at("path").get<std::string>());
            exported.format = exportedJson.at("format").get<std::string>();
            exported.sourceFingerprint = exportedJson.value("sourceFingerprint", std::string{});
            dataStore.replace(key, std::move(exported));
        }
    }

    // Un type de donnée du pipeline -> sa paire (sauvegarde, chargement).
    std::map<std::string, std::pair<CheckpointClass::Saver, CheckpointClass::Loader>> pipelineTypes() {
        return {
            {"Tiles", {saveTiles, loadTiles}},
            {"PairMatches", {savePairMatches, loadPairMatches}},
            {"Positions", {savePositions, loadPositions}},
            {"Seamlines", {saveSeamlines, loadSeamlines}},
            {"Territories", {saveTerritories, loadTerritories}},
            {"OverlapEstimates", {saveOverlapEstimates, loadOverlapEstimates}},
            {"IntensityCorrection", {saveIntensityCorrection, loadIntensityCorrection}},
            {"Mosaic", {saveMosaic, loadMosaic}},
            {"ExportedImage", {saveExportedImage, loadExportedImage}},
        };
    }

}
