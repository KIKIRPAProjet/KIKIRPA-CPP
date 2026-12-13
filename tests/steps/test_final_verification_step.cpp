// tests/steps/test_final_verification_step.cpp
#include "algorithms/verification/final_verification.h"
#include "core/checkpoint/checkpoint.h"
#include "core/data/algorithm_types.h"
#include "core/data/exported_image.h"
#include "core/data/quality_report.h"
#include "core/data/tile.h"
#include "core/data/verification_report.h"
#include "core/io/tiled_tiff_writer.h"
#include "core/step/data_store.h"
#include "steps/export_step.h"
#include "steps/final_verification_step.h"

#include <gtest/gtest.h>
#include <opencv2/core/hal/interface.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>
#include <opencv2/imgcodecs.hpp>
#include <tiff.h>
#include <tiffio.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {

    namespace fs = std::filesystem;

    constexpr std::uint32_t REFERENCE_WIDTH = 100;
    constexpr std::uint32_t REFERENCE_HEIGHT = 50;
    constexpr std::uint32_t OUTPUT_WIDTH = 120;
    constexpr std::uint32_t OUTPUT_HEIGHT = 60;
    constexpr std::uint32_t SMALL_IMAGE_WIDTH = 20;
    constexpr std::uint32_t SMALL_IMAGE_HEIGHT = 10;
    constexpr std::uint32_t JPEG_WIDTH = 24;
    constexpr std::uint32_t JPEG_HEIGHT = 12;
    constexpr std::uint32_t JPEG_OUTPUT_HEIGHT = 16;
    constexpr std::uint32_t CHECKPOINT_IMAGE_WIDTH = 30;
    constexpr std::uint32_t CHECKPOINT_IMAGE_HEIGHT = 20;
    constexpr std::uint32_t CHECKPOINT_OUTPUT_WIDTH = 32;
    constexpr std::uint16_t TEST_BITS_PER_SAMPLE = 8;
    constexpr std::uint16_t TEST_RGB_SAMPLES_PER_PIXEL = 3;
    constexpr std::uint16_t TEST_EXIF_TIFF_MAGIC = 42;
    constexpr std::uint32_t TEST_EXIF_FIRST_IFD_OFFSET = 8;
    constexpr std::uint16_t TEST_EXIF_ORIENTATION = 6;
    constexpr std::uint16_t TEST_EXIF_ORIENTATION_TAG = 0x0112;
    constexpr std::uint16_t TEST_EXIF_MAKE_TAG = 0x010F;
    constexpr std::uint8_t DIFFERENT_PROFILE_LAST_BYTE = 5;
    constexpr std::uint8_t JPEG_APP1_MARKER = 0xE1;
    constexpr std::uint8_t JPEG_APP2_MARKER_PREFIX = 0xFF;
    constexpr std::uint8_t JPEG_APP2_MARKER = 0xE2;
    constexpr std::uint8_t JPEG_START_OF_IMAGE = 0xD8;
    constexpr std::uint8_t BYTE_MASK = 0xFF;
    constexpr std::size_t BYTE_SHIFT = 8;
    constexpr std::uint16_t TRUNCATED_JPEG_SEGMENT_LENGTH = 16;
    constexpr int MOSAIC_SIDE = 64;
    constexpr std::uint16_t MOSAIC_VALUE = 30000;
    constexpr std::uint8_t MOSAIC_VALID = 255;

    struct TiffParameters {
        std::uint32_t width;                        // Largeur inscrite dans le répertoire TIFF.
        std::uint32_t height;                       // Hauteur inscrite dans le répertoire TIFF.
        std::vector<std::uint8_t> iccProfile = {};   // Profil optionnel utilisé par les tests ICC.
        std::uint16_t orientation = ORIENTATION_TOPLEFT; // Orientation TIFF facultative à simuler.
        std::uint16_t samplesPerPixel = 1;           // Nombre de composantes TIFF.
        std::uint16_t photometric = PHOTOMETRIC_MINISBLACK; // Interprétation des échantillons TIFF.
    };

    struct TemporaryDirectory {
        fs::path path;

        // Crée un répertoire propre à ce test afin que les exécutions parallèles restent isolées.
        TemporaryDirectory() {
            static std::atomic_uint64_t nextId = 0;
            const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
            for (;;) {
                path = fs::temp_directory_path() /
                       ("kikirpa_final_verification_test_" + std::to_string(timestamp) + "_" +
                        std::to_string(nextId.fetch_add(1)));
                std::error_code errorCode;
                if (fs::create_directory(path, errorCode)) return;
                if (errorCode) throw fs::filesystem_error("cannot create test directory", path, errorCode);
            }
        }

        // Supprime les fixtures du test une fois les assertions terminées.
        ~TemporaryDirectory() {
            std::error_code errorCode;
            fs::remove_all(path, errorCode);
        }
    };

    // Génère une image TIFF minimale dont les tags sont entièrement contrôlés par le test.
    void writeTiff(const fs::path& path, const TiffParameters& parameters) {
        // Générer un TIFF minimal avec les tags demandés par l'algorithme, sans dépendre de données externes.
        TIFF* tiffFile = TIFFOpen(path.string().c_str(), "w");
        ASSERT_NE(tiffFile, nullptr);
        ASSERT_TRUE(TIFFSetField(tiffFile, TIFFTAG_IMAGEWIDTH, parameters.width));
        ASSERT_TRUE(TIFFSetField(tiffFile, TIFFTAG_IMAGELENGTH, parameters.height));
        ASSERT_TRUE(TIFFSetField(tiffFile, TIFFTAG_SAMPLESPERPIXEL, parameters.samplesPerPixel));
        ASSERT_TRUE(TIFFSetField(tiffFile, TIFFTAG_BITSPERSAMPLE, TEST_BITS_PER_SAMPLE));
        ASSERT_TRUE(TIFFSetField(tiffFile, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT));
        ASSERT_TRUE(TIFFSetField(tiffFile, TIFFTAG_PHOTOMETRIC, parameters.photometric));
        ASSERT_TRUE(TIFFSetField(tiffFile, TIFFTAG_COMPRESSION, COMPRESSION_NONE));
        ASSERT_TRUE(TIFFSetField(tiffFile, TIFFTAG_ORIENTATION, parameters.orientation));
        ASSERT_TRUE(TIFFSetField(tiffFile, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG));
        ASSERT_TRUE(TIFFSetField(tiffFile, TIFFTAG_ROWSPERSTRIP, parameters.height));
        if (!parameters.iccProfile.empty())
            ASSERT_TRUE(TIFFSetField(tiffFile, TIFFTAG_ICCPROFILE,
                                     static_cast<std::uint32_t>(parameters.iccProfile.size()),
                                     parameters.iccProfile.data()));

        const std::size_t rowSize = static_cast<std::size_t>(parameters.width) * parameters.samplesPerPixel;
        std::vector<std::uint8_t> row(rowSize, 0);
        for (std::uint32_t rowIndex = 0; rowIndex < parameters.height; ++rowIndex)
            ASSERT_GE(TIFFWriteScanline(tiffFile, row.data(), rowIndex, 0), 0);
        TIFFClose(tiffFile);
    }

    // Écrit exactement les octets fournis pour créer des entrées JPEG invalides ou tronquées.
    void writeBytes(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
        std::ofstream output(path, std::ios::binary);   // ofstream tronque par défaut
        output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        ASSERT_TRUE(output.good());
    }

    // Insère un segment applicatif après SOI pour tester un chemin de lecture JPEG ciblé.
    void addJpegSegment(
        const fs::path& path, std::uint8_t marker, const std::vector<std::uint8_t>& payload
    ) {
        std::ifstream input(path, std::ios::binary);
        const std::vector<char> jpegBytes(
            (std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>{});
        ASSERT_GE(jpegBytes.size(), 2u);

        const std::uint16_t segmentLength = static_cast<std::uint16_t>(payload.size() + 2);
        std::ofstream output(path, std::ios::binary);   // ofstream tronque par défaut
        output.write(jpegBytes.data(), 2);
        const std::uint8_t markerAndLength[] = {
            JPEG_APP2_MARKER_PREFIX, marker,
            static_cast<std::uint8_t>(segmentLength >> BYTE_SHIFT),
            static_cast<std::uint8_t>(segmentLength & BYTE_MASK)
        };
        output.write(reinterpret_cast<const char*>(markerAndLength), sizeof(markerAndLength));
        output.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
        output.write(jpegBytes.data() + 2,
                     static_cast<std::streamsize>(jpegBytes.size() - 2));
        ASSERT_TRUE(output.good());
    }

    // Insère un profil ICC dans un segment APP2 pour exercer son assemblage ordonné.
    void addJpegIccProfile(
        const fs::path& path, const std::vector<std::uint8_t>& profile,
        std::uint8_t chunkIndex = 1, std::uint8_t chunkCount = 1
    ) {
        std::vector<std::uint8_t> payload{
            'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0, chunkIndex, chunkCount
        };
        payload.insert(payload.end(), profile.begin(), profile.end());
        addJpegSegment(path, JPEG_APP2_MARKER, payload);
    }

    enum class ByteOrder : std::uint8_t { LittleEndian, BigEndian };

    // Ajoute un entier de ByteCount octets au payload EXIF dans l'ordre annoncé par son en-tête TIFF.
    template <std::size_t ByteCount>
    void appendExifInteger(std::vector<std::uint8_t>& payload, std::uint32_t value, ByteOrder order) {
        for (std::size_t index = 0; index < ByteCount; ++index) {
            const std::size_t shiftIndex = order == ByteOrder::LittleEndian ? index : ByteCount - index - 1;
            payload.push_back(static_cast<std::uint8_t>(value >> (shiftIndex * BYTE_SHIFT)));
        }
    }

    // Construit un segment EXIF minimal avec une orientation et un tag Make, ou un IFD tronqué.
    std::vector<std::uint8_t> makeExifPayload(bool littleEndian, bool truncated = false) {
        std::vector<std::uint8_t> payload{'E', 'x', 'i', 'f', 0, 0};
        payload.push_back(littleEndian ? 'I' : 'M');
        payload.push_back(littleEndian ? 'I' : 'M');
        const ByteOrder order = littleEndian ? ByteOrder::LittleEndian : ByteOrder::BigEndian;
        appendExifInteger<2>(payload, TEST_EXIF_TIFF_MAGIC, order);
        appendExifInteger<4>(payload, TEST_EXIF_FIRST_IFD_OFFSET, order);
        appendExifInteger<2>(payload, truncated ? 1 : 2, order);
        if (truncated) return payload;

        appendExifInteger<2>(payload, TEST_EXIF_ORIENTATION_TAG, order);
        appendExifInteger<2>(payload, 3, order);
        appendExifInteger<4>(payload, 1, order);
        appendExifInteger<2>(payload, TEST_EXIF_ORIENTATION, order);
        appendExifInteger<2>(payload, 0, order);

        appendExifInteger<2>(payload, TEST_EXIF_MAKE_TAG, order);
        appendExifInteger<2>(payload, 2, order);
        appendExifInteger<4>(payload, 4, order);
        payload.insert(payload.end(), {'K', 'I', 'K', 0});
        appendExifInteger<4>(payload, 0, order);
        return payload;
    }

    // Vérifie les écarts dimensionnels et les ratios, sans introduire de comparaison de résolution.
    TEST(FinalVerification, ReportsDimensionsAndAspectRatios) {
        TemporaryDirectory directory;
        const fs::path inputPath = directory.path / "reference.tif";
        const fs::path outputPath = directory.path / "reconstructed.tif";
        writeTiff(inputPath, {REFERENCE_WIDTH, REFERENCE_HEIGHT});
        writeTiff(outputPath, {OUTPUT_WIDTH, OUTPUT_HEIGHT});

        const auto report = VerificationNs::compareImages(inputPath, outputPath);
        EXPECT_EQ(report.at("status"), "report_ready");
        EXPECT_EQ(report.at("dimensions").at("difference").at("width"), OUTPUT_WIDTH - REFERENCE_WIDTH);
        EXPECT_EQ(report.at("dimensions").at("difference").at("height"), OUTPUT_HEIGHT - REFERENCE_HEIGHT);
        EXPECT_DOUBLE_EQ(report.at("dimensions").at("outputToInputRatio").at("width").get<double>(), 1.2);
        EXPECT_DOUBLE_EQ(report.at("dimensions").at("outputToInputRatio").at("height").get<double>(), 1.2);
        EXPECT_FALSE(report.contains("resolution"));
    }

    // Vérifie qu'une différence de profil est signalée sans prétendre conclure sur l'équivalence visuelle.
    TEST(FinalVerification, ReportsMetadataAndIccByteIdentity) {
        TemporaryDirectory directory;
        const fs::path inputPath = directory.path / "reference.tif";
        const fs::path outputPath = directory.path / "reconstructed.tif";
        const std::vector<std::uint8_t> inputProfile{1, 2, 3, 4};
        const std::vector<std::uint8_t> outputProfile{1, 2, 3, DIFFERENT_PROFILE_LAST_BYTE};
        writeTiff(inputPath, {SMALL_IMAGE_WIDTH, SMALL_IMAGE_HEIGHT, inputProfile, ORIENTATION_TOPLEFT});
        writeTiff(outputPath, {SMALL_IMAGE_WIDTH, SMALL_IMAGE_HEIGHT, outputProfile, ORIENTATION_BOTLEFT});

        const auto report = VerificationNs::compareImages(inputPath, outputPath);
        EXPECT_EQ(report.at("iccProfile").at("colorimetricEquivalence"), "colorimetric_equivalence_undetermined");
        EXPECT_FALSE(report.at("iccProfile").at("identicalBytes").get<bool>());
        EXPECT_FALSE(report.at("metadataComparisons").at("orientation").at("equal").get<bool>());
        EXPECT_FALSE(report.at("differences").empty());
        EXPECT_FALSE(report.at("warnings").empty());
    }

    // Vérifie que des profils identiques octet par octet reçoivent le statut correspondant.
    TEST(FinalVerification, ReportsIdenticalIccProfileBytes) {
        TemporaryDirectory directory;
        const fs::path inputPath = directory.path / "reference.tif";
        const fs::path outputPath = directory.path / "reconstructed.tif";
        const std::vector<std::uint8_t> profile{1, 2, 3, 4};
        writeTiff(inputPath, {SMALL_IMAGE_WIDTH, SMALL_IMAGE_HEIGHT, profile});
        writeTiff(outputPath, {SMALL_IMAGE_WIDTH, SMALL_IMAGE_HEIGHT, profile});

        const auto report = VerificationNs::compareImages(inputPath, outputPath);
        EXPECT_TRUE(report.at("iccProfile").at("identicalBytes").get<bool>());
        EXPECT_EQ(report.at("iccProfile").at("colorimetricEquivalence"), "identical_profile_data");
    }

    // Vérifie la lecture d'une référence JPEG et sa comparaison à une sortie TIFF.
    TEST(FinalVerification, HandlesJpegMetadata) {
        TemporaryDirectory directory;
        const fs::path inputPath = directory.path / "reference.jpg";
        const fs::path outputPath = directory.path / "reconstructed.tif";
        ASSERT_TRUE(cv::imwrite(inputPath.string(), cv::Mat::zeros(JPEG_HEIGHT, JPEG_WIDTH, CV_8UC3)));
        writeTiff(outputPath, {
            JPEG_WIDTH, JPEG_OUTPUT_HEIGHT, {}, ORIENTATION_TOPLEFT,
            TEST_RGB_SAMPLES_PER_PIXEL, PHOTOMETRIC_RGB
        });

        const auto report = VerificationNs::compareImages(inputPath, outputPath);
        EXPECT_EQ(report.at("inputImage").at("format"), "JPEG");
        EXPECT_EQ(report.at("outputImage").at("format"), "TIFF");
        EXPECT_EQ(report.at("dimensions").at("input").at("width"), JPEG_WIDTH);
        EXPECT_EQ(report.at("dimensions").at("input").at("height"), JPEG_HEIGHT);
        EXPECT_EQ(report.at("dimensions").at("difference").at("height"), JPEG_OUTPUT_HEIGHT - JPEG_HEIGHT);
        EXPECT_FALSE(report.at("metadataComparisons").contains("compression"));
        EXPECT_FALSE(report.at("metadataComparisons").contains("photometricInterpretation"));
        EXPECT_FALSE(report.at("metadataComparisons").contains("planarConfiguration"));
        for (const auto& difference : report.at("differences"))
            EXPECT_NE(difference.at("property"), "jpegMetadataSegment");
    }

    // Vérifie qu'une référence JPEG et un TIFF équivalents ne produisent pas de faux écarts d'encodage.
    TEST(FinalVerification, DoesNotReportFormatSpecificDifferencesForEquivalentImages) {
        TemporaryDirectory directory;
        const fs::path inputPath = directory.path / "reference.jpg";
        const fs::path outputPath = directory.path / "reconstructed.tif";
        ASSERT_TRUE(cv::imwrite(inputPath.string(), cv::Mat::zeros(JPEG_HEIGHT, JPEG_WIDTH, CV_8UC3)));
        writeTiff(outputPath, {
            JPEG_WIDTH, JPEG_HEIGHT, {}, ORIENTATION_TOPLEFT,
            TEST_RGB_SAMPLES_PER_PIXEL, PHOTOMETRIC_RGB
        });

        const auto report = VerificationNs::compareImages(inputPath, outputPath);
        EXPECT_TRUE(report.at("differences").empty()) << report.at("differences").dump();
        EXPECT_TRUE(report.at("metadataComparisons").at("bitsPerSample").at("equal").get<bool>());
        EXPECT_TRUE(report.at("metadataComparisons").at("samplesPerPixel").at("equal").get<bool>());
        EXPECT_TRUE(report.at("metadataComparisons").at("orientation").at("equal").get<bool>());
        EXPECT_FALSE(report.at("metadataComparisons").contains("compression"));
        EXPECT_TRUE(report.at("inputImage").at("metadata").contains("compression"));
        EXPECT_TRUE(report.at("outputImage").at("metadata").contains("compression"));
    }

    // Vérifie que l'orientation TIFF 6 inverse les dimensions affichées sans écraser les dimensions stockées.
    TEST(FinalVerification, ReportsStoredAndDisplayedDimensionsForTiffOrientation) {
        TemporaryDirectory directory;
        const fs::path inputPath = directory.path / "reference.tif";
        const fs::path outputPath = directory.path / "reconstructed.tif";
        writeTiff(inputPath, {SMALL_IMAGE_WIDTH, SMALL_IMAGE_HEIGHT, {}, ORIENTATION_RIGHTTOP});
        writeTiff(outputPath, {SMALL_IMAGE_HEIGHT, SMALL_IMAGE_WIDTH});

        const auto report = VerificationNs::compareImages(inputPath, outputPath);
        EXPECT_EQ(report.at("dimensions").at("input").at("width"), SMALL_IMAGE_WIDTH);
        EXPECT_EQ(report.at("dimensions").at("input").at("height"), SMALL_IMAGE_HEIGHT);
        EXPECT_EQ(report.at("dimensions").at("displayed").at("input").at("width"), SMALL_IMAGE_HEIGHT);
        EXPECT_EQ(report.at("dimensions").at("displayed").at("input").at("height"), SMALL_IMAGE_WIDTH);
        EXPECT_EQ(report.at("dimensions").at("displayed").at("difference").at("width"), 0);
        EXPECT_EQ(report.at("dimensions").at("displayed").at("difference").at("height"), 0);
        EXPECT_FALSE(report.at("warnings").empty());
    }

    // Vérifie le décodage EXIF little-endian et big-endian, y compris les champs texte inline.
    TEST(FinalVerification, ReadsJpegExifInBothByteOrders) {
        TemporaryDirectory directory;
        const fs::path outputPath = directory.path / "reconstructed.tif";
        const fs::path littleEndianPath = directory.path / "little-endian.jpg";
        const fs::path bigEndianPath = directory.path / "big-endian.jpg";
        ASSERT_TRUE(cv::imwrite(
            littleEndianPath.string(), cv::Mat::zeros(JPEG_HEIGHT, JPEG_WIDTH, CV_8UC3)));
        ASSERT_TRUE(cv::imwrite(
            bigEndianPath.string(), cv::Mat::zeros(JPEG_HEIGHT, JPEG_WIDTH, CV_8UC3)));
        addJpegSegment(littleEndianPath, JPEG_APP1_MARKER, makeExifPayload(true));
        addJpegSegment(bigEndianPath, JPEG_APP1_MARKER, makeExifPayload(false));
        writeTiff(outputPath, {JPEG_HEIGHT, JPEG_WIDTH});

        const auto littleEndianReport = VerificationNs::compareImages(littleEndianPath, outputPath);
        const auto bigEndianReport = VerificationNs::compareImages(bigEndianPath, outputPath);
        EXPECT_EQ(littleEndianReport.at("inputImage").at("metadata").at("exif").at("parseStatus"), "parsed");
        EXPECT_EQ(bigEndianReport.at("inputImage").at("metadata").at("exif").at("parseStatus"), "parsed");
        EXPECT_EQ(littleEndianReport.at("inputImage").at("metadata").at("exif").at("orientation"), 6);
        EXPECT_EQ(bigEndianReport.at("inputImage").at("metadata").at("exif").at("orientation"), 6);
        EXPECT_EQ(littleEndianReport.at("inputImage").at("metadata").at("exif").at("make"), "KIK");
        EXPECT_EQ(bigEndianReport.at("inputImage").at("metadata").at("exif").at("make"), "KIK");
        EXPECT_EQ(
            littleEndianReport.at("dimensions").at("displayed").at("difference").at("width"), 0);
        EXPECT_EQ(
            littleEndianReport.at("dimensions").at("displayed").at("difference").at("height"), 0);
        EXPECT_EQ(
            bigEndianReport.at("dimensions").at("displayed").at("difference").at("width"), 0);
        EXPECT_EQ(
            bigEndianReport.at("dimensions").at("displayed").at("difference").at("height"), 0);
    }

    // Vérifie qu'un IFD tronqué est signalé dans le rapport sans lire hors du segment.
    TEST(FinalVerification, ReportsTruncatedJpegExifAsInvalid) {
        TemporaryDirectory directory;
        const fs::path inputPath = directory.path / "reference.jpg";
        const fs::path outputPath = directory.path / "reconstructed.tif";
        ASSERT_TRUE(cv::imwrite(inputPath.string(), cv::Mat::zeros(JPEG_HEIGHT, JPEG_WIDTH, CV_8UC3)));
        addJpegSegment(inputPath, JPEG_APP1_MARKER, makeExifPayload(true, true));
        writeTiff(outputPath, {JPEG_WIDTH, JPEG_HEIGHT});

        const auto report = VerificationNs::compareImages(inputPath, outputPath);
        EXPECT_EQ(report.at("inputImage").at("metadata").at("exif").at("parseStatus"), "invalid");
    }

    // Vérifie que les entrées mal formées et les extensions interdites échouent explicitement.
    TEST(FinalVerification, RejectsInvalidAndUnsupportedImageInputs) {
        TemporaryDirectory directory;
        const fs::path outputPath = directory.path / "reconstructed.tif";
        const fs::path invalidJpegPath = directory.path / "invalid.jpg";
        const fs::path truncatedJpegPath = directory.path / "truncated.jpg";
        const fs::path unsupportedPath = directory.path / "reference.bmp";
        writeTiff(outputPath, {JPEG_WIDTH, JPEG_HEIGHT});
        writeBytes(invalidJpegPath, {0, 1, 2, 3});
        writeBytes(truncatedJpegPath, {
            JPEG_APP2_MARKER_PREFIX, JPEG_START_OF_IMAGE, JPEG_APP2_MARKER_PREFIX, JPEG_APP1_MARKER,
            static_cast<std::uint8_t>(TRUNCATED_JPEG_SEGMENT_LENGTH >> BYTE_SHIFT),
            static_cast<std::uint8_t>(TRUNCATED_JPEG_SEGMENT_LENGTH & BYTE_MASK), 1, 2
        });
        writeBytes(unsupportedPath, {0});

        EXPECT_THROW(VerificationNs::compareImages(invalidJpegPath, outputPath), std::runtime_error);
        EXPECT_THROW(VerificationNs::compareImages(truncatedJpegPath, outputPath), std::runtime_error);
        EXPECT_THROW(VerificationNs::compareImages(unsupportedPath, outputPath), std::runtime_error);
        EXPECT_THROW(
            VerificationNs::compareImages(outputPath, directory.path / "output.jpg"), std::runtime_error);
    }

    // Vérifie qu'un profil ICC JPEG incomplet est refusé plutôt que comparé partiellement.
    TEST(FinalVerification, RejectsIncompleteJpegIccProfile) {
        TemporaryDirectory directory;
        const fs::path inputPath = directory.path / "reference.jpg";
        const fs::path outputPath = directory.path / "reconstructed.tif";
        ASSERT_TRUE(cv::imwrite(inputPath.string(), cv::Mat::zeros(JPEG_HEIGHT, JPEG_WIDTH, CV_8UC3)));
        addJpegIccProfile(inputPath, {1, 2, 3, 4}, 1, 2);
        writeTiff(outputPath, {JPEG_WIDTH, JPEG_HEIGHT});

        EXPECT_THROW(VerificationNs::compareImages(inputPath, outputPath), std::runtime_error);
    }

    // Vérifie que le profil réparti dans un segment APP2 est réassemblé avant comparaison.
    TEST(FinalVerification, ReadsJpegIccProfileSegments) {
        TemporaryDirectory directory;
        const fs::path inputPath = directory.path / "reference.jpg";
        const fs::path outputPath = directory.path / "reconstructed.tif";
        const std::vector<std::uint8_t> profile{1, 2, 3, 4};
        ASSERT_TRUE(cv::imwrite(inputPath.string(), cv::Mat::zeros(JPEG_HEIGHT, JPEG_WIDTH, CV_8UC3)));
        addJpegIccProfile(inputPath, profile);
        writeTiff(outputPath, {JPEG_WIDTH, JPEG_HEIGHT, profile});

        const auto report = VerificationNs::compareImages(inputPath, outputPath);
        EXPECT_TRUE(report.at("iccProfile").at("inputPresent").get<bool>());
        EXPECT_TRUE(report.at("iccProfile").at("identicalBytes").get<bool>());
    }

    // Vérifie le contrat d'exécution du step et la publication du rapport dans le DataStore.
    TEST(FinalVerificationStep, PublishesReportInDataStore) {
        TemporaryDirectory directory;
        const fs::path inputPath = directory.path / "reference.tif";
        const fs::path outputPath = directory.path / "reconstructed.tif";
        writeTiff(inputPath, {CHECKPOINT_IMAGE_WIDTH, CHECKPOINT_IMAGE_HEIGHT});
        writeTiff(outputPath, {CHECKPOINT_IMAGE_WIDTH, CHECKPOINT_IMAGE_HEIGHT});

        StepNs::DataStoreClass store;
        StepsNs::FinalVerificationStepClass step({
            inputPath.string(),
            outputPath.string()
        });
        step.setDataStore(store);

        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        EXPECT_EQ(store.get<DataNs::VerificationReport>("verificationReport").details.at("status"), "report_ready");
        EXPECT_EQ(step.getResult().at("dimensions").at("difference").at("width"), 0);
    }

    // Vérifie qu'un checkpoint restaure le même rapport après une sauvegarde réussie.
    TEST(FinalVerificationStep, SavesAndRestoresReportCheckpoint) {
        TemporaryDirectory directory;
        const fs::path inputPath = directory.path / "reference.tif";
        const fs::path outputPath = directory.path / "reconstructed.tif";
        const fs::path checkpointPath = directory.path / "checkpoints";
        writeTiff(inputPath, {CHECKPOINT_IMAGE_WIDTH, CHECKPOINT_IMAGE_HEIGHT});
        writeTiff(outputPath, {CHECKPOINT_OUTPUT_WIDTH, CHECKPOINT_IMAGE_HEIGHT});

        StepNs::DataStoreClass store;
        StepsNs::FinalVerificationStepClass step({inputPath.string(), outputPath.string()});
        step.setDataStore(store);
        ASSERT_TRUE(step.execute()) << step.getResult().dump();

        CheckpointNs::CheckpointClass checkpoint(checkpointPath);
        std::string failureReason;
        ASSERT_TRUE(checkpoint.save(0, step, store, failureReason)) << failureReason;
        ASSERT_TRUE(checkpoint.valid(0, step));

        StepNs::DataStoreClass restoredStore;
        checkpoint.load(0, step, "verificationReport", "VerificationReport", restoredStore);
        EXPECT_EQ(
            restoredStore.get<DataNs::VerificationReport>("verificationReport").details,
            store.get<DataNs::VerificationReport>("verificationReport").details
        );
    }

    // Vérifie qu'une entrée absente produit un échec explicite au lieu d'un rapport valide vide.
    TEST(FinalVerificationStep, ReportsUnreadableImage) {
        StepNs::DataStoreClass store;
        StepsNs::FinalVerificationStepClass step({
            "missing-reference.tif",
            "missing-output.tif"
        });
        step.setDataStore(store);
        EXPECT_FALSE(step.execute());
        EXPECT_FALSE(step.getResult().at("error").get<std::string>().empty());
    }

    // Écrit une image en un seul bloc avec le writer de fusion.
    void writeMosaicFile(const fs::path& path, const cv::Mat& image) {
        IONs::TiledTiffWriterClass writer;
        std::string errorMessage;
        ASSERT_TRUE(writer.open(path, image.size(), image.type(), errorMessage)) << errorMessage;
        ASSERT_TRUE(writer.writeBlock({0, 0}, image, errorMessage)) << errorMessage;
        ASSERT_TRUE(writer.close(errorMessage)) << errorMessage;
    }

    // Mosaïque uniforme d'une tuile, comme fusion la publie dans le DataStore.
    DataNs::Mosaic writeUniformMosaic(const fs::path& directory) {
        const cv::Size size(MOSAIC_SIDE, MOSAIC_SIDE);
        DataNs::Mosaic mosaic{directory / "mosaic_image.tif", directory / "mosaic_provenance.tif",
                              directory / "mosaic_mask.tif", size};
        writeMosaicFile(mosaic.imagePath, cv::Mat(size, CV_16UC3, cv::Scalar::all(MOSAIC_VALUE)));
        writeMosaicFile(mosaic.provenancePath, cv::Mat(size, CV_16UC1, cv::Scalar(0)));
        writeMosaicFile(mosaic.maskPath, cv::Mat(size, CV_8UC1, cv::Scalar(MOSAIC_VALID)));
        return mosaic;
    }

    struct MosaicStore {
        TemporaryDirectory directory;
        StepNs::DataStoreClass store;
        fs::path referencePath = directory.path / "reference.tif";
        fs::path exportedPath = directory.path / "export" / "mosaic.tif";

        MosaicStore() {
            store.replace("mosaic", writeUniformMosaic(directory.path));
            fs::create_directories(exportedPath.parent_path());
            writeTiff(referencePath, {MOSAIC_SIDE, MOSAIC_SIDE});
            writeTiff(exportedPath, {MOSAIC_SIDE, MOSAIC_SIDE});
            store.replace(StepsNs::EXPORTED_IMAGE_KEY, DataNs::ExportedImage{exportedPath, "tiff"});
            // Une seule tuile : le positionnement est mesuré, sans résidu à attendre.
            store.replace("tiles", DataNs::TileList{std::make_shared<DataNs::TileClass>(
                                       0, "tile.tif", "tile_cache.tif", MOSAIC_SIDE, MOSAIC_SIDE, CV_16UC3)});
        }
    };

    // Avec une mosaïque, le step l'audite et compare la référence au fichier publié par l'export, pas au cache.
    TEST(FinalVerificationStep, AuditsMosaicAndComparesExportedImage) {
        MosaicStore fixture;
        StepsNs::FinalVerificationStepClass step({fixture.referencePath.string(), ""});
        step.setDataStore(fixture.store);

        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        const auto& report = fixture.store.get<DataNs::VerificationReport>("verificationReport");
        EXPECT_EQ(report.details.at("status"), "report_ready");
        EXPECT_EQ(report.details.at("metadataComparison").at("status"), "done");
        EXPECT_EQ(fs::u8path(report.details.at("metadataComparison").at("comparedImagePath").get<std::string>()),
                  fixture.exportedPath);
        EXPECT_EQ(report.details.at("quality").at("status"), "completed");
        EXPECT_EQ(report.quality.status, DataNs::QualityStatus::Completed);
        EXPECT_EQ(report.quality.overallVerdict, DataNs::QualityVerdict::Ok);
        EXPECT_FALSE(report.quality.annotatedThumbnail.empty());
    }

    TEST(FinalVerificationStep, OutputImagePathOverridesExportedImage) {
        MosaicStore fixture;
        const fs::path otherPath = fixture.directory.path / "other.tif";
        writeTiff(otherPath, {MOSAIC_SIDE, MOSAIC_SIDE});
        StepsNs::FinalVerificationStepClass step({fixture.referencePath.string(), otherPath.string()});
        step.setDataStore(fixture.store);

        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        EXPECT_EQ(fs::u8path(step.getResult().at("metadataComparison").at("comparedImagePath").get<std::string>()),
                  otherPath);
    }

    TEST(FinalVerificationStep, AuditsWithoutReference) {
        MosaicStore fixture;
        StepsNs::FinalVerificationStepClass step;
        step.setDataStore(fixture.store);

        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        EXPECT_EQ(step.getResult().at("status"), "report_ready");
        EXPECT_EQ(step.getResult().at("metadataComparison").at("status"), "not_requested");
        EXPECT_EQ(step.getResult().at("quality").at("overallVerdict"), "ok");
    }

    // compareImages ne lit pas le Photoshop : la comparaison est sautée, l'audit reste publié.
    TEST(FinalVerificationStep, SkipsComparisonWithExportedPhotoshopDocument) {
        MosaicStore fixture;
        fixture.store.replace(StepsNs::EXPORTED_IMAGE_KEY,
                              DataNs::ExportedImage{fixture.directory.path / "mosaic.psb", "psb"});
        StepsNs::FinalVerificationStepClass step({fixture.referencePath.string(), ""});
        step.setDataStore(fixture.store);

        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        EXPECT_EQ(step.getResult().at("metadataComparison").at("status"), "skipped");
        EXPECT_EQ(step.getResult().at("quality").at("status"), "completed");
    }

    // compareImages ne lit qu'une sortie TIFF : un JPEG exporté n'est pas comparé, et le step n'échoue pas pour autant.
    TEST(FinalVerificationStep, SkipsComparisonWithExportedJpeg) {
        MosaicStore fixture;
        fixture.store.replace(StepsNs::EXPORTED_IMAGE_KEY,
                              DataNs::ExportedImage{fixture.directory.path / "mosaic.jpg", "jpeg"});
        StepsNs::FinalVerificationStepClass step({fixture.referencePath.string(), ""});
        step.setDataStore(fixture.store);

        ASSERT_TRUE(step.execute()) << step.getResult().dump();
        EXPECT_EQ(step.getResult().at("metadataComparison").at("status"), "skipped");
    }

    // Le rapport a changé de forme : un checkpoint écrit avant l'audit qualité n'est pas repris.
    TEST(FinalVerificationStep, CheckpointFormatIncludesQualityAudit) {
        EXPECT_EQ(StepsNs::FinalVerificationStepClass().checkpointFormatVersion(), 1);
    }

    TEST(FinalVerificationStep, FailsWithNothingToVerify) {
        TemporaryDirectory directory;
        const fs::path referencePath = directory.path / "reference.tif";
        writeTiff(referencePath, {MOSAIC_SIDE, MOSAIC_SIDE});
        StepNs::DataStoreClass store;
        StepsNs::FinalVerificationStepClass step({referencePath.string(), ""});
        step.setDataStore(store);

        EXPECT_FALSE(step.execute());
        EXPECT_EQ(store.get<DataNs::VerificationReport>("verificationReport").quality.status,
                  DataNs::QualityStatus::Failed);
    }

    // Une comparaison en échec n'efface pas un audit terminé.
    TEST(FinalVerificationStep, KeepsCompletedAuditWhenComparisonFails) {
        MosaicStore fixture;
        StepsNs::FinalVerificationStepClass step({(fixture.directory.path / "missing.tif").string(), ""});
        step.setDataStore(fixture.store);

        EXPECT_FALSE(step.execute());
        EXPECT_EQ(fixture.store.get<DataNs::VerificationReport>("verificationReport").quality.status,
                  DataNs::QualityStatus::Completed);
    }

    // L'empreinte est la même avant et après le rattachement du DataStore : une reprise ne refait pas le step.
    TEST(FinalVerificationStep, FingerprintDoesNotDependOnDataStore) {
        MosaicStore fixture;
        StepsNs::FinalVerificationStepClass step({fixture.referencePath.string(), ""});
        const auto beforeAttach = step.externalInputsFingerprint();
        step.setDataStore(fixture.store);

        EXPECT_EQ(step.externalInputsFingerprint(), beforeAttach);
    }

    TEST(FinalVerificationStep, CheckpointRestoresQualityReportAndThumbnail) {
        MosaicStore fixture;
        StepsNs::FinalVerificationStepClass step;
        step.setDataStore(fixture.store);
        ASSERT_TRUE(step.execute()) << step.getResult().dump();

        CheckpointNs::CheckpointClass checkpoint(fixture.directory.path / "checkpoints");
        std::string failureReason;
        ASSERT_TRUE(checkpoint.save(0, step, fixture.store, failureReason)) << failureReason;
        StepNs::DataStoreClass restoredStore;
        checkpoint.load(0, step, "verificationReport", "VerificationReport", restoredStore);

        const auto& saved = fixture.store.get<DataNs::VerificationReport>("verificationReport");
        const auto& restored = restoredStore.get<DataNs::VerificationReport>("verificationReport");
        EXPECT_EQ(restored.details, saved.details);
        EXPECT_EQ(DataNs::qualityReportToJson(restored.quality), DataNs::qualityReportToJson(saved.quality));
        EXPECT_EQ(restored.quality.annotatedThumbnail.size(), saved.quality.annotatedThumbnail.size());
    }

}
