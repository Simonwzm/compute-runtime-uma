/*
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#include "shared/source/os_interface/linux/copycut.h"
#include "shared/source/os_interface/linux/copycut_debugfs.h"
#include "shared/test/common/test_macros/test.h"

#include <cerrno>
#include <cstdlib>
#include <optional>
#include <string>

using namespace NEO;

namespace {

uint32_t ioctlCallCount = 0;

class EnvironmentVariableGuard {
  public:
    explicit EnvironmentVariableGuard(const char *name) : name(name) {
        if (const char *value = std::getenv(name)) {
            originalValue = value;
        }
    }

    ~EnvironmentVariableGuard() {
        if (originalValue.has_value()) {
            setenv(name.c_str(), originalValue->c_str(), 1);
        } else {
            unsetenv(name.c_str());
        }
    }

  private:
    std::string name;
    std::optional<std::string> originalValue;
};

int alignmentFailureIoctl(int, unsigned long request, void *argument) {
    ++ioctlCallCount;
    EXPECT_EQ(Copycut::ioctlCheck, request);
    auto args = static_cast<Copycut::CheckArgs *>(argument);
    args->capabilities = Copycut::capabilitySourceFileBacked |
                         Copycut::capabilityDestinationBackend;
    errno = EINVAL;
    return -1;
}

int successfulIoctl(int, unsigned long request, void *argument) {
    ++ioctlCallCount;
    if (request == Copycut::ioctlCheck) {
        static_cast<Copycut::CheckArgs *>(argument)->capabilities =
            Copycut::requiredCapabilities;
        return 0;
    }
    EXPECT_EQ(Copycut::ioctlDo, request);
    return 0;
}

Copycut::Request validRequest() {
    return {3, 1, 2, 0x700000000000, 0x800000000000,
            0x800000000000, 4096};
}

} // namespace

TEST(CopycutHelper, givenNoNewEnvironmentControlThenLegacyBehaviorIsPreserved) {
    EnvironmentVariableGuard enableGuard("COPYCUT_ENABLE");
    EnvironmentVariableGuard translationGuard("COPYCUT_TRANSLATION");
    EnvironmentVariableGuard baselineGuard("USE_BASELINE");
    unsetenv("COPYCUT_ENABLE");
    unsetenv("COPYCUT_TRANSLATION");
    unsetenv("USE_BASELINE");

    EXPECT_TRUE(Copycut::isEnabled());
    EXPECT_FALSE(Copycut::useCreateExtAllocationBackend());
    EXPECT_TRUE(Copycut::isTranslationEnabled());

    setenv("USE_BASELINE", "1", 1);
    EXPECT_FALSE(Copycut::isEnabled());
    EXPECT_FALSE(Copycut::isTranslationEnabled());
}

TEST(CopycutHelper, givenNewEnvironmentControlThenBackendAndTranslationAreIndependent) {
    EnvironmentVariableGuard enableGuard("COPYCUT_ENABLE");
    EnvironmentVariableGuard translationGuard("COPYCUT_TRANSLATION");
    EnvironmentVariableGuard baselineGuard("USE_BASELINE");
    setenv("USE_BASELINE", "1", 1);
    setenv("COPYCUT_ENABLE", "1", 1);
    unsetenv("COPYCUT_TRANSLATION");

    EXPECT_TRUE(Copycut::isEnabled());
    EXPECT_TRUE(Copycut::isCreateExtAllocationBackendRequested());
    EXPECT_FALSE(Copycut::useCreateExtAllocationBackend());
    EXPECT_FALSE(Copycut::isTranslationEnabled());

    {
        Copycut::AllocationBackendScope scope(true);
        EXPECT_TRUE(Copycut::useCreateExtAllocationBackend());

        setenv("COPYCUT_TRANSLATION", "1", 1);
        EXPECT_TRUE(Copycut::isTranslationEnabled());
    }
    EXPECT_FALSE(Copycut::useCreateExtAllocationBackend());

    setenv("COPYCUT_ENABLE", "0", 1);
    EXPECT_FALSE(Copycut::isEnabled());
    EXPECT_FALSE(Copycut::isCreateExtAllocationBackendRequested());
    EXPECT_FALSE(Copycut::useCreateExtAllocationBackend());
    EXPECT_FALSE(Copycut::isTranslationEnabled());
}

TEST(CopycutHelper, givenNewEnvironmentControlWhenAllocationScopeIsCreatedThenDebugfsIsNotActivated) {
    EnvironmentVariableGuard enableGuard("COPYCUT_ENABLE");
    setenv("COPYCUT_ENABLE", "1", 1);

    EXPECT_FALSE(Copycut::AllocationDebugfsScope::isActive());
    EXPECT_FALSE(Copycut::AllocationDebugfsScope::isDebugfsActive());
    {
        Copycut::AllocationDebugfsScope scope(true);

        EXPECT_TRUE(Copycut::AllocationDebugfsScope::isActive());
        EXPECT_FALSE(Copycut::AllocationDebugfsScope::isDebugfsActive());
        EXPECT_TRUE(Copycut::useCreateExtAllocationBackend());
    }
    EXPECT_FALSE(Copycut::AllocationDebugfsScope::isActive());
}

TEST(CopycutHelper, givenAlignmentIoctlFailureWhenCheckingThenCapabilitiesRemainRetryable) {
    ioctlCallCount = 0;
    const auto result = Copycut::check(alignmentFailureIoctl, validRequest());

    EXPECT_FALSE(result.passed);
    EXPECT_EQ(Copycut::FailureReason::missingCapabilities, result.failure.reason);
    EXPECT_EQ(-1, result.failure.ioctlReturn);
    EXPECT_EQ(EINVAL, result.failure.errorNumber);
    EXPECT_EQ(Copycut::capabilityPageAligned, result.failure.missingCapabilities);
    EXPECT_TRUE(Copycut::isRetryableAlignmentFailure(result.failure));
    EXPECT_EQ(1u, ioctlCallCount);
}

TEST(CopycutHelper, givenValidRequestWhenTryingCopyThenCheckAndDoAreIssued) {
    ioctlCallCount = 0;
    Copycut::FailureInfo failure = {};

    EXPECT_TRUE(Copycut::tryCopy(successfulIoctl, validRequest(), &failure));
    EXPECT_EQ(Copycut::FailureReason::none, failure.reason);
    EXPECT_EQ(Copycut::requiredCapabilities, failure.capabilities);
    EXPECT_EQ(2u, ioctlCallCount);
}
