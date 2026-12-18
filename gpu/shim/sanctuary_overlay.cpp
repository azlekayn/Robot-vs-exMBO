// SPDX-License-Identifier: GPL-2.0-or-later
#include "sanctuary_overlay.h"
#include "sdl_window.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

#include <SDL3/SDL.h>
#include "sanctuary_settings.h"
#include "sanctuary_graphics.h"
#include "sanctuary_audio.h"
#include "sanctuary_perf_stats.h"
#include "sanctuary_net_diag.h"
#include "rp_loader.h" // src/rp_loader.c: the host side of recomp_plugin.h (SaveServ et al.)

extern "C" void runtime_restart(void); // src/probe.c: starts run.py again, ends this process
#include "common/elf_info.h"
#include "imgui.h"
#include "imgui_internal.h" // RegisterUserTexture (save pictures)
#include "imgui_impl_vulkan.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderdoc.h"

// DejaVu Sans (Cyrillic), embedded (third_party/fonts, Bitstream Vera license).
#ifdef _WIN32
asm(".section .rdata,\"dr\"\n"
    ".balign 16\n"
    ".global sanctuary_font_ttf\n"
    "sanctuary_font_ttf:\n"
    ".incbin \"" EXMBO_FONT_PATH "\"\n"
    ".global sanctuary_font_ttf_end\n"
    "sanctuary_font_ttf_end:\n"
    ".text\n");
#else
asm(".section .rodata\n"
    ".balign 16\n"
    ".hidden sanctuary_font_ttf\n"
    ".global sanctuary_font_ttf\n"
    "sanctuary_font_ttf:\n"
    ".incbin \"" EXMBO_FONT_PATH "\"\n"
    ".hidden sanctuary_font_ttf_end\n"
    ".global sanctuary_font_ttf_end\n"
    "sanctuary_font_ttf_end:\n"
    ".previous\n");
#endif
extern "C" const unsigned char sanctuary_font_ttf[];
extern "C" const unsigned char sanctuary_font_ttf_end[];

namespace SanctuaryOverlay {

namespace {

std::mutex imgui_mutex; // the ImGui context: window thread (input) and present thread
bool initialized = false;
std::atomic<bool> menu_open{false};
bool select_down = false, start_down = false; // Select + Start opens the menu
std::string pad_name; // the gamepad in use, for the Controls tab (set from gamepad events)
std::atomic<bool> loading{false};
std::atomic<u32> loading_done{0}, loading_total{0};
std::atomic<u32> background_done{0}, background_total{0};
// A short message in a corner (saved screenshot), shown until notice_until.
std::mutex notice_mutex;
std::string notice_text;
std::atomic<s64> notice_until{0}; // steady_clock milliseconds
// Notices sent while one shows wait their turn (a trophy and the platinum it completes).
std::deque<std::pair<std::string, int>> notice_queue;
bool dirty = false; // settings changed while open: saved on close
int requested_tab = -1; // switch on the next frame (L1/R1, Q/E, menu opened)
void CyclePerformanceOverlay(); // F10 (defined with the tabs)
// The game's text dialog (SetTextEntry), guarded by imgui_mutex.
bool text_entry_active = false;
std::string text_entry_prompt, text_entry_text;
// The game's save list (sceSaveDataDialog): a choice made with the arrows/D-pad.
std::atomic<bool> choice_active{false};
std::string choice_title;
std::vector<std::string> choice_items;
int choice_index = 0;
std::atomic<int> choice_result{-1}; // -1 open, -2 cancelled, else the chosen index
std::atomic<u32> choice_owner{0};    // a joining player's gamepad: only it answers (0: any)
std::atomic<bool> choice_wait_release{false}; // ignore the cancel that opened the list until its release
std::atomic<u64> choice_release_deadline{0};  // ...or until this many SDL ticks have passed
// Save pictures: decoded by BeginChoice, made textures on the present thread (null = none).
// Closed lists' textures wait in choice_retired until the backend has destroyed them.
std::vector<SanctuaryPng::Image> choice_pictures;
std::vector<ImTextureData*> choice_textures, choice_retired;
std::atomic<bool> choice_retiring{false};
float base_scale = 1.0f;
// A plugin row's text field (rp_host.text_input): one edit at a time, in a modal window. The
// plugin's buf is only valid during its call, so the confirmed text is handed back on the next
// draw_tab for the same row id.
struct PluginEdit {
    bool active = false, focus = false, cancel = false;
    bool pending = false;
    std::string id, label, desc, pending_id, pending_value;
    size_t cap = 0;
    char value[1024] = {};
} plugin_edit;

// Present rate for the FPS counter.
std::chrono::steady_clock::time_point last_present{};
float frame_ms_avg = 0.0f;

void SetOpen(bool value) {
    if (menu_open.exchange(value) == value) {
        return;
    }
    ImGui::GetIO().MouseDrawCursor = value;
    if (value) {
        requested_tab = SanctuarySettings::Get().menu_tab;
    }
    if (!value && dirty) {
        dirty = false;
        SanctuarySettings::Save();
    }
}

ImGuiKey KeyFromSdl(SDL_Keycode key) {
    switch (key) {
    case SDLK_TAB: return ImGuiKey_Tab;
    case SDLK_LEFT: return ImGuiKey_LeftArrow;
    case SDLK_RIGHT: return ImGuiKey_RightArrow;
    case SDLK_UP: return ImGuiKey_UpArrow;
    case SDLK_DOWN: return ImGuiKey_DownArrow;
    case SDLK_PAGEUP: return ImGuiKey_PageUp;
    case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
    case SDLK_HOME: return ImGuiKey_Home;
    case SDLK_END: return ImGuiKey_End;
    case SDLK_DELETE: return ImGuiKey_Delete;
    case SDLK_BACKSPACE: return ImGuiKey_Backspace;
    case SDLK_SPACE: return ImGuiKey_Space;
    case SDLK_RETURN: return ImGuiKey_Enter;
    case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDLK_ESCAPE: return ImGuiKey_Escape;
    case SDLK_Q: return ImGuiKey_Q;
    case SDLK_E: return ImGuiKey_E;
    case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
    case SDLK_RCTRL: return ImGuiKey_RightCtrl;
    case SDLK_LSHIFT: return ImGuiKey_LeftShift;
    case SDLK_RSHIFT: return ImGuiKey_RightShift;
    case SDLK_LALT: return ImGuiKey_LeftAlt;
    case SDLK_RALT: return ImGuiKey_RightAlt;
    default: return ImGuiKey_None;
    }
}

ImGuiKey KeyFromGamepad(u8 button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceDown;
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceRight;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

float PixelDensity(SDL_WindowID id) {
    SDL_Window* window = SDL_GetWindowFromID(id);
    const float density = window ? SDL_GetWindowPixelDensity(window) : 1.0f;
    return density > 0.0f ? density : 1.0f;
}

// Marks the settings dirty when a widget changed them.
template <typename T>
void Store(std::atomic<T>& target, T value, bool changed) {
    if (changed) {
        target = value;
        dirty = true;
    }
}

void Checkbox(const char* label, std::atomic<bool>& value) {
    bool v = value;
    const bool changed = ImGui::Checkbox(label, &v);
    Store(value, v, changed);
}

// A combo over `count` labels storing an index or a value from `values`.
void Choice(const char* label, std::atomic<int>& target, const char* const* labels, const int* values,
            int count) {
    int current = 0;
    for (int i = 0; i < count; ++i) {
        if ((values ? values[i] : i) == target.load()) current = i;
    }
    if (ImGui::Combo(label, &current, labels, count)) {
        Store(target, values ? values[current] : current, true);
    }
}

// Controller button names in the help text follow EXMBO_GLYPHS (run.py sets xbox or nintendo when
// the glyph feature is on); unset is PlayStation. Read once: the environment is fixed for a run.
static const char* PadText(const char* playstation, const char* xbox, const char* nintendo) {
    static const char* style = std::getenv("EXMBO_GLYPHS");
    if (!style) return playstation;
    return !std::strcmp(style, "xbox") ? xbox : !std::strcmp(style, "nintendo") ? nintendo : playstation;
}

// The note for the item under the mouse or the gamepad/keyboard focus, shown in the footer.
const char* footer_help = nullptr;

void Help(const char* text) {
    if (text && (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused())) {
        footer_help = text;
    }
}

// ---- plugin rows (rp_host.heading/text/button/toggle/text_input) -----------------------------
// The plugin draws only through these; the widgets, focus and scaling are the menu's own.
void PluginRowHeading(const char* text) {
    if (text && *text) {
        ImGui::SeparatorText(text);
    }
}

void PluginRowText(const char* text, int warn) {
    if (!text || !*text) {
        return;
    }
    ImGui::PushTextWrapPos(0.0f);
    if (warn) {
        ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%s", text);
    } else {
        ImGui::TextWrapped("%s", text);
    }
    ImGui::PopTextWrapPos();
}

// A full-width action row with its value on the right.
int PluginRowButton(const char* id, const char* label, const char* value, const char* desc) {
    ImGui::PushID(id && *id ? id : label);
    const char* shown = value && *value ? value : "";
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float value_width = *shown ? ImGui::CalcTextSize(shown).x : 0.0f;
    float width = ImGui::GetContentRegionAvail().x - (value_width ? value_width + spacing : 0.0f);
    width = std::max(width, 1.0f);
    const bool pressed = ImGui::Button(label && *label ? label : "", ImVec2(width, 0.0f));
    if (value_width) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", shown);
    }
    Help(desc);
    ImGui::PopID();
    return pressed ? 1 : 0;
}

int PluginRowToggle(const char* id, const char* label, int on, const char* desc) {
    ImGui::PushID(id && *id ? id : label);
    bool value = on != 0;
    const bool changed = ImGui::Checkbox(label && *label ? label : "", &value);
    Help(desc);
    ImGui::PopID();
    return changed ? 1 : 0;
}

// A row showing buf; activating it opens a modal text field. The plugin's buffer is only valid
// during this call, so a confirmed edit is copied into it at the next call for the same row id.
int PluginRowTextInput(const char* id, const char* label, char* buf, size_t cap, const char* desc) {
    int confirmed = 0;
    if (plugin_edit.pending && plugin_edit.pending_id == (id ? id : "")) {
        if (buf && cap) {
            const size_t n = std::min(plugin_edit.pending_value.size(), cap - 1);
            std::memcpy(buf, plugin_edit.pending_value.data(), n);
            buf[n] = 0;
        }
        plugin_edit.pending = false;
        plugin_edit.pending_id.clear();
        plugin_edit.pending_value.clear();
        confirmed = 1;
    }
    ImGui::PushID(id && *id ? id : label);
    const char* shown = buf && *buf ? buf : "";
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float value_width = *shown ? ImGui::CalcTextSize(shown).x : 0.0f;
    float width = ImGui::GetContentRegionAvail().x - (value_width ? value_width + spacing : 0.0f);
    width = std::max(width, 1.0f);
    if (ImGui::Button(label && *label ? label : "", ImVec2(width, 0.0f)) && buf && cap) {
        plugin_edit.id = id ? id : "";
        plugin_edit.label = label ? label : "";
        plugin_edit.desc = desc ? desc : "";
        plugin_edit.cap = cap;
        std::snprintf(plugin_edit.value, sizeof(plugin_edit.value), "%s", buf);
        plugin_edit.active = true;
        plugin_edit.focus = true;
        plugin_edit.cancel = false;
        ImGui::OpenPopup("##plugin_text");
    }
    if (value_width) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", shown);
    }
    Help(desc);
    if (plugin_edit.active) {
        if (ImGui::BeginPopupModal("##plugin_text", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            if (plugin_edit.cancel) {
                plugin_edit.active = false;
                plugin_edit.cancel = false;
                ImGui::CloseCurrentPopup();
            } else {
                ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%s", plugin_edit.label.c_str());
                if (!plugin_edit.desc.empty()) {
                    ImGui::PushTextWrapPos(560.0f * base_scale);
                    ImGui::TextDisabled("%s", plugin_edit.desc.c_str());
                    ImGui::PopTextWrapPos();
                }
                ImGui::Separator();
                if (plugin_edit.focus) {
                    ImGui::SetKeyboardFocusHere();
                    plugin_edit.focus = false;
                }
                const bool enter = ImGui::InputText("##value", plugin_edit.value, sizeof(plugin_edit.value),
                                                    ImGuiInputTextFlags_EnterReturnsTrue);
                const float ok_width = 120.0f * base_scale;
                const bool ok = ImGui::Button("OK", ImVec2(ok_width, 0.0f)) || enter;
                ImGui::SameLine();
                const bool cancel = ImGui::Button("Cancel", ImVec2(ok_width, 0.0f));
                if (ok) {
                    const size_t n = std::min(std::strlen(plugin_edit.value), plugin_edit.cap ? plugin_edit.cap - 1 : 0);
                    plugin_edit.pending = true;
                    plugin_edit.pending_id = plugin_edit.id;
                    plugin_edit.pending_value.assign(plugin_edit.value, n);
                    plugin_edit.active = false;
                    ImGui::CloseCurrentPopup();
                } else if (cancel) {
                    plugin_edit.active = false;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::TextDisabled("Type an address, then OK. B / Esc cancels.");
            }
            ImGui::EndPopup();
        } else {
            plugin_edit.active = false; // closed by something outside this row
        }
    }
    ImGui::PopID();
    return confirmed;
}

// Two-column rows: the name on the left, the control on the right.
bool BeginRows(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp)) {
        return false;
    }
    ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 0.52f);
    ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.48f);
    return true;
}

