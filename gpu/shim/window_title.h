// SPDX-License-Identifier: GPL-2.0-or-later
//
// Window title for one game process. Several instances on one PC look identical in the window
// list and in screenshots, so EXMBO_INSTANCE_LABEL (set by tools/multi-instance.sh) appends a
// short marker: "MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON [MBO #2]".
#pragma once

#include <string>

inline std::string WindowTitleWithInstance(const char* title, const char* label) {
    std::string text = title && *title ? title : "Robot vs exMBO";
    if (label && *label) {
        text += " [";
        text += label;
        text += "]";
    }
    return text;
}
