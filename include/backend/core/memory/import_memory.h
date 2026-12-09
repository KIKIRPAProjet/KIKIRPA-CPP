// include/backend/core/memory/import_memory.h
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace MemoryNs {

    inline constexpr int DEFAULT_IMPORT_MEMORY_BUDGET_MIB = 4096;

    struct ImportMemoryLimits {
        int maximumWorkers = 0;   // 0 : limite matérielle
        int memoryBudgetMiB = DEFAULT_IMPORT_MEMORY_BUDGET_MIB;
    };

    std::optional<std::uint64_t> availableMemoryBytes();

    // Estimation prudente incluant décodage, conversions et pyramide.
    std::uint64_t estimatePyramidMemory(
        int width, int height, int imageType);

    // Refuse une tâche dont l'estimation dépasse le budget.
    std::size_t chooseImportWorkerCount(
        std::uint64_t largestTaskBytes,
        std::size_t taskCount,
        const ImportMemoryLimits& limits);

}