void Row(const char* label) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::PushID(label);
}

void CheckRow(const char* label, std::atomic<bool>& value, const char* help = nullptr) {
    Row(label);
    Checkbox("##value", value);
    Help(help);
    ImGui::PopID();
}

void ChoiceRow(const char* label, std::atomic<int>& target, const char* const* labels, const int* values,
               int count, const char* help = nullptr) {
    Row(label);
    Choice("##value", target, labels, values, count);
    Help(help);
    ImGui::PopID();
}


void InfoRow(const char* label, const char* text) {
    Row(label);
    ImGui::TextDisabled("%s", text);
    ImGui::PopID();
}

void SliderRow(const char* label, std::atomic<int>& value, int lo, int hi, const char* format, const char* help) {
    Row(label);
    int v = value;
    if (ImGui::SliderInt("##value", &v, lo, hi, format, ImGuiSliderFlags_AlwaysClamp)) {
        Store(value, std::clamp(v, lo, hi), true);
    }
    Help(help);
    ImGui::PopID();
}

const char* UpscalerLabel(int upscaler) {
    switch (upscaler) {
    case SanctuarySettings::UpscalerFsr3: return "FSR 3.1";
    case SanctuarySettings::UpscalerFsr4: return "FSR 4";
    case SanctuarySettings::UpscalerFsr411: return "FSR 4.1.1";
    case SanctuarySettings::UpscalerTaa: return "TAA";
    case SanctuarySettings::UpscalerDlss: return "DLSS";
    default: return "";
    }
}

const Vulkan::Instance* overlay_instance = nullptr; // for the overlay's measurements

// The performance overlay's text with the current settings (also the menu's preview).
std::string OverlayText() {
    namespace P = SanctuaryPerfStats;
    const auto& s = SanctuarySettings::Get();
    const unsigned items = s.overlay_items;
    if ((items & (P::Gpu | P::Cpu | P::Ram | P::Vram)) && overlay_instance) {
        P::Start(*overlay_instance);
    }
    P::Sample sample = P::Latest();
    sample.fps = frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f;
    sample.frame_ms = frame_ms_avg;
    sample.upscaler = UpscalerLabel(s.upscaler);
    if (sample.upscaler.empty()) {
        // No temporal upscaler: the size the game renders at this session (the render resolution
        // applied at start), and FSR 1 when it upscales the picture. "Native" read as if a 4K
        // choice had not been applied.
        namespace G = SanctuaryGraphics;
        const std::vector<std::string> names = G::ResolutionNames();
        const std::string& name =
            names[std::clamp(s.startup_render_resolution, 0, int(names.size()) - 1)];
        const auto [width, height] = G::ResolutionSize(name);
        char label[64];
        std::snprintf(label, sizeof(label), "%d × %d%s", width, height, s.fsr1.load() ? " · FSR 1" : "");
        sample.upscaler = label;
    }
    return P::Format(sample, items, s.overlay_layout == 0);
}


// SanctuaryPort: EXMBO_MENU_HIDE (a game profile's) names the rows this game has no use for, e.g.
// "vsync,engine_fps,readbacks" for Diablo III (VSync and the readbacks are kept off by its profile;
// it has no frame rate patch).
bool Hidden(const char* name) {
    static const std::string hidden = [] {
        const char* value = std::getenv("EXMBO_MENU_HIDE");
        return "," + std::string(value ? value : "") + ",";
    }();
    return hidden.find("," + std::string(name) + ",") != std::string::npos;
}


