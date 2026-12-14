/* Several games on one PC (tools/multi-instance.sh): EXMBO_PAD_INDEX=n gives player 1 the nth
 * pad SDL reports and keeps the other pads out of local co-op. Without it every game process
 * took the first pad, so one controller drove every instance. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <unistd.h>
#include "../src/runtime_pad.c"
void runtime_rollback_diag_pad_sample(int player, int connected) {
    (void)player;
    (void)connected;
}
#ifdef _WIN32
#define setenv(name, value, overwrite) _putenv_s(name, value)
#endif

int exmbogpu_overlay_captures_input(void) { return 0; }
int exmbogpu_vibration_percent(void) { return 100; }
void runtime_user_events(void) {}
static int not_ready, seats_left;
int runtime_profile_seat_ready(int user) { return !(not_ready & (1u<<user)); }
void runtime_profile_seat_left(int user) { seats_left|=1u<<user; }
void runtime_profile_device(int user, const char *serial, const char *path, const char *guid) {
    (void)user; (void)serial; (void)path; (void)guid;
}
int exmbogpu_stick_deadzone_percent(void) { return 0; }
void exmbogpu_request_screenshot(void) {}
int exmbogpu_mouse_prompt_distance(void) { return 0; }
void exmbogpu_mouse_pause_key(void) {}
int exmbogpu_mouse_aim_style(void) { return 0; }
int exmbogpu_mouse_aim_sensitivity(void) { return 100; }
int exmbogpu_mouse_click(void) { return 0; }
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    (void)table; (void)count; (void)name;
    return 0;
}
int runtime_menu_pointer_active(void) { return 0; }
int runtime_menu_pointer_title(void) { return 0; }
int runtime_menu_pointer_eula(void) { return 0; }
int exmbogpu_choice_begin(const char *title, const char *const *items, const char *const *images,
                          int count, int focus, int wait_release) {
    (void)title; (void)items; (void)images; (void)count; (void)focus; (void)wait_release; return 0;
}
int exmbogpu_choice_poll(void) { return -1; }
void exmbogpu_choice_end(void) {}
uint32_t runtime_menu_pointer(uint64_t now, uint32_t gamepad, float moved, int wheel) {
    (void)now; (void)moved; (void)wheel; return gamepad;
}
void runtime_menu_pointer_script(int on, float x, float y, int down, int right, int wheel) {
    (void)on; (void)x; (void)y; (void)down; (void)right; (void)wheel;
}
void runtime_menu_pointer_report(void) {}

static void pump(void) { SDL_UpdateJoysticks(); SDL_UpdateGamepads(); }
static SDL_Joystick *attach(SDL_VirtualJoystickDesc *desc, const char *name) {
    desc->name=name;
    const SDL_JoystickID id=SDL_AttachVirtualJoystick(desc);
    assert(id!=0);
    SDL_Joystick *joystick=SDL_OpenJoystick(id);
    assert(joystick);
    return joystick;
}

int main(void) {
#ifdef _WIN32
    _putenv_s("EXMBO_PAD_FILE","");
#else
    unsetenv("EXMBO_PAD_FILE");
#endif
    setenv("SDL_VIDEODRIVER","dummy",1);
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT,"0x1d50/0x6189");
    assert(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_GAMEPAD));
    assert(pad_init()==0 && pad_open(1,0,0,NULL)==1);

    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes=SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons=SDL_GAMEPAD_BUTTON_COUNT;
    desc.button_mask=(1u<<SDL_GAMEPAD_BUTTON_COUNT)-1;
    desc.axis_mask=(1u<<SDL_GAMEPAD_AXIS_COUNT)-1;
    desc.vendor_id=0x1d50;
    desc.product_id=0x6189;
    SDL_Joystick *first=attach(&desc,"multi instance pad 1");
    SDL_Joystick *second=attach(&desc,"multi instance pad 2");
    pump();

    /* Pick the index the second pad actually got, so the test does not depend on SDL's order. */
    int count=0, wanted=-1;
    SDL_JoystickID *ids=SDL_GetGamepads(&count);
    assert(ids && count==2);
    for (int i=0;i<count;++i) if (ids[i]==SDL_GetJoystickID(second)) wanted=i;
    SDL_free(ids);
    assert(wanted>=0);
    char index[16];
    snprintf(index,sizeof(index),"%d",wanted);
    setenv("EXMBO_PAD_INDEX",index,1);

    /* The two pads move differently: player 1 must hear the second one only. */
    assert(SDL_SetJoystickVirtualAxis(first,SDL_GAMEPAD_AXIS_LEFTX,-32768));
    assert(SDL_SetJoystickVirtualAxis(second,SDL_GAMEPAD_AXIS_LEFTX,32767));
    pump();
    PadData d;
    assert(pad_read_state(1,&d)==0);
    assert(d.left_x==255);

    /* The first pad is not offered to local co-op: its press joins nothing. */
    assert(SDL_SetJoystickVirtualButton(first,SDL_GAMEPAD_BUTTON_START,true));
    pump();
    runtime_pad_users();
    usleep(300000);
    pump();
    assert(extra_gamepad(2)==NULL);
    assert(runtime_pad_users()==0);

    SDL_Quit();
    puts("pad index test: ok");
    return 0;
}
