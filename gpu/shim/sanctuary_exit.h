// The end of the process when the player closes the window (guest threads are still running).
#pragma once

namespace SanctuaryExit {

/// Ends the process now with `code`: no exit handler, no static destructor and, on Windows, no DLL
/// detach. std::_Exit is ExitProcess there, which still runs every DLL's detach under the loader
/// lock after killing the other threads; rc13 stood there for about 25 s after a match.
[[noreturn]] void Now(int code);

/// Starts a thread that calls Now(code) after `limit_ms`. It bounds the steps a normal exit still
/// takes first (the plugins, the diagnostics writer's join, the report, the stdout flush). It cannot bound
/// ExitProcess itself: that kills this thread before the DLL detach, hence Now().
void Deadline(int limit_ms, int code);

} // namespace SanctuaryExit