void GameTab() {
    auto& s = SanctuarySettings::Get();
    ImGui::SeparatorText("This game");
    if (BeginRows("##game_info")) {
        const auto& elf = Common::ElfInfo::Instance();
        char text[160];
        if (elf.AppVer().empty()) {
            std::snprintf(text, sizeof(text), "%.*s", int(elf.GameSerial().size()), elf.GameSerial().data());
        } else {
            std::snprintf(text, sizeof(text), "%.*s v%.*s", int(elf.GameSerial().size()), elf.GameSerial().data(),
                          int(elf.AppVer().size()), elf.AppVer().data());
        }
        InfoRow("Title and version", text);
        const u32 total = background_total;
        if (total) {
            std::snprintf(text, sizeof(text), "loading %u%%", u32(u64(background_done) * 100 / total));
        } else {
            std::snprintf(text, sizeof(text), "ready");
        }
        InfoRow("Shader cache", text);
        std::snprintf(text, sizeof(text), "%d x %d", s.image_width.load(), s.image_height.load());
        InfoRow("Game image", text);
        ImGui::EndTable();
    }
    ImGui::SeparatorText("Where things go");
    if (BeginRows("##paths")) {
        // The data folder the launcher/AppRun picked: saves, screenshots, config, shader cache.
        static const std::string data = [] {
            const char* env = std::getenv("EXMBO_USER_DIR");
            if (env && env[0]) {
                return std::string(env);
            }
            const char* base = std::getenv("EXMBO_DATA_DIR");
            return std::string(base && base[0] ? base : ".") + "/user";
        }();
        // A long path is elided in the middle: the row has one column's width, and the interesting
        // part is the end.
        std::string shown = data;
        constexpr size_t MaxPath = 38;
        if (shown.size() > MaxPath) {
            shown = shown.substr(0, 14) + "\u2026" + shown.substr(shown.size() - (MaxPath - 15));
        }
        InfoRow("Saves and settings", shown.c_str());
        Help(data.c_str());
        ImGui::EndTable();
    }
    ImGui::TextDisabled("Settings are written when this menu closes. F12 saves a screenshot.");
}

// What the game feeds each audio port, and a master volume the runtime applies after the game's own
// per-channel volumes (src/runtime_audio.c). A port opened but never written shows 0 buffers: MBON's
// BGM port is one, which is why this build has no music.
const char* PortName(int port) {
    switch (port) {
    case 0: return "main: effects and voices";
    case 1: return "second: 5.1 effects";
    case 8: return "BGM";
    default: return "";
    }
}

