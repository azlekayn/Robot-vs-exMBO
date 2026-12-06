// SPDX-License-Identifier: GPL-2.0-or-later
// sanctuary: in-game settings menu (Dear ImGui), drawn by the presenter into the swapchain image
// after the game frame, at display resolution. Insert (keyboard) or R3+L2 (gamepad) opens it;
// while it is open the game gets no pad/keyboard input. Settings live in sanctuary_settings.h.

#pragma once

#include <string>
#include <vector>
#include "common/types.h"
#include "sanctuary_png.h"
#include "video_core/renderer_vulkan/vk_common.h"

union SDL_Event;
struct SDL_Window;

namespace Vulkan {
class Instance;
}

namespace SanctuaryOverlay {

/// Present thread, once: the ImGui context and its Vulkan backend.
void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count);

/// Window thread, for every SDL event: true when the menu consumed it.
bool HandleEvent(const SDL_Event& event);
/// Turns SDL text input on while the menu edits a value (window thread, once per poll).
void UpdateTextInput(SDL_Window* window);

/// Recomp plugins: load them at boot (before the game first reads its saves).
void StartPlugins();
/// Save lifecycle for the loaded plugins (see saveserv-plugin's SPEC.md).
void PluginsSavesLoading(const char* save_dir);
void PluginsSavesCommitted();
void PluginsShutdown(int max_ms);

/// Start-up loading screen (pipeline cache warm-up): `total` 0 shows no count.
void SetLoading(bool active, u32 done, u32 total);
/// Background cache warm-up: a small corner note while the game runs; `total` 0 hides it.
void SetBackgroundLoading(u32 done, u32 total);

/// Whether anything is drawn this frame (menu open or FPS counter on).
bool Visible();

/// Any thread: a short message in the lower right corner (a saved screenshot).
void ShowNotice(const std::string& text, int milliseconds = 3000);

/// Present thread: one call per presented frame. Records opt-in frame pacing; no-op when
/// EXMBO_NET_DIAGNOSTICS is off. Called even when the overlay is not visible.
void PresentTick();

/// Present thread: draws into `view` (layout ColorAttachmentOptimal).
void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent);

/// The menu is open or a text entry is shown: the game's input is held neutral.
bool CapturesInput();

/// Window thread: the game's text dialog (sceImeDialog). Shown as a box on screen until
/// `active` is false; typing goes to the window (sdl_window), the box only displays it.
void SetTextEntry(bool active, const std::string& prompt, const std::string& text);

/// The game's save list: shown until the player chooses (arrows/D-pad, Enter/Cross) or
/// cancels (Esc/Circle). `pictures`: one per item (empty = none), drawn beside its text.
/// PollChoice: -1 while open, -2 cancelled, else the chosen index.
/// wait_release: the input that opened the list (Circle/B or Esc/Backspace) is still held;
/// swallow its queued press until that source is released.
void BeginChoice(const std::string& title, const std::vector<std::string>& items,
                 std::vector<SanctuaryPng::Image> pictures, int focus, bool wait_release = false);
int PollChoice();
/// Only this gamepad (SDL joystick id) and the keyboard answer the open list, and the game's
/// input is not held for it (0: any input; every BeginChoice starts at 0).
void SetChoiceOwner(u32 joystick_id);
/// Closes the open list as cancelled.
void EndChoice();

} // namespace SanctuaryOverlay
