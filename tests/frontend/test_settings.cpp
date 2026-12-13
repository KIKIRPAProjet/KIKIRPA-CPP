// tests/frontend/test_settings.cpp
#include <gtest/gtest.h>

#include <QSettings>
#include <QString>
#include <QTemporaryDir>

#include <memory>

namespace {

    // Tous les exécutables frontend partagent la même isolation, avant la construction de leurs widgets.
    class TestSettingsEnvironmentClass final : public ::testing::Environment {

        public:
            void SetUp() override {
                settingsDirectory = std::make_unique<QTemporaryDir>();
                ASSERT_TRUE(settingsDirectory->isValid()) << "Cannot isolate frontend test settings";
                QSettings::setDefaultFormat(QSettings::IniFormat);
                QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                                   settingsDirectory->filePath(QStringLiteral("user")));
                // Les valeurs de repli du système doivent elles aussi rester étrangères aux préférences réelles.
                QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope,
                                   settingsDirectory->filePath(QStringLiteral("system")));
            }

        private:
            // Conservé jusqu'à la fin du processus : les derniers événements Qt restent dans ce stockage isolé.
            std::unique_ptr<QTemporaryDir> settingsDirectory;

    };

    [[maybe_unused]] const auto* const TEST_SETTINGS_ENVIRONMENT =
        ::testing::AddGlobalTestEnvironment(new TestSettingsEnvironmentClass);

}
