// SPDX-License-Identifier: GPL-2.0-or-later
#include "sanctuary_settings.h"
#include "sanctuary_graphics.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace SanctuarySettings {

namespace {

const char* Path() {
    const char* env = std::getenv("EXMBO_CONFIG");
    if (env && env[0]) return env;
    // A settings file from before the rename is copied once; the old one stays as a backup.
    static const std::string migrated = [] {
        std::error_code error;
        if (!std::filesystem::exists("exmbo.ini", error) &&
            std::filesystem::is_regular_file("sanctuary.ini", error)) {
            std::filesystem::copy_file("sanctuary.ini", "exmbo.ini",
                                       std::filesystem::copy_options::none, error);
        }
        return std::string("exmbo.ini");
    }();
    return migrated.c_str();
}

float Clamp(float v, float lo, float hi) {
    return std::clamp(v, lo, hi);
}

void Set(Values& v, const std::string& key, const std::string& value) {
    const float f = float(std::atof(value.c_str()));
    const int i = std::atoi(value.c_str());
    static const char* const overlay_keys[] = {"overlay_fps", "overlay_frametime", "overlay_upscaler",
                                               "overlay_gpu", "overlay_cpu", "overlay_ram", "overlay_vram"};
    for (unsigned item = 0; item < 7; ++item) {
        if (key == overlay_keys[item]) {
            const unsigned bit = 1u << item;
            v.overlay_items = i ? (v.overlay_items | bit) : (v.overlay_items & ~bit);
            return;
        }
    }
    if (key == "overlay_scale") {
        v.overlay_scale = std::clamp(i, 50, 300);
        return;
    }
    if (key == "overlay_corner") {
        v.overlay_corner = i >= 0 && i <= 3 ? i : 1;
        return;
    }
    if (key == "overlay_opacity") {
        v.overlay_opacity = std::clamp(i, 0, 100);
        return;
    }
    if (key == "overlay_layout") {
        v.overlay_layout = i == 1 ? 1 : 0;
        return;
    }
    if (key == "menu_tab") {
        v.menu_tab = i >= 0 && i <= MenuTabCount - 1 ? i : 0;
        return;
    }
    if (key == "volume") {
        v.volume = value.empty() ? 100 : std::clamp(i, 0, 200);
        return;
    }
    if (key == "mute") {
        v.mute = value.empty() || i != 0;
        return;
    }
    // SanctuaryPort: Diablo III's temporal anti-aliasing (off / fsr3). The older `upscaler` key
    // was saved by every build with FSR 3 as the default while run.py kept it off, so it is not
    // read: only a choice made with this key turns FSR 3 on.
    if (key == "temporal_aa") {
        v.upscaler = value == "fsr3" ? UpscalerFsr3 : UpscalerOff;
    } else if (key == "upscaler") {
        // ignored (see temporal_aa)
    } else if (key == "preset") {
        v.preset = std::clamp(i, 0, PresetCount - 1);
    } else if (key == "sharpen") {
        v.sharpen = i != 0;
    } else if (key == "sharpness") {
        v.sharpness = Clamp(f, 0.0f, 2.0f);
    } else if (key == "jitter") {
        v.jitter = i != 0;
    } else if (key == "reactive") {
        v.reactive = i != 0;
    } else if (key == "object_motion") {
        v.object_motion = i != 0;
    } else if (key == "frame_generation") {
        v.frame_generation = i != 0;
    } else if (key == "reactive_scale") {
        v.reactive_scale = Clamp(f, 0.0f, 16.0f);
    } else if (key == "reactive_threshold") {
        v.reactive_threshold = Clamp(f, 0.0f, 1.0f);
    } else if (key == "reactive_max") {
        v.reactive_max = Clamp(f, 0.0f, 1.0f);
    } else if (key == "debug_view") {
        v.debug_view = std::clamp(i, 0, DebugViewCount - 1);
    } else if (key == "show_fps") {
        v.show_fps = i != 0;
    } else if (key == "display_mode") {
        v.display_mode = SanctuaryGraphics::ParseDisplayMode(value);
    } else if (key == "vsync") {
        v.vsync = i != 0;
    } else if (key == "fps_limit") {
        v.fps_limit = SanctuaryGraphics::ParseFpsLimit(i);
    } else if (key == "async_shaders") {
        v.async_shaders = i != 0;
    } else if (key == "fsr1") {
        // SanctuaryPort: FSR 1 is back (launcher Graphics, in-game Image): Diablo III renders
        // below the window with its resolution patches and FSR 1 upscales the picture.
        v.fsr1 = i != 0;
    } else if (key == "rcas") {
        v.rcas = i != 0;
    } else if (key == "fxaa") {
        v.fxaa = i != 0;
    } else if (key == "gtao") {
        if (value == "high" || value == "2") {
            v.gtao = GtaoHigh;
        } else if (value == "low" || value == "1") {
            v.gtao = GtaoLow;
        } else {
            v.gtao = GtaoOff;
        }
    } else if (key == "rcas_strength") {
        v.rcas_strength = SanctuaryGraphics::ParseRcasStrength(value.empty() ? -1 : i);
    } else if (key == "frames_queued") {
        v.frames_queued = SanctuaryGraphics::ParseFramesQueued(value.empty() ? -1 : i);
    } else if (key == "render_resolution") {
        v.render_resolution = SanctuaryGraphics::ParseResolution(value);
    } else if (key == "engine_fps") {
        v.engine_fps = SanctuaryGraphics::ParseEngineFps(i);
    } else if (key == "deferred_readback") {
        v.deferred_readback = i != 0;
    } else if (key == "stale_readback") {
        v.stale_readback = i != 0;
    } else if (key == "anisotropy") {
        v.anisotropy = SanctuaryGraphics::ParseAnisotropy(i);
    } else if (key == "vibration") {
        v.vibration = value.empty() ? 100 : std::clamp(i, 0, 100);
    } else if (key == "mouse_prompt_distance") {
        v.mouse_prompt_distance = value.empty() ? 48 : std::clamp(i, 16, 200);
    } else if (key == "mouse_lock") {
        v.mouse_lock = value.empty() || i != 0;
    } else if (key == "mouse_click") {
        v.mouse_click = value.empty() || i != 0;
    } else if (key == "mouse_aim_style") {
        v.mouse_aim_style = std::clamp(i, 0, 1);
    } else if (key == "mouse_aim_sensitivity") {
        v.mouse_aim_sensitivity = value.empty() ? 100 : std::clamp(i, 10, 200);
    } else if (key == "restart_unconfirmed") {
        v.restart_unconfirmed = i != 0;
    } else if (key == "fsr4_auto_exposure") {
        v.fsr4_auto_exposure = i != 0;
    } else if (key == "fsr4_invert_jitter") {
        v.fsr4_invert_jitter = i != 0;
    } else if (key == "live_resolution") {
        v.live_resolution = value == "auto" ? -1 : std::clamp(i, 0, 1);
    } else if (key == "output_res") {
        for (int r = 0; r < OutputCount; ++r) {
            if (value == std::to_string(OutputWidths[r]) + "x" + std::to_string(OutputHeights[r])) {
                v.output_res = r;
            }
        }
    }
}

} // namespace

