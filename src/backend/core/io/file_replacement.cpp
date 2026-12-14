// src/backend/core/io/file_replacement.cpp
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "core/io/file_replacement.h"
#include "core/io/unicode_path.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <stdio.h>    // renameat2 (glibc) ou renamex_np (macOS)
#include <fcntl.h>    // AT_FDCWD
#include <unistd.h>   // link, unlink
#endif

namespace IONs {

    namespace fs = std::filesystem;

    fs::path makeTemporaryPath(const fs::path& destinationPath) {
        // Horloge et compteur : deux écritures simultanées vers la même destination ne partagent pas de temporaire.
        static std::atomic<std::uint64_t> sequence{0};
        const auto timeValue = std::chrono::steady_clock::now().time_since_epoch().count();
        fs::path temporaryPath = destinationPath;
        temporaryPath += "." + std::to_string(timeValue) + "." + std::to_string(sequence.fetch_add(1)) + ".tmp";
        return temporaryPath;
    }

    // L'autre moitié de la course décrite dans openTiff : ici c'est la publication qui perd, parce qu'un lecteur
    // tient la destination ouverte à cet instant. Les deux côtés doivent réessayer, sinon le perdant change mais
    // il y a toujours un perdant. Mêmes durées : le conflit se compte en millisecondes.
    namespace {
        constexpr int REPLACE_ATTEMPT_COUNT = 3;
        constexpr std::chrono::milliseconds REPLACE_RETRY_DELAY{4};
    }

    bool replaceFile(const fs::path& temporaryPath, const fs::path& destinationPath, std::string& errorMessage) {
        for (int attempt = 1;; ++attempt) {
#ifdef _WIN32
            // fs::rename ne remplace pas toujours un fichier existant sous Windows ; MoveFileExW le fait.
            if (MoveFileExW(temporaryPath.c_str(), destinationPath.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                return true;
            errorMessage = "cannot replace '" + IONs::pathToUtf8(destinationPath) + "': " +
                           std::system_category().message(static_cast<int>(GetLastError()));
#else
            std::error_code errorCode;
            fs::rename(temporaryPath, destinationPath, errorCode);
            if (!errorCode) return true;
            errorMessage = "cannot replace '" + IONs::pathToUtf8(destinationPath) + "': " + errorCode.message();
#endif
            if (attempt >= REPLACE_ATTEMPT_COUNT) return false;
            std::this_thread::sleep_for(REPLACE_RETRY_DELAY);
        }
    }

    namespace {

        std::string alreadyExists(const fs::path& destinationPath) {
            return "destination already exists: '" + IONs::pathToUtf8(destinationPath) + "'";
        }

#ifndef _WIN32
        // Repli portable : un lien physique échoue si la destination existe. Le temporaire est retiré ensuite.
        bool linkWithoutReplacing(const fs::path& temporaryPath, const fs::path& destinationPath,
                                  std::string& errorMessage) {
            if (::link(temporaryPath.c_str(), destinationPath.c_str()) == 0) {
                ::unlink(temporaryPath.c_str());
                return true;
            }
            const int error = errno;
            errorMessage = error == EEXIST ? alreadyExists(destinationPath)
                                           : "cannot publish '" + IONs::pathToUtf8(destinationPath) +
                                                 "' without replacing: " + std::generic_category().message(error);
            return false;
        }

        // Renommage natif sans remplacement, quand le système l'offre. Renvoie false si le volume ne le permet pas
        // (le lien physique prend alors le relais) ; `handled` dit si l'appel a tranché.
        bool nativeRenameWithoutReplacing(const fs::path& temporaryPath, const fs::path& destinationPath, bool& handled,
                                          std::string& errorMessage) {
            handled = false;
#if defined(RENAME_NOREPLACE)
            const int result = ::renameat2(AT_FDCWD, temporaryPath.c_str(), AT_FDCWD, destinationPath.c_str(),
                                           RENAME_NOREPLACE);
#elif defined(RENAME_EXCL)
            const int result = ::renamex_np(temporaryPath.c_str(), destinationPath.c_str(), RENAME_EXCL);
#else
            const int result = -1;
            errno = ENOTSUP;
#endif
            if (result == 0) {
                handled = true;
                return true;
            }
            if (errno == EEXIST) {
                handled = true;
                errorMessage = alreadyExists(destinationPath);
            }
            return false;
        }
#endif

    }

    bool renameWithoutReplacing(const fs::path& temporaryPath, const fs::path& destinationPath,
                                std::string& errorMessage) {
#ifdef _WIN32
        // Sans MOVEFILE_REPLACE_EXISTING, MoveFileExW échoue si la destination existe : contrôle et renommage sont
        // une seule opération.
        if (MoveFileExW(temporaryPath.c_str(), destinationPath.c_str(), MOVEFILE_WRITE_THROUGH)) return true;
        const DWORD error = GetLastError();
        errorMessage = error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS
            ? alreadyExists(destinationPath)
            : "cannot publish '" + IONs::pathToUtf8(destinationPath) + "': " +
                  std::system_category().message(static_cast<int>(error));
        return false;
#else
        bool handled = false;
        if (nativeRenameWithoutReplacing(temporaryPath, destinationPath, handled, errorMessage)) return true;
        if (handled) return false;
        return linkWithoutReplacing(temporaryPath, destinationPath, errorMessage);
#endif
    }

    bool copyFileWithoutReplacing(const fs::path& sourcePath,   // NOLINT(bugprone-easily-swappable-parameters)
                                  const fs::path& destinationPath, std::string& errorMessage) {
        const fs::path temporaryPath = makeTemporaryPath(destinationPath);
        std::error_code errorCode;
        fs::copy_file(sourcePath, temporaryPath, errorCode);
        if (errorCode) {
            errorMessage = "cannot copy '" + IONs::pathToUtf8(sourcePath) + "': " + errorCode.message();
        } else if (renameWithoutReplacing(temporaryPath, destinationPath, errorMessage)) {
            return true;
        }
        fs::remove(temporaryPath, errorCode);   // copie partielle ou publication refusée : rien ne doit rester
        return false;
    }

    bool copyFileReplacing(const fs::path& sourcePath, const fs::path& destinationPath, std::string& errorMessage) {
        std::error_code errorCode;
        if (fs::equivalent(sourcePath, destinationPath, errorCode)) return true;
        const fs::path temporaryPath = makeTemporaryPath(destinationPath);
        fs::copy_file(sourcePath, temporaryPath, errorCode);
        if (errorCode) {
            errorMessage = "cannot copy '" + IONs::pathToUtf8(sourcePath) + "': " + errorCode.message();
        } else if (replaceFile(temporaryPath, destinationPath, errorMessage)) {
            return true;
        }
        fs::remove(temporaryPath, errorCode);   // échec déjà signalé : le temporaire ne doit pas rester
        return false;
    }

}
