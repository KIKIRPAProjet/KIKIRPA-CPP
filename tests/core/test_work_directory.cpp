// tests/core/test_work_directory.cpp
// Dossier de travail du logiciel (core/io/work_directory.h) et dossier de cache donné par défaut aux steps d'un
// script lancé par la ligne de commande (PipelineNs::fillEmptyCacheDirectory).
#include "core/io/work_directory.h"
#include "core/pipeline/pipeline_builder.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <regex>
#include <stdexcept>
#include <string>

#include <stdlib.h>   // setenv, unsetenv (POSIX) et _putenv_s (MSVC) : absents de <cstdlib>

namespace {

    namespace fs = std::filesystem;
    using Json = nlohmann::json;

    constexpr const char* WORK_DIRECTORY_VARIABLE = "POLYPTIK_WORK_DIRECTORY";

    // Ne lève pas : appelé aussi par un destructeur.
    void setVariable(const char* name, const char* value) noexcept {
#ifdef _WIN32
        _putenv_s(name, value);   // une valeur vide retire la variable
#else
        if (value[0] == 0) unsetenv(name);
        else setenv(name, value, 1);
#endif
    }

    // Remplace POLYPTIK_WORK_DIRECTORY le temps d'un test, puis remet la variable donnée par CTest.
    class ScopedWorkDirectoryClass {
        public:
            explicit ScopedWorkDirectoryClass(const std::string& value) {
                const char* previous = std::getenv(WORK_DIRECTORY_VARIABLE);
                if (previous != nullptr) previousValue = previous;
                setVariable(WORK_DIRECTORY_VARIABLE, value.c_str());
            }
            ScopedWorkDirectoryClass(const ScopedWorkDirectoryClass&) = delete;
            ScopedWorkDirectoryClass& operator=(const ScopedWorkDirectoryClass&) = delete;
            ~ScopedWorkDirectoryClass() { setVariable(WORK_DIRECTORY_VARIABLE, previousValue ? previousValue->c_str() : ""); }

        private:
            std::optional<std::string> previousValue;
    };

    Json parameter(const std::string& name, const Json& value) {
        return {{"valueType", "string"}, {"name", name}, {"value", value}};
    }

    // Valeur du paramètre `name` du step d'indice `stepIndex` ; JSON nul s'il n'y est pas.
    Json parameterOf(const Json& script, std::size_t stepIndex, const std::string& name) {
        const Json& step = script.at("pipeline").at("steps").at(stepIndex);
        if (!step.contains("parameters")) return Json();
        for (const Json& entry : step.at("parameters"))
            if (entry.value("name", "") == name) return entry.at("value");
        return Json();
    }

}

TEST(WorkDirectoryTest, TheEnvironmentVariableReplacesTheDocumentsFolder) {
    const ScopedWorkDirectoryClass scoped("C:/travail-de-test");
    EXPECT_EQ(IONs::workDirectory(), fs::path("C:/travail-de-test"));
    EXPECT_EQ(IONs::cacheDirectoryForKey("Projet_0a1b2c3d"), fs::path("C:/travail-de-test") / ".cache" / "Projet_0a1b2c3d");
    EXPECT_EQ(IONs::defaultCacheDirectory(), fs::path("C:/travail-de-test") / ".cache" / "_default");
    EXPECT_EQ(IONs::projectDirectory("Philadelphia"), fs::path("C:/travail-de-test") / "Philadelphia");
}

TEST(WorkDirectoryTest, WithoutTheVariableItIsNamedAfterTheSoftwareInDocuments) {
    const ScopedWorkDirectoryClass scoped("");
    const fs::path workDirectory = IONs::workDirectory();
    EXPECT_EQ(workDirectory.filename(), fs::path(IONs::WORK_DIRECTORY_NAME));
    EXPECT_FALSE(workDirectory.parent_path().empty());
}

