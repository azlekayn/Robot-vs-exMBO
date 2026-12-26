/* libScePad on SDL3 gamepads, with a keyboard fallback. SDL events are pumped
 * by the window thread (gpu/shim/window.cpp); here state is only sampled.
 *
 * Default keyboard layout (EXMBO_KEY_MAP changes the buttons, see apply_button_map):
 *   WASD left stick, arrow keys right stick, J Cross, K Circle,
 *   I Square, O Triangle, [ L1, P R1, ; L2, L R2, Z L3, C R3,
 *   Enter Options, Tab left touchpad (photo mode), Right Shift right touchpad (pause menu).
 *   The d-pad has no default keys; IJKL is now used for attacks.
 * EXMBO_KEY_MAP also takes the mouse: Mouse Left, Mouse Right, Mouse Middle, Mouse Back,
 * Mouse Forward, Wheel Up and Wheel Down (see mouse_names). */
#define _GNU_SOURCE
#include "runtime.h"
#include "input_policy.h"
#include "gpu/exmbogpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <math.h>
#include <SDL3/SDL.h>
#include <sys/stat.h>

#define ERR_INVALID_ARG ((int32_t)0x80920001)
#define ERR_INVALID_HANDLE ((int32_t)0x80920003)
#define ERR_ALREADY_OPENED ((int32_t)0x80920004)
#define ERR_NOT_INITIALIZED ((int32_t)0x80920005)
#define PAD_HANDLE 1
/* Users 2..MAX_PLAYERS are local co-op players on further gamepads; user N's handle is N. */
#define MAX_PLAYERS 4

enum {
    BTN_L3=0x2, BTN_R3=0x4, BTN_OPTIONS=0x8, BTN_UP=0x10, BTN_RIGHT=0x20, BTN_DOWN=0x40, BTN_LEFT=0x80,
    BTN_L2=0x100, BTN_R2=0x200, BTN_L1=0x400, BTN_R1=0x800, BTN_TRIANGLE=0x1000, BTN_CIRCLE=0x2000,
    BTN_CROSS=0x4000, BTN_SQUARE=0x8000, BTN_TOUCHPAD=0x100000,
    /* Host-only sources, never shown to the game: a click on one side of the touchpad from a
     * button or key without a touch surface (play_click turns them into a touch and a click). */
    CLICK_LEFT=0x40000000, CLICK_RIGHT=0x80000000,
};
typedef struct { uint16_t x, y; uint8_t id, reserve[3]; } PadTouch;
typedef struct {
    uint32_t buttons;
    uint8_t left_x, left_y, right_x, right_y;
    uint8_t l2, r2, analog_padding[2];
    float orientation[4], acceleration[3], angular_velocity[3];
    uint8_t touch_count, touch_reserve[3];
    uint32_t touch_held_time;
    PadTouch touches[2];
    uint8_t connected, pad0[3];
    uint64_t timestamp;
    uint8_t extension[16];
    uint8_t connected_count, reserve[2], unique_length, unique[12];
} PadData;
typedef struct {
    float pixel_density; uint16_t resolution_x, resolution_y;
    uint8_t dead_zone_left, dead_zone_right, connection_type, connected_count;
    uint8_t connected, pad[3];
    int32_t device_class;
    uint8_t reserve[8];
} ControllerInfo;
_Static_assert(sizeof(PadData)==120,"OrbisPadData layout");
_Static_assert(sizeof(PadTouch)==8,"OrbisPadTouch layout");
_Static_assert(__builtin_offsetof(PadData,touches)==60,"OrbisPadData touch offset");
_Static_assert(__builtin_offsetof(PadData,timestamp)==80,"OrbisPadData timestamp offset");
_Static_assert(sizeof(ControllerInfo)==28,"OrbisPadControllerInformation layout");

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int initialized, opened_user[MAX_PLAYERS+1], sdl_ready;
static SDL_Gamepad *gamepad, *extra_pad[MAX_PLAYERS+1]; /* [2..MAX_PLAYERS] */
/* Further gamepads waiting for a button press to join (refresh_extra_pads). */
#define MAX_CANDIDATES 8
#define MIRROR_WINDOW_US 250000u
static SDL_Gamepad *candidate[MAX_CANDIDATES];
static uint32_t pending_mask[MAX_CANDIDATES]; /* buttons pressed on the candidate since pending_since */
static uint64_t pending_since[MAX_CANDIDATES];
static uint32_t ignored_mask[MAX_CANDIDATES]; /* held when it left its seat: not a press until released */
/* Seat 1 whose profile is chosen in the game ("ask", runtime_profiles.c): no gamepad is player 1
 * until one presses a button; the first press, on a gamepad or the keyboard, takes seat 1 and
 * shows its list. The game hears nothing from player 1 meanwhile, so it reads no save before. */
static int player1_pressed, player1_release; /* release: the cancelling press must end first */
/* EXMBO_PAD_INDEX=n picks the nth pad SDL reports (0-based) for player 1, instead of taking the
 * first one and offering the others to local co-op. Several games on one PC each need their own
 * controller; without this every process took the first pad. Unset (-1) keeps the old behaviour,
 * including the launcher's "press a button" profile seat and further-gamepad co-op seats. */
static int pad_index_env(void) {
    static int value=-2;
    if (value==-2) {
        const char *e=getenv("EXMBO_PAD_INDEX");
        value=-1;
        if (e && *e) {
            char *end=NULL;
            const long parsed=strtol(e,&end,10);
            if (end && *end==0 && parsed>=0 && parsed<64) value=(int)parsed;
            else printf("Runtime: EXMBO_PAD_INDEX='%s' is not a pad index (0..63); using the first gamepad\n",e);
        }
    }
    return value;
}
static int seat_one_waits(void) { return pad_index_env()<0 && !runtime_profile_seat_ready(1); }
static uint32_t pressed_buttons(SDL_Gamepad *g);
static void log_pad_inventory(void);
/* A gamepad took seat `user`: the profile module looks up the profile the launcher gave it, by
 * serial, device path or model (guid). Called under lock. */
static void seat_taken(int user, SDL_Gamepad *g) {
    char guid[33]="";
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(SDL_GetGamepadID(g)),guid,(int)sizeof(guid));
    runtime_profile_device(user,SDL_GetGamepadSerial(g),SDL_GetGamepadPath(g),guid);
}
static uint64_t first_down_us[32];            /* when each button was last seen down on player 1's pad */
static size_t reads;
static uint8_t connected_count;

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000u+(uint64_t)t.tv_nsec/1000u; }
static uint8_t axis(int16_t v) { int x=(v+32768)>>8; return (uint8_t)(x<0 ? 0 : x>255 ? 255 : x); }
static uint8_t trigger(int16_t v) { int x=v>>7; return (uint8_t)(x<0 ? 0 : x>255 ? 255 : x); }

/* The launcher sends EXMBO_DEADZONE_LEFT/RIGHT (percent, 0 = the game's own stick). The pad
 * applies it before the game reads the axes and reports the same value in ControllerInformation;
 * until now it was sent but never read, so a drifting stick (the Flydigi Hall sticks in
 * particular) reached the game's menus raw and could repeat left/right on a SpinEdit. */
static int deadzone_percent(int right) {
    static int values[2]={-1,-1};
    if (values[right]<0) {
        const char *name=right ? "EXMBO_DEADZONE_RIGHT" : "EXMBO_DEADZONE_LEFT";
        const int value=exmbo_parse_deadzone(getenv(name));
        values[right]=value<0 ? 0 : value;
        if (value<0)
            printf("Runtime: %s is not a dead zone (0..%d); the game's own stick is used\n",
                   name,EXMBO_STICK_MAX_DEADZONE);
        else if (value)
            printf("Runtime: %s stick dead zone %d%%\n",right ? "right" : "left",value);
    }
    return values[right];
}
/* State of the two dead zones and the two digital triggers, per player (a co-op pad must not
 * reset player 1's hysteresis), kept across samples. */
static bool stick_deadzone_state[MAX_PLAYERS+1][2], trigger_digital_state[MAX_PLAYERS+1][2];
static uint16_t touch_axis(float v, int max) {
    return (uint16_t)(v<=0.0f ? 0 : v>=1.0f ? max : (int)(v*max+0.5f));
}

/* A click without a touch surface (Back/View, Tab, Backspace, the pad file) is played like a
 * finger: the touch is reported CLICK_LEAD_US before the button, the button stays at least
 * CLICK_HOLD_US, and the touch lingers CLICK_TAIL_US after the release. Games may act on
 * the release of a click with the finger still down, and ignore a touch that comes and goes
 * with the button. The side is chosen when the click starts and kept: the
 * right source with L1 held is a left click (photo mode on pads without a touchpad). */
enum { CLICK_LEAD_US=50000, CLICK_HOLD_US=50000, CLICK_TAIL_US=100000 };
static struct { int side; uint64_t pressed, released; } click={-1,0,0};
static void play_click(PadData *d) {
    const uint64_t now=d->timestamp;
    uint32_t sources=d->buttons & (CLICK_LEFT|CLICK_RIGHT);
    d->buttons&=~(CLICK_LEFT|CLICK_RIGHT);
    if ((d->buttons & BTN_TOUCHPAD) && !d->touch_count) { /* a replay, or a pad without fingers */
        d->buttons&=~BTN_TOUCHPAD;
        sources|=CLICK_LEFT;
    }
    const int side=(sources & CLICK_LEFT) ? 0 : (sources & CLICK_RIGHT) ? !(d->buttons & BTN_L1) : -1;
    if (side>=0 && (click.side<0 || click.released)) { click.side=side; click.pressed=now; click.released=0; }
    else if (side<0 && click.side>=0 && !click.released) click.released=now;
    if (click.side<0) return;
    const uint64_t down=click.pressed+CLICK_LEAD_US;
    uint64_t up=down+CLICK_HOLD_US;
    if (!click.released) up=UINT64_MAX;
    else if (click.released>up) up=click.released;
    if (now>=up && now-up>=CLICK_TAIL_US) { click.side=-1; return; }
    if (d->touch_count<2) {
        d->touches[d->touch_count]=(PadTouch){.x=click.side ? 1440 : 480,.y=471,.id=d->touch_count};
        ++d->touch_count;
    }
    if (now>=down && now<up) d->buttons|=BTN_TOUCHPAD;
}

