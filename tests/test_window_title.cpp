// SPDX-License-Identifier: GPL-2.0-or-later
// Unit gate for the per-instance window label (tools/multi-instance.sh sets EXMBO_INSTANCE_LABEL).
#include <cstdio>

#include "window_title.h"

int main() {
    int failures = 0;
    const auto check = [&](const std::string& got, const char* want, const char* what) {
        if (got != want) {
            std::printf("FAIL %s: '%s' != '%s'\n", what, got.c_str(), want);
            ++failures;
        }
    };

    check(WindowTitleWithInstance("MAXIBOOST ON", nullptr), "MAXIBOOST ON", "no label");
    check(WindowTitleWithInstance("MAXIBOOST ON", ""), "MAXIBOOST ON", "empty label");
    check(WindowTitleWithInstance("MAXIBOOST ON", "MBO #2"), "MAXIBOOST ON [MBO #2]",
          "labelled");
    check(WindowTitleWithInstance(nullptr, "MBO #3"), "Robot vs exMBO [MBO #3]",
          "missing title fallback");
    check(WindowTitleWithInstance("", "MBO #4"), "Robot vs exMBO [MBO #4]",
          "empty title fallback");

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("window title: ok\n");
    return 0;
}
