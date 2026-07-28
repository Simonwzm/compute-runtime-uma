/*
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#include "level_zero/core/source/cmdlist/copycut_command.h"

#include "shared/source/helpers/aligned_memory.h"
#include "shared/source/helpers/constants.h"
#include "shared/source/helpers/ptr_math.h"

#include "level_zero/core/source/cmdlist/cmdlist.h"
#include "level_zero/core/source/cmdlist/copycut_stream_translator.h"
#include "level_zero/core/source/context/context.h"

#ifdef __linux__
#include "shared/source/device/device.h"
#include "shared/source/execution_environment/root_device_environment.h"
#include "shared/source/memory_manager/unified_memory_manager.h"
#include "shared/source/os_interface/linux/copycut.h"
#include "shared/source/os_interface/linux/copycut_debugfs.h"
#include "shared/source/os_interface/linux/drm_allocation.h"
#include "shared/source/os_interface/linux/drm_buffer_object.h"
#include "shared/source/os_interface/linux/drm_neo.h"
#include "shared/source/os_interface/linux/os_context_linux.h"
#include "shared/source/os_interface/linux/sys_calls.h"
#include "shared/source/os_interface/os_interface.h"

#include "level_zero/core/source/device/device.h"
#include "level_zero/core/source/driver/driver_handle.h"
#include "level_zero/core/source/event/event.h"
#endif

#include <algorithm>
#ifdef __linux__
#include <iostream>
#endif

namespace L0::Copycut {

namespace {

Context *getCopycutContext(CommandList *commandList) {
    return commandList == nullptr ? nullptr
                                  : Context::fromHandle(commandList->getCmdListContext());
}

} // namespace

#ifdef __linux__

namespace {

int ioctlCall(int fileDescriptor, unsigned long request, void *argument) {
    return NEO::SysCalls::ioctl(fileDescriptor, request, argument);
}

void traceSkip(const char *reason, CommandList *commandList, void *destination,
               const void *source, size_t size) {
    if (!NEO::Copycut::isTraceEnabled()) {
        return;
    }
    std::cerr << "[copycut] skip: " << reason
              << " commandList=" << commandList
              << " destination=" << destination
              << " source=" << source
              << " size=" << size << "\n";
}

void traceFailure(const char *prefix, const NEO::Copycut::FailureInfo &failure,
                  const NEO::Copycut::Request &request) {
    if (!NEO::Copycut::isTraceEnabled()) {
        return;
    }
    std::cerr << "[copycut] " << prefix << ": "
              << NEO::Copycut::failureReasonToString(failure.reason)
              << " errno=" << failure.errorNumber
              << " ioctlReturn=" << failure.ioctlReturn
              << " capabilities=0x" << std::hex << failure.capabilities
              << " missingCapabilities=0x" << failure.missingCapabilities
              << " fd=" << request.fileDescriptor
              << " contextId=" << request.contextId
              << " destinationHandle=" << request.destinationHandle
              << " source=0x" << request.sourcePointer
              << " destination=0x" << request.destinationAddress
              << " destinationObjectBase=0x" << request.destinationObjectBase
              << " size=0x" << request.size << std::dec << "\n";
}

uint32_t getDrmContextId(CommandList *commandList) {
    auto device = commandList->getDevice();
    auto memoryManager = device == nullptr ? nullptr : device->getNEODevice()->getMemoryManager();
    if (memoryManager == nullptr) {
        return 0;
    }

    auto osContext = memoryManager->getDefaultEngineContext(device->getRootDeviceIndex(),
                                                            device->getNEODevice()->getDeviceBitfield());
    if (osContext == nullptr) {
        return 0;
    }

    const auto &contextIds = static_cast<NEO::OsContextLinux *>(osContext)->getDrmContextIds();
    return contextIds.empty() ? 0 : contextIds[0];
}

bool signalCompletedEvent(ze_event_handle_t signalEvent) {
    if (signalEvent == nullptr) {
        return true;
    }
    auto event = Event::fromHandle(signalEvent);
    return event != nullptr && event->hostSignal(false) == ZE_RESULT_SUCCESS;
}

bool isSignalEventSupported(ze_event_handle_t signalEvent) {
    if (signalEvent == nullptr) {
        return true;
    }
    auto event = Event::fromHandle(signalEvent);
    return event != nullptr && !event->isCounterBased() &&
           !event->isEventTimestampFlagSet();
}

bool resolveDestination(CommandList *commandList, NEO::Copycut::Request &request,
                        NEO::GraphicsAllocation *&allocation) {
    auto device = commandList->getDevice();
    NEO::SvmAllocationData *allocationData = nullptr;
    if (!device->getDriverHandle()->findAllocationDataForRange(
            reinterpret_cast<void *>(request.destinationAddress), request.size, allocationData) ||
        allocationData == nullptr) {
        return false;
    }

    allocation = allocationData->gpuAllocations.getGraphicsAllocation(device->getRootDeviceIndex());
    if (allocation == nullptr) {
        return false;
    }

    auto bufferObject = static_cast<NEO::DrmAllocation *>(allocation)->getBO();
    if (bufferObject == nullptr) {
        return false;
    }

    request.destinationHandle = static_cast<uint32_t>(bufferObject->peekHandle());
    request.destinationObjectBase = bufferObject->peekAddress();
    return true;
}

} // namespace

bool tryMemoryCopy(CommandList *commandList, void *destination, const void *source,
                   size_t size, ze_event_handle_t signalEvent, uint32_t waitEventCount,
                   ze_result_t &result) {
    result = ZE_RESULT_SUCCESS;
    if (!NEO::Copycut::isEnabled()) {
        traceSkip("optimization is disabled", commandList, destination, source, size);
        return false;
    }
    if (commandList == nullptr || destination == nullptr || source == nullptr || size == 0) {
        traceSkip("invalid copy arguments", commandList, destination, source, size);
        return false;
    }
    if (waitEventCount != 0) {
        traceSkip("wait events are present", commandList, destination, source, size);
        return false;
    }
    if (!isAligned<MemoryConstants::pageSize>(source)) {
        traceSkip("source is not page aligned", commandList, destination, source, size);
        return false;
    }
    if (!isSignalEventSupported(signalEvent)) {
        traceSkip("signal event is unsupported", commandList, destination, source, size);
        return false;
    }
    if (commandList->isImmediateType()) {
        traceSkip("immediate command list", commandList, destination, source, size);
        return false;
    }
    if (NEO::Copycut::isAsyncPinEnabled()) {
        traceSkip("kernel asynchronous pinning is enabled", commandList,
                  destination, source, size);
        return false;
    }

    auto device = commandList->getDevice();
    if (device == nullptr || device->getDriverHandle() == nullptr || device->getNEODevice() == nullptr) {
        traceSkip("missing device state", commandList, destination, source, size);
        return false;
    }
    auto context = getCopycutContext(commandList);
    if (context == nullptr) {
        traceSkip("command list context is unavailable", commandList,
                  destination, source, size);
        return false;
    }

    auto &rootDeviceEnvironment = device->getNEODevice()->getRootDeviceEnvironment();
    auto osInterface = rootDeviceEnvironment.osInterface.get();
    if (osInterface == nullptr || osInterface->getDriverModel() == nullptr ||
        osInterface->getDriverModel()->getDriverModelType() != NEO::DriverModelType::drm) {
        traceSkip("driver model is not DRM", commandList, destination, source, size);
        return false;
    }

    const bool translationEnabled = NEO::Copycut::isTranslationEnabled();
    auto &translator = StreamTranslator::instance();
    StreamTranslator::OperationLock operationLock;
    if (translationEnabled) {
        operationLock = translator.lockOperations();
        uint64_t translatedSource = 0;
        if (translator.query(context, castToUint64(source), translatedSource)) {
            traceSkip("source already uses a translated layout", commandList,
                      destination, source, size);
            return false;
        }
    }

    auto drm = osInterface->getDriverModel()->as<NEO::Drm>();
    NEO::Copycut::Request originalRequest = {};
    originalRequest.fileDescriptor = drm->getFileDescriptor();
    originalRequest.contextId = getDrmContextId(commandList);
    originalRequest.sourcePointer = castToUint64(source);
    originalRequest.destinationAddress = castToUint64(destination);
    originalRequest.size = size;

    NEO::GraphicsAllocation *destinationAllocation = nullptr;
    if (originalRequest.contextId == 0 ||
        !resolveDestination(commandList, originalRequest, destinationAllocation)) {
        traceSkip("destination allocation or DRM context is unavailable", commandList,
                  destination, source, size);
        return false;
    }

    auto request = originalRequest;
    auto copycutAllocation = destinationAllocation;
    bool translatedDestination = false;
    TranslationPlan translationPlan = {};
    bool translationNeedsCommit = false;
    NEO::Copycut::CheckResult checkResult = {};
    bool hasCheckResult = false;

    uint64_t translatedAddress = 0;
    if (translationEnabled &&
        translator.query(context, originalRequest.destinationAddress, translatedAddress)) {
        const auto chunks = translator.getPhysicalLayout(context,
                                                         originalRequest.destinationAddress,
                                                         originalRequest.size);
        if (chunks.size() != 1 || chunks[0].size != originalRequest.size) {
            traceSkip("translated destination is not contiguous", commandList,
                      destination, source, size);
            return false;
        }
        request.destinationAddress = chunks[0].address;
        request.size = chunks[0].size;
        translatedDestination = true;
        if (!resolveDestination(commandList, request, copycutAllocation)) {
            return false;
        }
    } else {
        const auto originalCheck = NEO::Copycut::check(ioctlCall, originalRequest);
        if (!originalCheck.passed &&
            !NEO::Copycut::isRetryableAlignmentFailure(originalCheck.failure)) {
            traceFailure("check", originalCheck.failure, originalRequest);
            return false;
        }

        if (!translationEnabled) {
            if (!originalCheck.passed) {
                traceFailure("translation disabled", originalCheck.failure, originalRequest);
                return false;
            }
            checkResult = originalCheck;
            hasCheckResult = true;
        } else {
            translationPlan = translator.prepare(originalRequest.destinationAddress,
                                                 originalRequest.size, commandList);
            if (translationPlan.tracked) {
                request.destinationAddress = translationPlan.address;
                request.size = translationPlan.size;
                translatedDestination = true;
                if (translationPlan.needsAllocation && !translator.commit(translationPlan)) {
                    translator.cancel(translationPlan);
                    return false;
                }
                translationNeedsCommit = !translationPlan.needsAllocation;
                if (!resolveDestination(commandList, request, copycutAllocation)) {
                    if (translationNeedsCommit) {
                        translator.cancel(translationPlan);
                    }
                    return false;
                }
            } else {
                if (!originalCheck.passed || translationPlan.address == 0 ||
                    translationPlan.size == 0) {
                    traceFailure("translation guard", originalCheck.failure, originalRequest);
                    return false;
                }
                checkResult = originalCheck;
                hasCheckResult = true;
            }
        }
    }

    if (!hasCheckResult) {
        checkResult = NEO::Copycut::check(ioctlCall, request);
    }
    if (!checkResult.passed) {
        traceFailure(translatedDestination ? "translated check" : "check",
                     checkResult.failure, request);
        if (translationNeedsCommit) {
            translator.cancel(translationPlan);
        }
        return false;
    }

    if (translationNeedsCommit && !translator.commit(translationPlan)) {
        translator.cancel(translationPlan);
        return false;
    }

    NEO::Copycut::FailureInfo failure = {};
    if (!NEO::Copycut::execute(ioctlCall, request.fileDescriptor, checkResult.args, &failure)) {
        traceFailure(translatedDestination ? "translated execute" : "execute", failure, request);
        return false;
    }

    copycutAllocation->clearCopycutAllocationTimeResidencySkippable();
    destinationAllocation->clearCopycutAllocationTimeResidencySkippable();

    if (!signalCompletedEvent(signalEvent)) {
        result = ZE_RESULT_ERROR_INVALID_ARGUMENT;
        return true;
    }

    if (NEO::Copycut::isTraceEnabled()) {
        std::cerr << "[copycut] upload success"
                  << " commandList=" << commandList
                  << " destination=" << destination
                  << " source=" << source
                  << " size=" << size
                  << " translatedDestination=" << translatedDestination << "\n";
    }
    return true;
}

void prepareMemoryCopyFallback(CommandList *commandList, void *destination, size_t size) {
    if (commandList == nullptr || destination == nullptr || size == 0) {
        return;
    }
    auto device = commandList->getDevice();
    if (device == nullptr || device->getDriverHandle() == nullptr) {
        return;
    }
    NEO::SvmAllocationData *allocationData = nullptr;
    if (!device->getDriverHandle()->findAllocationDataForRange(destination, size,
                                                               allocationData) ||
        allocationData == nullptr) {
        return;
    }
    auto allocation = allocationData->gpuAllocations.getGraphicsAllocation(
        device->getRootDeviceIndex());
    if (allocation != nullptr) {
        allocation->clearCopycutAllocationTimeResidencySkippable();
    }
}

#else

bool tryMemoryCopy(CommandList *, void *, const void *, size_t, ze_event_handle_t,
                   uint32_t, ze_result_t &) {
    return false;
}

void prepareMemoryCopyFallback(CommandList *, void *, size_t) {
}

#endif

ze_result_t appendMemoryCopy(CommandList *commandList, void *destination, const void *source,
                             size_t size, ze_event_handle_t signalEvent,
                             uint32_t waitEventCount, ze_event_handle_t *waitEvents) {
    if (!NEO::Copycut::isTranslationEnabled()) {
        return commandList->appendMemoryCopy(destination, source, size, signalEvent,
                                             waitEventCount, waitEvents, false, false);
    }
    auto &translator = StreamTranslator::instance();
    auto context = getCopycutContext(commandList);
    uint64_t translated = 0;
    const bool destinationTracked = translator.query(context, castToUint64(destination), translated);
    const bool sourceTracked = translator.query(context, castToUint64(source), translated);
    if (!destinationTracked && !sourceTracked) {
        return commandList->appendMemoryCopy(destination, source, size, signalEvent,
                                             waitEventCount, waitEvents, false, false);
    }

    const auto destinationChunks = translator.getPhysicalLayout(context, castToUint64(destination), size);
    const auto sourceChunks = translator.getPhysicalLayout(context, castToUint64(source), size);
    size_t destinationIndex = 0;
    size_t sourceIndex = 0;
    uint64_t destinationOffset = 0;
    uint64_t sourceOffset = 0;
    uint64_t copied = 0;

    while (copied < size && destinationIndex < destinationChunks.size() &&
           sourceIndex < sourceChunks.size()) {
        const uint64_t chunkSize = std::min(destinationChunks[destinationIndex].size - destinationOffset,
                                            sourceChunks[sourceIndex].size - sourceOffset);
        const bool first = copied == 0;
        const bool last = copied + chunkSize == size;
        auto result = commandList->appendMemoryCopy(
            reinterpret_cast<void *>(destinationChunks[destinationIndex].address + destinationOffset),
            reinterpret_cast<void *>(sourceChunks[sourceIndex].address + sourceOffset),
            chunkSize, last ? signalEvent : nullptr,
            first ? waitEventCount : 0, first ? waitEvents : nullptr, false, false);
        if (result != ZE_RESULT_SUCCESS) {
            return result;
        }

        copied += chunkSize;
        destinationOffset += chunkSize;
        sourceOffset += chunkSize;
        if (destinationOffset == destinationChunks[destinationIndex].size) {
            ++destinationIndex;
            destinationOffset = 0;
        }
        if (sourceOffset == sourceChunks[sourceIndex].size) {
            ++sourceIndex;
            sourceOffset = 0;
        }
    }

    return copied == size ? ZE_RESULT_SUCCESS : ZE_RESULT_ERROR_UNKNOWN;
}

ze_result_t appendMemoryFill(CommandList *commandList, void *pointer, const void *pattern,
                             size_t patternSize, size_t size, ze_event_handle_t signalEvent,
                             uint32_t waitEventCount, ze_event_handle_t *waitEvents) {
    prepareMemoryCopyFallback(commandList, pointer, size);
    if (!NEO::Copycut::isTranslationEnabled()) {
        return commandList->appendMemoryFill(pointer, pattern, patternSize, size,
                                             signalEvent, waitEventCount, waitEvents, false);
    }
    auto &translator = StreamTranslator::instance();
    auto context = getCopycutContext(commandList);
    uint64_t translated = 0;
    if (!translator.query(context, castToUint64(pointer), translated)) {
        return commandList->appendMemoryFill(pointer, pattern, patternSize, size,
                                             signalEvent, waitEventCount, waitEvents, false);
    }

    const auto chunks = translator.getPhysicalLayout(context, castToUint64(pointer), size);
    uint64_t filled = 0;
    for (size_t index = 0; index < chunks.size(); ++index) {
        const bool first = index == 0;
        const bool last = index + 1 == chunks.size();
        auto result = commandList->appendMemoryFill(
            reinterpret_cast<void *>(chunks[index].address), pattern, patternSize,
            chunks[index].size, last ? signalEvent : nullptr,
            first ? waitEventCount : 0, first ? waitEvents : nullptr, false);
        if (result != ZE_RESULT_SUCCESS) {
            return result;
        }
        filled += chunks[index].size;
    }
    return filled == size ? ZE_RESULT_SUCCESS : ZE_RESULT_ERROR_UNKNOWN;
}

} // namespace L0::Copycut
