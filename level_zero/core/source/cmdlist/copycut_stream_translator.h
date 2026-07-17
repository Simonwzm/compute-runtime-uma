/*
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace L0 {

struct CommandList;
struct Context;
struct DriverHandle;

namespace Copycut {

struct PhysicalChunk {
    uint64_t address = 0;
    uint64_t size = 0;
};

struct TranslationPlan {
    uint64_t address = 0;
    uint64_t size = 0;
    bool tracked = false;
    bool needsAllocation = false;

  private:
    friend class StreamTranslator;

    Context *context = nullptr;
    DriverHandle *driver = nullptr;
    void *overflowPointer = nullptr;
    uint64_t originalAddress = 0;
    uint64_t originalSize = 0;
    uint64_t ownerAllocationBase = 0;
    uint64_t nextOriginalAddress = 0;
    uint64_t nextTranslatedAddress = 0;
    uint64_t remainingCapacity = 0;
    uint64_t expectedTailAddress = 0;
    uint64_t expectedTailRemainingCapacity = 0;
    bool connectsToTail = false;
};

class StreamTranslator {
  public:
    using OperationLock = std::unique_lock<std::recursive_mutex>;

    static StreamTranslator &instance();

    OperationLock lockOperations();
    TranslationPlan prepare(uint64_t originalAddress, uint64_t originalSize,
                            CommandList *commandList);
    bool commit(TranslationPlan &plan);
    void cancel(TranslationPlan &plan);

    bool query(Context *context, uint64_t originalAddress,
               uint64_t &translatedAddress) const;
    bool query(DriverHandle *driver, uint64_t originalAddress,
               uint64_t &translatedAddress) const;
    std::vector<PhysicalChunk> getPhysicalLayout(Context *context,
                                                 uint64_t originalAddress,
                                                 uint64_t size) const;

    void releaseAllocation(Context *context, const void *pointer);
    void releaseContext(Context *context);

  private:
    struct StreamTail {
        DriverHandle *driver = nullptr;
        uint64_t ownerAllocationBase = 0;
        uint64_t translatedNext = 0;
        uint64_t remainingCapacity = 0;
    };

    struct MappedBlock {
        DriverHandle *driver = nullptr;
        uint64_t ownerAllocationBase = 0;
        uint64_t originalAddress = 0;
        uint64_t originalSize = 0;
        uint64_t translatedAddress = 0;
        uint64_t translatedSize = 0;
    };

    struct OverflowAllocation {
        uint64_t ownerAllocationBase = 0;
        void *pointer = nullptr;
    };

    struct ContextState {
        DriverHandle *driver = nullptr;
        std::unordered_map<uint64_t, StreamTail> streamTails;
        std::map<uint64_t, MappedBlock> mappedBlocks;
        std::vector<OverflowAllocation> overflowAllocations;
    };

    StreamTranslator() = default;

    static constexpr uint64_t minimumInputSize = 128;
    static constexpr uint64_t alignment = 4096;

    uint64_t getTranslatedSize(uint64_t originalSize) const;
    bool getAllocationRange(Context *context, uint64_t address,
                            uint64_t &baseAddress, uint64_t &size) const;
    void *allocateOverflow(CommandList *commandList, uint64_t size);
    static bool contains(const MappedBlock &mapping, uint64_t address);
    static bool rangesOverlap(uint64_t firstAddress, uint64_t firstSize,
                              uint64_t secondAddress, uint64_t secondSize);

    mutable std::mutex stateMutex;
    std::recursive_mutex operationMutex;
    std::unordered_map<Context *, ContextState> contextStates;
};

} // namespace Copycut
} // namespace L0
