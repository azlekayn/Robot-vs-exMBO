// Startup settings: exmbo.ini first, then the EXMBO_* overrides (#2: "Apply and restart" used to
// inherit the old launch's environment, and the menu's V-Sync key was not the one run.py reads).
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include "sanctuary_settings.h"

static std::string Read(const char* path) {
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

static void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (value && *value) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

int main() {
    const char* path = "settings-precedence-test.ini";
    {
        std::ofstream out(path);
        out << "# launcher + menu\n"
               "vsync=1\nvertical_sync=0\ndeferred_readback=0\nstale_readback=0\nasync_shaders=0\n"
               "anisotropy=8\nno_msaa=1\n";
    }
    SetEnv("EXMBO_CONFIG", path);
    for (const char* name : {"EXMBO_VSYNC", "EXMBO_DEFERRED_READBACK", "EXMBO_STALE_READBACK",
                             "EXMBO_ASYNC_SHADERS", "EXMBO_ANISOTROPY", "EXMBO_NO_MSAA"}) {
        SetEnv(name, "");
    }

    // The file is read...
    SanctuarySettings::Load();
    auto& v = SanctuarySettings::Get();
    assert(v.vsync && !v.deferred_readback && !v.stale_readback && !v.async_shaders);
    assert(v.anisotropy == 8);

    // ...and the environment wins over it. run.py exports these from the ini; a restart used to
    // inherit the previous launch's values here, which is why the checkboxes looked saved while
    // the renderer kept the old choice.
    SetEnv("EXMBO_VSYNC", "0");
    SetEnv("EXMBO_DEFERRED_READBACK", "1");
    SanctuarySettings::Load();
    assert(!v.vsync && v.deferred_readback);

    // Save: the menu's `vsync` is mirrored to `vertical_sync` (the key run.py reads for the
    // launcher's V-Sync and exports as EXMBO_VSYNC), and keys the menu does not know survive.
    v.vsync = true;
    v.deferred_readback = false;
    SanctuarySettings::Save();
    const std::string saved = Read(path);
    assert(saved.find("vsync=1\n") != std::string::npos);
    assert(saved.find("vertical_sync=1\n") != std::string::npos);
    assert(saved.find("deferred_readback=0\n") != std::string::npos);
    assert(saved.find("no_msaa=1\n") != std::string::npos);  // run.py reads it; the menu keeps it

    // The menu's choice survives a reload once nothing in the environment overrides it.
    SetEnv("EXMBO_VSYNC", "");
    SetEnv("EXMBO_DEFERRED_READBACK", "");
    SanctuarySettings::Load();
    assert(v.vsync && !v.deferred_readback);

    std::remove(path);
    std::puts("PASS: settings precedence and the menu's V-Sync key");
}
