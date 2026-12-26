/* Pure input decisions shared by the pad and the menu pointer.
 *
 * Nothing here calls SDL, reads guest memory or prints: the tests exercise the thresholds and
 * hysteresis directly, so a stuck direction or a stray wheel notch stays a unit-test question
 * instead of something only a live game can show. */
#ifndef EXMBO_INPUT_POLICY_H
#define EXMBO_INPUT_POLICY_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* The most a stick dead zone may be, in percent of full travel (the launcher caps it there too:
 * more would swallow the useful part of the stick). */
#define EXMBO_STICK_MAX_DEADZONE 50

/* Parses EXMBO_DEADZONE_LEFT/RIGHT: empty is the game's own stick (0), 1..50 is a percentage,
 * anything else is -1 (the caller keeps the default and logs it). */
static inline int exmbo_parse_deadzone(const char *text) {
    if (!text || !*text) return 0;
    char *end = NULL;
    const long value = strtol(text, &end, 10);
    if (!end || *end || value < 0 || value > EXMBO_STICK_MAX_DEADZONE) return -1;
    return (int)value;
}

/* Whether a stick at (x, y) is past its dead zone.
 *
 * `percent` is the distance from the centre, in percent of full travel, and the zone is radial:
 * a diagonal push counts by its distance from the centre, not by one axis. Once the stick has
 * left the zone it stays out until it comes back to 80 % of that distance, so a stick resting
 * near the edge cannot chatter left/right on a setting. `engaged` is the caller's state and is
 * updated in place. 0 means no port dead zone: the game's own stick sees every value. */
static inline bool exmbo_stick_engaged(int16_t x, int16_t y, int percent, bool *engaged) {
    if (percent <= 0) {
        *engaged = x != 0 || y != 0;
        return *engaged;
    }
    if (percent > EXMBO_STICK_MAX_DEADZONE) percent = EXMBO_STICK_MAX_DEADZONE;
    const int64_t enter = (int64_t)(32767.0 * percent / 100.0);
    const int64_t leave = enter * 4 / 5;
    const int64_t magnitude = (int64_t)x * x + (int64_t)y * y;
    if (*engaged) {
        if (magnitude <= leave * leave) *engaged = false;
    } else if (magnitude > enter * enter) {
        *engaged = true;
    }
    return *engaged;
}

/* The cardinal directions a stick is past `percent` on, with the same 80 % release. Used by the
 * opt-in edge log to show a drifting stick; the game itself still reads the analog axes. */
enum { EXMBO_DIR_UP = 1u, EXMBO_DIR_RIGHT = 2u, EXMBO_DIR_DOWN = 4u, EXMBO_DIR_LEFT = 8u };
static inline unsigned exmbo_stick_directions(int16_t x, int16_t y, int percent, bool held[4]) {
    if (percent <= 0) percent = 1;
    if (percent > EXMBO_STICK_MAX_DEADZONE) percent = EXMBO_STICK_MAX_DEADZONE;
    const int64_t enter = (int64_t)(32767.0 * percent / 100.0);
    const int64_t leave = enter * 4 / 5;
    /* SDL's Y grows down. */
    const int64_t value[4] = {-(int64_t)y, (int64_t)x, (int64_t)y, -(int64_t)x};
    unsigned directions = 0;
    for (int i = 0; i < 4; ++i) {
        if (held[i]) {
            if (value[i] <= leave) held[i] = false;
        } else if (value[i] > enter) {
            held[i] = true;
        }
        if (held[i]) directions |= 1u << i;
    }
    return directions;
}

/* A stick direction that never travels beyond this much of the full range is a drift/chatter
 * candidate, not a deliberate menu push. The edge log prints only those, so a player's real
 * presses stay out of the log (their counts are still in the exit summary). */
