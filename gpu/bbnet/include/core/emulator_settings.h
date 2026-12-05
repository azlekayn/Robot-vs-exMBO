// sanctuary online module: shadPS4 settings as seen by the network and NP libraries, read from
// this port's EXMBO_* environment (a slimmed copy of gpu/shim/core/emulator_settings.h;
// only the online switches are here, so the module does not duplicate the GPU settings).
#pragma once
#include <atomic>
#include <cstdlib>
#include <string>
#include "common/types.h"

class EmulatorSettingsImpl {
public:
    static EmulatorSettingsImpl* GetInstance() { static EmulatorSettingsImpl s; return &s; }
    static bool Flag(const char* name, bool fallback) {
        const char* v = std::getenv(name);
        return v ? (v[0] == '1' || v[0] == 'y' || v[0] == 't') : fallback;
    }
    static std::string Text(const char* name, const char* fallback) {
        const char* v = std::getenv(name);
        return v && v[0] ? v : fallback;
    }
    // Online play through a shadNet server (EXMBO_ONLINE=1, set by tools/online.sh).
    bool IsConnectedToNetwork() { static const auto value = Flag("EXMBO_ONLINE", false); return value; }
    bool IsShadNetEnabled() { return IsConnectedToNetwork() && !shadnet_session_disabled.load(); }
    void SetShadNetSessionDisabled(bool v) { shadnet_session_disabled.store(v); }
    std::string GetShadNetServer() { return Text("EXMBO_SHADNET_SERVER", "127.0.0.1:31333"); }
    std::string GetShadNetWebApiServer() { return Text("EXMBO_SHADNET_WEBAPI", "http://127.0.0.1:31315"); }
    // The game module's own switch. The launcher always writes 0; EXMBO_UPNP belongs to the
    // host-side gvnet-server mapper and is deliberately not read here.
    bool IsUPnPEnabled() { static const auto value = Flag("EXMBO_GAME_UPNP", false); return value; }

private:
    std::atomic<bool> shadnet_session_disabled{false};
};
#define EmulatorSettings (*EmulatorSettingsImpl::GetInstance())