Values& Get() {
    static Values values;
    return values;
}

void Load() {
    auto& v = Get();
    if (FILE* file = std::fopen(Path(), "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), file)) {
            std::string text{line};
            text.erase(text.find_last_not_of(" \t\r\n") + 1);
            const auto eq = text.find('=');
            if (text.empty() || text[0] == '#' || eq == std::string::npos) {
                continue;
            }
            Set(v, text.substr(0, eq), text.substr(eq + 1));
        }
        std::fclose(file);
        std::printf("Settings: %s\n", Path());
    }
    // Environment overrides (scripts, A/B tests).
    if (const char* env = std::getenv("EXMBO_UPSCALER")) {
        v.upscaler = UpscalerOff;
        for (int u = 0; u < UpscalerCount; ++u) {
            if (std::strcmp(env, UpscalerName(u)) == 0) v.upscaler = u;
        }
    }
    const std::pair<const char*, const char*> env_keys[] = {
        {"EXMBO_FSR_SHARPNESS", "sharpness"},        {"EXMBO_JITTER", "jitter"},
        {"EXMBO_REACTIVE", "reactive"},              {"EXMBO_REACTIVE_SCALE", "reactive_scale"},
        {"EXMBO_REACTIVE_THRESHOLD", "reactive_threshold"}, {"EXMBO_REACTIVE_MAX", "reactive_max"},
        {"EXMBO_UPSCALE_PRESET", "preset"},            {"EXMBO_OBJECT_MOTION", "object_motion"},
        {"EXMBO_FRAME_GENERATION", "frame_generation"},
        {"EXMBO_ASYNC_SHADERS", "async_shaders"},      {"EXMBO_DEFERRED_READBACK", "deferred_readback"},
        {"EXMBO_STALE_READBACK", "stale_readback"},     {"EXMBO_FSR1", "fsr1"},
        {"EXMBO_RCAS", "rcas"},                        {"EXMBO_FRAMES_AHEAD", "frames_queued"},
        {"EXMBO_ANISOTROPY", "anisotropy"},            {"EXMBO_VIBRATION", "vibration"},
        {"EXMBO_MOUSE_PROMPT_DISTANCE", "mouse_prompt_distance"}, {"EXMBO_MOUSE_LOCK", "mouse_lock"},
        {"EXMBO_MOUSE_CLICK", "mouse_click"},
        {"EXMBO_MOUSE_AIM_STYLE", "mouse_aim_style"}, {"EXMBO_VSYNC", "vsync"}, {"EXMBO_MOUSE_AIM_SENSITIVITY", "mouse_aim_sensitivity"},
        {"EXMBO_GTAO", "gtao"},                         {"EXMBO_VOLUME", "volume"}, {"EXMBO_MUTE", "mute"},
    };
    for (const auto& [env, key] : env_keys) {
        if (const char* value = std::getenv(env); value && value[0]) {
            Set(v, key, value);
        }
    }
    v.startup_preset = v.preset;
    v.startup_upscaler = v.upscaler;
    v.startup_object_motion = v.object_motion;
    v.startup_output_res = v.output_res;
    v.startup_live_resolution = v.live_resolution;
    v.startup_render_resolution = v.render_resolution;
    v.startup_engine_fps = v.engine_fps;
    const char* applied = std::getenv("EXMBO_ENGINE_FPS");
    v.applied_engine_fps = applied && applied[0] ? SanctuaryGraphics::ParseEngineFps(std::atoi(applied))
                                                 : v.engine_fps.load();
    v.startup_deferred_readback = v.deferred_readback;
    v.startup_stale_readback = v.stale_readback;
    v.startup_anisotropy = v.anisotropy;
}

