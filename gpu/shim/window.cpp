// sanctuary: SDL3 window for the Vulkan swapchain (X11 or Wayland).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <SDL3/SDL.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include "sdl_window.h"
#include "window_title.h"
#include "sanctuary_overlay.h"
#include "sanctuary_graphics.h"
#include "sanctuary_settings.h"

namespace Frontend {

// sanctuary: set by the pause key (any thread), cleared by it or a click in the window.
static std::atomic<bool> mouse_paused{false};

void ToggleMousePause() {
    mouse_paused.store(!mouse_paused.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

// sanctuary: set by the pad code (any thread) while the mouse points at a game menu it knows how
// to click (src/runtime_menu_pointer.c): the mouse is let go and the system cursor shows.
static std::atomic<bool> menu_pointer{false};

void SetMenuPointer(bool on) {
    menu_pointer.store(on, std::memory_order_relaxed);
}

// sanctuary: the window's focus and the click that gave it focus. A click on an unfocused window
// is a focus click in the game too (SDL_GetMouseState reads the pointer even then), so it must not
// also press a game button: the window thread keeps it ignored until the buttons are released.
// One atomic, so a reader never sees "focused" before the focus click is suppressed.
enum ClickState : int { ClickUnfocused = 0, ClickReady = 1, ClickSuppressed = 2 };
static std::atomic<int> click_state{ClickUnfocused};

bool MouseClickReady() {
    return click_state.load(std::memory_order_relaxed) == ClickReady;
}

// sanctuary: the cursor follows the last input in a game without mouse control (EXMBO_MOUSE_FREE):
// a key or gamepad button hides it, the mouse brings it back.
static std::atomic<bool> mouse_active{false};

// sanctuary: EXMBO_MOUSE_FREE=1 (a game profile's) says the game has no mouse control: the window
// never takes the mouse, and the cursor follows the last input (its menus may still be clicked).
bool MouseFree() {
    static const bool free = [] {
        const char* value = std::getenv("EXMBO_MOUSE_FREE");
        return value && value[0] == '1';
    }();
    return free;
}

// sanctuary: a window opens at the render resolution chosen in the launcher (or the in-game menu); one too
// large for the screen's usable area (with room for the title bar) opens maximized, restoring to that
// size shrunk to fit. The picture is scaled to the window either way. True when shrunk.
static bool StartSize(s32& width, s32& height) {
    constexpr int title_room = 48;
    const std::vector<std::string> names = SanctuaryGraphics::ResolutionNames();
    const int index = std::clamp(SanctuarySettings::Get().render_resolution.load(), 0, int(names.size()) - 1);
    auto [w, h] = SanctuaryGraphics::ResolutionSize(names[index]);
    // SanctuaryPort: with FSR 1 a render resolution below 1080p opens a 1080p window, which FSR 1
    // upscales the picture to (borderless and fullscreen cover the screen either way).
    if (SanctuarySettings::Get().fsr1.load() && w < 1920) {
        h = h * 1920 / w;
        w = 1920;
    }
    double scale = 1.0;
    SDL_Rect usable{};
    if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable) && usable.w > 0 && usable.h > title_room) {
        scale = std::min({1.0, double(usable.w) / w, double(usable.h - title_room) / h});
    }
    width = std::max(320, int(w * scale));
    height = std::max(180, int(h * scale));
    return scale < 1.0;
}

WindowSDL::WindowSDL(s32 width_, s32 height_, const char* title) : width{width_}, height{height_} {
    // Gamepads are sampled by runtime_pad.c; their events are pumped here with the window's.
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        UNREACHABLE_MSG("Failed to initialize SDL video: {}", SDL_GetError());
    }
    const bool too_large = StartSize(width_, height_);
    // EXMBO_BACKGROUND_WINDOW=1 (test runs while the PC is in use): the window opens off-screen, is not
    // activated and cannot take the focus; screenshots (F12, pad file) still save the game's picture.
    const char* background_env = std::getenv("EXMBO_BACKGROUND_WINDOW");
    const bool background = background_env && background_env[0] == '1';
    if (background) {
        SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
        SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_RAISED, "0");
    }
    SDL_PropertiesID props = SDL_CreateProperties();
    const std::string window_title =
        WindowTitleWithInstance(title, std::getenv("EXMBO_INSTANCE_LABEL"));
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, window_title.c_str());
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, background ? -20000 : SDL_WINDOWPOS_CENTERED);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, background ? -20000 : SDL_WINDOWPOS_CENTERED);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FOCUSABLE_BOOLEAN, !background);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width_);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height_);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_MAXIMIZED_BOOLEAN, too_large && !background);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
    base_title = window_title;
    window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    ASSERT_MSG(window, "Failed to create window: {}", SDL_GetError());
    // sanctuary: the game's own icon (run.py converts sce_sys/icon0.png to BMP, SDL's built-in format).
    if (const char* icon_path = std::getenv("EXMBO_WINDOW_ICON")) {
        if (SDL_Surface* icon = SDL_LoadBMP(icon_path)) {
            SDL_SetWindowIcon(window, icon);
            SDL_DestroySurface(icon);
        }
    }
    click_state.store((SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) ? ClickReady : ClickUnfocused,
                      std::memory_order_relaxed);

    const char* driver = SDL_GetCurrentVideoDriver();
    const SDL_PropertiesID wp = SDL_GetWindowProperties(window);
