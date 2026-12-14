// src/backend/core/io/work_directory.cpp
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "core/io/work_directory.h"

#include "core/io/unicode_path.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#endif

namespace IONs {

    namespace fs = std::filesystem;

    namespace {

        constexpr const char* WORK_DIRECTORY_VARIABLE = "POLYPTIK_WORK_DIRECTORY";
        constexpr const char* CACHE_DIRECTORY_NAME = ".cache";
        constexpr const char* DEFAULT_CACHE_KEY = "_default";
        constexpr std::size_t KEY_TEXT_SIZE = 9;   // 8 chiffres hexadécimaux et le zéro final
        constexpr unsigned char FIRST_PRINTABLE_CHARACTER = 0x20;   // en dessous : caractères de contrôle
        constexpr unsigned char DELETE_CHARACTER = 0x7F;

        // FNV-1a sur 32 bits, comme la clé des pyramides (pyramid_cache.cpp) : une empreinte courte et stable.
        constexpr std::uint32_t FNV_OFFSET_BASIS = 2166136261U;
        constexpr std::uint32_t FNV_PRIME = 16777619U;

        std::string hexadecimal(std::uint32_t value) {
            std::array<char, KEY_TEXT_SIZE> text{};
            std::snprintf(text.data(), text.size(), "%08x", static_cast<unsigned int>(value));
            return text.data();
        }

        // Variable d'environnement en UTF-8 ; vide si elle n'est pas définie.
        std::string environmentVariable(const char* name) {
#ifdef _WIN32
            const std::wstring wideName(name, name + std::char_traits<char>::length(name));
            const wchar_t* value = _wgetenv(wideName.c_str());
            return (value != nullptr) ? pathToUtf8(fs::path(value)) : std::string();
#else
            const char* value = std::getenv(name);
            return (value != nullptr) ? std::string(value) : std::string();
#endif
        }

        // Dossier Documents de l'utilisateur : le dossier connu de Windows (qui suit une redirection vers OneDrive
        // ou un partage), sinon <profil>/Documents ; ailleurs $HOME/Documents.
        fs::path documentsDirectory() {
#ifdef _WIN32
            PWSTR knownFolderPath = nullptr;
            const HRESULT result = SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &knownFolderPath);
            if (SUCCEEDED(result) && knownFolderPath != nullptr) {
                const fs::path path(knownFolderPath);
                CoTaskMemFree(knownFolderPath);
                return path;
            }
            if (knownFolderPath != nullptr) CoTaskMemFree(knownFolderPath);
            const std::string profilePath = environmentVariable("USERPROFILE");
            if (!profilePath.empty()) return pathFromUtf8(profilePath) / "Documents";
#else
            const std::string homePath = environmentVariable("HOME");
            if (!homePath.empty()) return pathFromUtf8(homePath) / "Documents";
#endif
            throw std::runtime_error("cannot resolve the current user's Documents directory");
        }

        // COM¹ à COM³ et LPT¹ à LPT³ n'ont pas toujours été écartés : une clé de cache tirée avant
        // (« COM¹.etude_12345678 ») doit rester valide, sinon bindToProjectCache la remplacerait et le projet
        // perdrait son cache et sa reprise. Les noms proposés pour de nouveaux fichiers, eux, les écartent.
        enum class ReservedNames : std::uint8_t { All, WithoutSuperscriptDigits };

        // Noms de périphériques réservés par Windows, quelle que soit la casse, même suivis d'une extension
        // (« AUX.etude » est refusé comme « AUX »).
        bool isReservedWindowsName(const std::string& name, ReservedNames reservedNames) {
            std::string baseName = name.substr(0, name.find('.'));
            while (!baseName.empty() && baseName.back() == ' ') baseName.pop_back();
            std::transform(baseName.begin(), baseName.end(), baseName.begin(),
                           [](unsigned char character) { return static_cast<char>(std::toupper(character)); });
            if (baseName == "CON" || baseName == "PRN" || baseName == "AUX" || baseName == "NUL") return true;
            constexpr std::size_t PREFIX_LENGTH = 3;   // COM, LPT
            if (baseName.size() <= PREFIX_LENGTH ||
                (baseName.compare(0, PREFIX_LENGTH, "COM") != 0 && baseName.compare(0, PREFIX_LENGTH, "LPT") != 0))
                return false;
            const std::string_view number = std::string_view(baseName).substr(PREFIX_LENGTH);
            if (number.size() == 1) return number.front() >= '1' && number.front() <= '9';   // COM1, LPT9
            if (reservedNames == ReservedNames::WithoutSuperscriptDigits) return false;
            // Windows réserve aussi COM¹ à COM³ et LPT¹ à LPT³ : chiffres en exposant, deux octets en UTF-8.
            constexpr std::array<std::string_view, 3> SUPERSCRIPT_DIGITS{"\xC2\xB9", "\xC2\xB2", "\xC2\xB3"};
            return std::find(SUPERSCRIPT_DIGITS.begin(), SUPERSCRIPT_DIGITS.end(), number) != SUPERSCRIPT_DIGITS.end();
        }