/* Opens the first gamepad SDL knows about; called under lock. */
static SDL_Gamepad *current_gamepad(void) {
    if (!sdl_ready) sdl_ready = SDL_WasInit(SDL_INIT_GAMEPAD) ? 1 : SDL_InitSubSystem(SDL_INIT_GAMEPAD) ? 1 : -1;
    if (sdl_ready<0) return NULL;
    log_pad_inventory();
    /* EXMBO_VIRTUAL_PAD=1 (development): an SDL virtual gamepad, so scripted runs take the
     * game's path for a connected controller (GitHub #14 was on a Steam Deck's own controller). */
    static int virtual_pad;
    if (!virtual_pad) {
        const char *v=getenv("EXMBO_VIRTUAL_PAD");
        virtual_pad=-1;
        if (v && v[0]=='1') {
            SDL_VirtualJoystickDesc desc;
            SDL_INIT_INTERFACE(&desc);
            desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;
            desc.naxes=SDL_GAMEPAD_AXIS_COUNT;
            desc.nbuttons=SDL_GAMEPAD_BUTTON_COUNT;
            desc.name="Robot vs exMBO virtual gamepad";
            virtual_pad=SDL_AttachVirtualJoystick(&desc) ? 1 : -1;
            printf("Runtime: virtual gamepad %s\n", virtual_pad>0 ? "attached" : SDL_GetError());
        }
    }
    if (gamepad && !SDL_GamepadConnected(gamepad)) {
        printf("Runtime: gamepad of player 1 disconnected\n");
        SDL_CloseGamepad(gamepad); gamepad=NULL;
    }
    if (!gamepad) {
        const int want=pad_index_env();
        if (want>=0) {
            /* Multi-instance: this process owns exactly the pad at index `want`. It does not take
             * another pad and does not offer the rest to local co-op. */
            int count=0;
            SDL_JoystickID *ids=SDL_GetGamepads(&count);
            if (ids && want<count) gamepad=SDL_OpenGamepad(ids[want]);
            if (gamepad) {
                ++connected_count; player1_pressed=1;
                printf("Runtime: gamepad index %d (EXMBO_PAD_INDEX), player 1: %s\n",
                       want,SDL_GetGamepadName(gamepad));
            } else {
                printf("Runtime: EXMBO_PAD_INDEX=%d, but %d gamepad(s) are present; player 1 uses the keyboard\n",
                       want,count);
            }
            SDL_free(ids);
            return gamepad;
        }
    }
    if (!gamepad && seat_one_waits()) {
        /* The first gamepad no other player holds to press a button is player 1's. */
        int count=0;
        SDL_JoystickID *ids=SDL_GetGamepads(&count);
        for (int i=0;ids && i<count;++i) {
            int held=0;
            for (int u=2;u<=MAX_PLAYERS && !held;++u) held=extra_pad[u] && SDL_GetGamepadID(extra_pad[u])==ids[i];
            for (int c=0;c<MAX_CANDIDATES && !held;++c) held=candidate[c] && SDL_GetGamepadID(candidate[c])==ids[i];
            for (int c=0;c<MAX_CANDIDATES && !held;++c)
                if (!candidate[c] && (candidate[c]=SDL_OpenGamepad(ids[i]))) { pending_mask[c]=0; ignored_mask[c]=0; held=1; }
        }
        SDL_free(ids);
        for (int c=0;c<MAX_CANDIDATES && !gamepad;++c) {
            if (!candidate[c]) continue;
            const uint32_t held=pressed_buttons(candidate[c]);
            ignored_mask[c]&=held;
            if (!(held & ~ignored_mask[c])) continue;
            gamepad=candidate[c]; candidate[c]=NULL; pending_mask[c]=0;
            ++connected_count; player1_pressed=1;
            printf("Runtime: gamepad pressed first, player 1: %s\n",SDL_GetGamepadName(gamepad));
            seat_taken(1,gamepad);
        }
        return gamepad;
    }
    if (!gamepad) {
        /* Player 1 takes the first gamepad no other player holds. Taking any gamepad, a player 1
         * whose controller dropped (Bluetooth) took player 2's: one controller then drove both
         * players, and player 1's own controller came back as player 3. Now player 1 waits on the
         * keyboard and its controller, once back, is player 1's again. */
        int count=0;
        SDL_JoystickID *ids=SDL_GetGamepads(&count);
        for (int i=0;ids && i<count && !gamepad;++i) {
            int held=0;
            for (int u=2;u<=MAX_PLAYERS && !held;++u) held=extra_pad[u] && SDL_GetGamepadID(extra_pad[u])==ids[i];
            for (int c=0;c<MAX_CANDIDATES && !held;++c) held=candidate[c] && SDL_GetGamepadID(candidate[c])==ids[i] && pending_mask[c];
            if (held) continue;
            for (int c=0;c<MAX_CANDIDATES;++c)
                if (candidate[c] && SDL_GetGamepadID(candidate[c])==ids[i]) { SDL_CloseGamepad(candidate[c]); candidate[c]=NULL; pending_mask[c]=0; }
            gamepad=SDL_OpenGamepad(ids[i]);
            if (gamepad) { ++connected_count; printf("Runtime: gamepad connected: %s\n",SDL_GetGamepadName(gamepad)); }
        }
        SDL_free(ids);
    }
    return gamepad;
}
/* Local co-op seats. A further gamepad is only a candidate until a button is pressed on it: then it
 * takes the lowest free player after player 1's and keeps it until it disconnects ("press a
 * button to join", GitHub #20). Devices that never press a button stay out: the motion-sensor
 * device a DualSense adds on Linux, whose axes always move, took player 2 before, which then
 * "moved by itself" while the real second pad went to player 3. A candidate whose pressed
 * buttons are all pressed on player 1's pad too is a mirror of it (a Steam Input copy of the same
 * controller) and does not join. The copy can lag the real pad by a few milliseconds either way
 * (0.5.0 compared the same instant, and player 1's own physical pad still took player 2, which then
 * "moved by itself", #20): a press only decides after MIRROR_WINDOW_US, and a button player 1
 * pressed within that window before or after it counts as player 1's. Called under lock. */
static uint32_t pressed_buttons(SDL_Gamepad *g) {
    uint32_t mask=0;
    for (int b=0;b<SDL_GAMEPAD_BUTTON_COUNT && b<32;++b)
        if (SDL_GetGamepadButton(g,(SDL_GamepadButton)b)) mask|=1u<<b;
    return mask;
}
static int seated(SDL_JoystickID id, SDL_Gamepad *first) {
    if (first && SDL_GetGamepadID(first)==id) return 1;
    for (int u=2;u<=MAX_PLAYERS;++u) if (extra_pad[u] && SDL_GetGamepadID(extra_pad[u])==id) return 1;
    return 0;
}
static void refresh_extra_pads(void) {
    SDL_Gamepad *first=current_gamepad();
    for (int u=2;u<=MAX_PLAYERS;++u)
        if (extra_pad[u] && !SDL_GamepadConnected(extra_pad[u])) {
            printf("Runtime: gamepad of player %d disconnected\n",u);
            SDL_CloseGamepad(extra_pad[u]); extra_pad[u]=NULL;
            runtime_profile_seat_left(u);
        }
    for (int c=0;c<MAX_CANDIDATES;++c)
        if (candidate[c] && (!SDL_GamepadConnected(candidate[c]) || seated(SDL_GetGamepadID(candidate[c]),first))) {
            if (!SDL_GamepadConnected(candidate[c])) SDL_CloseGamepad(candidate[c]);
            candidate[c]=NULL; pending_mask[c]=0;
        }
    /* A multi-instance process owns one pad only (EXMBO_PAD_INDEX): the others belong to the
     * other games, so they are never candidates for local co-op here. */
    if (pad_index_env()>=0) return;
    if (!first) return;
    int count=0;
    SDL_JoystickID *ids=SDL_GetGamepads(&count);
    for (int i=0;ids && i<count;++i) {
        if (seated(ids[i],first)) continue;
        int known=0;
        for (int c=0;c<MAX_CANDIDATES && !known;++c) known=candidate[c] && SDL_GetGamepadID(candidate[c])==ids[i];
        for (int c=0;c<MAX_CANDIDATES && !known;++c)
            if (!candidate[c] && (candidate[c]=SDL_OpenGamepad(ids[i]))) {
                printf("Runtime: gamepad found: %s, %04x:%04x (press a button on it to join)\n",
                       SDL_GetGamepadName(candidate[c]),SDL_GetGamepadVendor(candidate[c]),SDL_GetGamepadProduct(candidate[c]));
                pending_mask[c]=0; ignored_mask[c]=0; known=1;
            }
    }
    SDL_free(ids);
    const uint64_t now=now_us();
    const uint32_t first_buttons=pressed_buttons(first);
    for (int b=0;b<32;++b) if (first_buttons & (1u<<b)) first_down_us[b]=now;
    for (int c=0;c<MAX_CANDIDATES;++c) {
        if (!candidate[c]) continue;
        const uint32_t held=pressed_buttons(candidate[c]);
        ignored_mask[c]&=held;
        const uint32_t pressed=held & ~ignored_mask[c];
        if (pressed & ~pending_mask[c]) {
            if (!pending_mask[c]) pending_since[c]=now;
            pending_mask[c]|=pressed;
        }
        if (!pending_mask[c] || now-pending_since[c]<MIRROR_WINDOW_US) continue;
        /* Its own buttons: those player 1 did not press from a window before the press until now. */
        uint32_t own=0;
        for (int b=0;b<32;++b)
            if ((pending_mask[c] & (1u<<b)) && first_down_us[b]+MIRROR_WINDOW_US<pending_since[c]) own|=1u<<b;
        if (!own && pending_mask[c]) printf("Runtime: gamepad %s pressed what player 1 pressed: a copy of player 1's, not joining\n",
                                            SDL_GetGamepadName(candidate[c]));
        pending_mask[c]=0;
        if (!own) continue;
        for (int u=2;u<=MAX_PLAYERS;++u) {
            if (extra_pad[u]) continue;
            extra_pad[u]=candidate[c]; candidate[c]=NULL;
            printf("Runtime: gamepad joined as player %d: %s, %04x:%04x\n",u,SDL_GetGamepadName(extra_pad[u]),
                   SDL_GetGamepadVendor(extra_pad[u]),SDL_GetGamepadProduct(extra_pad[u]));
            seat_taken(u,extra_pad[u]);
            break;
        }
    }
}
static SDL_Gamepad *extra_gamepad(int user) { refresh_extra_pads(); return extra_pad[user]; }
/* Button sources: a host button or key and the PS4 button it presses. The defaults below can be
 * changed per PS4 button with EXMBO_PAD_MAP (gamepad) and EXMBO_KEY_MAP (keyboard), e.g.
 * EXMBO_KEY_MAP="cross=Q,square=Left Shift" or EXMBO_PAD_MAP="cross=b,circle=a": comma-separated
 * <ps4 button>=<SDL key or gamepad button name>. A mapped PS4 button loses its default sources;
 * <ps4 button>=None leaves it without any.
 * touchpad_left (alias touchpad) and touchpad_right are the two sides of the touchpad click:
 * photo mode and the pause menu. Back/View (Share on a DualSense) is the right click, and with
 * L1 held the left one. Sticks, triggers, the real touchpad click and the overlay shortcuts are
 * not remapped. */
