/* C interface of the GPU library (gpu/): shadPS4's Liverpool/Vulkan video core,
 * GnmDriver, VideoOut and kernel event queues, adapted to the native loader. */
#ifndef SANCTUARYGPU_H
#define SANCTUARYGPU_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    const char *title;          /* window title */
    const char *serial;         /* CUSA id, names the pipeline cache */
    const char *user_dir;       /* pipeline cache/logs directory */
    uint32_t sdk_version;       /* from the eboot's procparam */
    uint32_t psf_attributes;    /* param.sfo ATTRIBUTE */
    int32_t width, height;      /* initial window size */
} SanctuaryGpuConfig;
/* Registers kernel event queues (needed with or without graphics). */
void exmbogpu_register_kernel(void);
/* Creates window, Vulkan device, presenter and GPU command processor. */
int exmbogpu_init(const SanctuaryGpuConfig *config);
/* Function for an imported NID ("NID#lib#mod"), or 0 when the GPU library does not provide it. */
uintptr_t exmbogpu_resolve(const char *scoped_nid);
/* Called first by the loader's SIGSEGV handler: 1 when a GPU page-tracking fault was handled. */
int exmbogpu_handle_fault(void *ucontext, void *address);
/* EXMBO_WRITE_LOG=1: prints the logged GPU-side writes to guest memory near the fault. */
void exmbogpu_dump_guest_writes(void *ucontext);
/* Keyboard text entry through the game window (IME dialog). begin returns 0 when
 * no window exists; poll returns 0 typing, 1 confirmed, 2 cancelled (UTF-8 text). */
int exmbogpu_text_input_begin(const char *initial_utf8, const char *prompt_utf8);
int exmbogpu_text_input_poll(char *out_utf8, uint64_t size);
/* A list for the player to choose from, drawn over the game (save list). images: a PNG path per
 * item drawn beside it (NULL array or entry: none). wait_release: 1 when the Circle/B (or
 * Esc/Backspace) that opened it is still held, so its queued press is not a cancel.
 * begin: 0 when no window exists. poll: -1 while open, -2 cancelled, else the chosen index. */
int exmbogpu_choice_begin(const char *title, const char *const *items, const char *const *images, int count, int focus, int wait_release);
int exmbogpu_choice_poll(void);
/* After begin: only this gamepad (SDL joystick id) and the keyboard answer the list, and the
 * game's input is not held while it is open (a joining player chooses; the others play on).
 * 0: any input, the game held (the default of every begin). */
void exmbogpu_choice_set_owner(uint32_t joystick_id);
/* Closes the list as cancelled (its owner's gamepad left). */
void exmbogpu_choice_end(void);
/* After text_input_begin: only this gamepad's Cross/Circle (and the keyboard) finish the text. */
void exmbogpu_text_input_set_owner(uint32_t joystick_id);
/* libScePngDec: PNG data decoded to RGBA8 rows `pitch` bytes apart in out (out_size bytes).
 * 1 with the size in width/height; 0 when the data is not a PNG or out is too small. */
int exmbogpu_png_decode(const void *png, uint64_t size, void *out, uint64_t out_size, uint32_t pitch,
                       uint32_t *width, uint32_t *height);
/* 1 while the in-game settings menu is open: the game's pad input is held neutral. */
int exmbogpu_overlay_captures_input(void);
/* Controller vibration strength set in the menu, 0 (off) to 100 (the game's own). */
int exmbogpu_vibration_percent(void);
/* The video decoder handed the game a picture: a cutscene is on screen (the presenter draws
 * black bars outside its 16:9 picture when the render resolution is not 16:9). */
void exmbogpu_movie_picture(void);
/* A battle's arrival phase started (the runtime saw the marker in the guest's own log). Opens a
 * bounded 5 s texture-cache diagnostics burst: which images were created, which pool/alias paths
 * dropped one after writing it back, and which readbacks were published, served or waited for.
 * Cheap: one atomic store; the guest may be in the menus, so it never waits for the GPU. */
void exmbogpu_note_battle_start(void);
/* Saves the game's next frame to the screenshots folder, as F12 does. */
void exmbogpu_request_screenshot(void);
/* A short message in the lower right corner for a few seconds (a trophy unlock). */
void exmbogpu_notice(const char *utf8);
/* Mouse movement in px that counts as one step of a stick prompt, set in the menu. */
int exmbogpu_mouse_prompt_distance(void);
/* The pause key (touchpad right) was pressed: it lets go of the mouse lock, or takes it back. */
void exmbogpu_mouse_pause_key(void);
/* 1 while the mouse points at a game menu the port can click: the mouse lock lets go and the
 * system cursor shows; 0 gives the mouse back to the game. */
void exmbogpu_menu_pointer(int on);
/* L2 aim with the mouse, set in the menu: 0 relative (follows movement), 1 absolute. */
int exmbogpu_mouse_aim_style(void);
/* L2 aim sensitivity in percent (10 to 200), set in the menu. */
int exmbogpu_mouse_aim_sensitivity(void);
/* Mouse left/right clicks as Cross/Circle while the port menu is closed: 1 ready, 0 the choice
 * is off, -1 ready but this click must be ignored (the window is not focused, or the click is
 * the one that gave it focus). */
int exmbogpu_mouse_click(void);
/* Number of symbols registered by the vendored libraries (diagnostics). */
unsigned exmbogpu_symbol_count(void);
/* Recomp plugins (saveserv-plugin's rp_loader): load them at boot, then tell them when the game
 * reads and finishes a save. save_dir is the folder that makes up the save (MBON's
 * <user>/savedata/<profile>/<title id>.memory). saves_released says the game does not hold its
 * saves any more (save data terminated, or the game is exiting): the plugins may sync both ways
 * again — without it the only both-way window is the few seconds before the game reads them at
 * boot. It is not called on a save directory's unmount: the folder a plugin is loaded for is the
 * one saves_loading named, and releasing another would point it at the wrong save. shutdown
 * finishes the last upload on a clean exit. */
void exmbogpu_plugins_start(void);
void exmbogpu_plugins_saves_loading(const char *save_dir);
void exmbogpu_plugins_saves_released(const char *save_dir);
void exmbogpu_plugins_saves_committed(void);
void exmbogpu_plugins_shutdown(int max_ms);
#ifdef __cplusplus
}
#endif
#endif