void SoundTab() {
    auto& s = SanctuarySettings::Get();
    ImGui::SeparatorText("Volume");
    if (BeginRows("##volume")) {
        SliderRow("Master volume", s.volume, 0, 200, "%d%%",
                  "Scales everything the game plays, after its own mixer. Above 100% amplifies.");
        CheckRow("Mute", s.mute, "Silence, keeping the volume where it is.");
        ImGui::EndTable();
    }
    ImGui::SeparatorText("Ports (sceAudioOut)");
    bool any = false;
    if (ImGui::BeginTable("##ports", 5, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("port");
        ImGui::TableSetupColumn("channels", ImGuiTableColumnFlags_WidthFixed, 64.0f);
        ImGui::TableSetupColumn("buffers", ImGuiTableColumnFlags_WidthFixed, 72.0f);
        ImGui::TableSetupColumn("starved", ImGuiTableColumnFlags_WidthFixed, 64.0f);
        ImGui::TableSetupColumn("level");
        ImGui::TableHeadersRow();
        const int ports = sanctuary_audio_port_count();
        for (int i = 0; i < ports; ++i) {
            int open = 0, channels = 0;
            unsigned queued = 0;
            unsigned long long buffers = 0, starved = 0;
            float peak = 0.0f;
            if (!sanctuary_audio_port_status(i, &open, &channels, &queued, &buffers, &starved, &peak) || !open) {
                continue;
            }
            any = true;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%d  %s", i, PortName(i));
            ImGui::TableNextColumn();
            ImGui::Text("%d", channels);
            ImGui::TableNextColumn();
            ImGui::Text("%llu", buffers);
            ImGui::TableNextColumn();
            ImGui::Text("%llu", starved);
            ImGui::TableNextColumn();
            char text[16];
            std::snprintf(text, sizeof(text), "%d%%", int(peak * 100.0f + 0.5f));
            ImGui::ProgressBar(std::min(peak, 1.0f), ImVec2(-FLT_MIN, 0.0f), text);
        }
        ImGui::EndTable();
    }
    if (!any) {
        ImGui::TextDisabled("No port open yet.");
    }
    ImGui::TextWrapped("A port with 0 buffers is open but never fed by the game. Starved counts buffers "
                       "that arrived after its device queue ran dry (the audible pop).");
}

// Controller and mouse settings, the pad in use, and the bindings this build ships (the same defaults
// as src/runtime_pad.c; EXMBO_PAD_MAP / EXMBO_KEY_MAP change them, not this menu).
void ControlsTab() {
    auto& s = SanctuarySettings::Get();
    ImGui::SeparatorText("Controller");
    if (BeginRows("##controller")) {
        SliderRow("Vibration", s.vibration, 0, 100, "%d%%",
                  "Strength of the controller's vibration. 0% turns it off.");
        if (!Frontend::MouseFree()) // the game has no mouse control: the window never takes it
            CheckRow("Keep mouse in window", s.mouse_lock,
                     "While you play, the mouse stays in the game window; this menu and other windows get it back.");
        CheckRow("Mouse clicks confirm", s.mouse_click,
                 "With this menu closed, the left mouse button is Cross (confirm) and the right one Circle (back), "
                 "wherever the pointer is. A click that gives the game window focus presses nothing.");
        static const char* const aim_labels[] = {"Follow the mouse", "Absolute position"};
        ChoiceRow("Mouse aim (L2)", s.mouse_aim_style, aim_labels, nullptr, 2,
                  "How the mouse moves the aim stick: by movement, or by where the pointer is.");
        SliderRow("Mouse aim speed", s.mouse_aim_sensitivity, 10, 200, "%d%%",
                  "Lower needs more mouse movement for the same stick deflection.");
        SliderRow("Mouse prompt distance", s.mouse_prompt_distance, 16, 200, "%d px",
                  "How far the mouse must move to count as one step of an on-screen prompt.");
        ImGui::EndTable();
    }
    ImGui::SeparatorText("In use");
    if (BeginRows("##pad")) {
        InfoRow("Gamepad", pad_name.empty() ? "keyboard only" : pad_name.c_str());
        InfoRow("Button glyphs", PadText("PlayStation", "Xbox", "Nintendo"));
        ImGui::EndTable();
    }
    ImGui::SeparatorText("Default bindings");
    if (ImGui::BeginTable("##bindings", 3, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("ps4");
        ImGui::TableSetupColumn("gamepad");
        ImGui::TableSetupColumn("keyboard");
        ImGui::TableHeadersRow();
        static const char* const rows[][3] = {
            {"Cross", "South (A / B)", "J"},          {"Circle", "East (B / A)", "K"},
            {"Square", "West (X / Y)", "I"},          {"Triangle", "North (Y / X)", "O"},
            {"L1 / R1", "LB / RB", "[ / P"},          {"L2 / R2", "LT / RT", "; / L"},
            {"L3 / R3", "Stick clicks", "Z / C"},     {"Options", "Menu / Start", "Enter"},
            {"Touchpad left", "Touchpad click", "Tab"}, {"Touchpad right", "View / Share", "Right Shift"},
            {"Left stick", "Left stick", "W / A / S / D"},
            {"Right stick", "Right stick", "Arrow keys"},
            {"D-pad", "D-pad", "Unbound"},
        };
        for (const auto& row : rows) {
            ImGui::TableNextRow();
            for (const char* cell : row) {
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(cell);
            }
        }
        ImGui::EndTable();
    }
    ImGui::TextDisabled("EXMBO_PAD_MAP and EXMBO_KEY_MAP remap these "
                        "(\"cross=b,square=leftshoulder\").");
    ImGui::SeparatorText("Shortcuts");
    ImGui::TextDisabled("F1 or Insert, or Select + Start: this menu.  F10: performance overlay.");
    ImGui::TextDisabled("F10 cycles it: off, FPS, everything.");
    ImGui::TextDisabled("F12: screenshot.  Esc / B / Circle closes this menu.");
}

void ImageTab() {
    namespace G = SanctuaryGraphics;
    auto& s = SanctuarySettings::Get();
    ImGui::SeparatorText("Display");
    if (BeginRows("##display")) {
        ChoiceRow("Display mode", s.display_mode, G::DisplayModeNames.data(), nullptr, G::DisplayModeCount,
                  "Windowed, borderless window or exclusive fullscreen.");
        if (!Hidden("vsync")) {
            CheckRow("VSync", s.vsync, "Waits for the monitor: no tearing, a little more input delay.");
        }
        ImGui::EndTable();
    }
    // The same sections as the launcher's Graphics page: Anti-aliasing, then Upscaling.
    const bool fsr3 = s.upscaler == SanctuarySettings::UpscalerFsr3;
    const int iw = s.image_width, ih = s.image_height, ww = s.window_width, wh = s.window_height;
    ImGui::SeparatorText("Anti-aliasing");
    if (BeginRows("##temporal")) {
        static const char* const aa_labels[] = {"Off", "FSR 3 (experimental)"};
        static const int aa_values[] = {SanctuarySettings::UpscalerOff, SanctuarySettings::UpscalerFsr3};
        ChoiceRow("Temporal anti-aliasing (FSR 3)", s.upscaler, aa_labels, aa_values, 2,
                  "Smooths edges using the previous frames: the best quality. Below the window it "
                  "also enlarges the picture (HUD at full size). Tell us if something smears or flickers.");
        ImGui::BeginDisabled(fsr3);
        CheckRow("FXAA", s.fxaa,
                 fsr3 ? "Not used while FSR 3 is on."
                      : "Cheap smoothing of the 3D picture (the HUD stays sharp), a little soft.");
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
    ImGui::SeparatorText("Ambient occlusion");
    if (BeginRows("##occlusion")) {
        static const char* const gtao_labels[] = {"Off (game SSAO)", "Low", "High"};
        static const int gtao_values[] = {SanctuarySettings::GtaoOff, SanctuarySettings::GtaoLow,
                                          SanctuarySettings::GtaoHigh};
        ChoiceRow("GTAO (experimental)", s.gtao, gtao_labels, gtao_values, 3,
                  "Improves contact shadows in the 3D scene. Low is lighter for integrated GPUs; "
                  "Off restores the game's SSAO.");
        ImGui::EndTable();
    }
    ImGui::SeparatorText("Upscaling");
    if (BeginRows("##scaling")) {
        ImGui::BeginDisabled(fsr3);
        CheckRow("Upscale with FSR 1", s.fsr1,
                 fsr3 ? "FSR 3 (Anti-aliasing) already enlarges the picture."
                      : "Used when the Render resolution is below the window: sharper than a plain stretch.");
        ImGui::EndDisabled();
        CheckRow("Sharpening (RCAS)", s.rcas, "Adds back detail after smoothing or enlarging.");
        ImGui::BeginDisabled(!s.rcas);
        SliderRow("Sharpening strength", s.rcas_strength, 0, 100, "%d%%", "How strong the sharpening is.");
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
    ImGui::SeparatorText("Textures (applied on restart)");
    if (BeginRows("##textures")) {
        static const char* const anisotropy_labels[] = {"Off (game default)", "2x", "4x", "8x", "16x"};
        ChoiceRow("Anisotropic filtering", s.anisotropy, anisotropy_labels, G::Anisotropies.data(),
                  int(G::Anisotropies.size()),
                  "Sharper floors and walls seen at an angle. Little cost on most GPUs.");
        ImGui::EndTable();
    }
    ImGui::TextDisabled("F12 saves a screenshot to the user\\screenshots folder.");
    ImGui::SeparatorText("Information");
    if (BeginRows("##image_info")) {
        char text[96];
        std::snprintf(text, sizeof(text), "%d x %d", iw, ih);
        InfoRow("Game image", text);
        std::snprintf(text, sizeof(text), "%d x %d", ww, wh);
        InfoRow("Window", text);
        InfoRow("Sharpening", s.rcas_applied ? "applied" : "not applied");
        ImGui::EndTable();
    }
}

void PerformanceTab() {
    namespace G = SanctuaryGraphics;
    auto& s = SanctuarySettings::Get();
    ImGui::SeparatorText("Live");
    if (BeginRows("##live")) {
        static const char* const fps_labels[] = {"30", "60", "100", "120", "240", "Unlimited"};
        if (!Hidden("fps_limit")) {
            ChoiceRow("Frame rate limit", s.fps_limit, fps_labels, G::FpsLimits.data(), int(G::FpsLimits.size()),
                      "Caps the frame rate. The engine frame rate (below) is the highest it can go.");
        } else if (const char* rate = std::getenv("EXMBO_FRAME_RATE"); rate && rate[0]) {
            // Diablo III: the game's own frame limiter, chosen in the launcher (Graphics > Frame rate).
            InfoRow("Frame rate", rate);
        }
        const int effective = G::EffectiveFps(s.fps_limit, s.applied_engine_fps);
        if (!Hidden("fps_limit") && (s.fps_limit == 0 || effective < s.fps_limit)) {
            char text[48];
            std::snprintf(text, sizeof(text), "%d FPS (engine frame rate)", effective);
            InfoRow("Effective limit", text);
        }
        if (!Hidden("engine_fps") && s.applied_engine_fps < s.startup_engine_fps) {
            InfoRow("Engine frame rate", "60 FPS: the frame rate patch is not available for this game build");
        }
        static const char* const queued_labels[] = {"1 (lowest latency)", "2", "Unlimited"};
        ChoiceRow("Frames queued", s.frames_queued, queued_labels, G::FramesQueued.data(),
                  int(G::FramesQueued.size()), "More frames queued: steadier FPS, slower response to input.");
        CheckRow("Compile new shaders in the background", s.async_shaders,
                 "Fewer stutters in new areas; an object or effect may appear a moment later.");
        ImGui::EndTable();
    }
    ImGui::SeparatorText("Applied on restart");
    if (BeginRows("##restart")) {
        // The built-in sizes, then those of the enabled mods' patch files (ultrawide, for one).
        // The same labels as the launcher (graphics_options.resolution_label): name, exact size, aspect ratio.
        static const char* const builtin_labels[] = {
            "Native · 1920 × 1080 · 16:9", "480p · 854 × 480 · 16:9",
            "720p · 1280 × 720 · 16:9", "900p · 1600 × 900 · 16:9",
            "1440p · 2560 × 1440 · 16:9",
            "1800p · 3200 × 1800 · 16:9", "4K · 3840 × 2160 · 16:9",
            "2560 × 1080 · 21:9 (beta)", "3440 × 1440 · 21:9 (beta)",
            "3840 × 1600 · 21:9 (beta)", "5120 × 1440 · 32:9 (beta)",
            "1920 × 1200 · 16:10 (beta)", "2560 × 1600 · 16:10 (beta)",
            "1280 × 800 · 16:10", "1440 × 900 · 16:10",
            "1360 × 768 · 16:9",
            "1280 × 960 · 4:3", "1440 × 1080 · 4:3 (beta)", "1920 × 1440 · 4:3 (beta)",
            "2048 × 1536 · 4:3 (beta)", "2560 × 1920 · 4:3 (beta)", "5120 × 2160 · 21:9 (beta)"};
        static_assert(std::size(builtin_labels) == G::Resolutions.size());
        const std::vector<std::string> resolution_names = G::ResolutionNames();
        std::vector<const char*> resolution_labels;
        // By name: EXMBO_ALLOWED_RESOLUTIONS leaves only some built-ins, so a position in the list
        // is not a position in builtin_labels (#17: native, 1440p and 3440x1440 read "480p", "720p").
        for (const auto& name : resolution_names) {
            const auto found = std::find(G::Resolutions.begin(), G::Resolutions.end(), name);
            resolution_labels.push_back(found != G::Resolutions.end()
                                            ? builtin_labels[found - G::Resolutions.begin()]
                                            : name.c_str());
        }
        ChoiceRow("Render resolution", s.render_resolution, resolution_labels.data(), nullptr,
                  int(resolution_labels.size()), "The resolution the game draws at. Higher is sharper and slower.");
        if (!Hidden("engine_fps")) {
            static const char* const engine_labels[] = {"60 (original)", "100", "120", "240"};
            ChoiceRow("Engine frame rate", s.engine_fps, engine_labels, G::EngineFps.data(),
                      int(G::EngineFps.size()), "The highest frame rate the game itself runs at.");
        }
        if (!Hidden("readbacks")) {
            CheckRow("Game reads GPU data without waiting", s.stale_readback,
                     "Big FPS gain. Switch it off if lighting or objects look wrong.");
            CheckRow("Deferred GPU readbacks", s.deferred_readback,
                     "Fewer waits for the GPU. Switch it off if textures or shadows look wrong.");
        }
        ImGui::EndTable();
    }
}

void OverlayTab() {
    namespace P = SanctuaryPerfStats;
    auto& s = SanctuarySettings::Get();
    if (BeginRows("##overlay_on")) {
        CheckRow("Show overlay", s.show_fps, "The performance overlay in a corner of the screen.");
        ImGui::EndTable();
    }
    if (ImGui::Button("Cycle (F10)")) {
        CyclePerformanceOverlay();
    }
    Help("Off, FPS only, then every item. The same on the keyboard's F10.");
    ImGui::SameLine();
    ImGui::TextDisabled("off > FPS > full");
    ImGui::BeginDisabled(!s.show_fps);
    ImGui::SeparatorText("What to show");
    if (ImGui::BeginTable("##overlay_items", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableNextColumn();
        static const char* const names[] = {"FPS", "Frametime", "Upscaler", "GPU (name and use)", "CPU (game)",
                                            "RAM (game / total)", "VRAM (used / available)"};
        for (unsigned item = 0; item < 7; ++item) {
            const unsigned bit = 1u << item;
            bool on = (s.overlay_items & bit) != 0;
            if (ImGui::Checkbox(names[item], &on)) {
                s.overlay_items = on ? (s.overlay_items | bit) : (s.overlay_items & ~bit);
                dirty = true;
            }
        }
        ImGui::TableNextColumn();
        ImGui::TextDisabled("Preview");
        ImGui::BeginChild("##preview", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        ImGui::SetWindowFontScale(s.overlay_scale / 100.0f);
        const std::string text = OverlayText();
        ImGui::TextUnformatted(text.empty() ? "(nothing selected)" : text.c_str());
        ImGui::SetWindowFontScale(1.0f);
        ImGui::EndChild();
        ImGui::EndTable();
    }
    ImGui::SeparatorText("Appearance");
    if (BeginRows("##appearance")) {
        SliderRow("Font size", s.overlay_scale, 50, 300, "%d%%", "Size of the overlay text.");
        static const char* const corners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
        ChoiceRow("Corner", s.overlay_corner, corners, nullptr, 4, "Where the overlay sits.");
        SliderRow("Background opacity", s.overlay_opacity, 0, 100, "%d%%", "0% is no background.");
        static const char* const layouts[] = {"One line", "One item per line"};
        ChoiceRow("Layout", s.overlay_layout, layouts, nullptr, 2, "Items side by side or stacked.");
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    ImGui::SeparatorText("About");
    if (BeginRows("##about")) {
        const auto& elf = Common::ElfInfo::Instance();
        char text[160];
        if (elf.AppVer().empty()) {
            std::snprintf(text, sizeof(text), "%.*s", int(elf.GameSerial().size()), elf.GameSerial().data());
        } else {
            std::snprintf(text, sizeof(text), "%.*s v%.*s", int(elf.GameSerial().size()), elf.GameSerial().data(),
                          int(elf.AppVer().size()), elf.AppVer().data());
        }
        InfoRow("Game", text);
        const u32 total = background_total;
        if (total) {
            std::snprintf(text, sizeof(text), "loading %u%%", u32(u64(background_done) * 100 / total));
        } else {
            std::snprintf(text, sizeof(text), "ready");
        }
        InfoRow("Shader cache", text);
        ImGui::EndTable();
    }
}

// Startup options changed since this launch (applied by "Apply and restart").
int RestartChanges() {
    const auto& s = SanctuarySettings::Get();
    return (s.render_resolution != s.startup_render_resolution) + (s.engine_fps != s.startup_engine_fps) +
           (s.deferred_readback != s.startup_deferred_readback) + (s.stale_readback != s.startup_stale_readback) +
           (s.anisotropy != s.startup_anisotropy);
}

// F10 and the Overlay tab's button: off, FPS only, then every item - the same cycle as the Switch
// ports, so the key means the same thing in both.
void CyclePerformanceOverlay() {
    auto& s = SanctuarySettings::Get();
    constexpr unsigned FpsOnly = 1u << 0; // SanctuaryPerfStats::Fps
    if (!s.show_fps.load()) {
        s.show_fps = true;
        s.overlay_items = FpsOnly;
        ShowNotice("Overlay: FPS");
    } else if ((s.overlay_items.load() & ~FpsOnly) == 0) {
        s.overlay_items = (1u << 7) - 1;
        ShowNotice("Overlay: full");
    } else {
        s.show_fps = false;
        ShowNotice("Overlay: off");
    }
    dirty = true;
}

void Menu() {
    auto& s = SanctuarySettings::Get();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(760.0f * base_scale, viewport->WorkSize.x * 0.95f),
                                    std::min(680.0f * base_scale, viewport->WorkSize.y * 0.9f)),
                             ImGuiCond_Appearing);
    bool keep_open = true;
    // sanctuary: the game's own title (param.sfo), not a fixed one.
    static const std::string heading = [] {
        const std::string_view title = Common::ElfInfo::Instance().Title();
        return std::string(title.empty() ? "Robot vs exMBO" : title) + PadText("  (F1 / Insert / SEL+STR)", "  (F1 / Insert / VIEW+MENU)", "  (F1 / Insert / MINUS+PLUS)");
    }();
    if (!ImGui::Begin(heading.c_str(), &keep_open, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }
    footer_help = nullptr;
    constexpr int OwnTabs = SanctuarySettings::MenuTabCount;
    const int plugin_tabs = rp_loader_tab_count();
    const int TabCount = OwnTabs + plugin_tabs;
    static int current_tab = 0;
    // A plugin with a question (a save conflict) brings the menu to its tab, once per request.
    if (const int attention = rp_loader_attention_tab(); attention >= 0) {
        requested_tab = OwnTabs + attention;
    }
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput && !plugin_edit.active) {
        const int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                         : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false)
                             ? -1
                             : 0;
        if (step) {
            const int base = requested_tab >= 0 ? requested_tab : current_tab;
            requested_tab = (base + step + TabCount) % TabCount;
        }
    }
    const float footer = ImGui::GetFrameHeightWithSpacing() * 2.0f + ImGui::GetTextLineHeightWithSpacing() * 2.0f;
    if (ImGui::BeginTabBar("##tabs")) {
        static const char* const own_tabs[OwnTabs] = {"Game", "Image", "Sound", "Controls", "Performance", "Overlay"};
        for (int tab = 0; tab < TabCount; ++tab) {
            const bool own = tab < OwnTabs;
            const char* label = own ? own_tabs[tab] : rp_loader_tab_label(tab - OwnTabs);
            const ImGuiTabItemFlags flags = requested_tab == tab ? ImGuiTabItemFlags_SetSelected : 0;
            ImGui::PushID(tab);
            if (!ImGui::BeginTabItem(label, nullptr, flags)) {
                ImGui::PopID();
                continue;
            }
            current_tab = tab;
            if (own && s.menu_tab != tab && requested_tab < 0) {
                s.menu_tab = tab;
                dirty = true;
            }
            if (ImGui::BeginChild("##body", ImVec2(0, -footer))) {
                if (own) {
                    switch (tab) {
                    case 0: GameTab(); break;
                    case 1: ImageTab(); break;
                    case 2: SoundTab(); break;
                    case 3: ControlsTab(); break;
                    case 4: PerformanceTab(); break;
                    default: OverlayTab(); break;
                    }
                } else {
                    rp_loader_draw_tab(tab - OwnTabs);
                }
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
            ImGui::PopID();
        }
        if (requested_tab >= 0) {
            if (requested_tab < OwnTabs) {
                s.menu_tab = requested_tab;
                dirty = true;
            }
            requested_tab = -1;
        }
        ImGui::EndTabBar();
    }

    ImGui::Separator();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", footer_help ? footer_help : PadText("L1 / R1 or Q / E: switch tabs. F1 / Esc / B closes this menu. Changes are saved.",
                                            "LB / RB or Q / E: switch tabs. F1 / Esc / B closes this menu. Changes are saved.",
                                            "L / R or Q / E: switch tabs. F1 / Esc / B closes this menu. Changes are saved."));
    ImGui::PopTextWrapPos();
    if (const int changes = RestartChanges()) {
        ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%d change%s need%s a restart (unsaved progress is lost).",
                           changes, changes == 1 ? "" : "s", changes == 1 ? "s" : "");
        ImGui::SameLine();
        ImGui::BeginDisabled(!std::getenv("EXMBO_RESTART_COMMAND"));
        if (ImGui::Button("Apply and restart")) {
            // The new launch confirms the options once the game shows; run.py restores the
            // previous ones if it never does (restart_unconfirmed).
            s.restart_unconfirmed = true;
            SanctuarySettings::Save();
            runtime_restart();
        }
        ImGui::EndDisabled();
    } else {
        ImGui::NewLine();
    }
    const float close_width = ImGui::CalcTextSize("Close").x + ImGui::GetStyle().FramePadding.x * 2;
    // A "Quit game" button, the same as closing the window (no need to go back to the
    // game's main menu first).
    const float quit_width = ImGui::CalcTextSize("Quit game").x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - close_width -
                         quit_width - ImGui::GetStyle().ItemSpacing.x);
    if (ImGui::Button("Quit game")) {
        SDL_Event quit{};
        quit.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&quit);
        keep_open = false;
    }
    ImGui::SameLine();
    if (ImGui::Button("Close")) {
        keep_open = false;
    }
    ImGui::End();
    if (!keep_open) {
        SetOpen(false);
    }
}