bool GraphicsNeedRestart() {
    const auto& v = Get();
    return v.render_resolution != v.startup_render_resolution ||
           v.engine_fps != v.startup_engine_fps ||
           v.deferred_readback != v.startup_deferred_readback ||
           v.stale_readback != v.startup_stale_readback ||
           v.anisotropy != v.startup_anisotropy;
}

void ConfigureUpscalerSupport(bool fsr4, bool fsr411) {
    auto& v = Get();
    v.fsr4_supported = fsr4;
    v.fsr411_supported = fsr4 && fsr411;
    const int requested = v.upscaler;
    if ((requested == UpscalerFsr4 && !v.fsr4_supported) ||
        (requested == UpscalerFsr411 && !v.fsr411_supported)) {
        v.fsr4_problem = "GPU does not support the selected FSR 4 shaders; using FSR 3.1";
        std::printf("Upscaler: %s unsupported on this GPU; falling back to FSR 3.1 before the first frame\n",
                    UpscalerName(requested));
        v.upscaler = UpscalerFsr3;
    }
}

void ConfigureDlssSupport(bool available, const char* problem) {
    auto& v = Get();
    v.dlss_supported = available;
    static std::string kept;
    kept = problem ? problem : "";
    v.dlss_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.upscaler == UpscalerDlss && !available) {
        std::printf("Upscaler: DLSS unavailable (%s); falling back to FSR 3.1\n",
                    kept.empty() ? "sanctuary_dlss.dll or nvngx_dlss.dll missing" : kept.c_str());
        v.upscaler = UpscalerFsr3;
    }
}

