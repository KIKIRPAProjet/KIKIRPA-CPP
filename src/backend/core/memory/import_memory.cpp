// src/backend/core/memory/import_memory.cpp
#include "core/memory/import_memory.h"

#include <opencv2/core/cvdef.h>
#include <opencv2/core/hal/interface.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace MemoryNs {

    namespace {

        constexpr std::uint64_t BYTES_PER_KIB = 1024;
        constexpr std::uint64_t BYTES_PER_MIB =
            BYTES_PER_KIB * BYTES_PER_KIB;
        // Image décodée + copie faite par la conversion BGR -> RGB. Mesuré sur une tuile Philadelphia (577 Mio) :
        // pic de 1 165 Mio.
        constexpr std::uint64_t WORKING_COPY_FACTOR = 2;
        // En 8 bits, OpenCV décode chaque bande en RGBA : 4 octets par pixel de plus quand une seule bande contient
        // toute l'image (mesuré en gris, RGB et RGBA). Compté pour tout TIFF 8 bits, donc surestimé s'il a des bandes courtes.
        constexpr std::uint64_t RGBA_DECODE_BYTES_8_BIT = 4;
        constexpr std::uint64_t TASK_OVERHEAD_MIB = 64;
        constexpr std::uint64_t AVAILABLE_MEMORY_DIVISOR = 2;

    }

    // NOLINTNEXTLINE(readability-function-size) -- Implémentations multi-plateformes Windows, Linux et macOS.
    std::optional<std::uint64_t> availableMemoryBytes() {
#if defined(_WIN32)
        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        if (!GlobalMemoryStatusEx(&status))
            return std::nullopt;
        return static_cast<std::uint64_t>(status.ullAvailPhys);
#elif defined(__linux__)
        std::ifstream stream("/proc/meminfo");
        std::string line;
        while (std::getline(stream, line)) {
            std::istringstream fields(line);
            std::string name;
            std::uint64_t value = 0;
            std::string unit;
            if (fields >> name >> value >> unit &&
                name == "MemAvailable:" && unit == "kB")
                return value * BYTES_PER_KIB;
        }
        return std::nullopt;
#elif defined(__APPLE__)
        vm_size_t pageSize = 0;
        vm_statistics64_data_t vmStats{};
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        const mach_port_t host = mach_host_self();
        if (host_page_size(host, &pageSize) != KERN_SUCCESS ||
            host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vmStats), &count) != KERN_SUCCESS)
            return std::nullopt;
        const std::uint64_t availablePages =
            static_cast<std::uint64_t>(vmStats.free_count) +
            static_cast<std::uint64_t>(vmStats.inactive_count) +
            static_cast<std::uint64_t>(vmStats.speculative_count);
        return availablePages * static_cast<std::uint64_t>(pageSize);
#else
        return std::nullopt;
#endif
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- API : largeur, hauteur, type OpenCV.
    std::uint64_t estimatePyramidMemory(int width, int height, int imageType) {
        if (width <= 0 || height <= 0)
            throw std::invalid_argument("invalid image dimensions");

        const auto pixelBytes =
            static_cast<std::uint64_t>(CV_ELEM_SIZE(imageType));
        const auto pixelCount =
            static_cast<std::uint64_t>(width) *
            static_cast<std::uint64_t>(height);
        const std::uint64_t peakPixelBytes =
            pixelBytes * WORKING_COPY_FACTOR +
            (CV_MAT_DEPTH(imageType) == CV_8U ? RGBA_DECODE_BYTES_8_BIT : 0);
        const std::uint64_t overhead =
            TASK_OVERHEAD_MIB * BYTES_PER_MIB;
        const std::uint64_t maximum =
            std::numeric_limits<std::uint64_t>::max();

        if (pixelBytes == 0 ||
            pixelCount > (maximum - overhead) / peakPixelBytes)
            throw std::invalid_argument("image memory estimate overflows");

        return pixelCount * peakPixelBytes + overhead;
    }

    // NOLINTNEXTLINE(readability-function-size, bugprone-easily-swappable-parameters) -- Regroupe les limites CPU/RAM ; ordre contractuel : octets, nombre de tâches, limites.
    ImportWorkerPlan chooseImportWorkerCount(std::uint64_t largestTaskBytes, std::size_t taskCount, const ImportMemoryLimits& limits,
                                             std::optional<std::uint64_t> availableBytes) {
        if (limits.maximumWorkers < 0 || limits.memoryBudgetMiB < 0)
            throw std::invalid_argument("invalid import memory limits");
        if (taskCount == 0)
            return {};
        if (largestTaskBytes == 0)
            throw std::invalid_argument("invalid import task memory estimate");

        const std::uint64_t explicitBudget =
            static_cast<std::uint64_t>(limits.memoryBudgetMiB) *
            BYTES_PER_MIB;
        if (explicitBudget > 0 && largestTaskBytes > explicitBudget)
            throw std::runtime_error(
                "estimated pyramid memory (" +
                std::to_string(largestTaskBytes / BYTES_PER_MIB) +
                " MiB) exceeds memoryBudgetMiB (" +
                std::to_string(limits.memoryBudgetMiB) + ")");

        // Sans mesure de RAM disponible, reste séquentiel.
        if (!availableBytes)
            return {1, false};

        std::uint64_t budget = availableBytes.value() / AVAILABLE_MEMORY_DIVISOR;
        if (largestTaskBytes > budget)
            return {1, true};
        if (explicitBudget > 0)
            budget = std::min(budget, explicitBudget);

        std::size_t workers = std::max(
            1U, std::thread::hardware_concurrency());
        if (limits.maximumWorkers > 0)
            workers = std::min(
                workers, static_cast<std::size_t>(limits.maximumWorkers));

        workers = std::min(workers, taskCount);
        return {static_cast<std::size_t>(
                    std::min<std::uint64_t>(workers, budget / largestTaskBytes)),
                false};
    }

}