TEST(WorkDirectoryTest, SafeFileStemKeepsLettersAndReplacesForbiddenCharacters) {
    EXPECT_EQ(IONs::safeFileStem("Philadelphia"), "Philadelphia");
    EXPECT_EQ(IONs::safeFileStem("Œuvre été 作品"), "Œuvre été 作品");
    EXPECT_EQ(IONs::safeFileStem("a/b\\c:d*e?f"), "a-b-c-d-e-f");
    EXPECT_EQ(IONs::safeFileStem("fin. "), "fin");
    EXPECT_EQ(IONs::safeFileStem(".."), "projet");
    EXPECT_EQ(IONs::safeFileStem(""), "projet");
}

// Deux projets de même nom n'ont pas le même cache : la clé porte une partie aléatoire.
TEST(WorkDirectoryTest, ProjectCacheKeysAreReadableAndUnique) {
    const std::string first = IONs::newProjectCacheKey("Philadelphia");
    const std::string second = IONs::newProjectCacheKey("Philadelphia");
    EXPECT_TRUE(std::regex_match(first, std::regex("Philadelphia_[0-9a-f]{8}"))) << first;
    EXPECT_NE(first, second);
}

// Le même script retrouve son cache d'un lancement à l'autre ; un script de même nom ailleurs a le sien.
TEST(WorkDirectoryTest, ScriptCacheKeyIsStableAndDependsOnTheFolder) {
    const fs::path script = fs::path("C:/oeuvres/a") / "script.json";
    EXPECT_EQ(IONs::scriptCacheKey(script), IONs::scriptCacheKey(script));
    EXPECT_NE(IONs::scriptCacheKey(script), IONs::scriptCacheKey(fs::path("C:/oeuvres/b") / "script.json"));
    EXPECT_TRUE(std::regex_match(IONs::scriptCacheKey(script), std::regex("script_[0-9a-f]{8}")));
}

// Ligne de commande : les steps qui déclarent cacheDirectory (import, fusion) reçoivent celui du script s'il manque
// ou s'il est vide ; un dossier écrit dans le script est gardé, et les autres steps ne reçoivent rien.
TEST(WorkDirectoryTest, FillsOnlyMissingOrEmptyCacheDirectories) {
    Json script = {{"pipeline", {{"steps", Json::array({
        {{"name", "import"}},
        {{"name", "phase-correlation"}},
        {{"name", "fusion"}, {"parameters", Json::array({parameter("cacheDirectory", "")})}},
        {{"name", "export"}},
        {{"name", "import"}, {"parameters", Json::array({parameter("cacheDirectory", "D:/choisi")})}},
    })}}}};

    PipelineNs::fillEmptyCacheDirectory(script, fs::path("C:/travail/.cache/script_01234567"));

    EXPECT_EQ(parameterOf(script, 0, "cacheDirectory"), "C:/travail/.cache/script_01234567");
    EXPECT_TRUE(parameterOf(script, 1, "cacheDirectory").is_null());
    EXPECT_EQ(parameterOf(script, 2, "cacheDirectory"), "C:/travail/.cache/script_01234567");
    EXPECT_TRUE(parameterOf(script, 3, "cacheDirectory").is_null());
    EXPECT_EQ(parameterOf(script, 4, "cacheDirectory"), "D:/choisi");
    // Chaque step accepte la configuration complétée (le paramètre ajouté a le bon type).
    for (const Json& step : script.at("pipeline").at("steps"))
        EXPECT_NO_THROW(PipelineNs::createStep(step.at("name").get<std::string>())->importConfig(step))
            << step.at("name");
}