bool FixedRenderSession() {
    const char* size = std::getenv("EXMBO_RENDER_RES");
    return size && size[0];
}

int RenderPreset() {
    const auto& v = Get();
    return FixedRenderSession() ? v.startup_preset :
        v.upscaler == UpscalerTaa ? NativeAA : v.preset.load();
}

bool ResolutionNeedsRestart() {
    const auto& v = Get();
    // TAA needs the live path (native guest targets): run.sh selects it on restart.
    return FixedRenderSession() &&
        (v.preset != v.startup_preset || v.output_res != v.startup_output_res ||
         (v.upscaler == UpscalerOff) != (v.startup_upscaler == UpscalerOff) ||
         (v.upscaler == UpscalerTaa) != (v.startup_upscaler == UpscalerTaa));
}

// The lines of `path` that hold a key (`key=value`), whole whatever their length.
static std::vector<std::string> KeyLines(const std::string& path) {
    std::vector<std::string> lines;
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line[0] != '#' && line.find('=') != std::string::npos) lines.push_back(line);
    }
    return lines;
}

static std::string KeyOf(const std::string& line) {
    return line.substr(0, line.find('='));
}

// sanctuary: the file holds the launcher's keys too (frame_rate, vertical_sync, dynamic_resolution,
// glyph_style, frame_stats, unlock_cosmetics...), which this menu does not know. They are kept: the
// menu's keys are written to a new file, the other lines of the old one follow, and the new file
// replaces the old in one rename, so a crash midway leaves the old file whole (GitHub PR #40, by
// thanosdk28: a save from the menu dropped them, and 120 FPS or V-Sync were gone next start).
static void SaveOwnKeys(FILE* file);

void Save() {
    const std::string path = Path();
    const std::string fresh = path + ".new";
    const std::vector<std::string> previous = KeyLines(path);
    FILE* file = std::fopen(fresh.c_str(), "w");
    if (!file) {
        std::printf("Settings: cannot write %s\n", fresh.c_str());
        return;
    }
    SaveOwnKeys(file);
    std::fclose(file);
    std::vector<std::string> written;
    for (const std::string& line : KeyLines(fresh)) written.push_back(KeyOf(line));
    if (FILE* append = std::fopen(fresh.c_str(), "a")) {
        for (const std::string& line : previous) {
            if (std::find(written.begin(), written.end(), KeyOf(line)) == written.end()) {
                std::fprintf(append, "%s\n", line.c_str());
            }
        }
        std::fclose(append);
    }
    std::error_code error;
    std::filesystem::rename(fresh, path, error);
    if (error) {
        std::printf("Settings: cannot replace %s: %s\n", path.c_str(), error.message().c_str());
        std::filesystem::remove(fresh, error);
    }
}

