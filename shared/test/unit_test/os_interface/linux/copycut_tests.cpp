/*
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#include "shared/source/os_interface/linux/copycut.h"
#include "shared/test/common/test_macros/test.h"

#include <cerrno>

using namespace NEO;

namespace {

uint32_t ioctlCallCount = 0;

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