static const struct { const char *name; uint32_t ps; } ps_names[]={
    {"cross",BTN_CROSS}, {"circle",BTN_CIRCLE}, {"square",BTN_SQUARE}, {"triangle",BTN_TRIANGLE},
    {"l1",BTN_L1}, {"r1",BTN_R1}, {"l2",BTN_L2}, {"r2",BTN_R2}, {"l3",BTN_L3}, {"r3",BTN_R3},
    {"options",BTN_OPTIONS}, {"touchpad",CLICK_LEFT}, {"touchpad_left",CLICK_LEFT}, {"touchpad_right",CLICK_RIGHT},
    {"up",BTN_UP}, {"down",BTN_DOWN}, {"left",BTN_LEFT}, {"right",BTN_RIGHT},
};
typedef struct { int source; uint32_t ps; } ButtonSource;
typedef struct { ButtonSource entries[48]; size_t count; } ButtonMap;
static ButtonMap pad_map={{
    {SDL_GAMEPAD_BUTTON_SOUTH,BTN_CROSS}, {SDL_GAMEPAD_BUTTON_EAST,BTN_CIRCLE},
    {SDL_GAMEPAD_BUTTON_WEST,BTN_SQUARE}, {SDL_GAMEPAD_BUTTON_NORTH,BTN_TRIANGLE},
    {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,BTN_L1}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,BTN_R1},
    {SDL_GAMEPAD_BUTTON_LEFT_STICK,BTN_L3}, {SDL_GAMEPAD_BUTTON_RIGHT_STICK,BTN_R3},
    {SDL_GAMEPAD_BUTTON_START,BTN_OPTIONS}, {SDL_GAMEPAD_BUTTON_BACK,CLICK_RIGHT},
    {SDL_GAMEPAD_BUTTON_TOUCHPAD,BTN_TOUCHPAD},
    {SDL_GAMEPAD_BUTTON_DPAD_UP,BTN_UP}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN,BTN_DOWN},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT,BTN_LEFT}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT,BTN_RIGHT},
},15};
static ButtonMap key_map={{
    {SDL_SCANCODE_J,BTN_CROSS}, {SDL_SCANCODE_K,BTN_CIRCLE}, {SDL_SCANCODE_I,BTN_SQUARE},
    {SDL_SCANCODE_O,BTN_TRIANGLE}, {SDL_SCANCODE_LEFTBRACKET,BTN_L1}, {SDL_SCANCODE_P,BTN_R1},
    {SDL_SCANCODE_SEMICOLON,BTN_L2}, {SDL_SCANCODE_L,BTN_R2}, {SDL_SCANCODE_Z,BTN_L3}, {SDL_SCANCODE_C,BTN_R3},
    {SDL_SCANCODE_RETURN,BTN_OPTIONS}, {SDL_SCANCODE_TAB,CLICK_LEFT}, {SDL_SCANCODE_RSHIFT,CLICK_RIGHT},
},13};

static char *trim(char *text) {
    while (*text==' ' || *text=='\t') ++text;
    char *end=text+strlen(text);
    while (end>text && (end[-1]==' ' || end[-1]=='\t' || end[-1]=='\r' || end[-1]=='\n')) *--end=0;
    return text;
}

/* Mouse sources of the keyboard map, numbered above every SDL scancode. Buttons are sampled like
 * keys; the wheel has no held state, so each notch becomes a short press (WHEEL_PRESS_US down,
 * then WHEEL_GAP_US up) that the game sees across several reads. */
enum { MOUSE_LEFT=0x10000, MOUSE_RIGHT, MOUSE_MIDDLE, MOUSE_BACK, MOUSE_FORWARD, WHEEL_UP, WHEEL_DOWN };
enum { WHEEL_PRESS_US=60000, WHEEL_GAP_US=40000, WHEEL_MAX_PENDING=4 };
static const struct { const char *name; int source; } mouse_names[]={
    {"Mouse Left",MOUSE_LEFT}, {"Mouse Right",MOUSE_RIGHT}, {"Mouse Middle",MOUSE_MIDDLE},
    {"Mouse Back",MOUSE_BACK}, {"Mouse Forward",MOUSE_FORWARD}, {"Wheel Up",WHEEL_UP}, {"Wheel Down",WHEEL_DOWN},
};
static int mouse_source(const char *name) {
    for (size_t i=0;i<sizeof(mouse_names)/sizeof(*mouse_names);++i)
        if (!SDL_strcasecmp(name,mouse_names[i].name)) return mouse_names[i].source;
    return 0;
}

static SDL_AtomicInt wheel_ticks[2]; /* notches not yet played: 0 up, 1 down */
static struct { int phase; uint64_t until; } wheel_pulse[2]; /* phase 0 idle, 1 pressed, 2 gap */
static SDL_AtomicInt mouse_motion[2]; /* x, y moved since the last read, in 1/16 px (stick prompts) */
static SDL_AtomicInt menu_motion;     /* distance moved since the last read, in 1/16 px (menu pointer) */
static SDL_AtomicInt menu_wheel;      /* wheel notches since the last read, up positive (menu pointer) */
/* Runs on the window thread for every queued event (SDL_AddEventWatch). */
static bool SDLCALL mouse_watch(void *userdata, SDL_Event *event) {
    (void)userdata;
    if (event->type==SDL_EVENT_MOUSE_MOTION) {
        SDL_AddAtomicInt(&mouse_motion[0],(int)(event->motion.xrel*16.0f));
        SDL_AddAtomicInt(&mouse_motion[1],(int)(event->motion.yrel*16.0f));
        SDL_AddAtomicInt(&menu_motion,(int)((SDL_fabsf(event->motion.xrel)+SDL_fabsf(event->motion.yrel))*16.0f));
        return true;
    }
    if (event->type!=SDL_EVENT_MOUSE_WHEEL) return true;
    int steps=event->wheel.integer_y;
    if (event->wheel.direction==SDL_MOUSEWHEEL_FLIPPED) steps=-steps;
    SDL_AddAtomicInt(&menu_wheel,steps);
    SDL_AtomicInt *ticks=&wheel_ticks[steps<0];
    for (int n=steps<0 ? -steps : steps; n>0 && SDL_GetAtomicInt(ticks)<WHEEL_MAX_PENDING; --n) SDL_AddAtomicInt(ticks,1);
    return true;
}
static void watch_wheel(void) {
    static bool watching;
    if (watching || !SDL_WasInit(SDL_INIT_VIDEO)) return;
    watching=SDL_AddEventWatch(mouse_watch,NULL);
}
static void drop_wheel(void) {
    for (int dir=0;dir<2;++dir) {
        SDL_SetAtomicInt(&wheel_ticks[dir],0); wheel_pulse[dir].phase=0;
        SDL_SetAtomicInt(&mouse_motion[dir],0);
    }
}
/* Whether the wheel's direction `dir` is held at `now`; call once per read for each direction. */
static bool wheel_held(int dir, uint64_t now) {
    if (wheel_pulse[dir].phase==1 && now>=wheel_pulse[dir].until) {
        wheel_pulse[dir].phase=2; wheel_pulse[dir].until=now+WHEEL_GAP_US;
    }
    if (wheel_pulse[dir].phase==2 && now>=wheel_pulse[dir].until) wheel_pulse[dir].phase=0;
    if (wheel_pulse[dir].phase==0 && SDL_GetAtomicInt(&wheel_ticks[dir])>0) {
        SDL_AddAtomicInt(&wheel_ticks[dir],-1);
        wheel_pulse[dir].phase=1; wheel_pulse[dir].until=now+WHEEL_PRESS_US;
    }
    return wheel_pulse[dir].phase==1;
}
/* Whether a keyboard-map source (a scancode or a mouse source) is down. */
static bool source_down(int source, const bool *keys, SDL_MouseButtonFlags mouse, const bool wheel[2]) {
    switch (source) {
    case MOUSE_LEFT: return mouse & SDL_BUTTON_LMASK;
    case MOUSE_RIGHT: return mouse & SDL_BUTTON_RMASK;
    case MOUSE_MIDDLE: return mouse & SDL_BUTTON_MMASK;
    case MOUSE_BACK: return mouse & SDL_BUTTON_X1MASK;
    case MOUSE_FORWARD: return mouse & SDL_BUTTON_X2MASK;
    case WHEEL_UP: return wheel[0];
    case WHEEL_DOWN: return wheel[1];
    default: return source>0 && source<SDL_SCANCODE_COUNT && keys[source];
    }
}

/* ---------------------------------------------------------------- edge log ---
 * EXMBO_INPUT_EDGE_LOG=1 is an opt-in reproduction aid: it prints to stdout, once, when a
 * non-player source changes (the mouse, the wheel, the menu pointer) or a stick direction turns
 * out to be drift, so a selector that moves on its own can be traced to one source. It is off by
 * default and the per-edge lines never record a player's pad buttons or keyboard presses: those
 * are only counted in the exit summary. */