static void SaveOwnKeys(FILE* file) {
    const auto& v = Get();
    std::fprintf(file,
                 "# exmbo settings (in-game menu: Insert / R3+L2)\n"
                 "temporal_aa=%s\npreset=%d\nsharpen=%d\nsharpness=%.2f\njitter=%d\n"
                 "reactive=%d\nobject_motion=%d\nframe_generation=%d\nreactive_scale=%.2f\nreactive_threshold=%.2f\nreactive_max=%.2f\n"
                 "debug_view=%d\nshow_fps=%d\nfsr4_auto_exposure=%d\nfsr4_invert_jitter=%d\n",
                 v.upscaler == UpscalerFsr3 ? "fsr3" : "off", v.preset.load(), int(v.sharpen.load()),
                 v.sharpness.load(), int(v.jitter.load()), int(v.reactive.load()),
                 int(v.object_motion.load()), int(v.frame_generation.load()),
                 v.reactive_scale.load(), v.reactive_threshold.load(), v.reactive_max.load(),
                 v.debug_view.load(), int(v.show_fps.load()),
                 int(v.fsr4_auto_exposure.load()), int(v.fsr4_invert_jitter.load()));
    std::fprintf(file, "output_res=%dx%d\n", OutputWidths[v.output_res], OutputHeights[v.output_res]);
    std::fprintf(file,
                 "overlay_fps=%d\noverlay_frametime=%d\noverlay_upscaler=%d\noverlay_gpu=%d\n"
                 "overlay_cpu=%d\noverlay_ram=%d\noverlay_vram=%d\noverlay_scale=%d\noverlay_corner=%d\n"
                 "overlay_opacity=%d\noverlay_layout=%d\nmenu_tab=%d\n",
                 int(v.overlay_items >> 0 & 1), int(v.overlay_items >> 1 & 1), int(v.overlay_items >> 2 & 1),
                 int(v.overlay_items >> 3 & 1), int(v.overlay_items >> 4 & 1), int(v.overlay_items >> 5 & 1),
                 int(v.overlay_items >> 6 & 1), v.overlay_scale.load(), v.overlay_corner.load(),
                 v.overlay_opacity.load(), v.overlay_layout.load(), v.menu_tab.load());
    const std::vector<std::string> resolution_names = SanctuaryGraphics::ResolutionNames();
    // run.py reads `vertical_sync` for the launcher's V-Sync choice (and exports EXMBO_VSYNC to
    // the shim). The menu's own key is `vsync`; writing both keeps the two in step, so a choice
    // made here survives the next start instead of being overridden by the old `vertical_sync`.
    std::fprintf(file,
                 "display_mode=%s\nvsync=%d\nvertical_sync=%d\nfps_limit=%d\nasync_shaders=%d\n"
                 "fsr1=%d\nrcas=%d\nrcas_strength=%d\nframes_queued=%d\n"
                 "render_resolution=%s\nengine_fps=%d\ndeferred_readback=%d\nstale_readback=%d\n"
                 "restart_unconfirmed=%d\n",
                 SanctuaryGraphics::DisplayModeKeys[std::clamp(v.display_mode.load(), 0, 2)].data(),
                 int(v.vsync.load()), int(v.vsync.load()), v.fps_limit.load(), int(v.async_shaders.load()),
                 int(v.fsr1.load()), int(v.rcas.load()), v.rcas_strength.load(), v.frames_queued.load(),
                 resolution_names[std::clamp(v.render_resolution.load(), 0, int(resolution_names.size()) - 1)].c_str(),
                 v.engine_fps.load(), int(v.deferred_readback.load()), int(v.stale_readback.load()),
                 int(v.restart_unconfirmed.load()));
    std::fprintf(file, "fxaa=%d\n", int(v.fxaa.load()));
    const int gtao = v.gtao.load();
    std::fprintf(file, "gtao=%s\n", gtao == GtaoHigh ? "high" : gtao == GtaoLow ? "low" : "off");
    std::fprintf(file, "anisotropy=%d\nvibration=%d\nmouse_prompt_distance=%d\nmouse_lock=%d\nmouse_click=%d\n"
                       "mouse_aim_style=%d\nmouse_aim_sensitivity=%d\n",
                 v.anisotropy.load(), v.vibration.load(), v.mouse_prompt_distance.load(), int(v.mouse_lock.load()),
                 int(v.mouse_click.load()), v.mouse_aim_style.load(), v.mouse_aim_sensitivity.load());
    // Read by run.sh at start.
    std::fprintf(file, "live_resolution=%s\n", v.live_resolution < 0 ? "auto"
                                                  : v.live_resolution ? "1" : "0");
}

float PresetScale(int preset) {
    static constexpr float scales[PresetCount] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f};
    return scales[std::clamp(preset, 0, PresetCount - 1)];
}

const char* PresetName(int preset) {
    static constexpr const char* names[PresetCount] = {"Native AA", "Quality", "Balanced",
                                                       "Performance", "Ultra Performance"};
    return names[std::clamp(preset, 0, PresetCount - 1)];
}

const char* UpscalerName(int upscaler) {
    static constexpr const char* names[UpscalerCount] = {"off", "fsr3", "fsr4", "fsr411", "taa", "dlss"};
    return names[std::clamp(upscaler, 0, UpscalerCount - 1)];
}

} // namespace SanctuarySettings