#define EXMBO_STICK_DRIFT_LIMIT 10
static inline int64_t exmbo_stick_magnitude_sq(int16_t x, int16_t y) {
    return (int64_t)x * x + (int64_t)y * y;
}
static inline int64_t exmbo_stick_limit_sq(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    const int64_t limit = (int64_t)(32767.0 * percent / 100.0);
    return limit * limit;
}
static inline bool exmbo_stick_is_drift(int64_t peak_sq, int percent) {
    return peak_sq <= exmbo_stick_limit_sq(percent);
}

/* L2/R2 become a digital button with a gap between press and release: a trigger resting near
 * 12 % (or a noisy Hall sensor) must not repeat a press every frame. The analog value itself
 * is unchanged, so an analog L2 aim still sees the whole travel. */
#define EXMBO_TRIGGER_PRESS 40
#define EXMBO_TRIGGER_RELEASE 20
static inline bool exmbo_trigger_button(int value, bool *engaged) {
    if (*engaged) {
        if (value <= EXMBO_TRIGGER_RELEASE) *engaged = false;
    } else if (value >= EXMBO_TRIGGER_PRESS) {
        *engaged = true;
    }
    return *engaged;
}

/* A wheel notch may move a game setting only when it is a deliberate turn on a slider the pointer
 * was already on: the notch that also makes the pointer enter a row must not change that row. */
static inline bool exmbo_wheel_adjusts(bool slider, int hover_part, int hit) {
    return slider && hover_part == hit;
}

/* A list row changes on a click, not because the pointer merely passed over it. Hovering a
 * Selector still focuses it (so the help line follows the pointer), but leaves its value alone. */
static inline int exmbo_hover_item(bool selector, int item) {
    return selector ? -1 : item;
}

/* A wheel event alone must not wake the menu pointer: while the mouse is captured for gameplay
 * the cursor is at an arbitrary last position, and a stray notch would then click/change whatever
 * row is under it. Real pointer movement still wakes it, and then the wheel works as before. */
static inline bool exmbo_menu_pointer_activates(bool moved, bool wheel) {
    (void)wheel;
    return moved;
}

/* Whether the game was told that circle is its enter button (Controls' "Menu confirmation":
 * EXMBO_MENU_CONFIRM_SWAP=1). runtime_services.c answers the game's
 * sceSystemServiceParamGetInt(1000) from it, and the game then takes that button as confirm, so
 * the menu pointer sends the same bits for the mouse's click and right button: a fixed Cross
 * would cancel under the circle layout. */
static inline bool exmbo_menu_circle_confirms(const char *menu_confirm_swap) {
    return menu_confirm_swap && menu_confirm_swap[0] == '1';
}

/* Two SDL gamepads can be one physical controller: the Flydigi Vader 5 Pro exposes a vendor HID
 * interface and an XInput one ("Flydigi Vader 5 Pro" / "Flydigi_Vader_5_Pro"), and Steam Input
 * adds a copy of the same pad. Compare what the drivers report, ignoring case and punctuation. */
static inline size_t exmbo_identity(const char *in, char *out, size_t size) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p && n + 1 < size; ++p) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9')) {
            out[n++] = (char)((*p >= 'A' && *p <= 'Z') ? *p - 'A' + 'a' : *p);
        }
    }
    out[n] = 0;
    return n;
}
static inline bool exmbo_same_pad(const char *serial_a, const char *path_a, const char *name_a,
                                  const char *serial_b, const char *path_b, const char *name_b) {
    char a[128], b[128];
    if (serial_a && *serial_a && serial_b && *serial_b) {
        exmbo_identity(serial_a, a, sizeof(a));
        exmbo_identity(serial_b, b, sizeof(b));
        if (*a && !strcmp(a, b)) return true;
    }
    if (path_a && *path_a && path_b && *path_b && !strcmp(path_a, path_b)) return true;
    const size_t na = exmbo_identity(name_a, a, sizeof(a));
    const size_t nb = exmbo_identity(name_b, b, sizeof(b));
    if (na >= 8 && nb >= 8) {
        if (na == nb && !strcmp(a, b)) return true;
        if (na < nb && strstr(b, a)) return true;
        if (nb < na && strstr(a, b)) return true;
    }
    return false;
}

#endif
