// include/backend/core/memory/import_memory.h
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace MemoryNs {

    struct ImportMemoryLimits {
        int maximumWorkers = 0;   // 0 : limite matérielle
        int memoryBudgetMiB = 0;  // 0 : automatique, la moitié de la RAM disponible
    };

    struct ImportWorkerPlan {
        std::size_t workerCount = 0;
        // Une seule tuile dépasse déjà la moitié de la RAM disponible : génération séquentielle, sans refus.
        bool memoryIsLow = false;
    };

    std::optional<std::uint64_t> availableMemoryBytes();

    // Estimation du pic d'une tâche : l'image décodée, sa copie pendant la conversion des canaux, le tampon RGBA du
    // décodage en 8 bits, et une marge fixe.
    std::uint64_t estimatePyramidMemory(
        int width, int height, int imageType);

    // `availableBytes` : RAM disponible (availableMemoryBytes()), vide si elle n'est pas mesurable.
    // Lève std::runtime_error si une tâche dépasse un budget donné explicitement. Une RAM disponible trop faible
    // ne fait que ramener la génération à une tâche à la fois.
    ImportWorkerPlan chooseImportWorkerCount(
        std::uint64_t largestTaskBytes,
        std::size_t taskCount,
        const ImportMemoryLimits& limits,
        std::optional<std::uint64_t> availableBytes);

}
