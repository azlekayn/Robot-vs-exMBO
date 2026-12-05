// SPDX-License-Identifier: GPL-2.0-or-later
// Test scaffolding for the fake-peer ShadNet tests. The emulator initializes ElfInfo before
// any NP client uses it; the standalone test has no emulator, so initialize the singleton
// through its declared friend instead of weakening the production ASSERT.
#include "common/elf_info.h"

namespace Core {
class Emulator {
public:
    static void InitElfInfoForTest() {
        auto& e = Common::ElfInfo::Instance();
        e.initialized = true;
        e.game_serial = "CUSA18758";
        e.title = "GUNDAM EXVS MBON";
    }
};
} // namespace Core

namespace {
struct InitElfInfoOnce {
    InitElfInfoOnce() {
        Core::Emulator::InitElfInfoForTest();
    }
} g_init_elf_info_once;
} // namespace
