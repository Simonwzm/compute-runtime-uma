/*
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#pragma once

#include "opencl/source/command_queue/command_queue_hw.h"

#include <CL/cl.h>

#ifdef __linux__

#include "shared/source/execution_environment/root_device_environment.h"
#include "shared/source/helpers/aligned_memory.h"
#include "shared/source/helpers/constants.h"
#include "shared/source/helpers/ptr_math.h"
#include "shared/source/os_interface/linux/copycut.h"
#include "shared/source/os_interface/linux/copycut_debugfs.h"
#include "shared/source/os_interface/linux/drm_allocation.h"
#include "shared/source/os_interface/linux/drm_buffer_object.h"
#include "shared/source/os_interface/linux/drm_neo.h"
#include "shared/source/os_interface/linux/os_context_linux.h"
#include "shared/source/os_interface/linux/sys_calls.h"
#include "shared/source/os_interface/os_interface.h"

#include "opencl/source/event/event.h"

#include <iostream>

namespace NEO::OpenClCopycut {

inline int ioctlCall(int fileDescriptor, unsigned long request, void *argument) {
    return SysCalls::ioctl(fileDescriptor, request, argument);
}

inline void traceSkip(const char *reason, CommandQueue *commandQueue, void *destination,
                      const void *source, size_t size) {
    if (!Copycut::isTraceEnabled()) {
        return;
    }
    std::cerr << "[copycut-opencl] skip: " << reason
              << " commandQueue=" << commandQueue
              << " destination=" << destination
              << " source=" << source
              << " size=" << size << "\n";
}

inline uint32_t getDrmContextId(CommandStreamReceiver &csr) {
    const auto &contextIds = static_cast<OsContextLinux *>(&csr.getOsContext())->getDrmContextIds();
    return contextIds.empty() ? 0 : contextIds[0];
}

template <typename GfxFamily>
bool tryUpload(CommandQueueHw<GfxFamily> *commandQueue, void *destination,
               const void *source, size_t size, cl_uint waitEventCount,
               cl_event *event, GraphicsAllocation *destinationAllocation,
               cl_int &result) {
    result = CL_SUCCESS;
    if (!Copycut::isEnabled()) {
        traceSkip("USE_BASELINE is set", commandQueue, destination, source, size);
        return false;
    }
    if (commandQueue == nullptr || destination == nullptr || source == nullptr || size == 0) {
        traceSkip("invalid copy arguments", commandQueue, destination, source, size);
        return false;
    }
    if (waitEventCount != 0 || commandQueue->isQueueBlocked()) {
        traceSkip("queue dependencies are present", commandQueue, destination, source, size);
        return false;
    }
    if (!isAligned<MemoryConstants::pageSize>(source)) {
        traceSkip("source is not page aligned", commandQueue, destination, source, size);
        return false;
    }
    if (!isAligned<MemoryConstants::pageSize>(destination)) {
        traceSkip("destination is not page aligned", commandQueue, destination, source, size);
        return false;
    }
    if (!isAligned<MemoryConstants::pageSize>(size)) {
        traceSkip("size is not page aligned", commandQueue, destination, source, size);
        return false;
    }
    if (destinationAllocation == nullptr) {
        traceSkip("destination allocation is unavailable", commandQueue, destination, source, size);
        return false;
    }

    auto &rootDeviceEnvironment = commandQueue->getDevice().getRootDeviceEnvironment();
    auto osInterface = rootDeviceEnvironment.osInterface.get();
    if (osInterface == nullptr || osInterface->getDriverModel() == nullptr ||
        osInterface->getDriverModel()->getDriverModelType() != DriverModelType::drm) {
        traceSkip("driver model is not DRM", commandQueue, destination, source, size);
        return false;
    }

    auto bufferObject = static_cast<DrmAllocation *>(destinationAllocation)->getBO();
    if (bufferObject == nullptr) {
        traceSkip("destination BO is unavailable", commandQueue, destination, source, size);
        return false;
    }
    if (Copycut::isAsyncPinEnabled()) {
        traceSkip("kernel asynchronous pinning is enabled", commandQueue, destination, source, size);
        return false;
    }

    result = commandQueue->finish();
    if (result != CL_SUCCESS) {
        return true;
    }

    const uint32_t contextId = getDrmContextId(commandQueue->getGpgpuCommandStreamReceiver());
    if (contextId == 0) {
        traceSkip("DRM context is unavailable", commandQueue, destination, source, size);
        return false;
    }

    auto drm = osInterface->getDriverModel()->template as<Drm>();
    Copycut::Request request = {};
    request.fileDescriptor = drm->getFileDescriptor();
    request.contextId = contextId;
    request.destinationHandle = static_cast<uint32_t>(bufferObject->peekHandle());
    request.sourcePointer = castToUint64(source);
    request.destinationAddress = castToUint64(destination);
    request.destinationObjectBase = bufferObject->peekAddress();
    request.size = size;

    Copycut::FailureInfo failure = {};
    if (!Copycut::tryCopy(ioctlCall, request, &failure)) {
        if (Copycut::isTraceEnabled()) {
            std::cerr << "[copycut-opencl] skip: "
                      << Copycut::failureReasonToString(failure.reason)
                      << " errno=" << failure.errorNumber
                      << " ioctlReturn=" << failure.ioctlReturn
                      << " capabilities=0x" << std::hex << failure.capabilities
                      << " missingCapabilities=0x" << failure.missingCapabilities
                      << std::dec << "\n";
        }
        return false;
    }

    destinationAllocation->clearCopycutAllocationTimeResidencySkippable();

    if (event != nullptr) {
        result = commandQueue->enqueueMarkerWithWaitList(0, nullptr, event);
        if (result != CL_SUCCESS) {
            return true;
        }
        castToObjectOrAbort<Event>(*event)->setCmdType(CL_COMMAND_SVM_MEMCPY);
    }

    if (Copycut::isTraceEnabled()) {
        std::cerr << "[copycut-opencl] upload success"
                  << " commandQueue=" << commandQueue
                  << " destination=" << destination
                  << " source=" << source
                  << " size=" << size << "\n";
    }
    return true;
}

} // namespace NEO::OpenClCopycut

#else

namespace NEO::OpenClCopycut {

template <typename GfxFamily>
bool tryUpload(CommandQueueHw<GfxFamily> *, void *, const void *, size_t, cl_uint,
               cl_event *, GraphicsAllocation *, cl_int &) {
    return false;
}

} // namespace NEO::OpenClCopycut

#endif