static int edge_log_on(void) {
    static int on=-1;
    if (on<0) { const char *e=getenv("EXMBO_INPUT_EDGE_LOG"); on=e && e[0]=='1'; }
    return on;
}
enum { EDGE_PAD, EDGE_STICK, EDGE_KEY, EDGE_MOUSE, EDGE_WHEEL, EDGE_MENU, EDGE_INJECT, EDGE_SOURCES };
static const char *const edge_source_names[EDGE_SOURCES]={"pad","stick","key","mouse","wheel","menu","inject"};
static uint32_t edge_prev[EDGE_SOURCES];
static unsigned edge_counts[EDGE_SOURCES][32];
static uint64_t edge_start_us;
static unsigned edge_device; /* SDL instance id of player 1's pad, 0 when the keyboard is player 1 */
static const char *edge_bit_name(uint32_t bit) {
    switch (bit) {
    case BTN_L3: return "l3";
    case BTN_R3: return "r3";
    case BTN_OPTIONS: return "options";
    case BTN_UP: return "up";
    case BTN_RIGHT: return "right";
    case BTN_DOWN: return "down";
    case BTN_LEFT: return "left";
    case BTN_L2: return "l2";
    case BTN_R2: return "r2";
    case BTN_L1: return "l1";
    case BTN_R1: return "r1";
    case BTN_TRIANGLE: return "triangle";
    case BTN_CIRCLE: return "circle";
    case BTN_CROSS: return "cross";
    case BTN_SQUARE: return "square";
    case BTN_TOUCHPAD: return "touchpad";
    case CLICK_LEFT: return "touchpad_left";
    case CLICK_RIGHT: return "touchpad_right";
    default: return NULL;
    }
}
static uint64_t edge_ms(uint64_t now) {
    if (!edge_start_us) edge_start_us=now;
    return now>=edge_start_us ? (now-edge_start_us)/1000 : 0;
}
/* Per-edge lines are only for the non-player sources: the mouse, the wheel and the menu
 * pointer's synthesised presses. Physical pad buttons and keyboard keys are counted for the
 * exit summary but never printed one by one; the log must not become a record of a player's
 * presses (last_run.log goes into Collect-logs bundles). */
static int edge_per_edge(int source) {
    return source==EDGE_MOUSE || source==EDGE_WHEEL || source==EDGE_MENU;
}
static void edge_log_mask(int source, uint32_t mask, uint64_t now) {
    if (!edge_log_on()) return;
    const uint32_t changed=mask ^ edge_prev[source];
    if (!changed) return;
    const uint64_t ms=edge_ms(now);
    for (int b=0;b<32;++b) {
        const uint32_t bit=1u<<b;
        if (!(changed & bit)) continue;
        const char *name=edge_bit_name(bit);
        if (!name) continue;
        const int down=(mask & bit)!=0;
        if (down) ++edge_counts[source][b];
        if (!edge_per_edge(source)) continue;
        const unsigned dev=(source==EDGE_PAD || source==EDGE_STICK) ? edge_device : 0;
        printf("Runtime: input edge %s %s src=%s dev=%u t=%llums n=%u\n",
               name,down ? "down" : "up",edge_source_names[source],dev,
               (unsigned long long)ms,edge_counts[source][b]);
    }
    edge_prev[source]=mask;
    fflush(stdout);
}
/* Directions are derived from the final left-stick bytes, so stick drift that reaches the game's
 * menus is visible even though the port itself sends the analog value unchanged. A direction is
 * counted whenever it changes, but only a direction whose whole travel stayed inside the drift
 * band is printed: a deliberate menu push is a player press and belongs in the exit summary, not
 * in the per-edge log. (The line is written when the drift event ends and the stick is back near
 * the centre.) */
static bool edge_direction_state[4];
static unsigned edge_direction_prev, edge_direction_counts[4], edge_drift_counts[4];
static int64_t edge_direction_peak_sq[4];
static void edge_log_stick(const PadData *d, uint64_t now) {
    if (!edge_log_on()) return;
    int percent=deadzone_percent(0);
    if (percent<=0) percent=2; /* the value reported to the game when no port zone is set */
    const int16_t x=(int16_t)(((int)d->left_x-128)*256);
    const int16_t y=(int16_t)(((int)d->left_y-128)*256);
    const int64_t magnitude=exmbo_stick_magnitude_sq(x,y);
    const unsigned directions=exmbo_stick_directions(x,y,percent,edge_direction_state);
    const unsigned changed=directions ^ edge_direction_prev;
    if (!changed) {
        for (int i=0;i<4;++i)
            if ((directions & (1u<<i)) && magnitude>edge_direction_peak_sq[i]) edge_direction_peak_sq[i]=magnitude;
        return;
    }
    static const char *const names[4]={"up","right","down","left"};
    const uint64_t ms=edge_ms(now);
    for (int i=0;i<4;++i) {
        const unsigned bit=1u<<i;
        if ((directions & bit) && magnitude>edge_direction_peak_sq[i]) edge_direction_peak_sq[i]=magnitude;
        if (!(changed & bit)) continue;
        const int down=(directions & bit)!=0;
        if (down) { ++edge_direction_counts[i]; edge_direction_peak_sq[i]=magnitude; }
        else {
            if (exmbo_stick_is_drift(edge_direction_peak_sq[i],EXMBO_STICK_DRIFT_LIMIT)) {
                ++edge_drift_counts[i];
                printf("Runtime: input edge stick %s drift src=stick dev=%u t=%llums n=%u\n",
                       names[i],edge_device,(unsigned long long)ms,edge_drift_counts[i]);
            }
            edge_direction_peak_sq[i]=0;
        }
    }
    edge_direction_prev=directions;
    fflush(stdout);
}
/* One line per SDL gamepad, including a warning when two indexes look like the same physical
 * controller (a Flydigi's vendor HID + XInput interfaces, or Steam Input's copy). */
static void log_pad_inventory(void) {
    static int logged;
    if (logged || !edge_log_on()) return;
    logged=1;
    int count=0;
    SDL_JoystickID *ids=SDL_GetGamepads(&count);
    printf("Runtime: input edge log on; %d gamepad(s)\n",count);
    for (int i=0;ids && i<count;++i) {
        char guid[33]="";
        SDL_GUIDToString(SDL_GetGamepadGUIDForID(ids[i]),guid,(int)sizeof(guid));
        const char *name=SDL_GetGamepadNameForID(ids[i]);
        const char *path=SDL_GetGamepadPathForID(ids[i]);
        printf("Runtime: gamepad %d (id=%u): %s, %04x:%04x, path='%s', guid=%s\n",i,
               (unsigned)ids[i],name ? name : "(unknown)",(unsigned)SDL_GetGamepadVendorForID(ids[i]),
               (unsigned)SDL_GetGamepadProductForID(ids[i]),path ? path : "",guid);
    }
    for (int i=0;ids && i<count;++i)
        for (int j=i+1;j<count;++j)
            if (exmbo_same_pad(NULL,SDL_GetGamepadPathForID(ids[i]),SDL_GetGamepadNameForID(ids[i]),
                               NULL,SDL_GetGamepadPathForID(ids[j]),SDL_GetGamepadNameForID(ids[j])))
                printf("Runtime: gamepads %d and %d look like one physical controller; "
                       "EXMBO_PAD_INDEX picks player 1's\n",i,j);
    SDL_free(ids);
    fflush(stdout);
}
/* The masks sample_host/sample_play hand to the edge log: one per source, not the merged pad. */
static uint32_t edge_pad_mask, edge_key_mask, edge_mouse_mask, edge_wheel_mask;
static uint32_t edge_menu_mask, edge_inject_mask;

/* Scancode of a key name: SDL's names, plus Comma and Equals for the two keys whose own names
 * (',' and '=') are separators of EXMBO_KEY_MAP. */
static int key_source(const char *name) {
    if (!SDL_strcasecmp(name,"Comma")) return SDL_SCANCODE_COMMA;
    if (!SDL_strcasecmp(name,"Equals")) return SDL_SCANCODE_EQUALS;
    return (int)SDL_GetScancodeFromName(name);
}

/* Applies a EXMBO_PAD_MAP/EXMBO_KEY_MAP value; returns how many entries were used. Bad entries are
 * logged and skipped, so their PS4 button keeps its default. */
static int apply_button_map(ButtonMap *map, const char *spec, bool keyboard) {
    if (!spec || !*spec) return 0;
    char copy[1024];
    snprintf(copy,sizeof(copy),"%s",spec);
    int used=0;
    char *entry=copy;
    while (entry) {
        char *next=strchr(entry,',');
        if (next) *next++=0;
        char *eq=strchr(entry,'=');
        if (!eq) {
            if (*trim(entry)) printf("Runtime: pad map: ignored '%s' (expected button=name)\n",trim(entry));
            entry=next;
            continue;
        }
        *eq=0;
        const char *button=trim(entry), *name=trim(eq+1);
        entry=next;
        uint32_t ps=0;
        for (size_t i=0;i<sizeof(ps_names)/sizeof(*ps_names);++i) if (!SDL_strcasecmp(button,ps_names[i].name)) ps=ps_names[i].ps;
        if (ps && !SDL_strcasecmp(name,"None")) { /* the button gets no source at all */
            size_t kept=0;
            for (size_t i=0;i<map->count;++i) if (map->entries[i].ps!=ps) map->entries[kept++]=map->entries[i];
            map->count=kept;
            ++used;
            continue;
        }
        const int mouse=keyboard && *name ? mouse_source(name) : 0;
        const int source=!*name ? -1 : mouse ? mouse : keyboard ? key_source(name)
                                                         : (int)SDL_GetGamepadButtonFromString(name);
        if (!ps || source<=(keyboard ? (int)SDL_SCANCODE_UNKNOWN : (int)SDL_GAMEPAD_BUTTON_INVALID)) {
            printf("Runtime: pad map: ignored '%s=%s'\n",button,name);
            continue;
        }
        size_t kept=0;
        for (size_t i=0;i<map->count;++i) if (map->entries[i].ps!=ps) map->entries[kept++]=map->entries[i];
        map->count=kept;
        if (map->count<sizeof(map->entries)/sizeof(*map->entries)) map->entries[map->count++]=(ButtonSource){source,ps};
        ++used;
    }
    return used;
}

static void load_button_maps(void) {
    static bool loaded;
    if (loaded) return;
    loaded=true;
    const int pad=apply_button_map(&pad_map,getenv("EXMBO_PAD_MAP"),false);
    const int keys=apply_button_map(&key_map,getenv("EXMBO_KEY_MAP"),true);
    if (pad || keys) printf("Runtime: pad map: %d gamepad and %d keyboard buttons remapped\n",pad,keys);
}