// Un .projetpolyptik modifié ne doit jamais faire viser autre chose qu'un sous-dossier direct du cache.
TEST(WorkDirectoryTest, OnlySingleSafeFolderNamesAreValidCacheKeys) {
    EXPECT_TRUE(IONs::isValidCacheKey("Philadelphia_3f9a2c1b"));
    EXPECT_TRUE(IONs::isValidCacheKey("Œuvre été_0a1b2c3d"));
    EXPECT_TRUE(IONs::isValidCacheKey(IONs::newProjectCacheKey("../../Documents")));
    for (const char* invalid : {"", ".", "..", "../autre", "a/b", "a\\b", "C:", "C:/Windows", " espace", "fin.",
                                      "CON", "aux.txt"})
        EXPECT_FALSE(IONs::isValidCacheKey(invalid)) << invalid;
    EXPECT_THROW(static_cast<void>(IONs::cacheDirectoryForKey("..")), std::invalid_argument);
    // Clé tirée avant que COM¹ à COM³ soient écartés : toujours valide, sans quoi le projet perdrait son cache.
    EXPECT_TRUE(IONs::isValidCacheKey("COM¹.etude_12345678"));
    EXPECT_TRUE(IONs::isValidCacheKey("lpt³_0a1b2c3d"));
    EXPECT_NO_THROW(static_cast<void>(IONs::cacheDirectoryForKey("COM¹.etude_12345678")));
    // Une nouvelle clé, elle, ne produit plus ces noms.
    EXPECT_EQ(IONs::newProjectCacheKey("COM¹.etude").rfind("_COM¹.etude_", 0), 0U);
}

TEST(WorkDirectoryTest, ReservedWindowsNamesArePrefixed) {
    EXPECT_EQ(IONs::safeFileStem("CON"), "_CON");
    EXPECT_EQ(IONs::safeFileStem("aux.etude"), "_aux.etude");
    EXPECT_EQ(IONs::safeFileStem("LPT1"), "_LPT1");
    EXPECT_EQ(IONs::safeFileStem("COM0"), "COM0");      // seuls COM1 à COM9 sont réservés
    EXPECT_EQ(IONs::safeFileStem("Console"), "Console");
    // Chiffres en exposant : Windows réserve COM¹ à COM³ et LPT¹ à LPT³, pas au-delà.
    EXPECT_EQ(IONs::safeFileStem("COM¹-"), "_COM¹");
    EXPECT_EQ(IONs::safeFileStem("lpt³.txt"), "_lpt³.txt");
    EXPECT_EQ(IONs::safeFileStem("COM⁴"), "COM⁴");
    EXPECT_EQ(IONs::safeFileStem("COM¹²"), "COM¹²");
}

// Garde de « Libérer l'espace » : un sous-dossier direct de <travail>/.cache, rien d'autre.
TEST(WorkDirectoryTest, OnlyDirectChildrenOfTheCacheRootAreProjectCaches) {
    const fs::path work = fs::temp_directory_path() / "kikirpa-work-directory-test";
    const ScopedWorkDirectoryClass scoped(work.string());
    EXPECT_TRUE(IONs::isProjectCacheDirectory(work / ".cache" / "Projet_0a1b2c3d"));
    EXPECT_FALSE(IONs::isProjectCacheDirectory(work / ".cache"));
    EXPECT_FALSE(IONs::isProjectCacheDirectory(work));
    EXPECT_FALSE(IONs::isProjectCacheDirectory(work / ".cache" / ".."));
    EXPECT_FALSE(IONs::isProjectCacheDirectory(work / ".cache" / "Projet_0a1b2c3d" / "pyramids"));
    EXPECT_FALSE(IONs::isProjectCacheDirectory(work / "Projet_0a1b2c3d"));
}

// Un "parameters" mal formé est laissé tel quel : la construction du pipeline doit le refuser, au lieu de lancer
// le step avec ses réglages par défaut.
TEST(WorkDirectoryTest, MalformedParametersAreLeftForValidation) {
    Json script = {{"pipeline", {{"steps", Json::array({
        {{"name", "import"}, {"parameters", {{"cacheDirectory", "custom-cache"}}}},
    })}}}};

    PipelineNs::fillEmptyCacheDirectory(script, fs::path("C:/travail/.cache/script_01234567"));

    EXPECT_EQ(script.at("pipeline").at("steps").at(0).at("parameters"), Json({{"cacheDirectory", "custom-cache"}}));
    EXPECT_THROW(static_cast<void>(PipelineNs::buildPipeline(script)), std::invalid_argument);
}