#ifdef _WIN32
    if (driver && !std::strcmp(driver, "windows")) {
        window_info.type = WindowSystemType::Windows;
        window_info.render_surface = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    } else
#endif
    if (driver && !std::strcmp(driver, "x11")) {
        window_info.type = WindowSystemType::X11;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
        window_info.render_surface = reinterpret_cast<void*>(SDL_GetNumberProperty(wp, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    } else if (driver && !std::strcmp(driver, "wayland")) {
        window_info.type = WindowSystemType::Wayland;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
        window_info.render_surface = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
    } else {
        UNREACHABLE_MSG("Unsupported SDL video driver {}", driver ? driver : "(none)");
    }
    // sanctuary: EXMBO_FULLSCREEN=1 (older launchers) still asks for fullscreen.
    if (const char* fullscreen = std::getenv("EXMBO_FULLSCREEN"); fullscreen && fullscreen[0] == '1' &&
        SanctuarySettings::Get().display_mode == SanctuaryGraphics::Windowed) {
        SanctuarySettings::Get().display_mode = SanctuaryGraphics::Borderless;
    }
    ApplyDisplayMode(SanctuarySettings::Get().display_mode);
    // sanctuary: the game has no mouse; the in-game menu draws its own cursor (SanctuaryOverlay::SetOpen).
    SDL_HideCursor();
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    width = w;
    height = h;
    LOG_INFO(Frontend, "Window {}x{} on {}", w, h, driver);
}

// Windowed, borderless (desktop-sized, no mode change) or exclusive fullscreen at the desktop
// mode. Window thread only (SDL). The swapchain follows the size events.
void WindowSDL::ApplyDisplayMode(int mode) {
    display_mode = mode;
    if (mode == SanctuaryGraphics::Windowed) {
        SDL_SetWindowFullscreen(window, false);
    } else {
        const SDL_DisplayMode* desktop = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(window));
        const bool exclusive = mode == SanctuaryGraphics::Fullscreen && desktop;
        if (!SDL_SetWindowFullscreenMode(window, exclusive ? desktop : nullptr)) {
            LOG_WARNING(Frontend, "Fullscreen mode: {}", SDL_GetError());
        }
        SDL_SetWindowFullscreen(window, true);
    }
    SDL_SyncWindow(window);
    std::printf("Window: %s\n", SanctuaryGraphics::DisplayModeNames[mode]);
}

WindowSDL::~WindowSDL() {
    SDL_DestroyWindow(window);
}

void WindowSDL::BeginTextInput(const std::string& initial, const std::string& prompt) {
    std::scoped_lock lock{text_mutex};
    text = initial;
    text_prompt = prompt;
    text_state = 0;
    text_owner = 0;
    text_requested = true;
}

void WindowSDL::SetTextInputOwner(u32 joystick_id) {
    std::scoped_lock lock{text_mutex};
    text_owner = joystick_id;
}

int WindowSDL::PollTextInput(std::string& out) {
    std::scoped_lock lock{text_mutex};
    out = text;
    return text_state;
}

void WindowSDL::UpdateTextTitle() {
    const std::string title = text_active ? base_title + " \u2014 " + text_prompt + ": " + text + "_  (Enter = OK, Esc = cancel)"
                                          : base_title;
    SDL_SetWindowTitle(window, title.c_str());
    SanctuaryOverlay::SetTextEntry(text_active, text_prompt, text);
}