static void key_axis(uint8_t *axis, bool negative, bool positive) {
    if (negative || positive) *axis=(uint8_t)(128-(negative ? 128 : 0)+(positive ? 127 : 0));
}
static void neutral(PadData *d);
static void read_gamepad(SDL_Gamepad *g, PadData *d, int user);
/* Left/right click as Cross/Circle while the port menu is closed: the game's confirm and back.
 * This is the gameplay mapping, so it does not follow Controls' Menu confirmation (that choice
 * must not move the combat buttons): a click made before the menu pointer has woken — no pointer
 * movement on the screen yet, or right after a pad press — presses Cross/Circle as such. Once the
 * pointer is active its clicks go through runtime_menu_pointer.c, which sends the enter button the
 * game was told. A click that gave the window focus (click -1), or one in an unfocused window,
 * presses nothing.
 * The two mouse sources are taken out of the mask the key map reads, so a button they were also
 * bound to (Square and Triangle by the launcher's defaults) does not fire as well.
 * `agreement`: the first-run usage agreement (SEQ::CSeqEula) is up. Its buttons are in a movie the
 * port cannot hit-test and a click there acts on Decline, so the left click presses nothing; the
 * right click keeps its Circle (back). Tester 2026-12-09: a left click confirmed Decline. */
static bool mouse_circle_pressed; /* the right click was mapped to Circle this sample */
static SDL_MouseButtonFlags mouse_click_buttons(PadData *d, SDL_MouseButtonFlags mouse, int click, bool pointer,
                                               bool agreement) {
    if (click<0) return 0;
    if (click==0 || pointer) return mouse;
    if ((mouse & SDL_BUTTON_LMASK) && !agreement) d->buttons|=BTN_CROSS;
    if (mouse & SDL_BUTTON_RMASK) { d->buttons|=BTN_CIRCLE; mouse_circle_pressed=true; }
    return mouse & ~(SDL_BUTTON_LMASK|SDL_BUTTON_RMASK);
}

/* The buttons of the last sample_host that only the keyboard or the mouse pressed. */
static uint32_t host_keyboard_buttons;
static void sample_host(PadData *d) {
    host_keyboard_buttons=0;
    edge_pad_mask=edge_key_mask=edge_mouse_mask=edge_wheel_mask=0;
    neutral(d);
    SDL_Gamepad *g=current_gamepad();
    watch_wheel();
    if (exmbogpu_overlay_captures_input()) { drop_wheel(); return; } /* settings menu open: neutral input */
    const bool *k=SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetKeyboardState(NULL) : NULL;
    load_button_maps();
    read_gamepad(g,d,1);
    edge_device=g ? (unsigned)SDL_GetGamepadID(g) : 0;
    edge_pad_mask=d->buttons;
    /* The keyboard works with or without a gamepad: its buttons add to the pad's, and a stick
     * follows the keys only while one of them is held. */
    if (!k) return;
    /* While the mouse points at a game menu, its clicks are the menu's (runtime_menu_pointer.c). */
    const bool pointer=runtime_menu_pointer_active();
    mouse_circle_pressed=false;
    const uint32_t before_click=d->buttons;
    const SDL_MouseButtonFlags mouse=mouse_click_buttons(d,pointer ? 0 : SDL_GetMouseState(NULL,NULL),
                                                          exmbogpu_mouse_click(),pointer,
                                                          runtime_menu_pointer_eula());
    edge_mouse_mask|=d->buttons & ~before_click;
    const bool wheel[2]={wheel_held(0,d->timestamp),wheel_held(1,d->timestamp)};
    const uint32_t pad_buttons=d->buttons;
    for (size_t i=0;i<key_map.count;++i)
        if (source_down(key_map.entries[i].source,k,mouse,wheel)) {
            d->buttons|=key_map.entries[i].ps;
            switch (key_map.entries[i].source) {
            case MOUSE_LEFT: case MOUSE_RIGHT: case MOUSE_MIDDLE: case MOUSE_BACK: case MOUSE_FORWARD:
                edge_mouse_mask|=key_map.entries[i].ps; break;
            case WHEEL_UP: case WHEEL_DOWN:
                edge_wheel_mask|=key_map.entries[i].ps; break;
            default:
                edge_key_mask|=key_map.entries[i].ps; break;
            }
        }
    /* A keyboard key mapped to L2/R2 is a binary press; the gamepad trigger stays analog. */
    const uint32_t from_keyboard=d->buttons & ~pad_buttons;
    host_keyboard_buttons=from_keyboard;
    if (from_keyboard & BTN_L2) d->l2=255;
    if (from_keyboard & BTN_R2) d->r2=255;
    key_axis(&d->left_x,k[SDL_SCANCODE_A],k[SDL_SCANCODE_D]);
    key_axis(&d->left_y,k[SDL_SCANCODE_W],k[SDL_SCANCODE_S]);
    key_axis(&d->right_x,k[SDL_SCANCODE_LEFT],k[SDL_SCANCODE_RIGHT]);
    key_axis(&d->right_y,k[SDL_SCANCODE_UP],k[SDL_SCANCODE_DOWN]);
}
/* A neutral, connected pad state. */
static void neutral(PadData *d) {
    memset(d,0,sizeof(*d));
    d->left_x=d->left_y=d->right_x=d->right_y=128;
    d->orientation[3]=1.0f;
    d->connected=1; d->connected_count=connected_count ? connected_count : 1;
    d->timestamp=now_us();
}
/* A gamepad's buttons (pad_map), sticks, triggers and touchpad; nothing without one. `user` is
 * 1..MAX_PLAYERS so each pad keeps its own dead-zone/trigger hysteresis. */
static void read_gamepad(SDL_Gamepad *g, PadData *d, int user) {
    if (g) {
        for (size_t i=0;i<pad_map.count;++i)
            if (SDL_GetGamepadButton(g,(SDL_GamepadButton)pad_map.entries[i].source)) d->buttons|=pad_map.entries[i].ps;
        const uint32_t mapped=d->buttons;
        int16_t lx=SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFTX), ly=SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFTY);
        int16_t rx=SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHTX), ry=SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHTY);
        /* A stick inside its zone is centred; once it leaves, it keeps reporting until it comes
         * back to 80 % of the zone, so a worn stick cannot repeat a direction. 0 leaves the
         * game's own stick in charge (the launcher's "0 %"). */
        const int dz_left=deadzone_percent(0), dz_right=deadzone_percent(1);
        if (dz_left>0 && !exmbo_stick_engaged(lx,ly,dz_left,&stick_deadzone_state[user][0])) lx=ly=0;
        if (dz_right>0 && !exmbo_stick_engaged(rx,ry,dz_right,&stick_deadzone_state[user][1])) rx=ry=0;
        d->left_x=axis(lx); d->left_y=axis(ly);
        d->right_x=axis(rx); d->right_y=axis(ry);
        d->l2=trigger(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
        d->r2=trigger(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
        if (mapped & BTN_L2) { d->l2=255; trigger_digital_state[user][0]=true; }
        else if (exmbo_trigger_button(d->l2,&trigger_digital_state[user][0])) d->buttons|=BTN_L2;
        if (mapped & BTN_R2) { d->r2=255; trigger_digital_state[user][1]=true; }
        else if (exmbo_trigger_button(d->r2,&trigger_digital_state[user][1])) d->buttons|=BTN_R2;
        if (mapped & BTN_L2) d->buttons|=BTN_L2;
        if (mapped & BTN_R2) d->buttons|=BTN_R2;
        if (SDL_GetNumGamepadTouchpads(g)>0) {
            const int fingers=SDL_GetNumGamepadTouchpadFingers(g,0);
            for (int finger=0;finger<fingers && d->touch_count<2;++finger) {
                bool down=false;
                float x=0, y=0;
                if (SDL_GetGamepadTouchpadFinger(g,0,finger,&down,&x,&y,NULL) && down) {
                    d->touches[d->touch_count++]=(PadTouch){.x=touch_axis(x,1919),
                        .y=touch_axis(y,942),.id=(uint8_t)finger};
                }
            }
        }
    }
}

/* EXMBO_PAD_FILE=<file>: scripted input for automated runs. The file holds whitespace-separated
 * tokens, re-read when it changes: button names (cross circle square triangle l1 r1 l2 r2 l3 r3
 * options touchpad touchpad_left touchpad_right up down left right) are held while listed;
 * touchpad is the left side; lx= ly= rx= ry= (0..255) override the sticks; shot saves a
 * screenshot (as F12, without taking the focus); tokens after p2, p3 or p4 are that player's (the
 * user then stays logged in, as with a further gamepad); mx= my= put the menu pointer at that
 * point of the 1920x1080 picture, mclick and mrclick hold its left and right buttons and mwheel=N
 * turns the wheel N notches (up positive, once per write of the file; runtime_menu_pointer.c). An
 * empty file releases everything. */
