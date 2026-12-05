// SPDX-License-Identifier: GPL-2.0-or-later
// sanctuary: the audio runtime (src/runtime_audio.c) as the in-game menu sees it (Sound tab in
// sanctuary_overlay.cpp). The probe exports these; the GPU library calls them, like the other
// runtime_* hooks.
//
// The menu's master volume scales every buffer the game writes, after the game's own per-channel
// volumes: the game's mixer state is untouched and the player still gets a single control.
#pragma once

extern "C" {

/// 0..200 (percent), clamped. 0 is silence; above 100 amplifies.
void sanctuary_audio_set_master(int percent);
int sanctuary_audio_master(void);

/// Number of ports of the sceAudioOut range (type 0 at 0, type 1 at 8, and so on).
int sanctuary_audio_port_count(void);

/// 1 when `index` is a valid port, 0 otherwise. Writes only the outputs that are not null:
/// whether the port is open, its channel count, the bytes queued in the device stream, the
/// buffers it has played, how often its queue ran dry (the audible pop), and 0..1 peak level.
int sanctuary_audio_port_status(int index, int* open, int* channels, unsigned* queued,
                                unsigned long long* buffers, unsigned long long* starved, float* peak);

} // extern "C"
