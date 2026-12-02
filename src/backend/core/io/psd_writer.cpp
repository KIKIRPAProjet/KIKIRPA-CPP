#include "core/io/psd_writer.h"

#include "core/io/file_replacement.h"
#include "core/io/pyramidal_tiff_reader.h"
#include "core/io/unicode_path.h"

#include <opencv2/core/mat.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>
#include <vector>

namespace IONs {
    namespace fs = std::filesystem;

    namespace {
        constexpr std::uint32_t MAXIMUM_PSD_DIMENSION = 30000;
        constexpr std::uint32_t MAXIMUM_PSB_DIMENSION = 300000;
        constexpr std::uint64_t MAXIMUM_PSD_FILE_SIZE = 0x7fffffffULL;
        constexpr int ROWS_PER_READ = 16;
        constexpr std::array<char, 4> PSD_SIGNATURE{'8', 'B', 'P', 'S'};
        constexpr std::array<char, 4> RESOURCE_SIGNATURE{'8', 'B', 'I', 'M'};

        void writeU16(std::ostream &output, std::uint16_t value) {
            const std::array<char, 2> bytes{static_cast<char>(value >> 8), static_cast<char>(value & 0xff)};
            output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }

        void writeU32(std::ostream &output, std::uint32_t value) {
            const std::array<char, 4> bytes{
                static_cast<char>(value >> 24), static_cast<char>((value >> 16) & 0xff),
                static_cast<char>((value >> 8) & 0xff), static_cast<char>(value & 0xff)
            };
            output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }

        void writeU64(std::ostream &output, std::uint64_t value) {
            writeU32(output, static_cast<std::uint32_t>(value >> 32));
            writeU32(output, static_cast<std::uint32_t>(value));
        }

        void writePhotoshopHeader(std::ostream &output, bool isLargeDocument, std::uint32_t width,
                                  std::uint32_t height, const std::vector<std::uint8_t> &iccProfile) {
            output.write(PSD_SIGNATURE.data(), static_cast<std::streamsize>(PSD_SIGNATURE.size()));
            writeU16(output, isLargeDocument ? 2 : 1);
            const std::array<char, 6> reserved{};
            output.write(reserved.data(), static_cast<std::streamsize>(reserved.size()));
            writeU16(output, 3);
            writeU32(output, height);
            writeU32(output, width);
            writeU16(output, 16);
            writeU16(output, 3); // RGB
            writeU32(output, 0); // Color mode data

            const std::uint32_t resourcePadding = static_cast<std::uint32_t>(iccProfile.size() % 2);
            const std::uint32_t resourceSize = iccProfile.empty()
                                                   ? 0
                                                   : static_cast<std::uint32_t>(
                                                       12 + iccProfile.size() + resourcePadding);
            writeU32(output, resourceSize);
            if (!iccProfile.empty()) {
                output.write(RESOURCE_SIGNATURE.data(), static_cast<std::streamsize>(RESOURCE_SIGNATURE.size()));
                writeU16(output, 0x040f); // ICC profile
                output.put('\0'); // Pascal string name length
                output.put('\0'); // even padding
                writeU32(output, static_cast<std::uint32_t>(iccProfile.size()));
                output.write(reinterpret_cast<const char *>(iccProfile.data()),
                             static_cast<std::streamsize>(iccProfile.size()));
                if (resourcePadding != 0) output.put('\0');
            }

            if (isLargeDocument)
                writeU64(output, 0); // PSB: 64-bit layer and mask section length
            else
                writeU32(output, 0); // PSD: 32-bit layer and mask section length
            writeU16(output, 0); // Raw compression
        }

        void removeTemporaryFile(const std::filesystem::path &path) {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    }