typedef struct { uint32_t buttons; int stick[4]; } Injected;
static Injected injected={0,{-1,-1,-1,-1}}, injected_user[MAX_PLAYERS+1];
static int injected_seen[MAX_PLAYERS+1];
static int replay_armed;      /* 1 while a EXMBO_PAD_REPLAY recording plays, 2 once it ended */
static uint64_t replay_start; /* 0: (re)start at the next sample */
static void read_inject(void) {
    static const char *path; static int checked; static uint64_t last_check; static struct timespec mtime;
    if (!checked) {
        /* No stick override for players 2..4 until the pad file sets one. Zero-initialized they
         * held both sticks of a real further gamepad at 0 (up-left) without a pad file:
         * player 2 walked off on their own and ignored their stick (GitHub #20). */
        for (int u=2;u<=MAX_PLAYERS;++u) injected_user[u]=injected;
        path=getenv("EXMBO_PAD_FILE"); checked=1;
    }
    if (!path || !*path) return;
    uint64_t now=now_us();
    if (now-last_check<20000) return;
    last_check=now;
    struct stat st;
    if (stat(path,&st)!=0) return;
#ifdef _WIN32
    /* Whole-second mtimes: the size tells two edits within a second apart. */
    if (st.st_mtime==mtime.tv_sec && st.st_size==mtime.tv_nsec) return;
    mtime=(struct timespec){st.st_mtime,(long)st.st_size};
#else
    if (st.st_mtim.tv_sec==mtime.tv_sec && st.st_mtim.tv_nsec==mtime.tv_nsec) return;
    mtime=st.st_mtim;
#endif
    FILE *f=fopen(path,"r");
    if (!f) return;
    static const char *sticks[]={"lx=","ly=","rx=","ry="};
    injected=(Injected){0,{-1,-1,-1,-1}};
    for (int u=2;u<=MAX_PLAYERS;++u) injected_user[u]=injected;
    Injected *target=&injected;
    float pointer_x=-1, pointer_y=-1; int pointer_down=0, pointer_right=0, pointer_wheel=0;
    char token[64];
    while (fscanf(f,"%63s",token)==1) {
        if (!strcmp(token,"replay") && replay_armed!=1) { replay_armed=1; replay_start=0; } /* EXMBO_PAD_REPLAY */
        if (!strcmp(token,"shot")) exmbogpu_request_screenshot();
        if (!strncmp(token,"mx=",3)) pointer_x=(float)atof(token+3);
        if (!strncmp(token,"my=",3)) pointer_y=(float)atof(token+3);
        if (!strcmp(token,"mclick")) pointer_down=1;
        if (!strcmp(token,"mrclick")) pointer_right=1;
        if (!strncmp(token,"mwheel=",7)) pointer_wheel+=atoi(token+7);
        if (token[0]=='p' && token[1]>='2' && token[1]<='0'+MAX_PLAYERS && !token[2]) {
            const int u=token[1]-'0'; target=&injected_user[u]; injected_seen[u]=1;
        }
        for (size_t i=0;i<sizeof(ps_names)/sizeof(*ps_names);++i) if (!strcmp(token,ps_names[i].name)) target->buttons|=ps_names[i].ps;
        for (int i=0;i<4;++i) if (!strncmp(token,sticks[i],3)) { int v=atoi(token+3); target->stick[i]=v<0 ? 0 : v>255 ? 255 : v; }
    }
    fclose(f);
    runtime_menu_pointer_script(pointer_x>=0 && pointer_y>=0,pointer_x,pointer_y,pointer_down,pointer_right,pointer_wheel);
    printf("Runtime: pad file: buttons 0x%x sticks %d %d %d %d\n",injected.buttons,
           injected.stick[0],injected.stick[1],injected.stick[2],injected.stick[3]);
}
/* EXMBO_PAD_RECORD=<file>: F9 starts and stops recording the pad state (gamepad or keyboard) with
 * the time since F9; EXMBO_PAD_REPLAY=<file> plays such a recording back, started by the token
 * "replay" in EXMBO_PAD_FILE (scripted tests repeat a route the player ran once). Lines: ms buttons
 * lx ly rx ry l2 r2, written when the state changes. */
typedef struct { uint32_t ms, buttons; uint8_t axes[4], l2, r2; } PadSample;
static FILE *record_file;
static uint64_t record_start;
static PadSample record_last;
static void record_sample(const PadData *d) {
    static const char *path; static int checked, f9_was_down;
    if (!checked) { path=getenv("EXMBO_PAD_RECORD"); checked=1; }
    if (!path || !*path || !sdl_ready) return;
    const bool *k=SDL_GetKeyboardState(NULL);
    const int f9=k && k[SDL_SCANCODE_F9];
    if (f9 && !f9_was_down) {
        if (record_file) {
            fclose(record_file); record_file=NULL;
            printf("Runtime: pad recording stopped (%s)\n",path);
        } else if ((record_file=fopen(path,"w"))) {
            record_start=now_us();
            memset(&record_last,0xff,sizeof(record_last));
            printf("Runtime: pad recording started (%s, F9 stops)\n",path);
        }
    }
    f9_was_down=f9;
    if (!record_file) return;
    PadSample s={(uint32_t)((now_us()-record_start)/1000),d->buttons,
                 {d->left_x,d->left_y,d->right_x,d->right_y},d->l2,d->r2};
    if (s.buttons==record_last.buttons && !memcmp(s.axes,record_last.axes,4) &&
        s.l2==record_last.l2 && s.r2==record_last.r2) return;
    record_last=s;
    fprintf(record_file,"%u %u %u %u %u %u %u %u\n",s.ms,s.buttons,s.axes[0],s.axes[1],s.axes[2],
            s.axes[3],s.l2,s.r2);
    fflush(record_file);
}
static PadSample *replay; static size_t replay_count, replay_next;
static void replay_sample(PadData *d) {
    if (!replay_armed) return;
    if (!replay_start) {
        static int loaded;
        if (!loaded) {
            loaded=1;
            const char *path=getenv("EXMBO_PAD_REPLAY");
            FILE *f=path ? fopen(path,"r") : NULL;
            PadSample s; unsigned v[8]; size_t cap=0;
            while (f && fscanf(f,"%u %u %u %u %u %u %u %u",&v[0],&v[1],&v[2],&v[3],&v[4],&v[5],&v[6],&v[7])==8) {
                s=(PadSample){v[0],v[1],{(uint8_t)v[2],(uint8_t)v[3],(uint8_t)v[4],(uint8_t)v[5]},(uint8_t)v[6],(uint8_t)v[7]};
                if (replay_count==cap && !(replay=realloc(replay,(cap=cap ? cap*2 : 1024)*sizeof(*replay)))) break;
                replay[replay_count++]=s;
            }
            if (f) fclose(f);
            printf("Runtime: pad replay of %zu samples from %s\n",replay_count,path ? path : "(unset)");
        }
        replay_start=now_us();
        replay_next=0;
    }
    const uint32_t ms=(uint32_t)((now_us()-replay_start)/1000);
    while (replay_next<replay_count && replay[replay_next].ms<=ms) ++replay_next;
    if (!replay_next) return;
    if (replay_next==replay_count && ms>replay[replay_count-1].ms+500) {
        if (replay_armed==1) { puts("Runtime: pad replay finished"); replay_armed=2; }
        return;
    }
    const PadSample *s=&replay[replay_next-1];
    d->buttons=s->buttons;
    d->left_x=s->axes[0]; d->left_y=s->axes[1]; d->right_x=s->axes[2]; d->right_y=s->axes[3];
    d->l2=s->l2; d->r2=s->r2;
}
/* Mouse aim while L2 is held, in the menu's right stick style.
 * Relative: while L2 is held, moving the mouse pushes the right stick the way it moves, as far as
 * it moves fast (full tilt at AIM_FULL_PX_PER_MS); when the mouse stops the stick is left alone
 * again. A direction holds AIM_HOLD_US after the last movement, over the gaps between mouse reports.
 * Absolute: where the mouse was when L2 was pressed is the centre, and the stick points from it to
 * where the mouse is (full tilt AIM_RADIUS_PX away at 100 %; the offset stops there, so coming back
 * works at once). The menu's sensitivity divides both distances. Reads after the stick prompts, so a
 * prompt drawn with the mouse comes first. */
enum { AIM_HOLD_US=40000, AIM_STEP_MIN_US=1000, AIM_STEP_MAX_US=50000, AIM_RADIUS_PX=200 };
static const float AIM_FULL_PX_PER_MS=1.2f;
static struct { uint64_t last, moved; int x, y; bool held; float offset_x, offset_y; } aim;
static void apply_mouse_aim(PadData *d) {
    const float dx=SDL_SetAtomicInt(&mouse_motion[0],0)/16.0f, dy=SDL_SetAtomicInt(&mouse_motion[1],0)/16.0f;
    uint64_t step=d->timestamp-aim.last;
    aim.last=d->timestamp;
    if (!(d->buttons & BTN_L2)) { aim.moved=0; aim.held=false; return; }
    if (!aim.held) { aim.held=true; aim.offset_x=aim.offset_y=0; }  /* a new press: the centre is here */
    const float sensitivity=exmbogpu_mouse_aim_sensitivity()/100.0f;
    if (exmbogpu_mouse_aim_style()==1) {
        const float radius=AIM_RADIUS_PX/sensitivity;
        aim.offset_x+=dx; aim.offset_y+=dy;
        const float length=sqrtf(aim.offset_x*aim.offset_x+aim.offset_y*aim.offset_y);
        if (length>radius) { aim.offset_x*=radius/length; aim.offset_y*=radius/length; }
        if (aim.offset_x!=0 || aim.offset_y!=0) {
            d->right_x=(uint8_t)(128+(int)(aim.offset_x*127/radius));
            d->right_y=(uint8_t)(128+(int)(aim.offset_y*127/radius));
        }
        return;
    }
    if (dx!=0 || dy!=0) {
        step=step<AIM_STEP_MIN_US ? AIM_STEP_MIN_US : step>AIM_STEP_MAX_US ? AIM_STEP_MAX_US : step;
        const float scale=127.0f*1000.0f*sensitivity/(AIM_FULL_PX_PER_MS*(float)step);
        const float x=dx*scale, y=dy*scale;
        aim.x=x>127 ? 127 : x<-128 ? -128 : (int)x;
        aim.y=y>127 ? 127 : y<-128 ? -128 : (int)y;
        aim.moved=d->timestamp;
    }
    if (aim.moved && d->timestamp-aim.moved<AIM_HOLD_US) {
        d->right_x=(uint8_t)(128+aim.x);
        d->right_y=(uint8_t)(128+aim.y);
    }
}

/* The pause key (touchpad right without L1, which is photo mode) lets go of the window's mouse
 * lock while the game's pause menu is up, and takes it back (gpu/shim/window.cpp). Only when it
 * comes from the keyboard or the mouse (`keyboard`): a gamepad's Select opens the same menu, and
 * showing the system cursor to a gamepad player only gets in the way (GitHub #36). */
static void note_pause_key(const PadData *d, uint32_t keyboard) {
    static bool held;
    const bool pause=(keyboard & CLICK_RIGHT) && !(d->buttons & BTN_L1);
    if (pause && !held) exmbogpu_mouse_pause_key();
    held=pause;
}

/* After the menu or the text dialog closes, buttons still held (the Cross that accepted a
 * name) stay hidden until released: the game would take them as a new press. */
static int hold_after_capture;

/* On the title screen, Circle/B asks before quitting. The prompt is the overlay's save-list
 * choice box, so D-pad/keys, Cross/A, Circle/B and the mouse-free focus all behave as there.
 * Yes uses the same SDL_EVENT_QUIT as the overlay's "Quit game" button, so saves, logs and the
 * net-diag writer flush through the identical clean-shutdown path. */