        bool isForbiddenInFileName(unsigned char character) {
            if (character < FIRST_PRINTABLE_CHARACTER || character == DELETE_CHARACTER) return true;
            switch (character) {
                case '\\': case '/': case ':': case '*': case '?': case '"': case '<': case '>': case '|':
                    return true;
                default:
                    return false;
            }
        }

        // Octet par octet : un caractère UTF-8 hors ASCII n'a que des octets >= 0x80, jamais confondus avec un
        // caractère interdit, et il est gardé tel quel.
        std::string sanitizeFileStem(const std::string& name, ReservedNames reservedNames) {
            std::string result;
            result.reserve(name.size());
            for (const unsigned char character : name) {
                if (!isForbiddenInFileName(character)) result.push_back(static_cast<char>(character));
                else if (!result.empty() && result.back() != '-') result.push_back('-');
            }
            // Windows refuse un nom qui finit par un espace ou un point, et un nom fait de points (".", "..").
            while (!result.empty() && (result.back() == ' ' || result.back() == '.' || result.back() == '-'))
                result.pop_back();
            while (!result.empty() && (result.front() == ' ' || result.front() == '.'))
                result.erase(result.begin());
            if (result.empty()) return "projet";
            return isReservedWindowsName(result, reservedNames) ? "_" + result : result;
        }

    }

    fs::path workDirectory() {
        const std::string overridden = environmentVariable(WORK_DIRECTORY_VARIABLE);
        if (!overridden.empty()) return pathFromUtf8(overridden);
        return documentsDirectory() / pathFromUtf8(WORK_DIRECTORY_NAME);
    }

    fs::path cacheDirectoryForKey(const std::string& cacheKey) {
        if (!isValidCacheKey(cacheKey)) throw std::invalid_argument("invalid cache key '" + cacheKey + "'");
        return workDirectory() / CACHE_DIRECTORY_NAME / pathFromUtf8(cacheKey);
    }

    // sanitizeFileStem ne laisse ni séparateur, ni caractère interdit, ni « . » / « .. » (réduits à "projet"), ni
    // nom réservé : une clé qu'il rend inchangée est donc un seul nom de dossier, utilisable tel quel. Les noms en
    // exposant (COM¹…) restent acceptés pour ne pas invalider les clés tirées avant qu'ils soient écartés.
    bool isValidCacheKey(const std::string& cacheKey) {
        return !cacheKey.empty() &&
               sanitizeFileStem(cacheKey, ReservedNames::WithoutSuperscriptDigits) == cacheKey;
    }

    // Comparaison sur les chemins canoniques : un dossier de cache qui serait un lien ou une jonction vers
    // ailleurs est résolu avant d'être comparé, et n'est donc pas reconnu comme un cache.
    bool isProjectCacheDirectory(const fs::path& directory) {
        try {
            if (!isValidCacheKey(pathToUtf8(directory.lexically_normal().filename()))) return false;
            std::error_code errorCode;
            const fs::path resolvedDirectory = fs::weakly_canonical(directory, errorCode);
            if (errorCode) return false;
            const fs::path resolvedCacheRoot = fs::weakly_canonical(workDirectory() / CACHE_DIRECTORY_NAME, errorCode);
            if (errorCode) return false;
            return resolvedDirectory.parent_path() == resolvedCacheRoot &&
                   resolvedDirectory.filename() == directory.lexically_normal().filename();
        } catch (const std::exception&) {
            return false;   // dossier Documents introuvable : rien n'est reconnu, donc rien n'est supprimé
        }
    }

    fs::path defaultCacheDirectory() {
        return cacheDirectoryForKey(DEFAULT_CACHE_KEY);
    }

    fs::path projectDirectory(const std::string& projectName) {
        return workDirectory() / pathFromUtf8(safeFileStem(projectName));
    }

    std::string safeFileStem(const std::string& name) {
        return sanitizeFileStem(name, ReservedNames::All);
    }

    std::string newProjectCacheKey(const std::string& projectName) {
        std::random_device randomDevice;
        std::uniform_int_distribution<std::uint32_t> distribution;
        return safeFileStem(projectName) + "_" + hexadecimal(distribution(randomDevice));
    }

    std::string scriptCacheKey(const fs::path& scriptFile) {
        std::error_code errorCode;
        const fs::path absolutePath = fs::absolute(scriptFile, errorCode);
        std::uint32_t hash = FNV_OFFSET_BASIS;
        for (const char character : pathToUtf8((errorCode ? scriptFile : absolutePath).lexically_normal())) {
            hash ^= static_cast<unsigned char>(character);
            hash *= FNV_PRIME;
        }
        return safeFileStem(pathToUtf8(scriptFile.stem())) + "_" + hexadecimal(hash);
    }

}