    namespace {
        bool writePhotoshopImage(const std::filesystem::path &sourceTiffPath, const cv::Rect &region,
                                 const std::filesystem::path &destinationPath, std::string &errorMessage,
                                 bool isLargeDocument) {
            errorMessage.clear();
            if (region.x < 0 || region.y < 0 || region.width <= 0 || region.height <= 0) {
                errorMessage = isLargeDocument
                                   ? "PSB region must have positive dimensions and non-negative coordinates"
                                   : "PSD region must have positive dimensions and non-negative coordinates";
                return false;
            }
            const std::uint32_t maximumDimension = isLargeDocument ? MAXIMUM_PSB_DIMENSION : MAXIMUM_PSD_DIMENSION;
            if (static_cast<std::uint32_t>(region.width) > maximumDimension ||
                static_cast<std::uint32_t>(region.height) > maximumDimension) {
                errorMessage = isLargeDocument
                                   ? "PSB dimensions cannot exceed 300000 pixels"
                                   : "PSD dimensions cannot exceed 30000 pixels";
                return false;
            }

            const std::uint64_t pixelBytes = static_cast<std::uint64_t>(region.width) *
                                             static_cast<std::uint64_t>(region.height) * 3 * sizeof(std::uint16_t);
            if (!isLargeDocument && pixelBytes + 40 > MAXIMUM_PSD_FILE_SIZE) {
                errorMessage = "PSD file would exceed the 2 GiB format limit";
                return false;
            }

            const fs::path temporaryPath = makeTemporaryPath(destinationPath);
            std::error_code filesystemError;
            try {
                PyramidalTiffReaderClass reader(sourceTiffPath);
                int sourceWidth = 0;
                int sourceHeight = 0;
                if (!reader.getLevelDimensions(0, sourceWidth, sourceHeight, errorMessage)) return false;
                if (static_cast<std::int64_t>(region.x) + region.width > sourceWidth ||
                    static_cast<std::int64_t>(region.y) + region.height > sourceHeight) {
                    errorMessage = isLargeDocument
                                       ? "PSB region extends beyond the source TIFF"
                                       : "PSD region extends beyond the source TIFF";
                    return false;
                }

                std::vector<std::uint8_t> iccProfile;
                double scaleX = 1.0;
                double scaleY = 1.0;
                if (!reader.readMetadata(iccProfile, scaleX, scaleY, errorMessage)) return false;
                if (iccProfile.size() > std::numeric_limits<std::uint32_t>::max() - 12U) {
                    errorMessage = "ICC profile is too large to store in a Photoshop document";
                    return false;
                }
                const std::uint64_t resourceBytes =
                        iccProfile.empty() ? 0 : 12 + iccProfile.size() + iccProfile.size() % 2;
                if (!isLargeDocument && pixelBytes + 40 + resourceBytes > MAXIMUM_PSD_FILE_SIZE) {
                    errorMessage = "PSD file would exceed the 2 GiB format limit";
                    return false;
                }

                std::ofstream output(temporaryPath, std::ios::binary | std::ios::trunc);
                if (!output) {
                    errorMessage = "cannot create Photoshop temporary file '" + pathToUtf8(temporaryPath) + "'";
                    return false;
                }
                writePhotoshopHeader(output, isLargeDocument, static_cast<std::uint32_t>(region.width),
                                     static_cast<std::uint32_t>(region.height), iccProfile);

                std::vector<std::uint8_t> rowBytes(static_cast<std::size_t>(region.width) * sizeof(std::uint16_t));
                for (int channel = 0; channel < 3; ++channel) {
                    for (int rowOffset = 0; rowOffset < region.height; rowOffset += ROWS_PER_READ) {
                        const int rowCount = std::min(ROWS_PER_READ, region.height - rowOffset);
                        cv::Mat pixels;
                        if (!reader.readRegion(0, cv::Rect(region.x, region.y + rowOffset, region.width, rowCount),
                                               pixels, errorMessage)) {
                            output.close();
                            removeTemporaryFile(temporaryPath);
                            return false;
                        }
                        if (pixels.type() != CV_16UC3) {
                            errorMessage = "Photoshop export requires a 16-bit RGB source TIFF";
                            output.close();
                            removeTemporaryFile(temporaryPath);
                            return false;
                        }
                        for (int row = 0; row < pixels.rows; ++row) {
                            const std::uint16_t *pixel = pixels.ptr<std::uint16_t>(row);
                            for (int column = 0; column < pixels.cols; ++column) {
                                const std::uint16_t sample = pixel[column * 3 + channel];
                                rowBytes[static_cast<std::size_t>(column) * 2] = static_cast<std::uint8_t>(sample >> 8);
                                rowBytes[static_cast<std::size_t>(column) * 2 + 1] = static_cast<std::uint8_t>(
                                    sample & 0xff);
                            }
                            output.write(reinterpret_cast<const char *>(rowBytes.data()),
                                         static_cast<std::streamsize>(rowBytes.size()));
                        }
                        if (!output) {
                            errorMessage = "cannot write Photoshop image data";
                            output.close();
                            removeTemporaryFile(temporaryPath);
                            return false;
                        }
                    }
                }
                output.close();
                if (!output) {
                    errorMessage = "cannot finish writing Photoshop image data";
                    removeTemporaryFile(temporaryPath);
                    return false;
                }
            } catch (const std::exception &exception) {
                removeTemporaryFile(temporaryPath);
                errorMessage = exception.what();
                return false;
            }

            if (replaceFile(temporaryPath, destinationPath, errorMessage)) return true;
            fs::remove(temporaryPath, filesystemError);
            return false;
        }
    }

    bool writePsd(const std::filesystem::path &sourceTiffPath, const cv::Rect &region,
                  const std::filesystem::path &destinationPath, std::string &errorMessage) {
        return writePhotoshopImage(sourceTiffPath, region, destinationPath, errorMessage, false);
    }

    bool writePsb(const std::filesystem::path &sourceTiffPath, const cv::Rect &region,
                  const std::filesystem::path &destinationPath, std::string &errorMessage) {
        return writePhotoshopImage(sourceTiffPath, region, destinationPath, errorMessage, true);
    }
}