// The game's text dialog: what is typed, and how to finish (keyboard or controller).
void TextEntryBox() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.42f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(viewport->WorkSize.x * 0.32f, 0.0f),
                                        ImVec2(viewport->WorkSize.x * 0.8f, FLT_MAX));
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::Begin("##text_entry", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%s", text_entry_prompt.c_str());
    ImGui::Separator();
    ImGui::SetWindowFontScale(1.4f);
    ImGui::Text("%s_", text_entry_text.c_str());
    ImGui::SetWindowFontScale(1.0f);
    ImGui::Separator();
    ImGui::TextDisabled("Keyboard: type, Backspace to erase, Enter = OK, Esc = cancel");
    ImGui::TextDisabled("%s", PadText("Controller: Cross (A) = OK, Circle (B) = cancel", "Controller: A = OK, B = cancel", "Controller: B = OK, A = cancel"));
    ImGui::End();
}

void ChoiceBox() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(viewport->WorkSize.x * 0.36f, 0.0f),
                                        ImVec2(viewport->WorkSize.x * 0.8f, viewport->WorkSize.y * 0.8f));
    ImGui::SetNextWindowBgAlpha(0.94f);
    ImGui::Begin("##choice", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%s", choice_title.c_str());
    ImGui::Separator();
    // Save pictures are 228x128; rows without one keep the text aligned when others have one.
    const bool pictures = std::any_of(choice_textures.begin(), choice_textures.end(),
                                      [](ImTextureData* tex) { return tex != nullptr; });
    const ImVec2 picture_size(228.0f * base_scale, 128.0f * base_scale);
    for (int i = 0; i < int(choice_items.size()); ++i) {
        const bool selected = i == choice_index;
        ImGui::BeginGroup();
        ImTextureData* tex = i < int(choice_textures.size()) ? choice_textures[i] : nullptr;
        if (tex) {
            ImGui::Image(tex->GetTexRef(), picture_size);
        } else if (pictures) {
            ImGui::Dummy(picture_size);
        }
        if (pictures) {
            ImGui::SameLine();
        }
        if (selected) {
            ImGui::TextColored(ImVec4(1.0f, 0.9f, 0.55f, 1.0f), "> %s", choice_items[i].c_str());
        } else {
            ImGui::Text("  %s", choice_items[i].c_str());
        }
        ImGui::EndGroup();
        if (selected) {
            if (pictures) {
                const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
                const float pad = 3.0f * base_scale;
                ImGui::GetWindowDrawList()->AddRect(ImVec2(min.x - pad, min.y - pad),
                                                    ImVec2(max.x + pad, max.y + pad),
                                                    IM_COL32(255, 230, 140, 255), 0.0f, 0,
                                                    2.0f * base_scale);
            }
            ImGui::SetScrollHereY();
        }
    }
    ImGui::Separator();
    ImGui::TextDisabled("%s", PadText("Up/Down or D-pad: choose   Enter or Cross (A): OK   Esc or Circle (B): cancel", "Up/Down or D-pad: choose   Enter or A: OK   Esc or B: cancel", "Up/Down or D-pad: choose   Enter or B: OK   Esc or A: cancel"));
    ImGui::End();
}

