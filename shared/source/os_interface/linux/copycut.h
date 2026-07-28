/*
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sys/ioctl.h>

namespace NEO::Copycut {

constexpr uint32_t drmCommandCheck = 0x40;
constexpr uint32_t drmCommandDo = 0x41;
constexpr uint32_t drmCommandBase = 0x40;
constexpr uint32_t gemCreateExtFlagCopycut = 1u << 1;

constexpr uint32_t capabilitySourceFileBacked = 1u << 0;
constexpr uint32_t capabilityDestinationBackend = 1u << 1;
constexpr uint32_t capabilityPageAligned = 1u << 2;
constexpr uint32_t requiredCapabilities = capabilitySourceFileBacked |
                                          capabilityDestinationBackend |
                                          capabilityPageAligned;

struct CheckArgs {
    uint32_t contextId = 0;
    uint32_t destinationHandle = 0;
    uint64_t sourcePointer = 0;
    uint64_t destinationAddress = 0;
    uint64_t destinationObjectBase = 0;
    uint64_t size = 0;
    uint64_t sourceVmaStart = 0;
    uint64_t sourceVmaEnd = 0;
    uint64_t destinationOffset = 0;
    uint32_t capabilities = 0;
    uint32_t flags = 0;
    uint64_t reserved[2] = {};
};

struct DoArgs {
    uint32_t contextId = 0;
    uint32_t destinationHandle = 0;
    uint64_t sourcePointer = 0;
    uint64_t destinationAddress = 0;
    uint64_t destinationObjectBase = 0;
    uint64_t size = 0;
    uint32_t flags = 0;
    uint32_t reserved = 0;
    uint64_t reserved2[2] = {};
};

static_assert(sizeof(CheckArgs) == 88);
static_assert(sizeof(DoArgs) == 64);
static_assert(offsetof(CheckArgs, capabilities) == 64);

constexpr unsigned long ioctlCheck = _IOWR('d', drmCommandBase + drmCommandCheck, CheckArgs);
constexpr unsigned long ioctlDo = _IOWR('d', drmCommandBase + drmCommandDo, DoArgs);

struct Request {
    int fileDescriptor = -1;
    uint32_t contextId = 0;
    uint32_t destinationHandle = 0;
    uint64_t sourcePointer = 0;
    uint64_t destinationAddress = 0;
    uint64_t destinationObjectBase = 0;
    uint64_t size = 0;
};

enum class FailureReason {
    none,
    invalidIoctlFunction,
    invalidFileDescriptor,
    invalidContextId,
    invalidDestinationHandle,
    invalidSourcePointer,
    invalidDestinationAddress,
    invalidSize,
    checkIoctlFailed,
    missingCapabilities,
    doIoctlFailed
};

struct FailureInfo {
    FailureReason reason = FailureReason::none;
    int errorNumber = 0;
    int ioctlReturn = 0;
    uint32_t capabilities = 0;
    uint32_t missingCapabilities = 0;
};

struct CheckResult {
    bool passed = false;
    FailureInfo failure = {};
    CheckArgs args = {};
};

using IoctlFunction = int (*)(int fileDescriptor, unsigned long request, void *argument);

inline bool isEnvironmentValueEnabled(const char *value) {
    return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

inline bool isInvalidArgumentError(int returnValue) {
    return returnValue == EINVAL || returnValue == -EINVAL || errno == EINVAL;
}

inline bool hasEnvironmentControl() {
    return std::getenv("COPYCUT_ENABLE") != nullptr;
}

inline bool isEnabled() {
    if (const char *value = std::getenv("COPYCUT_ENABLE")) {
        return isEnvironmentValueEnabled(value);
    }
    return std::getenv("USE_BASELINE") == nullptr;
}

inline bool isCreateExtAllocationBackendRequested() {
    return hasEnvironmentControl() && isEnabled();
}

class AllocationBackendScope {
  public:
    explicit AllocationBackendScope(bool enabled)
        : enabled(enabled && isCreateExtAllocationBackendRequested()) {
        if (this->enabled) {
            ++activeDepth;
        }
    }

    ~AllocationBackendScope() {
        if (enabled) {
            --activeDepth;
        }
    }

    AllocationBackendScope(const AllocationBackendScope &) = delete;
    AllocationBackendScope &operator=(const AllocationBackendScope &) = delete;

    static bool isActive() {
        return activeDepth != 0;
    }

  private:
    inline static thread_local uint32_t activeDepth = 0;
    bool enabled = false;
};

inline bool useCreateExtAllocationBackend() {
    return isCreateExtAllocationBackendRequested() &&
           AllocationBackendScope::isActive();
}

inline bool isTranslationEnabled() {
    if (!isEnabled()) {
        return false;
    }
    if (const char *value = std::getenv("COPYCUT_TRANSLATION")) {
        return isEnvironmentValueEnabled(value);
    }
    return !hasEnvironmentControl();
}

inline bool isTraceEnabled() {
    return std::getenv("COPYCUT_TRACE") != nullptr;
}

inline const char *failureReasonToString(FailureReason reason) {
    switch (reason) {
    case FailureReason::none:
        return "none";
    case FailureReason::invalidIoctlFunction:
        return "invalid ioctl function";
    case FailureReason::invalidFileDescriptor:
        return "invalid drm fd";
    case FailureReason::invalidContextId:
        return "invalid drm context id";
    case FailureReason::invalidDestinationHandle:
        return "invalid destination BO handle";
    case FailureReason::invalidSourcePointer:
        return "invalid source pointer";
    case FailureReason::invalidDestinationAddress:
        return "invalid destination address";
    case FailureReason::invalidSize:
        return "invalid size";
    case FailureReason::checkIoctlFailed:
        return "COPYCUT_CHECK ioctl failed";
    case FailureReason::missingCapabilities:
        return "COPYCUT_CHECK missing required capabilities";
    case FailureReason::doIoctlFailed:
        return "COPYCUT_DO ioctl failed";
    }
    return "unknown";
}

inline bool fail(FailureInfo *failure, FailureReason reason, int ioctlReturn = 0,
                 int errorNumber = 0, uint32_t capabilities = 0,
                 uint32_t missingCapabilities = 0) {
    if (failure != nullptr) {
        *failure = {reason, errorNumber, ioctlReturn, capabilities, missingCapabilities};
    }
    return false;
}

inline bool validateRequest(const Request &request, FailureInfo *failure) {
    if (request.fileDescriptor < 0) {
        return fail(failure, FailureReason::invalidFileDescriptor);
    }
    if (request.contextId == 0) {
        return fail(failure, FailureReason::invalidContextId);
    }
    if (request.destinationHandle == 0) {
        return fail(failure, FailureReason::invalidDestinationHandle);
    }
    if (request.sourcePointer == 0) {
        return fail(failure, FailureReason::invalidSourcePointer);
    }
    if (request.destinationAddress == 0) {
        return fail(failure, FailureReason::invalidDestinationAddress);
    }
    if (request.size == 0) {
        return fail(failure, FailureReason::invalidSize);
    }
    return true;
}

inline CheckResult check(IoctlFunction ioctlFunction, const Request &request) {
    CheckResult result = {};
    if (ioctlFunction == nullptr) {
        fail(&result.failure, FailureReason::invalidIoctlFunction);
        return result;
    }
    if (!validateRequest(request, &result.failure)) {
        return result;
    }

    result.args.contextId = request.contextId;
    result.args.destinationHandle = request.destinationHandle;
    result.args.sourcePointer = request.sourcePointer;
    result.args.destinationAddress = request.destinationAddress;
    result.args.destinationObjectBase = request.destinationObjectBase;
    result.args.size = request.size;

    errno = 0;
    const int ioctlResult = ioctlFunction(request.fileDescriptor, ioctlCheck, &result.args);
    const int errorNumber = ioctlResult != 0 ? errno : 0;

    const uint32_t missingCapabilities = requiredCapabilities & ~result.args.capabilities;
    if (missingCapabilities != 0) {
        fail(&result.failure, FailureReason::missingCapabilities, ioctlResult, errorNumber,
             result.args.capabilities, missingCapabilities);
        return result;
    }
    if (ioctlResult != 0) {
        fail(&result.failure, FailureReason::checkIoctlFailed, ioctlResult, errorNumber,
             result.args.capabilities);
        return result;
    }

    result.passed = true;
    result.failure.capabilities = result.args.capabilities;
    return result;
}

inline bool isRetryableAlignmentFailure(const FailureInfo &failure) {
    return failure.reason == FailureReason::missingCapabilities &&
           failure.missingCapabilities == capabilityPageAligned &&
           (failure.capabilities & (capabilitySourceFileBacked | capabilityDestinationBackend)) ==
               (capabilitySourceFileBacked | capabilityDestinationBackend);
}

inline bool execute(IoctlFunction ioctlFunction, int fileDescriptor, const CheckArgs &checkArgs,
                    FailureInfo *failure = nullptr) {
    if (failure != nullptr) {
        *failure = {};
    }
    if (ioctlFunction == nullptr) {
        return fail(failure, FailureReason::invalidIoctlFunction);
    }

    Request request = {fileDescriptor,
                       checkArgs.contextId,
                       checkArgs.destinationHandle,
                       checkArgs.sourcePointer,
                       checkArgs.destinationAddress,
                       checkArgs.destinationObjectBase,
                       checkArgs.size};
    if (!validateRequest(request, failure)) {
        return false;
    }

    DoArgs args = {};
    args.contextId = checkArgs.contextId;
    args.destinationHandle = checkArgs.destinationHandle;
    args.sourcePointer = checkArgs.sourcePointer;
    args.destinationAddress = checkArgs.destinationAddress;
    args.destinationObjectBase = checkArgs.destinationObjectBase;
    args.size = checkArgs.size;

    errno = 0;
    const int ioctlResult = ioctlFunction(fileDescriptor, ioctlDo, &args);
    if (ioctlResult != 0) {
        return fail(failure, FailureReason::doIoctlFailed, ioctlResult, errno,
                    checkArgs.capabilities);
    }
    if (failure != nullptr) {
        failure->capabilities = checkArgs.capabilities;
    }
    return true;
}

inline bool tryCopy(IoctlFunction ioctlFunction, const Request &request,
                    FailureInfo *failure = nullptr) {
    const auto checkResult = check(ioctlFunction, request);
    if (!checkResult.passed) {
        if (failure != nullptr) {
            *failure = checkResult.failure;
        }
        return false;
    }
    return execute(ioctlFunction, request.fileDescriptor, checkResult.args, failure);
}

} // namespace NEO::Copycut
