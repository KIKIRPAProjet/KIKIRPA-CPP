// src/backend/steps/graph_cut_step.cpp
#include "steps/graph_cut_step.h"

#include "algorithms/seamline/graph_cut/graph_cut_seam_finder.h"
#include "algorithms/seamline/graph_cut/image_pretreatment.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/artwork_mask.h"
#include "core/data/tile.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/unicode_path.h"
#include "core/step/data_store.h"
#include "core/step/step.h"

#include <opencv2/core/mat.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace StepsNs {

    namespace {

        bool attachArtworkMasks(std::vector<DataNs::TileTerritory>& territories, const GraphCutInput& input,
                                const StepNs::DataStoreClass* store, StepNs::Json& result) {
            const auto* sourceTiles = store && store->has("tiles") ? &store->get<DataNs::TileList>("tiles") : nullptr;
            const int level = std::clamp(static_cast<int>(std::floor(-std::log2(input.scale))), 0, DataNs::LEVEL_COUNT - 1);
            for (auto& territory : territories) {
                const auto index = static_cast<std::size_t>(territory.tileIndex);
                if (index >= input.tilePaths.size()) {
                    result["error"] = "territory of an unknown tile index " + std::to_string(territory.tileIndex);
                    return false;
                }
                const auto cache = sourceTiles ? sourceTiles->at(index)->getTiff() : std::filesystem::path{};
                const cv::Mat reduced = IONs::readTileLevel(IONs::pathFromUtf8(input.tilePaths[index]), cache, level);
                if (reduced.empty()) {
                    result["error"] = "cannot read the artwork mask for tile " + std::to_string(index);
                    return false;
                }
                // Ce masque est indépendant des territoires modifiés par GraphCut, et reste consultable après reprise.
                territory.artworkMask = DataNs::computeArtworkMask(reduced);
            }
            return true;
        }

        // La carte de provenance réduite est sur 16 bits et réserve NO_TILE à « aucune tuile » : il reste NO_TILE - 1 tuiles possibles.
        constexpr std::size_t MAX_TILE_COUNT = static_cast<std::size_t>(GraphCutNs::NO_TILE) - 1;

        bool checkIntensityCorrection(const GraphCutInput& resolvedInput, StepNs::Json& result) {
            if (!resolvedInput.intensityCorrection)
                return true;
            const auto& correction = *resolvedInput.intensityCorrection;
            if (correction.tileGains.size() != resolvedInput.tilePaths.size()) {
                result["error"] = "Intensity correction gains count (" +
                                  std::to_string(correction.tileGains.size()) +
                                  ") doesn't match the number of tiles (" +
                                  std::to_string(resolvedInput.tilePaths.size()) + ")";
                return false;
            }
            if (!std::isfinite(correction.fieldStrength)) {
                result["error"] = "Intensity correction fieldStrength must be finite";
                return false;
            }
            for (double gain : correction.tileGains) {
                if (!std::isfinite(gain) || gain <= 0.0) {
                    result["error"] = "Intensity correction gains must be finite and greater than zero";
                    return false;
                }
            }
            return true;
        }

        // Contrôles : au moins une tuile, pas trop de tuiles, une position par tuile, facteur de réduction valide.
        // Renvoie false au premier problème, avec la cause dans result["error"].
        bool checkInputs(const GraphCutInput& resolvedInput, StepNs::Json& result) {
            if (resolvedInput.tilePaths.empty()) {
                result["error"] = "No tile provided for graph cut step";
                return false;
            }
            if (resolvedInput.tilePaths.size() > MAX_TILE_COUNT) {
                result["error"] = "Too many tiles provided for graph cut step (got " +
                                  std::to_string(resolvedInput.tilePaths.size()) + ", max " + std::to_string(MAX_TILE_COUNT) + ")";
                return false;
            }
            if (resolvedInput.positions.size() != resolvedInput.tilePaths.size()) {
                result["error"] = "The number of positions (" + std::to_string(resolvedInput.positions.size()) +
                                  ") doesn't match the number of tile paths (" + std::to_string(resolvedInput.tilePaths.size()) + ")";
                return false;
            }
            if (!std::isfinite(resolvedInput.scale) || resolvedInput.scale <= 0.0 || resolvedInput.scale > 1.0) {
                result["error"] = "Reduction scale must be finite, greater than 0 and at most 1, got " + std::to_string(resolvedInput.scale);
                return false;
            }
            return checkIntensityCorrection(resolvedInput, result);
        }

        // Positions remises dans l'ordre des tuiles, chacune associée à sa tuile par TileClass::getId(). Lève
        // std::invalid_argument si une tuile n'a pas de position.
        std::vector<DataNs::TilePositionData> orderPositionsByTile(const DataNs::TileList& tiles,
                                                                   const std::vector<DataNs::TilePositionData>& positions) {
            std::map<int, const DataNs::TilePositionData*> positionByTileId;
            for (const DataNs::TilePositionData& tilePosition : positions) positionByTileId[tilePosition.tileId] = &tilePosition;
            std::vector<DataNs::TilePositionData> orderedPositions;
            for (const auto& tile : tiles) {
                const auto entry = positionByTileId.find(tile->getId());
                if (entry == positionByTileId.end())
                    throw std::invalid_argument("no position provided for tile " + std::to_string(tile->getId()));
                orderedPositions.push_back(*entry->second);
            }
            return orderedPositions;
        }

        // Prétraitement : tailles des tuiles, coins dans la mosaïque et masques réduits.
        // Renvoie false en cas d'échec, avec la cause dans result["error"].
        bool preprocessTiles(const GraphCutInput& resolvedInput, GraphCutNs::PreprocessedTiles& tiles, StepNs::Json& result) {
            GraphCutNs::ImagePretreatmentClass imagePretreatment;
            const int status = imagePretreatment.processImages(resolvedInput.positions, resolvedInput.tilePaths, resolvedInput.scale,
                                                               tiles);
            if (status < 0) {
                result["error"] = "Image pretreatment error: " + imagePretreatment.getErrorMessage();
                return false;
            }
            return true;
        }

        GraphCutNs::TileSourceOptions buildSourceOptions(const GraphCutInput& resolvedInput) {
            GraphCutNs::TileSourceOptions options;
            options.pyramidPaths = resolvedInput.pyramidPaths;
            if (resolvedInput.intensityCorrection) {
                options.gains = resolvedInput.intensityCorrection->tileGains;
                options.fieldStrength = resolvedInput.intensityCorrection->fieldStrength;
                options.isolatedTileIndices = resolvedInput.intensityCorrection->isolatedTileIndices;
            }
            return options;
        }

        // Bilan du calcul : pixels réattribués par les arrondis de la grille réduite, coutures affinées en pleine
        // résolution et coutures abandonnées, chacune avec sa cause dans `warnings` (son tracé reste en escalier).
        void publishSeamReport(const GraphCutNs::GraphCutSeamFinderClass& graphCut, StepNs::Json& result) {
            const GraphCutNs::SeamRefinementReport& report = graphCut.getRefinementReport();
            result["fallbackPixels"] = graphCut.getFallbackPixelCount();
            result["refinedSeams"] = report.refinedSeamCount;
            result["skippedSeams"] = report.skippedSeams.size();
            StepNs::Json warnings = StepNs::Json::array();
            for (const GraphCutNs::SkippedSeam& skipped : report.skippedSeams) {
                warnings.push_back("seam between tiles " + std::to_string(skipped.tileIndexA) + " and " +
                                   std::to_string(skipped.tileIndexB) + " kept its reduced-grid outline: " +
                                   skipped.reason);
            }
            result["warnings"] = std::move(warnings);
        }

    }

    // Déclare l'identité du step : son nom, son paramètre `scale` (valeur par défaut = celle de l'entrée), les données
    // qu'il lit (tuiles et positions) et celle qu'il produit (territoires). Le pipeline s'en sert pour vérifier l'enchaînement.
    GraphCutStepClass::GraphCutStepClass(const GraphCutInput& initialInput) : input(initialInput) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "graphcut";
        stepConfig.parameters = {{"float", "scale", initialInput.scale}};
        stepConfig.inputs = {{"Tiles", "tiles"}, {"Positions", "positions"}};
        stepConfig.outputs = {{"Territories", "territories"}};
        configJson = stepConfig;
    }

    // NOLINTNEXTLINE(readability-function-size)
    bool GraphCutStepClass::readInputs(GraphCutInput& resolvedInput) {
        resolvedInput = input;
        try {
            const bool hasStoredTiles = dataStore && dataStore->has("tiles");
            if (hasStoredTiles) {
                resolvedInput.tilePaths.clear();
                resolvedInput.pyramidPaths.clear();
                // La correction d'intensité de l'entrée directe est calée sur les tuiles de l'entrée directe : elle ne
                // vaut pas pour les tuiles du DataStore qui les remplacent. Seule celle du DataStore peut s'appliquer.
                resolvedInput.intensityCorrection.reset();
                for (const auto& tile : dataStore->get<DataNs::TileList>("tiles")) {
                    resolvedInput.tilePaths.push_back(IONs::pathToUtf8(tile->getSource()));
                    resolvedInput.pyramidPaths.push_back(IONs::pathToUtf8(tile->getTiff()));
                }
            }
            if (dataStore && dataStore->has("positions")) {
                const auto& positions = dataStore->get<std::vector<DataNs::TilePositionData>>("positions");
                // Une position par tuile, dans l'ordre des tuiles : c'est ce qu'attend le prétraitement. Si les nombres
                // diffèrent, les positions sont gardées telles quelles et checkInputs signale l'écart.
                const bool canOrder = hasStoredTiles && positions.size() == resolvedInput.tilePaths.size();
                resolvedInput.positions = canOrder ? orderPositionsByTile(dataStore->get<DataNs::TileList>("tiles"), positions)
                                                   : positions;
            }
            if (dataStore && dataStore->has("intensityCorrection"))
                resolvedInput.intensityCorrection = dataStore->get<DataNs::IntensityCorrection>("intensityCorrection");
            resolvedInput.scale = getParameter("scale").get<double>();
        } catch (const std::exception& exception) {
            result["error"] = std::string("Impossible to read inputs: ") + exception.what();
            return false;
        }
        return true;
    }

    bool GraphCutStepClass::execute() {
        output = {};
        result = StepNs::Json::object();   // un échec ne garde ni le rapport ni l'erreur de l'exécution d'avant
        GraphCutInput resolvedInput;
        if (!readInputs(resolvedInput))
            return false;
        if (!checkInputs(resolvedInput, result))
            return false;
        GraphCutNs::PreprocessedTiles tiles;
        if (!preprocessTiles(resolvedInput, tiles, result))
            return false;

        GraphCutNs::GraphCutSeamFinderClass graphCut;
        graphCut.setTileSourceOptions(buildSourceOptions(resolvedInput));
        const GraphCutNs::FullResolutionGeometry fullResolution{tiles.tileSizes, tiles.originalCorners};
        GraphCutNs::ReducedGrid reducedGrid{resolvedInput.scale, tiles.cornersSmall, tiles.masksUmatSmall};
        // Calcul dans un vecteur local : la sortie du step n'est publiée qu'une fois toutes les composantes réussies.
        std::vector<DataNs::TileTerritory> territories;
        if (!graphCut.computeTerritories(resolvedInput.tilePaths, fullResolution, reducedGrid, territories)) {
            result["error"] = "Graph cut computation error: " + graphCut.getErrorMessage();
            return false;
        }
        if (!attachArtworkMasks(territories, resolvedInput, dataStore, result)) return false;
        output.territories = std::move(territories);

        if (dataStore)
            dataStore->replace("territories", output.territories);
        result["territories"] = output.territories.size();
        publishSeamReport(graphCut, result);
        return true;
    }

}
