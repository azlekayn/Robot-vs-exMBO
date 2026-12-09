// sanctuary: GPU-side assertion failures stop the port with exit code 23.
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include "common/assert.h"
#include "common/logging/log.h"

namespace {

/// The STOP line is read one line at a time, so a multi-line assertion message is folded onto it.
std::string OneLine(const char* text) {
    std::string line = text ? text : "";
    for (char& c : line) {
        if (c == '\n' || c == '\r' || c == '\t') {
            c = ' ';
        }
    }
    return line;
}

} // namespace

void assert_fail_impl() {
    std::fflush(stdout);
    const auto& failure = Common::Assert::CurrentFailure();
    if (failure.file != nullptr && *failure.file != '\0') {
        const std::string message = OneLine(failure.message);
        std::fprintf(stderr,
                     "STOP: GPU library assertion failed at %s:%d: %s (see GPU log above)\n",
                     failure.file, failure.line, message.c_str());
    } else {
        std::fputs("STOP: GPU library assertion failed (see GPU log above)\n", stderr);
    }
    std::_Exit(23);
}

[[noreturn]] void unreachable_impl() {
    assert_fail_impl();
    throw std::runtime_error("Unreachable code");
}

void assert_fail_debug_msg(const char* msg) {
    LOG_CRITICAL(Debug, "Assertion Failed!\n{}", msg);
    assert_fail_impl();
}