bool WindowSDL::PollEvents() {
    {
        std::scoped_lock lock{text_mutex};
        if (text_requested) { // SDL text input must be toggled from the window thread
            text_requested = false;
            text_active = true;
            SDL_StartTextInput(window);
            UpdateTextTitle();
        }
    }
    if (!text_active) {
        SanctuaryOverlay::UpdateTextInput(window);
    }
    if (const int mode = SanctuarySettings::Get().display_mode; mode != display_mode) {
        ApplyDisplayMode(mode);
    }
    SDL_Event event;
    bool button_down = false;
    // A pointer entering the window is not movement: the first motion event only records where it
    // is, so the cursor does not appear at start just because the mouse was already over the window.
    static float last_mouse_x = -1.0f, last_mouse_y = -1.0f;
    while (SDL_PollEvent(&event)) {
        // The cursor follows the last input in a game the window never locks the mouse for: any
        // key or pad button (and a real stick push) hides it, the mouse brings it back.
        switch (event.type) {
        case SDL_EVENT_MOUSE_MOTION: {
            const bool moved = event.motion.xrel != 0 || event.motion.yrel != 0 ||
                               (last_mouse_x >= 0 && (event.motion.x != last_mouse_x || event.motion.y != last_mouse_y));
            last_mouse_x = event.motion.x;
            last_mouse_y = event.motion.y;
            if (moved) mouse_active.store(true, std::memory_order_relaxed);
            break;
        }
        case SDL_EVENT_MOUSE_WHEEL:
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            mouse_active.store(true, std::memory_order_relaxed);
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) button_down = true;
            break;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            mouse_active.store(false, std::memory_order_relaxed);
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            if ((event.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || event.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY ||
                 event.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHTX || event.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHTY) &&
                (event.gaxis.value > 16000 || event.gaxis.value < -16000)) {
                mouse_active.store(false, std::memory_order_relaxed);
            }
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            click_state.store(ClickSuppressed, std::memory_order_relaxed);
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            click_state.store(ClickUnfocused, std::memory_order_relaxed);
            break;
        default:
            break;
        }
        if (text_active && (event.type == SDL_EVENT_TEXT_INPUT || event.type == SDL_EVENT_KEY_DOWN)) {
            std::scoped_lock lock{text_mutex};
            if (event.type == SDL_EVENT_TEXT_INPUT) {
                text += event.text.text;
            } else if (event.key.key == SDLK_BACKSPACE && !text.empty()) {
                size_t cut = text.size() - 1; // drop one UTF-8 code point
                while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
                text.erase(cut);
            } else if (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER || event.key.key == SDLK_ESCAPE) {
                text_state = event.key.key == SDLK_ESCAPE ? 2 : 1;
                text_active = false;
                SDL_StopTextInput(window);
            }
            UpdateTextTitle();
            continue;
        }
        // The controller finishes the text dialog too: Cross (A) accepts, Circle (B) cancels.
        if (text_active && event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
            (event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ||
             event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST)) {
            std::scoped_lock lock{text_mutex};
            if (text_owner && event.gbutton.which != text_owner) {
                continue; // a joining player names their profile: other pads do not answer
            }
            text_state = event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ? 1 : 2;
            text_active = false;
            SDL_StopTextInput(window);
            UpdateTextTitle();
            continue;
        }
        if (SanctuaryOverlay::HandleEvent(event)) {
            continue;
        }
        switch (event.type) {
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_RESIZED: {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(window, &w, &h);
            width = w;
            height = h;
            break;
        }
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            is_open = false;
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            mouse_paused = false; // a click in the window takes the mouse back
            break;
        default:
            break;
        }
    }
    // A click that just gave the window focus is not a game press: it stays ignored until the
    // buttons are released (a focus change without a click is not suppressed).
    const SDL_MouseButtonFlags buttons = SDL_GetMouseState(NULL, NULL);
    const SDL_MouseButtonFlags button_mask = SDL_BUTTON_LMASK | SDL_BUTTON_RMASK | SDL_BUTTON_MMASK |
                                             SDL_BUTTON_X1MASK | SDL_BUTTON_X2MASK;
    if (!(buttons & button_mask) && !button_down && click_state.load(std::memory_order_relaxed) == ClickSuppressed) {
        click_state.store(ClickReady, std::memory_order_relaxed);
    }
    // sanctuary: while the game has the mouse it stays in the window (relative mode: hidden, no edges,
    // so a click cannot land on another monitor); the menu, the save list, a text dialog,
    // another window or the game's pause menu (the pause key) get it back. Taken back, it starts
    // at the window's centre; let go by the pause key, the system cursor shows. A game without
    // mouse control (EXMBO_MOUSE_FREE) starts with the cursor hidden: it follows the last input.
    const bool paused = mouse_paused.load(std::memory_order_relaxed) || menu_pointer.load(std::memory_order_relaxed);
    const bool lock = !MouseFree() && SanctuarySettings::Get().mouse_lock.load(std::memory_order_relaxed) && !text_active && !paused &&
                      !SanctuaryOverlay::CapturesInput() && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS);
    if (lock != mouse_locked) {
        if (lock) SDL_WarpMouseInWindow(window, width / 2.0f, height / 2.0f);
        if (SDL_SetWindowRelativeMouseMode(window, lock)) mouse_locked = lock;
    }
    const bool show = MouseFree()
                          ? (SanctuaryOverlay::CapturesInput() || mouse_paused.load(std::memory_order_relaxed) ||
                             mouse_active.load(std::memory_order_relaxed))
                          : (paused && !mouse_locked);
    if (show != cursor_shown) {
        show ? SDL_ShowCursor() : SDL_HideCursor();
        cursor_shown = show;
    }
    return is_open;
}

} // namespace Frontend