void LoadingScreen() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x * 0.4f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.0f);
    ImGui::Begin("##loading", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
    const u32 done = loading_done, total = loading_total;
    ImGui::SetWindowFontScale(1.6f);
    ImGui::TextUnformatted(total ? "Loading shader cache..." : "Preparing graphics...");
    ImGui::SetWindowFontScale(1.0f);
    if (total) {
        char count[64];
        std::snprintf(count, sizeof(count), "%u / %u (%u%%)", done, total,
                      u32(u64(done) * 100 / total));
        ImGui::ProgressBar(float(done) / float(total), ImVec2(-1.0f, 0.0f), count);
    }
    ImGui::TextDisabled("The first start after an update takes longer.");
    ImGui::End();
}

void FpsCounter() {
    const auto& s = SanctuarySettings::Get();
    const std::string text = OverlayText();
    if (text.empty()) {
        return;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    const int corner = s.overlay_corner;
    const bool right = corner == 1 || corner == 3, bottom = corner >= 2;
    ImGui::SetNextWindowPos(ImVec2(right ? viewport->WorkPos.x + viewport->WorkSize.x - pad : viewport->WorkPos.x + pad,
                                   bottom ? viewport->WorkPos.y + viewport->WorkSize.y - pad : viewport->WorkPos.y + pad),
                            ImGuiCond_Always, ImVec2(right ? 1.0f : 0.0f, bottom ? 1.0f : 0.0f));
    ImGui::SetNextWindowBgAlpha(s.overlay_opacity / 100.0f);
    ImGui::Begin("##fps", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::SetWindowFontScale(s.overlay_scale / 100.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::End();
}

void BackgroundLoading() {
    const u32 done = background_done, total = std::max(background_total.load(), 1u);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + pad,
                                   viewport->WorkPos.y + viewport->WorkSize.y - pad),
                            ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.35f);
    ImGui::Begin("##background_loading", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextDisabled("Loading shader cache %u%%", u32(u64(done) * 100 / total));
    ImGui::End();
}

s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool NoticeActive() {
    const s64 now = NowMs();
    if (notice_until.load(std::memory_order_relaxed) > now) {
        return true;
    }
    std::scoped_lock lock{notice_mutex};
    if (notice_queue.empty()) {
        return false;
    }
    notice_text = std::move(notice_queue.front().first);
    notice_until.store(now + notice_queue.front().second, std::memory_order_relaxed);
    notice_queue.pop_front();
    return true;
}

void Notice() {
    std::string text;
    {
        std::scoped_lock lock{notice_mutex};
        text = notice_text;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - pad,
                                   viewport->WorkPos.y + viewport->WorkSize.y - pad),
                            ImGuiCond_Always, ImVec2(1.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##notice", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextUnformatted(text.c_str());
    ImGui::End();
}

} // namespace

void ShowNotice(const std::string& text, int milliseconds) {
    std::scoped_lock lock{notice_mutex};
    if (notice_until.load(std::memory_order_relaxed) > NowMs()) {
        if (notice_queue.size() < 8) {
            notice_queue.emplace_back(text, milliseconds);
        }
        return;
    }
    notice_text = text;
    notice_until.store(NowMs() + milliseconds, std::memory_order_relaxed);
}

void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count) {
    std::scoped_lock lock{imgui_mutex};
    if (initialized) {
        return;
    }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // window positions are not kept
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.BackendPlatformName = "sanctuary";

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.Colors[ImGuiCol_WindowBg].w = 0.92f;

    ImFontConfig font_config;
    font_config.FontDataOwnedByAtlas = false;
    io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(sanctuary_font_ttf),
                                   int(sanctuary_font_ttf_end - sanctuary_font_ttf), 18.0f, &font_config);

    const vk::Instance vk_instance = instance.GetInstance();
    ImGui_ImplVulkan_LoadFunctions(
        instance.ApiVersion(),
        [](const char* name, void* user) {
            return VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(
                *static_cast<const vk::Instance*>(user), name);
        },
        const_cast<vk::Instance*>(&vk_instance));

    const VkFormat color_format = static_cast<VkFormat>(format);
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = instance.ApiVersion();
    info.Instance = vk_instance;
    info.PhysicalDevice = instance.GetPhysicalDevice();
    info.Device = instance.GetDevice();
    info.QueueFamily = instance.GetGraphicsQueueFamilyIndex();
    info.Queue = instance.GetGraphicsQueue();
    // Font atlas plus the save list pictures (up to 33, and a closed list's until freed).
    info.DescriptorPoolSize = 128;
    info.MinImageCount = std::max(image_count, 2u);
    info.ImageCount = std::max(image_count, 2u);
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    if (!ImGui_ImplVulkan_Init(&info)) {
        std::printf("Overlay: ImGui Vulkan backend init failed\n");
        ImGui::DestroyContext();
        return;
    }
    overlay_instance = &instance;
    initialized = true;
    std::printf("Overlay: menu ready (Insert or R3+L2)\n");
}

void UpdateTextInput(SDL_Window* window) {
    bool want = false;
    {
        std::scoped_lock lock{imgui_mutex};
        want = initialized && menu_open && ImGui::GetIO().WantTextInput;
    }
    if (want != SDL_TextInputActive(window)) {
        if (want) {
            SDL_StartTextInput(window);
        } else {
            SDL_StopTextInput(window);
        }
    }
}

// imgui_mutex held. The backend frees a texture some frames after its last use.
void RetireChoiceTextures() {
    for (ImTextureData* tex : choice_textures) {
        if (tex) {
            tex->WantDestroyNextFrame = true;
            choice_retired.push_back(tex);
        }
    }
    choice_textures.clear();
    choice_pictures.clear();
    choice_retiring = !choice_retired.empty();
}

