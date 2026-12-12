// src/backend/steps/fusion_step.cpp
#include "steps/fusion_step.h"

#include "algorithms/brightness_equalization/output.h"
#include "core/config/pipeline_config.h"
#include "core/data/algorithm_types.h"
#include "core/data/mosaic_corners.h"
#include "core/data/tile.h"
#include "core/io/file_fingerprint.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/tile_pixel_reader.h"
#include "core/io/tiled_tiff_writer.h"
#include "core/io/unicode_path.h"
#include "core/io/work_directory.h"
#include "core/step/data_store.h"

#include <nlohmann/json.hpp>
#include <opencv2/core/base.hpp>
#include <opencv2/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>
#include <opencv2/core/saturate.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace StepsNs {

    namespace fs = std::filesystem;

    namespace {

        constexpr int VALID_PIXEL = 255;   // valeur du masque pour un pixel fourni par une tuile
        constexpr int MAXIMUM_PROVENANCE_ID = std::numeric_limits<std::uint16_t>::max();
        constexpr int CHANNEL_COUNT_GRAY = 1;
        constexpr int CHANNEL_COUNT_COLOR = 3;
        constexpr int CHANNEL_COUNT_COLOR_ALPHA = 4;
        constexpr int SEAM_BLEND_RADIUS = 24;
        constexpr double SEAM_LUMINANCE_SIGMA = 8.0;
        constexpr int SEAM_BLUR_RADIUS = 24;
        constexpr int SEAM_WORKING_MARGIN = SEAM_BLEND_RADIUS + SEAM_BLUR_RADIUS;
        constexpr float SEAM_BLEND_HALF = 0.5F;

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

        struct SeamPairBuffers {
            int tileIdA = 0;
            int tileIdB = 0;
            cv::Rect overlap;
            cv::Rect area;
            cv::Point localOrigin;
            cv::Mat labels;
            cv::Mat validityMask;
            cv::Mat distanceA;
            cv::Mat distanceB;
            cv::Mat lowFrequencyA;
            cv::Mat lowFrequencyB;
        };

        struct SeamBlendAccumulator {
            cv::Mat correctionSum;
            cv::Mat normalizationWeightSum;
        };

        struct SeamMaskPair {
            const cv::Mat& own;
            const cv::Mat& adjacent;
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

        DataNs::Mosaic makeMosaicPaths(const fs::path& directory, cv::Size canvasSize) {
            return {directory / "mosaic_image.tif", directory / "mosaic_provenance.tif", directory / "mosaic_mask.tif",
                    canvasSize};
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
            if (!(placedTile.gain > 0.0) || !std::isfinite(placedTile.gain))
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
            // Décidé une fois par tuile : readCorrectedRgb est appelé à chaque bloc de la mosaïque.
            placedTile.levelZeroInSource =
                IONs::TilePixelReaderClass(placedTile.sourcePath, placedTile.tiffPath).readsLevelZeroFromSource();
            placedTile.mosaicRect = cv::Rect(corner, cv::Size(fullResolution.width, fullResolution.height));
            return placedTile;
        }

        FusionContext buildFusionContext(const FusionInputs& inputs) {
            validateInputs(inputs);
            const std::vector<cv::Point> corners = DataNs::computeMosaicCorners(findTilePositions(inputs));
            std::vector<std::vector<TerritoryPolygon>> polygonsByTileIndex = indexTerritories(inputs);
            FusionContext context;
            for (std::size_t tileIndex = 0; tileIndex < inputs.tiles.size(); ++tileIndex) {
                PlacedTile placedTile = placeTile(*inputs.tiles[tileIndex], corners[tileIndex]);
                if (inputs.intensityCorrection) applyIntensityCorrection(*inputs.intensityCorrection, tileIndex, placedTile);
                placedTile.territory = std::move(polygonsByTileIndex[tileIndex]);
                context.canvasSize.width = std::max(context.canvasSize.width, placedTile.mosaicRect.br().x);
                context.canvasSize.height = std::max(context.canvasSize.height, placedTile.mosaicRect.br().y);
                context.tiles.push_back(std::move(placedTile));
            }

            // Récupère le profil ICC de la première tuile pour le transmettre à la mosaïque finale
            if (!inputs.tiles.empty()) {
                const auto& firstTile = *inputs.tiles.front();
                double scaleX = 1.0;
                double scaleY = 1.0;
                std::string metaErr;
                if (!firstTile.getSource().empty()) {
                    IONs::PyramidalTiffReaderClass(firstTile.getSource()).readMetadata(context.iccProfile, scaleX, scaleY, metaErr);
                }
                if (context.iccProfile.empty() && !firstTile.getTiff().empty()) {
                    IONs::PyramidalTiffReaderClass(firstTile.getTiff()).readMetadata(context.iccProfile, scaleX, scaleY, metaErr);
                }
            }

            return context;
        }

        // Même règle que GraphCutSeamFinderClass::verifyTiling : le trou est vidé, mais son contour appartient au
        // territoire (findContours place le contour d'un trou sur les pixels du territoire qui le bordent).
        void eraseHoles(cv::Mat& polygonMask, const std::vector<std::vector<cv::Point>>& holes, cv::Point offset) {
            if (holes.empty()) return;
            cv::drawContours(polygonMask, holes, -1, cv::Scalar(0), cv::FILLED, cv::LINE_8, cv::noArray(),
                             std::numeric_limits<int>::max(), offset);
            cv::drawContours(polygonMask, holes, -1, cv::Scalar(VALID_PIXEL), 1, cv::LINE_8, cv::noArray(),
                             std::numeric_limits<int>::max(), offset);
        }

        // Masque (VALID_PIXEL = pixel du territoire) de la zone `area` de la mosaïque. Chaque polygone est dessiné à
        // part puis ajouté : les trous d'un polygone n'effacent pas un autre polygone posé dedans.
        cv::Mat rasterizeTerritory(const std::vector<TerritoryPolygon>& territory, const cv::Rect& area) {
            cv::Mat territoryMask = cv::Mat::zeros(area.size(), CV_8UC1);
            cv::Mat polygonMask(area.size(), CV_8UC1);
            const cv::Point offset = -area.tl();
            for (const TerritoryPolygon& polygon : territory) {
                if ((polygon.boundingBox & area).empty()) continue;
                polygonMask.setTo(cv::Scalar(0));
                cv::drawContours(polygonMask, std::vector<std::vector<cv::Point>>{polygon.outline}, -1,
                                 cv::Scalar(VALID_PIXEL), cv::FILLED, cv::LINE_8, cv::noArray(),
                                 std::numeric_limits<int>::max(), offset);
                eraseHoles(polygonMask, polygon.holes, offset);
                territoryMask |= polygonMask;
            }
            return territoryMask;
        }

        // Le TIFF pyramidal contient ce qu'il déclare : du RGB à 3 canaux, du RGBA à 4 (core/io/pyramid_cache.h),
        // et la mosaïque est en RGB.
        // Il n'y a donc plus d'échange à faire ici, seulement le gris à étaler et l'alpha à laisser tomber.
        cv::Mat convertToRgb(const cv::Mat& image) {
            cv::Mat rgb;
            switch (image.channels()) {
                case CHANNEL_COUNT_GRAY: cv::cvtColor(image, rgb, cv::COLOR_GRAY2RGB); break;
                case CHANNEL_COUNT_COLOR: return image;
                case CHANNEL_COUNT_COLOR_ALPHA: cv::cvtColor(image, rgb, cv::COLOR_RGBA2RGB); break;
                default: throw std::runtime_error("fusion: unsupported tile channel count");
            }
            return rgb;
        }

        // Pixels de la tuile qui tombent dans `overlap` (repère de la mosaïque), corrigés et en RGB 16 bits.
        // Les tuiles 8 bits passent en 16 bits (× 257) dans la correction.
        cv::Mat readCorrectedRgb(const PlacedTile& tile, const cv::Rect& overlap) {
            const cv::Rect regionInTile(overlap.tl() - tile.mosaicRect.tl(), overlap.size());
            cv::Mat region;
            std::string errorMessage;
            const IONs::TilePixelReaderClass reader(tile.sourcePath, tile.tiffPath, tile.levelZeroInSource);
            if (!reader.readRegion(0, regionInTile, region, errorMessage))
                throw std::runtime_error("fusion: cannot read tile " + std::to_string(tile.tileId) + ": " + errorMessage);
            if (region.depth() != CV_8U && region.depth() != CV_16U)
                throw std::runtime_error("fusion: tile " + std::to_string(tile.tileId) + " is not an 8 or 16-bit image");
            const BrightnessEqualizationNs::RegionInTile placement{regionInTile.tl(), tile.mosaicRect.size()};
            return convertToRgb(BrightnessEqualizationNs::OutputClass::correctRegion(region, placement, tile.gain,
                                                                                     tile.fieldStrength));
        }

        void renderTileInBlock(const PlacedTile& tile, DataNs::CompositeBlock& block) {
            const cv::Rect overlap = block.blockRect & tile.mosaicRect;
            if (overlap.empty()) return;
            const cv::Mat territoryMask = rasterizeTerritory(tile.territory, overlap);
            if (cv::countNonZero(territoryMask) == 0) return;   // aucun pixel de cette tuile ici : rien à lire
            const cv::Rect target(overlap.tl() - block.blockRect.tl(), overlap.size());
            readCorrectedRgb(tile, overlap).copyTo(block.imageRgb(target), territoryMask);
            block.provenance(target).setTo(cv::Scalar(tile.tileId), territoryMask);
            block.mask(target).setTo(cv::Scalar(VALID_PIXEL), territoryMask);
        }

        cv::Mat readLowFrequencyLuminance(const PlacedTile& tile, const cv::Rect& area) {
            const cv::Rect expandedArea(area.x - SEAM_BLUR_RADIUS, area.y - SEAM_BLUR_RADIUS,
                                        area.width + 2 * SEAM_BLUR_RADIUS, area.height + 2 * SEAM_BLUR_RADIUS);
            const cv::Rect readArea = expandedArea & tile.mosaicRect;
            cv::Mat rgbFloat;
            readCorrectedRgb(tile, readArea).convertTo(rgbFloat, CV_32FC3);
            cv::Mat luminance;
            cv::cvtColor(rgbFloat, luminance, cv::COLOR_RGB2GRAY);
            cv::GaussianBlur(luminance, luminance, cv::Size(), SEAM_LUMINANCE_SIGMA, SEAM_LUMINANCE_SIGMA,
                             cv::BORDER_REFLECT_101);
            const cv::Rect crop(area.tl() - readArea.tl(), area.size());
            return luminance(crop).clone();
        }

        bool computeSeamDistance(const SeamMaskPair& masks, cv::Mat& distance) {
            static const cv::Mat neighbors = cv::getStructuringElement(cv::MORPH_CROSS, cv::Size(3, 3));
            cv::Mat adjacentPixels;
            cv::dilate(masks.adjacent, adjacentPixels, neighbors);
            cv::Mat seamPixels;
            cv::bitwise_and(masks.own, adjacentPixels, seamPixels);
            if (cv::countNonZero(seamPixels) == 0) return false;

            cv::Mat distanceInput(masks.own.size(), CV_8UC1, cv::Scalar(VALID_PIXEL));
            distanceInput.setTo(cv::Scalar(0), seamPixels);
            cv::distanceTransform(distanceInput, distance, cv::DIST_L2, cv::DIST_MASK_PRECISE);
            return true;
        }

        bool prepareSeamPair(const DataNs::CompositeBlock& block, const PlacedTile& tileA, const PlacedTile& tileB,
                            SeamPairBuffers& pair) {
            pair.overlap = tileA.mosaicRect & tileB.mosaicRect;
            pair.area = block.blockRect & pair.overlap;
            if (pair.area.empty()) return false;

            pair.tileIdA = tileA.tileId;
            pair.tileIdB = tileB.tileId;
            const cv::Rect localArea(pair.area.tl() - block.blockRect.tl(), pair.area.size());
            pair.localOrigin = localArea.tl();
            pair.labels = block.provenance(localArea);
            pair.validityMask = block.mask(localArea);
            cv::Mat maskA;
            cv::Mat maskB;
            cv::compare(pair.labels, cv::Scalar(tileA.tileId), maskA, cv::CMP_EQ);
            cv::compare(pair.labels, cv::Scalar(tileB.tileId), maskB, cv::CMP_EQ);
            cv::bitwise_and(maskA, pair.validityMask, maskA);
            cv::bitwise_and(maskB, pair.validityMask, maskB);
            if (!computeSeamDistance({maskA, maskB}, pair.distanceA) ||
                !computeSeamDistance({maskB, maskA}, pair.distanceB))
                return false;

            pair.lowFrequencyA = readLowFrequencyLuminance(tileA, pair.area);
            pair.lowFrequencyB = readLowFrequencyLuminance(tileB, pair.area);
            return true;
        }

        float availableOverlapWeight(const SeamPairBuffers& pair, cv::Point localPosition) {
            const int x = pair.area.x + localPosition.x;
            const int y = pair.area.y + localPosition.y;
            const int distanceToBoundary =
                std::min({x - pair.overlap.x, pair.overlap.x + pair.overlap.width - 1 - x, y - pair.overlap.y,
                          pair.overlap.y + pair.overlap.height - 1 - y});
            return std::min(1.0F, static_cast<float>(distanceToBoundary) / static_cast<float>(SEAM_BLEND_RADIUS));
        }

        void accumulateSeamRow(const SeamPairBuffers& pair, int row, SeamBlendAccumulator& accumulator) {
            const auto* labels = pair.labels.ptr<std::uint16_t>(row);
            const auto* validityMask = pair.validityMask.ptr<std::uint8_t>(row);
            const auto* distanceA = pair.distanceA.ptr<float>(row);
            const auto* distanceB = pair.distanceB.ptr<float>(row);
            const auto* lowFrequencyA = pair.lowFrequencyA.ptr<float>(row);
            const auto* lowFrequencyB = pair.lowFrequencyB.ptr<float>(row);
            auto* correctionSum = accumulator.correctionSum.ptr<float>(pair.localOrigin.y + row);
            auto* normalizationWeightSum =
                accumulator.normalizationWeightSum.ptr<float>(pair.localOrigin.y + row);
            for (int column = 0; column < pair.area.width; ++column) {
                if (validityMask[column] == 0) continue;
                float seamWeight = 0.0F;
                float luminanceDifference = 0.0F;
                if (labels[column] == pair.tileIdA && distanceA[column] <= SEAM_BLEND_RADIUS) {
                    seamWeight =
                        SEAM_BLEND_HALF * (1.0F - distanceA[column] / static_cast<float>(SEAM_BLEND_RADIUS));
                    luminanceDifference = lowFrequencyB[column] - lowFrequencyA[column];
                } else if (labels[column] == pair.tileIdB && distanceB[column] <= SEAM_BLEND_RADIUS) {
                    seamWeight =
                        SEAM_BLEND_HALF * (1.0F - distanceB[column] / static_cast<float>(SEAM_BLEND_RADIUS));
                    luminanceDifference = lowFrequencyA[column] - lowFrequencyB[column];
                } else {
                    continue;
                }
                const float normalizationWeight = seamWeight * availableOverlapWeight(pair, {column, row});
                if (normalizationWeight <= 0.0F) continue;
                correctionSum[pair.localOrigin.x + column] += normalizationWeight * luminanceDifference;
                normalizationWeightSum[pair.localOrigin.x + column] += normalizationWeight;
            }
        }

        void accumulateSeamPair(const SeamPairBuffers& pair, SeamBlendAccumulator& accumulator) {
            for (int row = 0; row < pair.area.height; ++row) accumulateSeamRow(pair, row, accumulator);
        }

        void applySeamCorrections(DataNs::CompositeBlock& block, const SeamBlendAccumulator& accumulator) {
            for (int row = 0; row < block.blockRect.height; ++row) {
                auto* pixels = block.imageRgb.ptr<cv::Vec<std::uint16_t, 3>>(row);
                const auto* correctionSum = accumulator.correctionSum.ptr<float>(row);
                const auto* normalizationWeightSum = accumulator.normalizationWeightSum.ptr<float>(row);
                for (int column = 0; column < block.blockRect.width; ++column) {
                    if (normalizationWeightSum[column] == 0.0F) continue;
                    const float normalizationWeight = std::max(normalizationWeightSum[column], 1.0F);
                    const float correction = correctionSum[column] / normalizationWeight;
                    for (int channel = 0; channel < CHANNEL_COUNT_COLOR; ++channel)
                        pixels[column][channel] =
                            cv::saturate_cast<std::uint16_t>(static_cast<float>(pixels[column][channel]) + correction);
                }
            }
        }

        void blendSeamLuminance(DataNs::CompositeBlock& block, const FusionContext& context) {
            SeamBlendAccumulator accumulator{
                cv::Mat::zeros(block.blockRect.size(), CV_32FC1),
                cv::Mat::zeros(block.blockRect.size(), CV_32FC1),
            };
            for (std::size_t indexA = 0; indexA < context.tiles.size(); ++indexA)
                for (std::size_t indexB = indexA + 1; indexB < context.tiles.size(); ++indexB) {
                    SeamPairBuffers pair;
                    if (prepareSeamPair(block, context.tiles[indexA], context.tiles[indexB], pair))
                        accumulateSeamPair(pair, accumulator);
                }
            applySeamCorrections(block, accumulator);
        }

        DataNs::CompositeBlock renderBaseBlock(const cv::Rect& blockRect, const FusionContext& context) {
            DataNs::CompositeBlock block{cv::Mat::zeros(blockRect.size(), CV_16UC3),
                                         cv::Mat::zeros(blockRect.size(), CV_16UC1),
                                         cv::Mat::zeros(blockRect.size(), CV_8UC1), blockRect};
            for (const PlacedTile& tile : context.tiles) renderTileInBlock(tile, block);
            return block;
        }

        cv::Rect expandBlockRect(const cv::Rect& blockRect, cv::Size canvasSize) {
            const cv::Rect expanded(blockRect.x - SEAM_WORKING_MARGIN, blockRect.y - SEAM_WORKING_MARGIN,
                                    blockRect.width + 2 * SEAM_WORKING_MARGIN,
                                    blockRect.height + 2 * SEAM_WORKING_MARGIN);
            return expanded & cv::Rect({0, 0}, canvasSize);
        }

        DataNs::CompositeBlock cropCompositeBlock(const DataNs::CompositeBlock& block, const cv::Rect& cropRect) {
            const cv::Rect localCrop(cropRect.tl() - block.blockRect.tl(), cropRect.size());
            return {block.imageRgb(localCrop).clone(), block.provenance(localCrop).clone(), block.mask(localCrop).clone(),
                    cropRect};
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
                         const std::vector<std::uint8_t>& iccProfile = {}) {
            writers.image.setIccProfile(iccProfile);
            return writers.image.open(mosaic.imagePath, mosaic.canvasSize, CV_16UC3, errorMessage) &&
                   writers.provenance.open(mosaic.provenancePath, mosaic.canvasSize, CV_16UC1, errorMessage) &&
                   writers.mask.open(mosaic.maskPath, mosaic.canvasSize, CV_8UC1, errorMessage);
        }

        bool writeBlock(MosaicWriters& writers, const DataNs::CompositeBlock& block, std::string& errorMessage) {
            const cv::Point origin = block.blockRect.tl();
            return writers.image.writeBlock(origin, block.imageRgb, errorMessage) &&
                   writers.provenance.writeBlock(origin, block.provenance, errorMessage) &&
                   writers.mask.writeBlock(origin, block.mask, errorMessage);
        }

        bool closeWriters(MosaicWriters& writers, std::string& errorMessage) {
            return writers.image.close(errorMessage) && writers.provenance.close(errorMessage) &&
                   writers.mask.close(errorMessage);
        }

        // Un bloc à la fois : calculé, écrit dans les trois fichiers, puis libéré. Après un échec, les writers
        // détruits suppriment leurs temporaires.
        void writeMosaic(const FusionContext& context, const DataNs::Mosaic& mosaic) {
            MosaicWriters writers;
            std::string errorMessage;
            bool isWritten = openWriters(writers, mosaic, errorMessage, context.iccProfile);
            for (const cv::Rect& blockRect : blockRectangles(context.canvasSize)) {
                if (!isWritten) break;
                isWritten = writeBlock(writers, renderBlock(blockRect, context), errorMessage);
            }
            if (!isWritten || !closeWriters(writers, errorMessage))
                throw std::runtime_error("fusion: cannot write the mosaic: " + errorMessage);
        }

        FusionInputs readInputs(const StepNs::DataStoreClass& dataStore) {
            const bool hasIntensityCorrection = dataStore.has("intensityCorrection");
            return {dataStore.get<DataNs::TileList>("tiles"),
                    dataStore.get<std::vector<DataNs::TilePositionData>>("positions"),
                    dataStore.get<std::vector<DataNs::TileTerritory>>("territories"),
                    hasIntensityCorrection ? &dataStore.get<DataNs::IntensityCorrection>("intensityCorrection") : nullptr};
        }

    }

    DataNs::CompositeBlock renderBlock(const cv::Rect& blockRect, const FusionContext& context) {
        const cv::Rect workingRect = expandBlockRect(blockRect, context.canvasSize);
        DataNs::CompositeBlock block = renderBaseBlock(workingRect, context);
        blendSeamLuminance(block, context);
        return workingRect == blockRect ? std::move(block) : cropCompositeBlock(block, blockRect);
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
        const DataNs::Mosaic mosaic = makeMosaicPaths(resolveMosaicDirectory(configJson), {});
        return Json::array({IONs::computeFileFingerprint(mosaic.imagePath),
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
            output.value = makeMosaicPaths(mosaicDirectory, context.canvasSize);
            writeMosaic(context, output.value);
            dataStore->replace(output.key, output.value);
            result["image"] = output.value.imagePath.u8string();
            result["canvasSize"] = {output.value.canvasSize.width, output.value.canvasSize.height};
            result["blockCount"] = blockRectangles(output.value.canvasSize).size();
            return true;
        } catch (const std::exception& exception) {
            result["error"] = exception.what();
            return false;
        }
    }

}
