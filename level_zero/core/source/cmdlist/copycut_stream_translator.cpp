/*
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#include "level_zero/core/source/cmdlist/copycut_stream_translator.h"

#include "level_zero/core/source/cmdlist/cmdlist.h"
#include "level_zero/core/source/context/context.h"
#include "level_zero/core/source/device/device.h"

#ifdef __linux__
#include "shared/source/os_interface/linux/copycut.h"
#include "shared/source/os_interface/linux/copycut_debugfs.h"
#endif

#include <algorithm>
#include <iterator>
#include <limits>

namespace L0::Copycut {

namespace {

Context *getContext(CommandList *commandList) {
    return commandList == nullptr ? nullptr : Context::fromHandle(commandList->getCmdListContext());
}

DriverHandle *getDriver(CommandList *commandList) {
    auto device = commandList == nullptr ? nullptr : commandList->getDevice();
    return device == nullptr ? nullptr : device->getDriverHandle();
}

bool addWithoutOverflow(uint64_t first, uint64_t second, uint64_t &result) {
    if (first > std::numeric_limits<uint64_t>::max() - second) {
        return false;
    }
    result = first + second;
    return true;
}

} // namespace

StreamTranslator &StreamTranslator::instance() {
    static StreamTranslator translator;
    return translator;
}

StreamTranslator::OperationLock StreamTranslator::lockOperations() {
    return OperationLock{operationMutex};
}

uint64_t StreamTranslator::getTranslatedSize(uint64_t originalSize) const {
    const uint64_t effectiveSize = std::max(originalSize, minimumInputSize);
    if (effectiveSize > std::numeric_limits<uint64_t>::max() - (alignment - 1)) {
        return 0;
    }
    return (effectiveSize + alignment - 1) & ~(alignment - 1);
}

bool StreamTranslator::getAllocationRange(Context *context, uint64_t address,
                                          uint64_t &baseAddress, uint64_t &size) const {
    if (context == nullptr) {
        return false;
    }

    void *base = nullptr;
    size_t allocationSize = 0;
    const auto result = context->getMemAddressRange(reinterpret_cast<void *>(address),
                                                    &base, &allocationSize);
    if (result != ZE_RESULT_SUCCESS || base == nullptr || allocationSize == 0) {
        return false;
    }

    baseAddress = reinterpret_cast<uint64_t>(base);
    size = allocationSize;
    return true;
}

void *StreamTranslator::allocateOverflow(CommandList *commandList, uint64_t size) {
    auto context = getContext(commandList);
    auto device = commandList == nullptr ? nullptr : commandList->getDevice();
    if (context == nullptr || device == nullptr || size == 0 ||
        size > std::numeric_limits<size_t>::max()) {
        return nullptr;
    }

    ze_device_mem_alloc_desc_t descriptor = {ZE_STRUCTURE_TYPE_DEVICE_MEM_ALLOC_DESC,
                                             nullptr, 0, 0};
    void *pointer = nullptr;
#ifdef __linux__
    NEO::Copycut::AllocationDebugfsScope allocationScope(NEO::Copycut::isEnabled());
#endif
    const auto result = context->allocDeviceMem(device->toHandle(), &descriptor,
                                                static_cast<size_t>(size), alignment, &pointer);
    return result == ZE_RESULT_SUCCESS ? pointer : nullptr;
}

TranslationPlan StreamTranslator::prepare(uint64_t originalAddress, uint64_t originalSize,
                                          CommandList *commandList) {
    if (!NEO::Copycut::isTranslationEnabled()) {
        return {};
    }
    auto operationLock = lockOperations();
    auto context = getContext(commandList);
    auto driver = getDriver(commandList);
    if (context == nullptr || driver == nullptr || originalAddress == 0 || originalSize == 0) {
        return {};
    }

    const uint64_t effectiveSize = std::max(originalSize, minimumInputSize);
    const uint64_t translatedSize = getTranslatedSize(originalSize);
    uint64_t nextOriginalAddress = 0;
    if (translatedSize == 0 ||
        !addWithoutOverflow(originalAddress, effectiveSize, nextOriginalAddress)) {
        return {};
    }

    const bool directLayout =
        ((originalAddress | originalSize) & (alignment - 1)) == 0;
    bool tailFound = false;
    uint64_t tailOwnerAllocationBase = 0;
    uint64_t expectedTailAddress = 0;
    uint64_t expectedTailRemainingCapacity = 0;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        auto state = contextStates.find(context);
        if (state != contextStates.end() && state->second.driver != nullptr &&
            state->second.driver != driver) {
            return {};
        }
        if (state != contextStates.end()) {
            auto tail = state->second.streamTails.find(originalAddress);
            if (tail != state->second.streamTails.end() &&
                tail->second.driver == driver) {
                tailFound = true;
                tailOwnerAllocationBase = tail->second.ownerAllocationBase;
                expectedTailAddress = tail->second.translatedNext;
                expectedTailRemainingCapacity = tail->second.remainingCapacity;
            }
        }
    }

    // An aligned block can still continue a translated stream after padding.
    // Preserve the stream tail before selecting the direct-layout fast path.
    if (!tailFound && directLayout) {
        TranslationPlan plan = {};
        plan.address = originalAddress;
        plan.size = originalSize;
        return plan;
    }

    uint64_t ownerAllocationBase = 0;
    uint64_t ownerAllocationSize = 0;
    if (!getAllocationRange(context, originalAddress, ownerAllocationBase,
                            ownerAllocationSize) ||
        originalAddress < ownerAllocationBase ||
        originalAddress - ownerAllocationBase >= ownerAllocationSize) {
        return {};
    }

    const bool connectsToTail = tailFound &&
                                tailOwnerAllocationBase == ownerAllocationBase;
    if (!connectsToTail && directLayout) {
        TranslationPlan plan = {};
        plan.address = originalAddress;
        plan.size = originalSize;
        return plan;
    }
    if (!connectsToTail) {
        std::lock_guard<std::mutex> lock(stateMutex);
        auto &state = contextStates[context];
        if (state.driver == nullptr) {
            state.driver = driver;
        } else if (state.driver != driver) {
            return {};
        }
    }

    uint64_t translatedAddress = connectsToTail ? expectedTailAddress
                                                 : originalAddress;
    uint64_t availableCapacity = connectsToTail
                                     ? expectedTailRemainingCapacity
                                     : ownerAllocationSize -
                                           (originalAddress - ownerAllocationBase);

    const bool requiresOverflow =
        (!connectsToTail && (originalAddress & (alignment - 1)) != 0) ||
        translatedSize > availableCapacity;
    void *overflowPointer = nullptr;
    if (requiresOverflow) {
        overflowPointer = allocateOverflow(commandList, translatedSize);
        if (overflowPointer == nullptr) {
            return {};
        }
        translatedAddress = reinterpret_cast<uint64_t>(overflowPointer);
        availableCapacity = translatedSize;
    }

    uint64_t nextTranslatedAddress = 0;
    if (!addWithoutOverflow(translatedAddress, translatedSize, nextTranslatedAddress)) {
        if (overflowPointer != nullptr) {
            context->freeMem(overflowPointer, true);
        }
        return {};
    }

    TranslationPlan plan = {};
    plan.address = translatedAddress;
    plan.size = translatedSize;
    plan.tracked = true;
    plan.needsAllocation = requiresOverflow;
    plan.context = context;
    plan.driver = driver;
    plan.overflowPointer = overflowPointer;
    plan.originalAddress = originalAddress;
    plan.originalSize = originalSize;
    plan.ownerAllocationBase = ownerAllocationBase;
    plan.nextOriginalAddress = nextOriginalAddress;
    plan.nextTranslatedAddress = nextTranslatedAddress;
    plan.remainingCapacity = requiresOverflow ? 0 : availableCapacity - translatedSize;
    plan.expectedTailAddress = expectedTailAddress;
    plan.expectedTailRemainingCapacity = expectedTailRemainingCapacity;
    plan.connectsToTail = connectsToTail;
    return plan;
}

bool StreamTranslator::rangesOverlap(uint64_t firstAddress, uint64_t firstSize,
                                     uint64_t secondAddress, uint64_t secondSize) {
    if (firstSize == 0 || secondSize == 0) {
        return false;
    }
    if (firstAddress <= secondAddress) {
        return secondAddress - firstAddress < firstSize;
    }
    return firstAddress - secondAddress < secondSize;
}

bool StreamTranslator::commit(TranslationPlan &plan) {
    auto operationLock = lockOperations();
    if (!plan.tracked) {
        return plan.address != 0 && plan.size != 0;
    }
    if (plan.context == nullptr || plan.driver == nullptr || plan.address == 0 ||
        plan.size == 0 || plan.originalAddress == 0 || plan.originalSize == 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(stateMutex);
    auto stateIterator = contextStates.find(plan.context);
    if (stateIterator == contextStates.end() ||
        stateIterator->second.driver != plan.driver) {
        return false;
    }
    auto &state = stateIterator->second;

    auto currentTail = state.streamTails.find(plan.originalAddress);
    if (plan.connectsToTail) {
        if (currentTail == state.streamTails.end() ||
            currentTail->second.driver != plan.driver ||
            currentTail->second.ownerAllocationBase != plan.ownerAllocationBase ||
            currentTail->second.translatedNext != plan.expectedTailAddress ||
            currentTail->second.remainingCapacity != plan.expectedTailRemainingCapacity) {
            return false;
        }
    } else if (currentTail != state.streamTails.end()) {
        return false;
    }

    auto nextBlock = state.mappedBlocks.lower_bound(plan.originalAddress);
    if (nextBlock != state.mappedBlocks.end() &&
        rangesOverlap(plan.originalAddress, plan.originalSize,
                      nextBlock->second.originalAddress, nextBlock->second.originalSize)) {
        return false;
    }
    if (nextBlock != state.mappedBlocks.begin()) {
        const auto &previous = std::prev(nextBlock)->second;
        if (rangesOverlap(plan.originalAddress, plan.originalSize,
                          previous.originalAddress, previous.originalSize)) {
            return false;
        }
    }
    if (plan.nextOriginalAddress != plan.originalAddress &&
        state.streamTails.find(plan.nextOriginalAddress) != state.streamTails.end()) {
        return false;
    }

    if (currentTail != state.streamTails.end()) {
        state.streamTails.erase(currentTail);
    }
    state.streamTails[plan.nextOriginalAddress] = {
        plan.driver, plan.ownerAllocationBase, plan.nextTranslatedAddress,
        plan.remainingCapacity};
    state.mappedBlocks.emplace(plan.originalAddress,
                               MappedBlock{plan.driver, plan.ownerAllocationBase,
                                           plan.originalAddress, plan.originalSize,
                                           plan.address, plan.size});
    if (plan.overflowPointer != nullptr) {
        state.overflowAllocations.push_back(
            {plan.ownerAllocationBase, plan.overflowPointer});
        plan.overflowPointer = nullptr;
    }
    plan.context = nullptr;
    return true;
}

void StreamTranslator::cancel(TranslationPlan &plan) {
    auto operationLock = lockOperations();
    auto context = plan.context;
    auto overflowPointer = plan.overflowPointer;
    plan = {};
    if (context != nullptr && overflowPointer != nullptr) {
        context->freeMem(overflowPointer, true);
    }
}

bool StreamTranslator::contains(const MappedBlock &mapping, uint64_t address) {
    return address >= mapping.originalAddress &&
           address - mapping.originalAddress < mapping.originalSize;
}

bool StreamTranslator::query(Context *context, uint64_t originalAddress,
                             uint64_t &translatedAddress) const {
    if (!NEO::Copycut::isTranslationEnabled()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(stateMutex);
    auto state = contextStates.find(context);
    if (state == contextStates.end()) {
        return false;
    }

    auto block = state->second.mappedBlocks.upper_bound(originalAddress);
    if (block == state->second.mappedBlocks.begin()) {
        return false;
    }
    --block;
    if (!contains(block->second, originalAddress)) {
        return false;
    }

    translatedAddress = block->second.translatedAddress +
                        (originalAddress - block->second.originalAddress);
    return true;
}

bool StreamTranslator::query(DriverHandle *driver, uint64_t originalAddress,
                             uint64_t &translatedAddress) const {
    if (!NEO::Copycut::isTranslationEnabled()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(stateMutex);
    bool found = false;
    uint64_t candidate = 0;
    for (const auto &[context, state] : contextStates) {
        static_cast<void>(context);
        if (state.driver != driver) {
            continue;
        }
        auto block = state.mappedBlocks.upper_bound(originalAddress);
        if (block == state.mappedBlocks.begin()) {
            continue;
        }
        --block;
        if (!contains(block->second, originalAddress)) {
            continue;
        }
        if (found) {
            return false;
        }
        candidate = block->second.translatedAddress +
                    (originalAddress - block->second.originalAddress);
        found = true;
    }
    if (found) {
        translatedAddress = candidate;
    }
    return found;
}

std::vector<PhysicalChunk> StreamTranslator::getPhysicalLayout(
    Context *context, uint64_t originalAddress, uint64_t size) const {
    std::lock_guard<std::mutex> lock(stateMutex);
    std::vector<PhysicalChunk> chunks;
    if (size == 0) {
        return chunks;
    }

    auto state = contextStates.find(context);
    if (state == contextStates.end()) {
        chunks.push_back({originalAddress, size});
        return chunks;
    }

    uint64_t currentAddress = originalAddress;
    uint64_t remaining = size;
    while (remaining > 0) {
        auto block = state->second.mappedBlocks.upper_bound(currentAddress);
        bool mapped = false;
        if (block != state->second.mappedBlocks.begin()) {
            const auto previous = std::prev(block);
            const auto &mapping = previous->second;
            if (contains(mapping, currentAddress)) {
                const uint64_t offset = currentAddress - mapping.originalAddress;
                const uint64_t chunkSize =
                    std::min(remaining, mapping.originalSize - offset);
                chunks.push_back({mapping.translatedAddress + offset, chunkSize});
                currentAddress += chunkSize;
                remaining -= chunkSize;
                mapped = true;
            }
        }

        if (!mapped) {
            const uint64_t chunkSize =
                block == state->second.mappedBlocks.end()
                    ? remaining
                    : std::min(remaining, block->second.originalAddress - currentAddress);
            if (chunkSize == 0) {
                return {};
            }
            chunks.push_back({currentAddress, chunkSize});
            currentAddress += chunkSize;
            remaining -= chunkSize;
        }
    }
    return chunks;
}

void StreamTranslator::releaseAllocation(Context *context, const void *pointer) {
    auto operationLock = lockOperations();
    uint64_t allocationBase = 0;
    uint64_t allocationSize = 0;
    if (context == nullptr || pointer == nullptr ||
        !getAllocationRange(context, reinterpret_cast<uint64_t>(pointer),
                            allocationBase, allocationSize)) {
        return;
    }

    std::vector<void *> allocationsToFree;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        auto state = contextStates.find(context);
        if (state == contextStates.end()) {
            return;
        }
        for (auto tail = state->second.streamTails.begin();
             tail != state->second.streamTails.end();) {
            tail = tail->second.ownerAllocationBase == allocationBase
                       ? state->second.streamTails.erase(tail)
                       : std::next(tail);
        }
        for (auto block = state->second.mappedBlocks.begin();
             block != state->second.mappedBlocks.end();) {
            block = block->second.ownerAllocationBase == allocationBase
                        ? state->second.mappedBlocks.erase(block)
                        : std::next(block);
        }
        for (auto overflow = state->second.overflowAllocations.begin();
             overflow != state->second.overflowAllocations.end();) {
            if (overflow->ownerAllocationBase == allocationBase) {
                allocationsToFree.push_back(overflow->pointer);
                overflow = state->second.overflowAllocations.erase(overflow);
            } else {
                ++overflow;
            }
        }
    }

    for (auto allocation : allocationsToFree) {
        context->freeMem(allocation, true);
    }
}

void StreamTranslator::releaseContext(Context *context) {
    auto operationLock = lockOperations();
    std::vector<void *> allocationsToFree;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        auto state = contextStates.find(context);
        if (state == contextStates.end()) {
            return;
        }
        for (const auto &overflow : state->second.overflowAllocations) {
            allocationsToFree.push_back(overflow.pointer);
        }
        contextStates.erase(state);
    }

    if (context != nullptr) {
        for (auto allocation : allocationsToFree) {
            context->freeMem(allocation, true);
        }
    }
}

} // namespace L0::Copycut