enum { TITLE_STEP_NONE, TITLE_STEP_HANDLED, TITLE_STEP_QUIT };
static int title_prompt, title_circle_down;
static bool portuguese_ui(void) {
    /* The overlay's PluginLanguage() rule: PS4 languages 7 (pt-PT) and 17 (pt-BR). */
    const char *lang=getenv("EXMBO_LANGUAGE");
    return lang && (!strcmp(lang,"7") || !strcmp(lang,"17"));
}
static int title_prompt_step(PadData *d, int on_title, int wait_release) {
    const bool circle=(d->buttons & BTN_CIRCLE)!=0;
    if (title_prompt) {
        const int result=exmbogpu_choice_poll();
        if (result<0) { /* still open */
            title_circle_down=circle;
            neutral(d); hold_after_capture=1; click.side=-1;
            return TITLE_STEP_HANDLED;
        }
        title_prompt=0;
        title_circle_down=circle;
        neutral(d); hold_after_capture=1; click.side=-1;
        return result==0 ? TITLE_STEP_QUIT : TITLE_STEP_HANDLED;
    }
    const bool edge=circle && !title_circle_down;
    title_circle_down=circle;
    /* The B that closed the port menu or a dialog is still held: it is not a new title press. */
    if (hold_after_capture || !on_title || !edge) return TITLE_STEP_NONE;
    static const char *en[]={"Yes","No"};
    static const char *pt[]={"Sim","Não"};
    const bool pt_br=portuguese_ui();
    if (!exmbogpu_choice_begin(pt_br ? "Sair do Robot vs exMBO?" : "Quit Robot vs exMBO?",
                               pt_br ? pt : en, NULL, 2, 0, wait_release))
        return TITLE_STEP_NONE; /* no window: the press stays the game's */
    title_prompt=1;
    neutral(d); hold_after_capture=1; click.side=-1;
    return TITLE_STEP_HANDLED;
}
/* The opening Circle needs its queued release swallowed only when it is Circle/B on a gamepad,
 * or a key mapped to Circle that is Esc/Backspace (the list's cancel keys). A right-click has no
 * queued Circle at all; Circle mapped to another key is not a cancel. */
static bool circle_key_is_cancel(void) {
    for (size_t i=0;i<key_map.count;++i)
        if (key_map.entries[i].ps==BTN_CIRCLE &&
            (key_map.entries[i].source==SDL_SCANCODE_ESCAPE ||
             key_map.entries[i].source==SDL_SCANCODE_BACKSPACE))
            return true;
    return false;
}
static int circle_needs_release(const PadData *d, uint32_t host_buttons) {
    if (mouse_circle_pressed || !(d->buttons & BTN_CIRCLE)) return 0;
    if (!(host_buttons & BTN_CIRCLE)) return 1; /* gamepad (or a scripted press) */
    return circle_key_is_cancel();
}
static void request_quit(void) {
    SDL_Event quit;
    memset(&quit,0,sizeof(quit));
    quit.type=SDL_EVENT_QUIT;
    SDL_PushEvent(&quit);
}
static void sample(PadData *d) {
    sample_host(d);
    /* Select+Start opens the port's in-game menu (sanctuary_overlay.cpp). The pair never reaches the
     * game: Select alone is the game's pause menu, and it must not open behind ours. */
    if ((d->buttons & CLICK_RIGHT) && (d->buttons & BTN_OPTIONS)) {
        d->buttons&=~(CLICK_RIGHT|BTN_OPTIONS);
        click.side=-1;
    }
    /* The title prompt is polled even though the overlay holds the game's input while it is up. */
    if (title_prompt) {
        const int action=title_prompt_step(d,1,0);
        if (action==TITLE_STEP_QUIT) request_quit();
        return;
    }
    if (exmbogpu_overlay_captures_input()) { hold_after_capture=1; click.side=-1; return; }
    if (seat_one_waits()) { /* player 1 is choosing a profile, or has not pressed a button yet */
        read_inject(); /* a scripted press (EXMBO_PAD_FILE) counts too */
        const uint32_t pressed=(d->buttons|injected.buttons) & ~(CLICK_LEFT|CLICK_RIGHT);
        if (player1_release && !pressed) player1_release=0;
        if (pressed && !player1_release && !player1_pressed) {
            player1_pressed=1; puts("Runtime: player 1 pressed a key first");
            runtime_profile_device(1,NULL,NULL,"keyboard");
        }
        const uint8_t connected=d->connected; const uint64_t timestamp=d->timestamp;
        neutral(d); d->connected=connected; d->timestamp=timestamp;
        hold_after_capture=1; click.side=-1;
        return;
    }
    record_sample(d); /* the click sources as they are: a replay plays them again */
    const uint32_t gamepad_buttons=d->buttons & ~host_keyboard_buttons;
    edge_menu_mask=runtime_menu_pointer(d->timestamp,gamepad_buttons,SDL_SetAtomicInt(&menu_motion,0)/16.0f,
                                        SDL_SetAtomicInt(&menu_wheel,0));
    d->buttons|=edge_menu_mask;
    read_inject();
    edge_inject_mask=injected.buttons;
    replay_sample(d);
    d->buttons|=injected.buttons;
    if (injected.buttons & BTN_L2) d->l2=255;
    if (injected.buttons & BTN_R2) d->r2=255;
    uint8_t *axes[4]={&d->left_x,&d->left_y,&d->right_x,&d->right_y};
    for (int i=0;i<4;++i) if (injected.stick[i]>=0) *axes[i]=(uint8_t)injected.stick[i];
    apply_mouse_aim(d);
    if (edge_log_on()) {
        const uint64_t now=d->timestamp;
        edge_log_mask(EDGE_PAD,edge_pad_mask,now);
        edge_log_mask(EDGE_KEY,edge_key_mask,now);
        edge_log_mask(EDGE_MOUSE,edge_mouse_mask,now);
        edge_log_mask(EDGE_WHEEL,edge_wheel_mask,now);
        edge_log_mask(EDGE_MENU,edge_menu_mask,now);
        edge_log_mask(EDGE_INJECT,edge_inject_mask,now);
        edge_log_stick(d,now);
    }
    const int title_action=title_prompt_step(d,runtime_menu_pointer_title(),
                                              circle_needs_release(d,host_keyboard_buttons));
    if (title_action==TITLE_STEP_QUIT) { request_quit(); return; }
    if (title_action!=TITLE_STEP_NONE) return;
    note_pause_key(d,host_keyboard_buttons);
    play_click(d);
    if (hold_after_capture) {
        if (d->buttons) d->buttons=0;
        else hold_after_capture=0;
    }
}

static void sample_extra(int user, PadData *d) {
    neutral(d);
    read_inject();
    SDL_Gamepad *g=extra_gamepad(user);
    const Injected *in=&injected_user[user];
    d->connected=g || injected_seen[user];
    if (exmbogpu_overlay_captures_input()) return;
    load_button_maps();
    read_gamepad(g,d,user);
    d->buttons|=in->buttons;
    if (d->buttons & (CLICK_LEFT|CLICK_RIGHT)) d->buttons|=BTN_TOUCHPAD; /* no touch surface to aim */
    d->buttons&=~(CLICK_LEFT|CLICK_RIGHT);
    if (in->buttons & BTN_L2) d->l2=255;
    if (in->buttons & BTN_R2) d->r2=255;
    uint8_t *axes[4]={&d->left_x,&d->left_y,&d->right_x,&d->right_y};
    for (int i=0;i<4;++i) if (in->stick[i]>=0) *axes[i]=(uint8_t)in->stick[i];
}
/* Seats 2..4 taken, as bit N for seat N: each is while its gamepad is connected, or while the
 * pad file has its pN tokens. */
static unsigned seated_mask(void) {
    if (sdl_ready>0 || SDL_WasInit(SDL_INIT_VIDEO)) refresh_extra_pads(); /* never the first SDL init */
    read_inject();
    unsigned mask=player1_pressed && seat_one_waits() ? 1u<<1 : 0;
    for (int u=2;u<=MAX_PLAYERS;++u) if (extra_pad[u] || injected_seen[u]) mask|=1u<<u;
    return mask;
}
unsigned runtime_pad_seated(void) {
    pthread_mutex_lock(&lock);
    const unsigned mask=seated_mask();
    pthread_mutex_unlock(&lock);
    return mask;
}
/* Users 2..4 logged in: seats taken whose player has a profile (runtime_profiles.c), so the
 * game mounts no save for a player still choosing one. */
unsigned runtime_pad_users(void) {
    pthread_mutex_lock(&lock);
    unsigned mask=seated_mask() & ~(1u<<1);
    for (int u=2;u<=MAX_PLAYERS;++u) if ((mask & (1u<<u)) && !runtime_profile_seat_ready(u)) mask&=~(1u<<u);
    pthread_mutex_unlock(&lock);
    return mask;
}
uint32_t runtime_pad_seat_device(int user) {
    pthread_mutex_lock(&lock);
    SDL_Gamepad *g=user==1 ? gamepad : user>=2 && user<=MAX_PLAYERS ? extra_pad[user] : NULL;
    const uint32_t id=g ? (uint32_t)SDL_GetGamepadID(g) : 0;
    pthread_mutex_unlock(&lock);
    return id;
}
/* The player cancelled the profile list: the gamepad leaves the seat and joins again with its
 * next press (not the Circle that cancelled, still held). Seat 1 waits for a first press again,
 * from any gamepad or the keyboard. */
void runtime_pad_unseat(int user) {
    pthread_mutex_lock(&lock);
    SDL_Gamepad **seat=user==1 ? &gamepad : user>=2 && user<=MAX_PLAYERS ? &extra_pad[user] : NULL;
    if (user==1) { player1_pressed=0; player1_release=1; }
    if (seat && *seat) {
        int c=0;
        while (c<MAX_CANDIDATES && candidate[c]) ++c;
        if (c<MAX_CANDIDATES) {
            candidate[c]=*seat; pending_mask[c]=0;
            ignored_mask[c]=pressed_buttons(candidate[c]) | 1u<<SDL_GAMEPAD_BUTTON_EAST;
        } else SDL_CloseGamepad(*seat);
        *seat=NULL;
        if (user>=2) runtime_profile_seat_left(user);
    }
    pthread_mutex_unlock(&lock);
}

