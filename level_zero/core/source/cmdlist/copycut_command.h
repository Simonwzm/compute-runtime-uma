/*
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#pragma once

#include <level_zero/ze_api.h>

#include <cstddef>
#include <cstdint>

namespace L0 {

struct CommandList;

namespace Copycut {

bool tryMemoryCopy(CommandList *commandList, void *destination, const void *source,
                   size_t size, ze_event_handle_t signalEvent, uint32_t waitEventCount,
                   ze_result_t &result);

void prepareMemoryCopyFallback(CommandList *commandList, void *destination, size_t size);

ze_result_t appendMemoryCopy(CommandList *commandList, void *destination, const void *source,
                             size_t size, ze_event_handle_t signalEvent,
                             uint32_t waitEventCount, ze_event_handle_t *waitEvents);

ze_result_t appendMemoryFill(CommandList *commandList, void *pointer, const void *pattern,
                             size_t patternSize, size_t size, ze_event_handle_t signalEvent,
                             uint32_t waitEventCount, ze_event_handle_t *waitEvents);

} // namespace Copycut
} // namespace L0