// imgui_mutex held, before NewFrame: new pictures become textures, destroyed ones are freed.
void UpdateChoiceTextures() {
    if (!choice_pictures.empty()) {
        choice_textures.assign(choice_pictures.size(), nullptr);
        for (size_t i = 0; i < choice_pictures.size(); ++i) {
            const SanctuaryPng::Image& picture = choice_pictures[i];
            if (picture.rgba.empty()) {
                continue;
            }
            ImTextureData* tex = IM_NEW(ImTextureData)();
            tex->Create(ImTextureFormat_RGBA32, picture.width, picture.height);
            std::memcpy(tex->GetPixels(), picture.rgba.data(), picture.rgba.size());
            ImGui::RegisterUserTexture(tex);
            choice_textures[i] = tex;
        }
        choice_pictures.clear();
    }
    std::erase_if(choice_retired, [](ImTextureData* tex) {
        if (tex->Status != ImTextureStatus_Destroyed) {
            return false;
        }
        ImGui::UnregisterUserTexture(tex);
        IM_DELETE(tex);
        return true;
    });
    choice_retiring = !choice_retired.empty();
}

// The save list takes the keys and buttons that move and confirm; the rest stays with the game
// (held neutral by CapturesInput).
bool HandleChoiceEvent(const SDL_Event& event) {
    // A list opened by Circle/B (or Esc/Backspace) can have that press still queued. It is the
    // press that opened the list, not a new cancel: swallow it until the same source is released.
    if (choice_wait_release.load()) {
        if (choice_release_deadline.load() && SDL_GetTicks() > choice_release_deadline.load()) {
            choice_wait_release = false; // the release event was already seen or missed
        } else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_UP &&
            event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST) {
            choice_wait_release = false;
        } else if (event.type == SDL_EVENT_KEY_UP &&
                   (event.key.key == SDLK_ESCAPE || event.key.key == SDLK_BACKSPACE)) {
            choice_wait_release = false;
        } else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
                   event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST) {
            return true;
        } else if (event.type == SDL_EVENT_KEY_DOWN &&
                   (event.key.key == SDLK_ESCAPE || event.key.key == SDLK_BACKSPACE)) {
            return true;
        }
    }
    int move = 0, finish = 0; // finish: 1 accept, 2 cancel
    if (event.type == SDL_EVENT_KEY_DOWN) {
        const SDL_Keycode key = event.key.key;
        move = key == SDLK_UP || key == SDLK_W ? -1 : key == SDLK_DOWN || key == SDLK_S ? 1 : 0;
        finish = key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE ? 1
                 : key == SDLK_ESCAPE || key == SDLK_BACKSPACE                   ? 2
                                                                                 : 0;
    } else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        if (const u32 owner = choice_owner.load(); owner && event.gbutton.which != owner) {
            return false; // another player's pad: theirs to play with
        }
        const u8 button = event.gbutton.button;
        move = button == SDL_GAMEPAD_BUTTON_DPAD_UP ? -1 : button == SDL_GAMEPAD_BUTTON_DPAD_DOWN ? 1 : 0;
        finish = button == SDL_GAMEPAD_BUTTON_SOUTH ? 1 : button == SDL_GAMEPAD_BUTTON_EAST ? 2 : 0;
    } else {
        return event.type == SDL_EVENT_KEY_UP || event.type == SDL_EVENT_GAMEPAD_BUTTON_UP;
    }
    const int count = int(choice_items.size());
    if (move && count) {
        choice_index = (choice_index + move + count) % count;
    }
    if (finish) {
        choice_result = finish == 1 && count ? choice_index : -2;
        choice_active = false;
        RetireChoiceTextures();
    }
    return true;
}