static int valid(int32_t handle) { return handle>=1 && handle<=MAX_PLAYERS && opened_user[handle]; }
static ABI int32_t pad_init(void) { pthread_mutex_lock(&lock); initialized=1; pthread_mutex_unlock(&lock); return 0; }
volatile int runtime_pad_opened;
static ABI int32_t pad_open(int32_t user, int32_t type, int32_t index, const void *param) {
    (void)param;
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (user<1 || user>MAX_PLAYERS) return ERR_INVALID_ARG;
    if (type!=0 && type!=2) return ERR_INVALID_ARG; /* standard / special port */
    if (index) return ERR_INVALID_ARG;
    int *flag=&opened_user[user];
    pthread_mutex_lock(&lock);
    int already=*flag; *flag=1;
    pthread_mutex_unlock(&lock);
    if (already) return ERR_ALREADY_OPENED;
    if (user==1) puts("Runtime: pad opened for user 1 (SDL gamepad or keyboard)");
    else printf("Runtime: pad opened for user %d (gamepad %d)\n",user,user);
    return user; /* PAD_HANDLE for user 1 */
}
static ABI int32_t pad_close(int32_t handle) {
    if (!valid(handle)) return ERR_INVALID_HANDLE;
    opened_user[handle]=0; return 0;
}
static ABI int32_t pad_read_state(int32_t handle, PadData *data) {
    if (!valid(handle)) return ERR_INVALID_HANDLE;
    if (!data) return ERR_INVALID_ARG;
    pthread_mutex_lock(&lock);
    const int first=handle==PAD_HANDLE;
    if (first) { sample(data); if (++reads>=30) runtime_pad_opened=1; }
    else sample_extra(handle,data);
    pthread_mutex_unlock(&lock);
    /* Phase 2 input timing: one timestamp per sample, no button values. */
    runtime_rollback_diag_pad_sample(handle - 1, data->connected ? 1 : 0);
    if (first) runtime_user_events(); /* users 2..4 logging in or out (local co-op) */
    return 0;
}
/* Buffered read: the port samples once per call, so one entry is returned. */
static ABI int32_t pad_read(int32_t handle, PadData *data, int32_t count) {
    if (!valid(handle)) return ERR_INVALID_HANDLE;
    if (!data || count<1 || count>64) return ERR_INVALID_ARG;
    pad_read_state(handle,data);
    return 1;
}
static ABI int32_t pad_info(int32_t handle, ControllerInfo *info) {
    if (!valid(handle)) return ERR_INVALID_HANDLE;
    if (!info) return ERR_INVALID_ARG;
    memset(info,0,sizeof(*info));
    info->pixel_density=44.86f; info->resolution_x=1920; info->resolution_y=943;
    /* The game's own stick when the launcher has no dead zone (2 keeps the old report); a
     * configured zone is what the pad also applies above. */
    info->dead_zone_left=(uint8_t)(deadzone_percent(0) ? deadzone_percent(0) : 2);
    info->dead_zone_right=(uint8_t)(deadzone_percent(1) ? deadzone_percent(1) : 2);
    info->connection_type=0; info->connected=1; info->device_class=0;
    pthread_mutex_lock(&lock);
    current_gamepad();
    info->connected_count=connected_count ? connected_count : 1;
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t pad_vibration(int32_t handle, const uint8_t *param) {
    if (!valid(handle)) return ERR_INVALID_HANDLE;
    if (!param) return ERR_INVALID_ARG;
    pthread_mutex_lock(&lock);
    SDL_Gamepad *g=handle==PAD_HANDLE ? current_gamepad() : extra_gamepad(handle);
    /* The menu's vibration strength scales the game's motors (0: off). */
    const unsigned percent=(unsigned)exmbogpu_vibration_percent();
    bool rumbled=false;
    if (g) rumbled=SDL_RumbleGamepad(g,(uint16_t)(param[0]*257u*percent/100u),(uint16_t)(param[1]*257u*percent/100u),1000);
    /* The first request with the motors on, in the log: whether the game asks and the pad takes it. */
    static bool logged;
    if (!logged && (param[0] || param[1])) {
        logged=true;
        printf("Runtime: vibration %u/%u at %u%% -> %s\n",param[0],param[1],percent,
               !g ? "no gamepad" : rumbled ? "sent" : SDL_GetError());
        fflush(stdout);
    }
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t pad_ok_handle(int32_t handle) { return valid(handle) ? 0 : ERR_INVALID_HANDLE; }
static ABI int32_t pad_ok_handle_flag(int32_t handle, uint8_t flag) { (void)flag; return pad_ok_handle(handle); }

static ABI int32_t pad_light_bar(int32_t handle, const uint8_t *rgb) {
    if (!valid(handle)) return ERR_INVALID_HANDLE;
    (void)rgb; return 0;
}
static const RuntimeExport exports[]={
    {"scePadSetLightBar",pad_light_bar}, {"scePadResetLightBar",pad_ok_handle},
    {"scePadInit",pad_init}, {"scePadOpen",pad_open}, {"scePadClose",pad_close},
    {"scePadReadState",pad_read_state}, {"scePadRead",pad_read},
    {"scePadGetControllerInformation",pad_info}, {"scePadSetVibration",pad_vibration},
    {"scePadResetOrientation",pad_ok_handle},
    {"scePadSetAngularVelocityDeadbandState",pad_ok_handle_flag}, {"scePadSetTiltCorrectionState",pad_ok_handle_flag},
    {"scePadSetMotionSensorState",pad_ok_handle_flag},
};
uintptr_t runtime_pad_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_pad_report(void) {
    printf("Runtime: pad reads=%zu, gamepad=%s\n",reads,gamepad ? SDL_GetGamepadName(gamepad) : "none");
    runtime_menu_pointer_report();
    if (edge_log_on()) {
        /* One line, one printf: concurrent threads used to splice their output into the middle
         * of this report because it was printed piece by piece (issue #8). */
        char report[4096];
        size_t at = 0;
        int n = snprintf(report, sizeof(report), "Runtime: input edge counts (opt-in, this run only):");
        if (n > 0) at = (size_t)n < sizeof(report) ? (size_t)n : sizeof(report) - 1;
        for (int source=0;source<EDGE_SOURCES;++source)
            for (int b=0;b<32;++b)
                if (edge_counts[source][b]) {
                    const char *name=edge_bit_name(1u<<b);
                    if (name && at + 1 < sizeof(report)) {
                        n = snprintf(report + at, sizeof(report) - at, " %s/%s=%u",edge_source_names[source],name,edge_counts[source][b]);
                        if (n > 0) at += (size_t)n < sizeof(report) - at ? (size_t)n : sizeof(report) - at - 1;
                    }
                }
        static const char *const directions[4]={"up","right","down","left"};
        for (int i=0;i<4;++i) if (edge_direction_counts[i] && at + 1 < sizeof(report)) {
            n = snprintf(report + at, sizeof(report) - at, " stick/%s=%u",directions[i],edge_direction_counts[i]);
            if (n > 0) at += (size_t)n < sizeof(report) - at ? (size_t)n : sizeof(report) - at - 1;
        }
        for (int i=0;i<4;++i) if (edge_drift_counts[i] && at + 1 < sizeof(report)) {
            n = snprintf(report + at, sizeof(report) - at, " stick_drift/%s=%u",directions[i],edge_drift_counts[i]);
            if (n > 0) at += (size_t)n < sizeof(report) - at ? (size_t)n : sizeof(report) - at - 1;
        }
        if (at + 1 < sizeof(report)) report[at++] = '\n';
        report[at] = '\0';
        printf("%s", report);
    }
}

/* probe --gamepad: runs before any game state exists, so it uses its own SDL gamepad and leaves
 * the lock and statics above alone. run.py parses this line; keep the format. */
static const char *label_name(SDL_GamepadButtonLabel label) {
    switch (label) {
    case SDL_GAMEPAD_BUTTON_LABEL_A: return "a";
    case SDL_GAMEPAD_BUTTON_LABEL_B: return "b";
    case SDL_GAMEPAD_BUTTON_LABEL_X: return "x";
    case SDL_GAMEPAD_BUTTON_LABEL_Y: return "y";
    case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return "cross";
    case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return "circle";
    case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: return "square";
    case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return "triangle";
    default: return "unknown";
    }
}
int runtime_pad_describe(void) {
    SDL_Gamepad *g=NULL;
    const bool ready=SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    /* No event loop yet, so pads show up only after a pump: poll for about 300 ms. */
    for (int waited=0; ready && !g && waited<30; ++waited) {
        SDL_PumpEvents();
        int count=0;
        SDL_JoystickID *ids=SDL_GetGamepads(&count);
        if (ids && count>0) g=SDL_OpenGamepad(ids[0]);
        SDL_free(ids);
        if (!g) SDL_Delay(10);
    }
    if (!g) puts("Gamepad: none");
    else {
        const char *type=SDL_GetGamepadStringForType(SDL_GetGamepadType(g));
        const char *name=SDL_GetGamepadName(g);
        printf("Gamepad: type=%s south=%s east=%s west=%s north=%s name=%s\n",
               type ? type : "unknown",
               label_name(SDL_GetGamepadButtonLabel(g,SDL_GAMEPAD_BUTTON_SOUTH)),
               label_name(SDL_GetGamepadButtonLabel(g,SDL_GAMEPAD_BUTTON_EAST)),
               label_name(SDL_GetGamepadButtonLabel(g,SDL_GAMEPAD_BUTTON_WEST)),
               label_name(SDL_GetGamepadButtonLabel(g,SDL_GAMEPAD_BUTTON_NORTH)),
               name ? name : "unknown");
        SDL_CloseGamepad(g);
    }
    if (ready) {
        /* Multi-instance (EXMBO_PAD_INDEX): print SDL's order so each game can be given its own
         * controller without guessing. The index is the position in this list. */
        int pads=0;
        SDL_JoystickID *ids=SDL_GetGamepads(&pads);
        printf("Gamepads: %d\n",pads);
        for (int i=0;ids && i<pads;++i) {
            const char *name=SDL_GetGamepadNameForID(ids[i]);
            printf("  [%d] %s\n",i,name ? name : "unknown");
        }
        SDL_free(ids);
    }
    if (ready) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    return g!=NULL;
}
