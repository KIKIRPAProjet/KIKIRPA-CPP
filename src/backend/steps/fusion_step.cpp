// src/backend/steps/fusion_step.cpp
#include "steps/fusion_step.h"

#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/artwork_mask.h"
#include "core/data/mosaic_corners.h"
#include "core/data/tile.h"
#include "core/io/file_fingerprint.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/tiled_tiff_writer.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"
#include "core/step/data_store.h"
#include "steps/fusion_renderer.h"

#include <nlohmann/json.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/core/utility.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <ios>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace StepsNs {

    namespace fs = std::filesystem;

    namespace {

        constexpr int MAXIMUM_PROVENANCE_ID = std::numeric_limits<std::uint16_t>::max();
        // En-tête d'un profil ICC : l'espace de couleur des pixels occupe les octets 16 à 19.
        constexpr std::size_t ICC_COLOR_SPACE_OFFSET = 16;
        constexpr std::array<std::uint8_t, 4> ICC_RGB_SIGNATURE{'R', 'G', 'B', ' '};

        // Les trois fichiers de la mosaïque, écrits en parallèle bloc par bloc.
        struct MosaicWriters {
            IONs::TiledTiffWriterClass image;
            IONs::TiledTiffWriterClass provenance;
            IONs::TiledTiffWriterClass mask;
        };

        // Entrées du step, lues dans le DataStore.
        struct FusionInputs {
            const DataNs::TileList& tiles;
            const std::vector<DataNs::TilePositionData>& positions;
            const std::vector<DataNs::TileTerritory>& territories;
            const DataNs::IntensityCorrection* intensityCorrection = nullptr;   // nul : pas de correction
        };

        // Dossier des trois TIFF : <cacheDirectory>/mosaic, à côté des pyramides du même cache. Sans cacheDirectory :
        // le cache par défaut du dossier de travail (core/io/work_directory.h), jamais le dossier des images. Il ne
        // dépend pas des tuiles : l'empreinte est donc connue avant execute(), et une reprise peut sauter fusion.
        fs::path resolveMosaicDirectory(const Json& configJson) {
            std::string directory;
            for (const Json& parameter : configJson.at("parameters"))
                if (parameter.at("name") == "cacheDirectory") directory = parameter.at("value").get<std::string>();
            const fs::path cacheDirectory = directory.empty() ? IONs::defaultCacheDirectory() : IONs::pathFromUtf8(directory);
            return cacheDirectory / "mosaic";
        }

        // Crée le dossier et y dépose DataNs::MOSAIC_CACHE_MARKER : export saura que ces fichiers sont un cache.
        void markAsMosaicCache(const fs::path& directory) {
            std::error_code errorCode;
            fs::create_directories(directory, errorCode);
            if (errorCode)
                throw std::runtime_error("cannot create " + IONs::pathToUtf8(directory) + ": " + errorCode.message());
            std::ofstream marker(directory / DataNs::MOSAIC_CACHE_MARKER, std::ios::binary);
            if (!marker) throw std::runtime_error("cannot write the cache marker in " + IONs::pathToUtf8(directory));
        }

        // Position de chaque tuile, dans l'ordre de `tiles`, retrouvée par son identifiant (TileClass::getId()), comme
        // graphcut.
        std::vector<cv::Point2d> findTilePositions(const FusionInputs& inputs) {
            std::map<int, cv::Point2d> positionByTileId;
            for (const DataNs::TilePositionData& tilePosition : inputs.positions)
                positionByTileId[tilePosition.tileId] = tilePosition.position;
            std::vector<cv::Point2d> positions;
            for (const auto& tile : inputs.tiles) {
                const auto positionEntry = positionByTileId.find(tile->getId());
                if (positionEntry == positionByTileId.end())
                    throw std::runtime_error("fusion: no position for tile " + std::to_string(tile->getId()));
                positions.push_back(positionEntry->second);
            }
            return positions;
        }

        // Polygones du territoire de chaque tuile, par indice dans `tiles` ; une tuile sans territoire n'a aucun pixel.
        std::vector<std::vector<TerritoryPolygon>> indexTerritories(const FusionInputs& inputs) {
            std::vector<std::vector<TerritoryPolygon>> polygonsByTileIndex(inputs.tiles.size());
            for (const DataNs::TileTerritory& territory : inputs.territories) {
                if (territory.tileIndex < 0 || static_cast<std::size_t>(territory.tileIndex) >= inputs.tiles.size() ||
                    territory.holes.size() != territory.polygons.size())
                    throw std::runtime_error("fusion: invalid territory for tile index " +
                                             std::to_string(territory.tileIndex));
                for (std::size_t polygonIndex = 0; polygonIndex < territory.polygons.size(); ++polygonIndex) {
                    const std::vector<cv::Point>& outline = territory.polygons[polygonIndex];
                    if (outline.empty()) continue;
                    polygonsByTileIndex[static_cast<std::size_t>(territory.tileIndex)].push_back(
                        {outline, territory.holes[polygonIndex], cv::boundingRect(outline)});
                }
            }
            return polygonsByTileIndex;
        }

        // Gain et champ d'éclairage de la tuile `tileIndex` ; une tuile isolée n'est pas corrigée.
        void applyIntensityCorrection(const DataNs::IntensityCorrection& correction, std::size_t tileIndex,
                                      PlacedTile& placedTile) {
            const auto& isolated = correction.isolatedTileIndices;
            if (std::find(isolated.begin(), isolated.end(), static_cast<int>(tileIndex)) != isolated.end()) return;
            placedTile.gain = correction.tileGains[tileIndex];
            placedTile.fieldStrength = correction.fieldStrength;
            if (!(placedTile.gain > 0.0) || !std::isfinite(placedTile.gain) || !std::isfinite(placedTile.fieldStrength))
                throw std::runtime_error("fusion: invalid intensity gain for tile index " + std::to_string(tileIndex));
        }

        void validateInputs(const FusionInputs& inputs) {
            if (inputs.tiles.empty()) throw std::runtime_error("fusion: no tile");
            if (inputs.positions.size() != inputs.tiles.size())
                throw std::runtime_error("fusion: the number of positions differs from the number of tiles");
            if (inputs.intensityCorrection && inputs.intensityCorrection->tileGains.size() != inputs.tiles.size())
                throw std::runtime_error("fusion: the number of intensity gains differs from the number of tiles");
        }

        PlacedTile placeTile(const DataNs::TileClass& tile, cv::Point corner) {
            if (tile.getTiff().empty())
                throw std::runtime_error("fusion: tile " + std::to_string(tile.getId()) + " has no pyramidal TIFF");
            if (tile.getId() < 0 || tile.getId() > MAXIMUM_PROVENANCE_ID)
                throw std::runtime_error("fusion: tile id " + std::to_string(tile.getId()) +
                                         " does not fit in the 16-bit provenance map");
            const DataNs::Level& fullResolution = tile.getLevel(0);
            PlacedTile placedTile;
            placedTile.tileId = tile.getId();
            placedTile.sourcePath = tile.getSource();
            placedTile.tiffPath = tile.getTiff();
            // Décidé une fois par tuile, pas à chaque bloc de la mosaïque.
            placedTile.levelZeroInSource =
                IONs::TilePixelReaderClass(placedTile.sourcePath, placedTile.tiffPath).readsLevelZeroFromSource();
            placedTile.mosaicRect = cv::Rect(corner, cv::Size(fullResolution.width, fullResolution.height));
            return placedTile;
        }

        cv::Mat makeArtworkMask(const DataNs::TileClass& tile) {
            int level = 0;
            constexpr int MAXIMUM_MASK_SIDE = 1024;
            while (level < DataNs::LEVEL_COUNT - 1 &&
                   std::max(tile.getLevel(level).width, tile.getLevel(level).height) > MAXIMUM_MASK_SIDE) ++level;
            const auto reduced = IONs::readTileLevel(tile.getSource(), tile.getTiff(), level);
            if (reduced.empty()) throw std::runtime_error("fusion: cannot read artwork mask for tile " + std::to_string(tile.getId()));
            return DataNs::computeArtworkMask(reduced);
        }

        std::vector<cv::Mat> indexArtworkMasks(const FusionInputs& inputs) {
            std::vector<cv::Mat> masks(inputs.tiles.size());
            for (const auto& territory : inputs.territories) {
                const auto index = static_cast<std::size_t>(territory.tileIndex);
                if (!territory.artworkMask.empty()) {
                    if (territory.artworkMask.type() != CV_8UC1)
                        throw std::runtime_error("fusion: invalid artwork mask type");
                    masks.at(index) = territory.artworkMask;
                }
            }
            return masks;
        }

        std::vector<std::uint8_t> readTileProfile(const DataNs::TileClass& tile) {
            std::vector<std::uint8_t> profile;
            double scaleX = 1.0, scaleY = 1.0;
            std::string error;
            std::error_code fileError;
            if (!tile.getSource().empty() && fs::exists(tile.getSource(), fileError))
                IONs::PyramidalTiffReaderClass(tile.getSource()).readMetadata(profile, scaleX, scaleY, error);
            if (profile.empty())
                IONs::PyramidalTiffReaderClass(tile.getTiff()).readMetadata(profile, scaleX, scaleY, error);
            return profile;
        }

        // La mosaïque est en RGB : un profil gris ne peut pas l'étiqueter.
        bool describesRgb(const std::vector<std::uint8_t>& profile) {
            return profile.size() >= ICC_COLOR_SPACE_OFFSET + ICC_RGB_SIGNATURE.size() &&
                   std::equal(ICC_RGB_SIGNATURE.begin(), ICC_RGB_SIGNATURE.end(),
                              profile.begin() + static_cast<std::ptrdiff_t>(ICC_COLOR_SPACE_OFFSET));
        }

        // Le profil RGB le plus fréquent (à égalité, celui de la première tuile) ; vide si aucune tuile n'en a.
        std::vector<std::uint8_t> chooseMosaicProfile(const std::vector<PlacedTile>& tiles) {
            std::map<std::vector<std::uint8_t>, int> tileCountByProfile;
            for (const PlacedTile& tile : tiles)
                if (describesRgb(tile.iccProfile)) ++tileCountByProfile[tile.iccProfile];
            std::vector<std::uint8_t> mosaicProfile;
            int highestCount = 0;
            for (const PlacedTile& tile : tiles) {
                const auto entry = tileCountByProfile.find(tile.iccProfile);
                if (entry == tileCountByProfile.end() || entry->second <= highestCount) continue;
                highestCount = entry->second;
                mosaicProfile = entry->first;
            }
            return mosaicProfile;
        }

        void addWarning(Json& warnings, const fs::path& file, const std::string& reason) {
            warnings.push_back({{"file", IONs::pathToUtf8(file)}, {"reason", reason}});
        }

        // Étiquette la mosaïque et signale les tuiles dont les couleurs seront mal interprétées : les pixels ne sont
        // pas convertis. Aucune tuile étiquetée : la mosaïque ne l'est pas non plus, sans avertissement.
        void assignMosaicProfile(FusionContext& context) {
            context.iccProfile = chooseMosaicProfile(context.tiles);
            for (const PlacedTile& tile : context.tiles) {
                if (tile.iccProfile == context.iccProfile) continue;
                const fs::path& file = tile.sourcePath.empty() ? tile.tiffPath : tile.sourcePath;
                if (context.iccProfile.empty()) {
                    addWarning(context.warnings, file, "ICC profile is not RGB: the mosaic has no ICC profile");
                    return;   // vaut pour toute la mosaïque : une seule ligne suffit
                }
                addWarning(context.warnings, file, tile.iccProfile.empty()
                    ? "no ICC profile: colors are read with the mosaic profile and may be wrong"
                    : "ICC profile differs from the mosaic profile: colors are not converted and may be wrong");
            }
        }

        FusionContext buildFusionContext(const FusionInputs& inputs) {
            validateInputs(inputs);
            const std::vector<cv::Point> corners = DataNs::computeMosaicCorners(findTilePositions(inputs));
            std::vector<std::vector<TerritoryPolygon>> polygonsByTileIndex = indexTerritories(inputs);
            const auto masks = indexArtworkMasks(inputs);
            FusionContext context;
            std::error_code fileError;
            context.metadataSource = fs::exists(inputs.tiles.front()->getSource(), fileError)
                ? inputs.tiles.front()->getSource() : inputs.tiles.front()->getTiff();
            for (std::size_t tileIndex = 0; tileIndex < inputs.tiles.size(); ++tileIndex) {
                PlacedTile placedTile = placeTile(*inputs.tiles[tileIndex], corners[tileIndex]);
                if (inputs.intensityCorrection) applyIntensityCorrection(*inputs.intensityCorrection, tileIndex, placedTile);
                placedTile.territory = std::move(polygonsByTileIndex[tileIndex]);
                placedTile.artworkMask = masks[tileIndex].empty() ? makeArtworkMask(*inputs.tiles[tileIndex]) : masks[tileIndex];
                placedTile.iccProfile = readTileProfile(*inputs.tiles[tileIndex]);
                context.canvasSize.width = std::max(context.canvasSize.width, placedTile.mosaicRect.br().x);
                context.canvasSize.height = std::max(context.canvasSize.height, placedTile.mosaicRect.br().y);
                context.tiles.push_back(std::move(placedTile));
            }
            assignMosaicProfile(context);
            return context;
        }

        // Grille des blocs, ligne par ligne, depuis (0, 0) ; les blocs du bord droit et du bas sont plus petits.
        std::vector<cv::Rect> blockRectangles(cv::Size canvasSize) {
            std::vector<cv::Rect> rectangles;
            for (int blockY = 0; blockY < canvasSize.height; blockY += DataNs::BLOCK_SIZE)
                for (int blockX = 0; blockX < canvasSize.width; blockX += DataNs::BLOCK_SIZE)
                    rectangles.emplace_back(blockX, blockY, std::min(DataNs::BLOCK_SIZE, canvasSize.width - blockX),
                                            std::min(DataNs::BLOCK_SIZE, canvasSize.height - blockY));
            return rectangles;
        }

        bool openWriters(MosaicWriters& writers, const DataNs::Mosaic& mosaic, std::string& errorMessage,
                         const FusionContext& context) {
            writers.image.setIccProfile(context.iccProfile);
            writers.image.setResolution(IONs::readDecodedTiffResolution(context.metadataSource));
            return writers.image.open(mosaic.imagePath, mosaic.canvasSize, CV_16UC3, errorMessage) &&
                   writers.provenance.open(mosaic.provenancePath, mosaic.canvasSize, CV_16UC1, errorMessage) &&
                   writers.mask.open(mosaic.maskPath, mosaic.canvasSize, CV_8UC1, errorMessage);
        }

        bool closeWriters(MosaicWriters& writers, std::string& errorMessage) {
            return writers.image.close(errorMessage) && writers.provenance.close(errorMessage) &&
                   writers.mask.close(errorMessage);
        }

        // Rendu par rangées de blocs (préserve le cache de bandes) et compression DEFLATE parallèle multi-cœurs.
        // Après un échec, les writers détruits suppriment leurs temporaires.
        FusionRenderStatistics writeMosaic(const FusionContext& context, const DataNs::Mosaic& mosaic) {
            MosaicWriters writers;
            FusionRendererClass renderer(context);
            std::string errorMessage;
            bool isWritten = openWriters(writers, mosaic, errorMessage, context);
            const std::vector<cv::Rect> blocks = blockRectangles(context.canvasSize);
            constexpr std::size_t MAX_BATCH_BLOCKS = 16;

            for (std::size_t index = 0; index < blocks.size() && isWritten;) {
                // Ne regroupe dans un même lot que des blocs partageant la même ligne Y (même bande horizontale).
                std::size_t count = 1;
                while (count < MAX_BATCH_BLOCKS && index + count < blocks.size() &&
                       blocks[index + count].y == blocks[index].y) {
                    ++count;
                }
                std::vector<DataNs::CompositeBlock> rendered(count);
                if (count == 1) {
                    rendered[0] = renderer.render(blocks[index]);
                } else {
                    std::mutex errorMutex;
                    std::exception_ptr firstError;
                    cv::parallel_for_(cv::Range(0, static_cast<int>(count)), [&](const cv::Range& range) {
                        for (int offset = range.start; offset < range.end; ++offset) {
                            try {
                                rendered[static_cast<std::size_t>(offset)] =
                                    renderer.render(blocks[index + static_cast<std::size_t>(offset)]);
                            } catch (...) {
                                const std::lock_guard<std::mutex> lock(errorMutex);
                                if (!firstError) firstError = std::current_exception();
                            }
                        }
                    });
                    if (firstError) std::rethrow_exception(firstError);
                }

                std::vector<cv::Point> origins(count);
                std::vector<cv::Mat> imageBlocks(count);
                std::vector<cv::Mat> provenanceBlocks(count);
                std::vector<cv::Mat> maskBlocks(count);
                for (std::size_t offset = 0; offset < count; ++offset) {
                    origins[offset] = rendered[offset].blockRect.tl();
                    imageBlocks[offset] = std::move(rendered[offset].imageRgb);
                    provenanceBlocks[offset] = std::move(rendered[offset].provenance);
                    maskBlocks[offset] = std::move(rendered[offset].mask);
                }

                // Écrit l'image (DEFLATE multi-thread) puis provenance et masque (très légers, également en batch).
                if (!writers.image.writeBlocksBatch(origins, imageBlocks, errorMessage)) {
                    isWritten = false;
                } else if (!writers.provenance.writeBlocksBatch(origins, provenanceBlocks, errorMessage)) {
                    isWritten = false;
                } else if (!writers.mask.writeBlocksBatch(origins, maskBlocks, errorMessage)) {
                    isWritten = false;
                }
                index += count;
            }
            if (!isWritten || !closeWriters(writers, errorMessage))
                throw std::runtime_error("fusion: cannot write the mosaic: " + errorMessage);
            return renderer.getStatistics();
        }

        FusionInputs readInputs(const StepNs::DataStoreClass& dataStore) {
            const bool hasIntensityCorrection = dataStore.has("intensityCorrection");
            return {dataStore.get<DataNs::TileList>("tiles"),
                    dataStore.get<std::vector<DataNs::TilePositionData>>("positions"),
                    dataStore.get<std::vector<DataNs::TileTerritory>>("territories"),
                    hasIntensityCorrection ? &dataStore.get<DataNs::IntensityCorrection>("intensityCorrection") : nullptr};
        }

        Json renderReport(const FusionRenderStatistics& statistics) {
            const double clippingRate = statistics.validPixelCount
                ? static_cast<double>(statistics.clippedPixelCount) / static_cast<double>(statistics.validPixelCount) : 0.0;
            return {{"openCount", statistics.openCount}, {"tileDecodeCount", statistics.tileDecodeCount},
                    {"stripDecodeCount", statistics.stripDecodeCount}, {"cacheHitCount", statistics.cacheHitCount},
                    {"tileVisitCount", statistics.tileVisitCount}, {"peakCacheBytes", statistics.peakCacheBytes},
                    {"peakOpenReaders", statistics.peakOpenReaders}, {"validPixelCount", statistics.validPixelCount},
                    {"intensityClippedPixelCount", statistics.clippedPixelCount}, {"intensityClippedPixelRate", clippingRate}};
        }

    }


    DataNs::Mosaic mosaicCachePaths(const std::filesystem::path& directory, cv::Size canvasSize) {
        return {directory / "mosaic_image.tif", directory / "mosaic_provenance.tif", directory / "mosaic_mask.tif",
                canvasSize};
    }

    FusionStepClass::FusionStepClass(const FusionInput& initialInput) {
        ConfigNs::StepConfig stepConfig;
        stepConfig.name = "fusion";
        stepConfig.parameters = {{"string", "cacheDirectory", initialInput.cacheDirectory}};
        stepConfig.inputs = {{"Tiles", "tiles"}, {"Positions", "positions"}, {"Territories", "territories"}};
        stepConfig.outputs = {{output.type, output.key}};
        configJson = stepConfig;
    }

    // Le dossier ne dépend que de la configuration : l'empreinte est connue même avant le premier execute() d'un
    // nouveau processus, et une reprise saute fusion tant que les trois fichiers n'ont pas changé.
    Json FusionStepClass::externalInputsFingerprint() const {
        const DataNs::Mosaic mosaic = mosaicCachePaths(resolveMosaicDirectory(configJson), {});
        return Json::array({Json{{"fusionVersion", 3}}, IONs::computeFileFingerprint(mosaic.imagePath),
                            IONs::computeFileFingerprint(mosaic.provenancePath),
                            IONs::computeFileFingerprint(mosaic.maskPath)});
    }

    bool FusionStepClass::execute() {
        output = {};
        result = Json::object();
        try {
            if (!dataStore) throw std::runtime_error("fusion: data store is not available");
            // Après un échec, l'ancienne mosaïque ne doit plus être publiée.
            dataStore->replace(output.key, DataNs::Mosaic{});
            const FusionInputs inputs = readInputs(*dataStore);
            const FusionContext context = buildFusionContext(inputs);
            const fs::path mosaicDirectory = resolveMosaicDirectory(configJson);
            markAsMosaicCache(mosaicDirectory);
            output.value = mosaicCachePaths(mosaicDirectory, context.canvasSize);
            const auto statistics = writeMosaic(context, output.value);
            dataStore->replace(output.key, output.value);
            result["image"] = IONs::pathToUtf8(output.value.imagePath);
            result["canvasSize"] = {output.value.canvasSize.width, output.value.canvasSize.height};
            result["blockCount"] = blockRectangles(output.value.canvasSize).size();
            result["rendering"] = renderReport(statistics);
            result["warnings"] = context.warnings;
            if (statistics.clippedPixelCount)
                addWarning(result["warnings"], output.value.imagePath,
                           "intensity correction clips highlights: " + std::to_string(statistics.clippedPixelCount) +
                           " of " + std::to_string(statistics.validPixelCount) + " pixels");
            return true;
        } catch (const std::exception& exception) {
            result["error"] = exception.what();
            return false;
        }
    }

}
