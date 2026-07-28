/*
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#pragma once

#include "shared/source/os_interface/linux/copycut.h"

#include <array>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <unistd.h>

namespace NEO::Copycut {

inline const std::string &debugfsBase() {
    static const std::string base = [] {
        const char *overridePath = std::getenv("COPYCUT_DEBUGFS_BASE");
        if (overridePath == nullptr || overridePath[0] == '\0') {
            return std::string{"/sys/kernel/debug/dri/0000:00:02.0/"};
        }
        std::string value{overridePath};
        if (value.back() != '/') {
            value.push_back('/');
        }
        return value;
    }();
    return base;
}

inline std::optional<int64_t> readDebugfsValue(const std::string &path) {
    std::ifstream stream(path);
    int64_t value = 0;
    if (!stream.is_open() || !(stream >> value)) {
        if (isTraceEnabled()) {
            std::cerr << "[copycut] failed to read debugfs path=" << path << "\n";
        }
        return std::nullopt;
    }
    return value;
}

inline bool writeDebugfsValue(const std::string &path, int64_t value) {
    std::ofstream stream(path, std::ios::out);
    if (!stream.is_open()) {
        if (isTraceEnabled()) {
            std::cerr << "[copycut] failed to open debugfs path=" << path
                      << " value=" << value << "\n";
        }
        return false;
    }
    stream << value << '\n';
    stream.flush();
    return stream.good();
}

inline bool isAllocationBackendEnabled() {
    if (!isEnabled()) {
        return false;
    }
    if (isCreateExtAllocationBackendRequested()) {
        return true;
    }
    const auto switchValue = readDebugfsValue(debugfsBase() + "i915_gem_copycut_switch2");
    const auto backendValue = readDebugfsValue(debugfsBase() + "i915_gem_use_cma_backend");
    const bool appliesToProcess = switchValue.has_value() &&
                                  (switchValue.value() == 1 ||
                                   switchValue.value() == static_cast<int64_t>(getpid()));
    return appliesToProcess &&
           backendValue.has_value() && backendValue.value() == 2;
}

inline bool isAsyncPinEnabled() {
    if (hasEnvironmentControl()) {
        return false;
    }
    const auto value = readDebugfsValue(debugfsBase() + "i915_copycut_async_pin");
    return value.has_value() && value.value() != 0;
}

class AllocationDebugfsScope {
  public:
    explicit AllocationDebugfsScope(bool enabled)
        : backendScope(enabled), enabled(enabled && !hasEnvironmentControl()) {
        if (!this->enabled) {
            return;
        }

        lock = std::unique_lock<std::recursive_mutex>(debugfsMutex);
        ++activeDepth;
        knobs = {{{"i915_gem_copycut_switch2", static_cast<int64_t>(getpid()), std::nullopt},
                  {"i915_gem_use_cma_backend", 2, std::nullopt},
                  {"i915_gem_copycut_force_skip_pin", 1, std::nullopt}}};

        if (isTraceEnabled()) {
            std::cerr << "[copycut] enabling allocation debugfs hints base="
                      << debugfsBase() << "\n";
        }
        for (auto &knob : knobs) {
            const auto path = debugfsBase() + knob.name;
            knob.previousValue = readDebugfsValue(path);
            if (knob.previousValue.has_value()) {
                writeDebugfsValue(path, knob.requestedValue);
            }
        }
    }

    ~AllocationDebugfsScope() {
        if (!enabled) {
            return;
        }
        for (auto knob = knobs.rbegin(); knob != knobs.rend(); ++knob) {
            if (knob->previousValue.has_value()) {
                writeDebugfsValue(debugfsBase() + knob->name, knob->previousValue.value());
            }
        }
        --activeDepth;
    }

    static bool isActive() {
        return activeDepth != 0 || AllocationBackendScope::isActive();
    }

    static bool isDebugfsActive() {
        return activeDepth != 0;
    }

  private:
    struct KnobState {
        std::string name;
        int64_t requestedValue = 0;
        std::optional<int64_t> previousValue;
    };

    inline static std::recursive_mutex debugfsMutex;
    inline static thread_local uint32_t activeDepth = 0;

    AllocationBackendScope backendScope;
    std::array<KnobState, 3> knobs = {};
    std::unique_lock<std::recursive_mutex> lock;
    bool enabled = false;
};

} // namespace NEO::Copycut
