// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <utility>

#include <fmt/format.h>

#include "common/logging/log.h"

// Sometimes we want to try to continue even after hitting an assert.
// However touching this file yields a global recompilation as this header is included almost
// everywhere. So let's just move the handling of the failed assert to a single cpp file.

namespace Common::Assert {

/// The check that failed on this thread, for the STOP line the exit-23 path prints.
struct Failure {
    const char* file = "";
    int line = 0;
    const char* message = "";
};

inline std::string& FailureMessage() {
    static thread_local std::string message;
    return message;
}

inline Failure& CurrentFailure() {
    static thread_local Failure failure{};
    return failure;
}

inline void SetFailure(const char* file, int line, std::string message) {
    FailureMessage() = std::move(message);
    CurrentFailure() = Failure{file, line, FailureMessage().c_str()};
}

} // namespace Common::Assert

void assert_fail_impl();
[[noreturn]] void unreachable_impl();

#ifdef _MSC_VER
#define SHAD_NO_INLINE __declspec(noinline)
#else
#define SHAD_NO_INLINE __attribute__((noinline))
#endif

#define ASSERT(_a_)                                                                                \
    do {                                                                                           \
        if (!(_a_)) [[unlikely]] {                                                                 \
            LOG_CRITICAL(Debug, "Assertion Failed!");                                              \
            Common::Assert::SetFailure(__FILE__, __LINE__, #_a_);                                  \
            assert_fail_impl();                                                                    \
        }                                                                                          \
    } while (false)

#define ASSERT_MSG(_a_, ...)                                                                       \
    do {                                                                                           \
        if (!(_a_)) [[unlikely]] {                                                                 \
            std::string _assert_message = fmt::format("" __VA_OPT__(__VA_ARGS__));                 \
            if (_assert_message.empty()) {                                                         \
                _assert_message = #_a_;                                                            \
            }                                                                                      \
            LOG_CRITICAL(Debug, "Assertion Failed!\n{}", _assert_message);                         \
            Common::Assert::SetFailure(__FILE__, __LINE__, std::move(_assert_message));            \
            assert_fail_impl();                                                                    \
        }                                                                                          \
    } while (false)

#define UNREACHABLE()                                                                              \
    do {                                                                                           \
        LOG_CRITICAL(Debug, "Unreachable code!");                                                  \
        Common::Assert::SetFailure(__FILE__, __LINE__, "unreachable code");                        \
        unreachable_impl();                                                                        \
    } while (0)

#define UNREACHABLE_MSG(...)                                                                       \
    do {                                                                                           \
        std::string _assert_message = fmt::format("" __VA_OPT__(__VA_ARGS__));                     \
        if (_assert_message.empty()) {                                                             \
            _assert_message = "unreachable code";                                                  \
        }                                                                                          \
        LOG_CRITICAL(Debug, "Unreachable code!\n{}", _assert_message);                             \
        Common::Assert::SetFailure(__FILE__, __LINE__, std::move(_assert_message));                \
        unreachable_impl();                                                                        \
    } while (0)

#ifdef _DEBUG
#define DEBUG_ASSERT(_a_) ASSERT(_a_)
#define DEBUG_ASSERT_MSG(_a_, ...) ASSERT_MSG(_a_, __VA_ARGS__)
#else // not debug
#define DEBUG_ASSERT(_a_)                                                                          \
    do {                                                                                           \
    } while (0)
#define DEBUG_ASSERT_MSG(_a_, _desc_, ...)                                                         \
    do {                                                                                           \
    } while (0)
#endif

#define UNIMPLEMENTED() ASSERT_MSG(false, "Unimplemented code!")
#define UNIMPLEMENTED_MSG(...) ASSERT_MSG(false, __VA_ARGS__)

#define UNIMPLEMENTED_IF(cond) ASSERT_MSG(!(cond), "Unimplemented code!")
#define UNIMPLEMENTED_IF_MSG(cond, ...) ASSERT_MSG(!(cond), __VA_ARGS__)

// If the assert is ignored, execute _b_
#define ASSERT_OR_EXECUTE(_a_, _b_)                                                                \
    do {                                                                                           \
        ASSERT(_a_);                                                                               \
        if (!(_a_)) [[unlikely]] {                                                                 \
            _b_                                                                                    \
        }                                                                                          \
    } while (0)

// If the assert is ignored, execute _b_
#define ASSERT_OR_EXECUTE_MSG(_a_, _b_, ...)                                                       \
    do {                                                                                           \
        ASSERT_MSG(_a_, __VA_ARGS__);                                                              \
        if (!(_a_)) [[unlikely]] {                                                                 \
            _b_                                                                                    \
        }                                                                                          \
    } while (0)
