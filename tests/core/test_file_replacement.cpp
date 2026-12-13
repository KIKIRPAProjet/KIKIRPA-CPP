// tests/core/test_file_replacement.cpp
#include "core/io/file_replacement.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <string>
#include <system_error>

namespace fs = std::filesystem;

namespace {

    class TemporaryDirectoryClass {
        public:
            TemporaryDirectoryClass() {
                const auto uniqueValue = std::chrono::steady_clock::now().time_since_epoch().count();
                path = fs::temp_directory_path() / ("kikirpa-replace-" + std::to_string(uniqueValue));
                fs::create_directories(path);
            }
            ~TemporaryDirectoryClass() {
                std::error_code errorCode;
                fs::remove_all(path, errorCode);
            }
            TemporaryDirectoryClass(const TemporaryDirectoryClass&) = delete;
            TemporaryDirectoryClass& operator=(const TemporaryDirectoryClass&) = delete;

            fs::path path;
    };

    void writeText(const fs::path& path, const std::string& text) {
        std::ofstream(path, std::ios::binary) << text;
    }

    std::string readText(const fs::path& path) {
        std::ifstream input(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

    bool hasTemporaryFile(const fs::path& directory) {
        return std::any_of(fs::directory_iterator(directory), fs::directory_iterator(),
                           [](const fs::directory_entry& entry) { return entry.path().extension() == ".tmp"; });
    }

}

TEST(FileReplacementTest, RenameWithoutReplacingPublishesToAFreeName) {
    const TemporaryDirectoryClass directory;
    const fs::path temporary = directory.path / "new.tmp";
    const fs::path destination = directory.path / "export.psd";
    writeText(temporary, "new export");

    std::string errorMessage;
    ASSERT_TRUE(IONs::renameWithoutReplacing(temporary, destination, errorMessage)) << errorMessage;
    EXPECT_EQ(readText(destination), "new export");
    EXPECT_FALSE(fs::exists(temporary));
}

// Un fichier apparu sous le nom choisi n'est jamais écrasé ; le temporaire reste à l'appelant.
TEST(FileReplacementTest, RenameWithoutReplacingKeepsAnExistingDestination) {
    const TemporaryDirectoryClass directory;
    const fs::path temporary = directory.path / "new.tmp";
    const fs::path destination = directory.path / "export.psd";
    writeText(temporary, "new export");
    writeText(destination, "earlier export");

    std::string errorMessage;
    EXPECT_FALSE(IONs::renameWithoutReplacing(temporary, destination, errorMessage));
    EXPECT_NE(errorMessage.find("destination already exists"), std::string::npos) << errorMessage;
    EXPECT_EQ(readText(destination), "earlier export");
    EXPECT_EQ(readText(temporary), "new export");
}

TEST(FileReplacementTest, CopyWithoutReplacingCopiesThroughATemporaryFile) {
    const TemporaryDirectoryClass directory;
    const fs::path source = directory.path / "mosaic_image.tif";
    const fs::path destination = directory.path / "mosaic.tif";
    writeText(source, "mosaic pixels");

    std::string errorMessage;
    ASSERT_TRUE(IONs::copyFileWithoutReplacing(source, destination, errorMessage)) << errorMessage;
    EXPECT_EQ(readText(destination), "mosaic pixels");
    EXPECT_EQ(readText(source), "mosaic pixels");
    EXPECT_FALSE(hasTemporaryFile(directory.path));
}

TEST(FileReplacementTest, CopyWithoutReplacingLeavesNothingBehindWhenRefused) {
    const TemporaryDirectoryClass directory;
    const fs::path source = directory.path / "mosaic_image.tif";
    const fs::path destination = directory.path / "mosaic.tif";
    writeText(source, "mosaic pixels");
    writeText(destination, "earlier export");

    std::string errorMessage;
    EXPECT_FALSE(IONs::copyFileWithoutReplacing(source, destination, errorMessage));
    EXPECT_EQ(readText(destination), "earlier export");
    EXPECT_FALSE(hasTemporaryFile(directory.path));
}

TEST(FileReplacementTest, CopyWithoutReplacingReportsAMissingSource) {
    const TemporaryDirectoryClass directory;
    const fs::path destination = directory.path / "mosaic.tif";

    std::string errorMessage;
    EXPECT_FALSE(IONs::copyFileWithoutReplacing(directory.path / "missing.tif", destination, errorMessage));
    EXPECT_NE(errorMessage.find("cannot copy"), std::string::npos) << errorMessage;
    EXPECT_FALSE(fs::exists(destination));
    EXPECT_FALSE(hasTemporaryFile(directory.path));
}