bool HandleEvent(const SDL_Event& event) {
    std::scoped_lock lock{imgui_mutex};
    if (!initialized) {
        return false;
    }
    if (choice_active && !menu_open) {
        return HandleChoiceEvent(event);
    }
    ImGuiIO& io = ImGui::GetIO();
    const bool is_open = menu_open;
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        const bool down = event.type == SDL_EVENT_KEY_DOWN;
        // A plugin's text field is modal: Esc / F1 close the field, not the menu.
        if (plugin_edit.active && down && !event.key.repeat &&
            (event.key.key == SDLK_ESCAPE || event.key.key == SDLK_F1 || event.key.key == SDLK_INSERT)) {
            plugin_edit.cancel = true;
            return true;
        }
        static const bool capture_key = [] {
            const char* env = std::getenv("EXMBO_FRAME_CAPTURE_KEY");
            return env && *env == '1';
        }();
        if (event.key.key == SDLK_F12) {
            if (down && !event.key.repeat) {
                VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::GameOnly);
            }
            return true;
        }
        if (down && !event.key.repeat && capture_key && event.key.key == SDLK_F11) {
            Vulkan::FrameCapture::Request();
            return true;
        }
        if (down && !event.key.repeat && event.key.key == SDLK_F10) {
            CyclePerformanceOverlay();
            return true;
        }
        // F1 and Insert toggle (F1 as in the Switch ports), Esc closes.
        if (down && !event.key.repeat &&
            (event.key.key == SDLK_F1 || event.key.key == SDLK_INSERT ||
             (is_open && event.key.key == SDLK_ESCAPE))) {
            SetOpen(event.key.key == SDLK_ESCAPE ? false : !is_open);
            return true;
        }
        if (!is_open) {
            return false;
        }
        io.AddKeyEvent(ImGuiMod_Ctrl, (event.key.mod & SDL_KMOD_CTRL) != 0);
        io.AddKeyEvent(ImGuiMod_Shift, (event.key.mod & SDL_KMOD_SHIFT) != 0);
        io.AddKeyEvent(ImGuiMod_Alt, (event.key.mod & SDL_KMOD_ALT) != 0);
        if (const ImGuiKey key = KeyFromSdl(event.key.key); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const bool down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        if (pad_name.empty()) {
            if (const char* name = SDL_GetGamepadNameForID(event.gbutton.which)) {
                pad_name = name;
            }
        }
        const u8 button = event.gbutton.button;
        // A plugin's text field is modal: Circle / B closes the field, not the menu.
        if (plugin_edit.active && down && button == SDL_GAMEPAD_BUTTON_EAST) {
            plugin_edit.cancel = true;
            return true;
        }
        // Select + Start (Share + Options on a DualShock, Minus + Plus on a Nintendo pad) opens and
        // closes the menu: the combo every emulator uses, and no game action needs both at once.
        // Either button alone still reaches the game.
        if (button == SDL_GAMEPAD_BUTTON_BACK) {
            select_down = down;
            if (down && start_down) {
                SetOpen(!is_open);
                return true;
            }
        } else if (button == SDL_GAMEPAD_BUTTON_START) {
            start_down = down;
            if (down && select_down) {
                SetOpen(!is_open);
                return true;
            }
        }
        if (!is_open) {
            return false;
        }
        if (const ImGuiKey key = KeyFromGamepad(button); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        return false;
    case SDL_EVENT_TEXT_INPUT: {
        // Typed characters (Ctrl+click on a slider, a text field): key events alone erase but
        // do not type. SDL sends them while text input is on (UpdateTextInput).
        if (!is_open) {
            return false;
        }
        io.AddInputCharactersUTF8(event.text.text);
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        if (!is_open) {
            return false;
        }
        const float density = PixelDensity(event.motion.windowID);
        io.AddMousePosEvent(event.motion.x * density, event.motion.y * density);
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (!is_open) {
            return false;
        }
        const int button = event.button.button == SDL_BUTTON_LEFT    ? 0
                           : event.button.button == SDL_BUTTON_RIGHT  ? 1
                           : event.button.button == SDL_BUTTON_MIDDLE ? 2
                                                                      : -1;
        if (button >= 0) {
            io.AddMouseButtonEvent(button, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        if (!is_open) {
            return false;
        }
        io.AddMouseWheelEvent(event.wheel.x, event.wheel.y);
        return true;
    default:
        return false;
    }
}

// After "Apply and restart", the new options are kept once the game has shown about ten
// seconds of frames after loading (run.py restores the previous ones otherwise).
void ConfirmRestart() {
    static u32 frames = 0;
    auto& s = SanctuarySettings::Get();
    if (!s.restart_unconfirmed || loading || ++frames < 600) {
        return;
    }
    s.restart_unconfirmed = false;
    SanctuarySettings::Save();
    std::puts("Settings: graphics options confirmed after restart");
}

void SetBackgroundLoading(u32 done, u32 total) {
    background_done = done;
    background_total = total;
}

// The Sound tab's volume and mute, after the game's own per-channel volumes (src/runtime_audio.c).
void ApplyVolume() {
    const auto& s = SanctuarySettings::Get();
    const int target = s.mute.load() ? 0 : s.volume.load();
    static int applied = -1;
    if (target != applied) {
        applied = target;
        sanctuary_audio_set_master(target);
    }
}

void SetLoading(bool active, u32 done, u32 total) {
    loading_done = done;
    loading_total = total;
    loading = active;
}

bool Visible() {
    const auto& s = SanctuarySettings::Get();
    // Development: EXMBO_OPEN_MENU_AFTER=<seconds>[:<tab>] opens the menu once, that long after the
    // first frame, on that tab (scripted runs, whose pad file reaches the game but not the menu).
    static const char* open_spec = std::getenv("EXMBO_OPEN_MENU_AFTER");
    static const int open_after = open_spec ? std::atoi(open_spec) : 0;
    if (open_after > 0) {
        static const auto first = std::chrono::steady_clock::now();  // the first frame asked
        static bool opened = false;
        if (!opened && std::chrono::steady_clock::now() - first >= std::chrono::seconds(open_after)) {
            opened = true;
            if (const char* tab = std::strchr(open_spec, ':')) {
                requested_tab = std::atoi(tab + 1);
            }
            menu_open = true;  // the frame draws it; SetOpen needs the ImGui lock
            std::printf("Overlay: menu opened (EXMBO_OPEN_MENU_AFTER)\n");
        }
    }

    // A plugin with a question while the menu is closed (SaveServ's save conflict at the start):
    // a notice points at its tab; opening the menu then takes the player there.
    static std::string last_attention;
    if (const char* attention = rp_loader_attention_text(); attention && *attention) {
        if (last_attention != attention) {
            last_attention = attention;
            ShowNotice("SaveServ: " + last_attention, 8000);
        }
    } else {
        last_attention.clear();
    }

    return initialized && (loading || background_total || menu_open || text_entry_active || choice_active ||
                           choice_retiring || s.show_fps || NoticeActive());
}

bool CapturesInput() {
    return menu_open || text_entry_active || (choice_active && !choice_owner.load());
}

void BeginChoice(const std::string& title, const std::vector<std::string>& items,
                 std::vector<SanctuaryPng::Image> pictures, int focus, bool wait_release) {
    std::scoped_lock lock{imgui_mutex};
    RetireChoiceTextures();
    choice_pictures = std::move(pictures);
    choice_pictures.resize(items.size());
    choice_title = title;
    choice_items = items;
    choice_index = focus >= 0 && focus < int(items.size()) ? focus : 0;
    choice_result = -1;
    choice_owner = 0;
    choice_wait_release = wait_release;
    choice_release_deadline = wait_release ? SDL_GetTicks() + 750 : 0;
    choice_active = true;
}

int PollChoice() {
    return choice_result;
}

void SetChoiceOwner(u32 joystick_id) {
    choice_owner = joystick_id;
}

void EndChoice() {
    std::scoped_lock lock{imgui_mutex};
    if (!choice_active) {
        return;
    }
    choice_result = -2;
    choice_active = false;
    RetireChoiceTextures();
}

void SetTextEntry(bool active, const std::string& prompt, const std::string& text) {
    std::scoped_lock lock{imgui_mutex};
    text_entry_active = active;
    text_entry_prompt = prompt;
    text_entry_text = text;
}

// ---- recomp plugins (saveserv-plugin) --------------------------------------------------------
void PluginLog(const char* line) {
    if (line && *line) {
        std::printf("%s\n", line);
        std::fflush(stdout);
    }
}

// The port's menu is English or follows the game's system language (EXMBO_LANGUAGE).
const char* PluginLanguage() {
    static const char* lang = [] {
        const char* value = std::getenv("EXMBO_LANGUAGE");
        // PS4 language ids: 7 Portuguese (Portugal), 17 Portuguese (Brazil).
        return value && (!std::strcmp(value, "7") || !std::strcmp(value, "17")) ? "pt-BR" : "en";
    }();
    return lang;
}

void StartPlugins() {
    static bool started = false;
    if (started) {
        return;
    }
    started = true;
    // The port's data folder (run.sh / AppRun set EXMBO_DATA_DIR); plugins next to run.py
    // (the AppImage's usr/share/exmbo/plugins), or EXMBO_PLUGINS_DIR.
    const char* data = std::getenv("EXMBO_DATA_DIR");
    if (!data || !*data) {
        data = ".";
    }
    const char* plugins = std::getenv("EXMBO_PLUGINS_DIR");
    if (!plugins || !*plugins) {
        plugins = "plugins";
    }
    // memory.dat is the save. param.bin is the save dialog's metadata and gets a fresh mtime at
    // every boot; syncing it would look like a new save on each start.
    static const char* const save_files[] = {"memory.dat", nullptr};
    rp_host host{};
    host.port = "Robot-vs-exMBO";
    host.game_id = "mbon";
    host.game_title = "MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON";
    host.save_files = save_files;
    host.lang = PluginLanguage();
    host.log = PluginLog;
    host.heading = PluginRowHeading;
    host.text = PluginRowText;
    host.button = PluginRowButton;
    host.toggle = PluginRowToggle;
    host.text_input = PluginRowTextInput;
    // The save is the SaveDataMemory blob: <user>/savedata/<profile>/<title id>.memory. The same
    // layout in CUSA18683, CUSA18758 and CUSA15006, so all regions share the "mbon" save on the
    // server.
    const int count = rp_loader_load(plugins, data, &host);
    std::printf("plugins: %d loaded from %s (data %s)\n", count, plugins, data);
    std::fflush(stdout);
}

void PluginsSavesLoading(const char* save_dir) {
    rp_loader_saves_loading(save_dir);
}

// Save data terminated, or the game is exiting: it does not hold its saves, so a plugin may sync
// both ways (SaveServ: the post-play window rc11 never had). Not on a save directory's unmount —
// a plugin's save folder is the one saves_loading named. save_dir NULL keeps that folder.
void PluginsSavesReleased(const char* save_dir) {
    rp_loader_saves_released(save_dir);
}

void PluginsSavesCommitted() {
    rp_loader_saves_committed();
}

void PluginsShutdown(int max_ms) {
    rp_loader_shutdown(max_ms);
}

void PresentTick() {
    static const bool net_diag = sanctuary_net_diag_enabled() != 0;
    if (!net_diag) {
        return;
    }
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();
    if (last.time_since_epoch().count() != 0) {
        const double ms = std::chrono::duration<double, std::milli>(now - last).count();
        if (ms > 0.0 && ms < 60000.0) {
            sanctuary_net_diag_frame(ms);
        }
    }
    last = now;
}

void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent) {
    // Present interval for the FPS readout (measured also while nothing is drawn).
    const auto now = std::chrono::steady_clock::now();
    const float ms = std::chrono::duration<float, std::milli>(now - last_present).count();
    last_present = now;
    if (ms > 0.0f && ms < 1000.0f) {
        frame_ms_avg = frame_ms_avg == 0.0f ? ms : frame_ms_avg * 0.95f + ms * 0.05f;
    }
    ConfirmRestart();
    ApplyVolume();
    if (!Visible()) {
        return;
    }
    std::scoped_lock lock{imgui_mutex};
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(extent.width), float(extent.height));
    io.DeltaTime = ms > 0.0f && ms < 1000.0f ? ms / 1000.0f : 1.0f / 60.0f;
    // UI scale follows the display height (1080p = 1).
    const float scale = std::max(float(extent.height) / 1080.0f, 0.75f);
    if (std::abs(scale - base_scale) > 0.01f) {
        ImGuiStyle& style = ImGui::GetStyle();
        style.ScaleAllSizes(scale / base_scale);
        style.FontScaleMain = scale;
        base_scale = scale;
    }

    UpdateChoiceTextures();
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (loading) {
        LoadingScreen();
    }
    if (menu_open) {
        Menu();
    }
    if (SanctuarySettings::Get().show_fps && !menu_open) {
        FpsCounter();
    }
    if (NoticeActive()) {
        Notice();
    }
    if (background_total && !loading && !menu_open) {
        BackgroundLoading();
    }
    if (text_entry_active) {
        TextEntryBox();
    }
    if (choice_active && !menu_open) {
        ChoiceBox();
    }
    ImGui::Render();

    const vk::RenderingAttachmentInfo attachment{
        .imageView = view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {{0, 0}, extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    {
        // Font atlas uploads submit to the graphics queue themselves.
        std::scoped_lock submit_lock{Vulkan::Scheduler::submit_mutex};
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmdbuf);
    }
    cmdbuf.endRendering();
}

} // namespace SanctuaryOverlay

// The C interface in gpu/exmbogpu.h: the runtime calls these at the save boundaries.
extern "C" void exmbogpu_plugins_start(void) {
    SanctuaryOverlay::StartPlugins();
}

extern "C" void exmbogpu_plugins_saves_loading(const char* save_dir) {
    SanctuaryOverlay::PluginsSavesLoading(save_dir);
}

extern "C" void exmbogpu_plugins_saves_released(const char* save_dir) {
    SanctuaryOverlay::PluginsSavesReleased(save_dir);
}

extern "C" void exmbogpu_plugins_saves_committed(void) {
    SanctuaryOverlay::PluginsSavesCommitted();
}

extern "C" void exmbogpu_plugins_shutdown(int max_ms) {
    SanctuaryOverlay::PluginsShutdown(max_ms);
}
