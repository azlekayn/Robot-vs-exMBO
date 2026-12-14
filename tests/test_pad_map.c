/* EXMBO_PAD_MAP / EXMBO_KEY_MAP parsing (src/runtime_pad.c). */
#define _GNU_SOURCE
#include <assert.h>
#include "../src/runtime_pad.c"

int exmbogpu_overlay_captures_input(void) { return 0; }
int exmbogpu_vibration_percent(void) { return 100; }
void exmbogpu_request_screenshot(void) {}
void runtime_user_events(void) {}
/* Profiles (runtime_profiles.c): every seat has one unless a test says otherwise. */
static unsigned not_ready, seats_left;
int runtime_profile_seat_ready(int user) { return !(not_ready & (1u<<user)); }
void runtime_profile_seat_left(int user) { seats_left|=1u<<user; }
static int devices_seen;
void runtime_profile_device(int user, const char *serial, const char *path, const char *guid) { (void)user; (void)serial; (void)path; (void)guid; ++devices_seen; }
static int pause_keys;
void exmbogpu_mouse_pause_key(void) { ++pause_keys; }
static int aim_style;
int exmbogpu_mouse_aim_style(void) { return aim_style; }
static int aim_sensitivity=100;
int exmbogpu_mouse_aim_sensitivity(void) { return aim_sensitivity; }
static int mouse_click=1;
int exmbogpu_mouse_click(void) { return mouse_click; }
/* Menu pointer (runtime_menu_pointer.c): the pad polls it only for scripted pointer input. */
int runtime_menu_pointer_active(void) { return 0; }
uint32_t runtime_menu_pointer(uint64_t now, uint32_t gamepad, float moved, int wheel) {
    (void)now; (void)moved; (void)wheel; return gamepad;
}
void runtime_menu_pointer_script(int on, float x, float y, int down, int right, int wheel) {
    (void)on; (void)x; (void)y; (void)down; (void)right; (void)wheel;
}
void runtime_menu_pointer_report(void) {}
static int title_test;
int runtime_menu_pointer_title(void) { return title_test; }
static int eula_test;
int runtime_menu_pointer_eula(void) { return eula_test; }
/* The overlay's choice box (gpu/exmbogpu.h), stubbed for the title-prompt state machine. */
static char choice_title_seen[128];
static char choice_items_seen[2][64];
static int choice_count_seen, choice_begin_calls, choice_wait_release_seen;
static int choice_result=-1;
int exmbogpu_choice_begin(const char *title, const char *const *items, const char *const *images,
                          int count, int focus, int wait_release) {
    (void)images; (void)focus;
    ++choice_begin_calls;
    choice_count_seen=count; choice_wait_release_seen=wait_release;
    snprintf(choice_title_seen,sizeof(choice_title_seen),"%s",title ? title : "");
    for (int i=0;i<count && i<2;++i)
        snprintf(choice_items_seen[i],sizeof(choice_items_seen[i]),"%s",items[i] ? items[i] : "");
    return 1;
}
int exmbogpu_choice_poll(void) { return choice_result; }
void exmbogpu_choice_end(void) {}
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    (void)table; (void)count; (void)name;
    return 0;
}

/* PS4 buttons a host source presses in `map`. */
static uint32_t pressed_by(const ButtonMap *map, int source) {
    uint32_t ps=0;
    for (size_t i=0;i<map->count;++i) if (map->entries[i].source==source) ps|=map->entries[i].ps;
    return ps;
}

int main(void) {
    /* rc11 keyboard rows, Start and Select/right-touchpad, without old IJKL directions. */
    const ButtonSource defaults[]={
        {SDL_SCANCODE_I,BTN_SQUARE}, {SDL_SCANCODE_O,BTN_TRIANGLE},
        {SDL_SCANCODE_P,BTN_R1}, {SDL_SCANCODE_LEFTBRACKET,BTN_L1},
        {SDL_SCANCODE_J,BTN_CROSS}, {SDL_SCANCODE_K,BTN_CIRCLE},
        {SDL_SCANCODE_L,BTN_R2}, {SDL_SCANCODE_SEMICOLON,BTN_L2},
        {SDL_SCANCODE_RETURN,BTN_OPTIONS}, {SDL_SCANCODE_RSHIFT,CLICK_RIGHT},
        {SDL_SCANCODE_TAB,CLICK_LEFT}, {SDL_SCANCODE_Z,BTN_L3}, {SDL_SCANCODE_C,BTN_R3},
    };
    assert(key_map.count==sizeof(defaults)/sizeof(*defaults));
    for (size_t i=0;i<sizeof(defaults)/sizeof(*defaults);++i)
        assert(pressed_by(&key_map,defaults[i].source)==defaults[i].ps);
    assert(!pressed_by(&key_map,SDL_SCANCODE_SPACE));
    assert(!pressed_by(&key_map,SDL_SCANCODE_LSHIFT));
    assert(!pressed_by(&key_map,SDL_SCANCODE_BACKSPACE));
    assert(SDL_GetScancodeFromName("[")==SDL_SCANCODE_LEFTBRACKET);
    assert(SDL_GetScancodeFromName(";")==SDL_SCANCODE_SEMICOLON);
    assert(SDL_GetScancodeFromName("Right Shift")==SDL_SCANCODE_RSHIFT);
    PadData direction={0};
    neutral(&direction);
    key_axis(&direction.left_y,true,false);
    key_axis(&direction.left_x,true,false);
    assert(direction.left_y==0 && direction.left_x==0);
    neutral(&direction);
    key_axis(&direction.left_y,false,true);
    key_axis(&direction.left_x,false,true);
    assert(direction.left_y==255 && direction.left_x==255);
    ButtonMap keys=key_map;
    assert(apply_button_map(&keys,NULL,true)==0 && apply_button_map(&keys,"",true)==0);
    assert(keys.count==key_map.count);

    /* Swap: Q presses Cross, Space presses Triangle; Space no longer presses Cross. */
    assert(apply_button_map(&keys," cross = Q , triangle=Space",true)==2);
    assert(pressed_by(&keys,SDL_SCANCODE_Q)==BTN_CROSS);
    assert(pressed_by(&keys,SDL_SCANCODE_SPACE)==BTN_TRIANGLE);
    assert(pressed_by(&keys,SDL_SCANCODE_I)==BTN_SQUARE);

    /* Names with spaces, any case; the last entry for a button wins. */
    ButtonMap again=key_map;
    assert(apply_button_map(&again,"CIRCLE=left shift,circle=Left Ctrl",true)==2);
    assert(pressed_by(&again,SDL_SCANCODE_LCTRL)==BTN_CIRCLE);
    assert(pressed_by(&again,SDL_SCANCODE_LSHIFT)==0);

    /* Bad entries are skipped and leave the defaults alone. */
    ButtonMap bad=key_map;
    assert(apply_button_map(&bad,"bogus=Q,cross=NotAKey,circle,=Q,square=,,",true)==0);
    assert(bad.count==key_map.count && pressed_by(&bad,SDL_SCANCODE_J)==BTN_CROSS);

    /* Gamepad: Xbox layout swap; 'touchpad' is the left click, Back stays the right click and
     * the real touchpad click keeps its fingers. */
    ButtonMap pad=pad_map;
    assert(apply_button_map(&pad,"cross=b,circle=a,touchpad=misc1",false)==3);
    assert(pressed_by(&pad,SDL_GAMEPAD_BUTTON_EAST)==BTN_CROSS);
    assert(pressed_by(&pad,SDL_GAMEPAD_BUTTON_SOUTH)==BTN_CIRCLE);
    assert(pressed_by(&pad,SDL_GAMEPAD_BUTTON_MISC1)==CLICK_LEFT);
    assert(pressed_by(&pad,SDL_GAMEPAD_BUTTON_BACK)==CLICK_RIGHT);
    assert(pressed_by(&pad,SDL_GAMEPAD_BUTTON_TOUCHPAD)==BTN_TOUCHPAD);
    assert(apply_button_map(&pad,"touchpad_right=guide,touchpad_left=paddle1",false)==2);
    assert(pressed_by(&pad,SDL_GAMEPAD_BUTTON_BACK)==0 && pressed_by(&pad,SDL_GAMEPAD_BUTTON_GUIDE)==CLICK_RIGHT);
    assert(pressed_by(&pad,SDL_GAMEPAD_BUTTON_MISC1)==0 && pressed_by(&pad,SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1)==CLICK_LEFT);
    assert(apply_button_map(&pad,"cross=Space",false)==0); /* a key name is no gamepad button */
    /* Keyboard: each side has a key of its own. */
    assert(pressed_by(&key_map,SDL_SCANCODE_TAB)==CLICK_LEFT && pressed_by(&key_map,SDL_SCANCODE_RSHIFT)==CLICK_RIGHT);
    ButtonMap sides=key_map;
    assert(apply_button_map(&sides,"touchpad_right=Delete",true)==1);
    assert(pressed_by(&sides,SDL_SCANCODE_RSHIFT)==0 && pressed_by(&sides,SDL_SCANCODE_DELETE)==CLICK_RIGHT);
    /* Comma and Equals stand for the two separator keys; Escape is an ordinary key. */
    ButtonMap marks=key_map;
    assert(apply_button_map(&marks,"cross=Comma,circle=equals,square=Escape",true)==3);
    assert(pressed_by(&marks,SDL_SCANCODE_COMMA)==BTN_CROSS && pressed_by(&marks,SDL_SCANCODE_EQUALS)==BTN_CIRCLE);
    assert(pressed_by(&marks,SDL_SCANCODE_ESCAPE)==BTN_SQUARE);

    /* Mouse names on the keyboard map (any case); they take the button from its default key. */
    ButtonMap mouse=key_map;
    assert(apply_button_map(&mouse,"square=Mouse Left,triangle=mouse right,circle=Mouse Middle,"
                                   "l1=Wheel Up,r1=wheel down,l2=Mouse Back,r2=Mouse Forward",true)==7);
    assert(pressed_by(&mouse,MOUSE_LEFT)==BTN_SQUARE && pressed_by(&mouse,SDL_SCANCODE_I)==0);
    assert(pressed_by(&mouse,MOUSE_RIGHT)==BTN_TRIANGLE && pressed_by(&mouse,MOUSE_MIDDLE)==BTN_CIRCLE);
    assert(pressed_by(&mouse,WHEEL_UP)==BTN_L1 && pressed_by(&mouse,WHEEL_DOWN)==BTN_R1);
    assert(pressed_by(&mouse,MOUSE_BACK)==BTN_L2 && pressed_by(&mouse,MOUSE_FORWARD)==BTN_R2);
    assert(apply_button_map(&pad_map,"cross=Mouse Left",false)==0); /* the gamepad map has no mouse */

    /* Menu-less mouse clicks: left is Cross, right is Circle, and neither is left for the key
     * map when custom bindings use them. Off, the key map keeps them;
     * a focus click presses nothing. A known game menu keeps its own hit-tested pointer. */
    PadData click={0};
    assert(mouse_click_buttons(&click,SDL_BUTTON_LMASK|SDL_BUTTON_RMASK,1,false,false)==0);
    assert(click.buttons==(BTN_CROSS|BTN_CIRCLE));
    /* The launcher's square=Mouse Left entry sees no mouse left after the mapping, so the same
     * click does not also press Square. */
    ButtonMap click_map=key_map;
    assert(apply_button_map(&click_map,"square=Mouse Left",true)==1);
    click=(PadData){0};
    bool no_keys[SDL_SCANCODE_COUNT]={0};
    const bool no_wheel_click[2]={false,false};
    const SDL_MouseButtonFlags left_mask=mouse_click_buttons(&click,SDL_BUTTON_LMASK,1,false,false);
    uint32_t also_pressed=0;
    for (size_t i=0;i<click_map.count;++i)
        if (source_down(click_map.entries[i].source,no_keys,left_mask,no_wheel_click)) also_pressed|=click_map.entries[i].ps;
    assert(also_pressed==0 && click.buttons==BTN_CROSS);
    click=(PadData){0};
    assert(mouse_click_buttons(&click,SDL_BUTTON_LMASK,0,false,false)==SDL_BUTTON_LMASK && !click.buttons);
    click=(PadData){0};
    assert(mouse_click_buttons(&click,SDL_BUTTON_LMASK,-1,false,false)==0 && !click.buttons);
    click=(PadData){0};
    assert(mouse_click_buttons(&click,SDL_BUTTON_LMASK,1,true,false)==SDL_BUTTON_LMASK && !click.buttons);
    /* First-run usage agreement (SEQ::CSeqEula, the /riyoukiyaku_mc movie): its buttons cannot be
     * hit-tested and its focused control is Decline, so the blind left click must press nothing
     * (tester 2026-12-09: a click confirmed Decline). The right click stays Circle (back), and the
     * click is still taken out of the mask the key map reads, so a launcher Mouse Left row does
     * not press Square instead. */
    click=(PadData){0};
    assert(mouse_click_buttons(&click,SDL_BUTTON_LMASK,1,false,true)==0 && !click.buttons);
    click=(PadData){0};
    assert(mouse_click_buttons(&click,SDL_BUTTON_RMASK,1,false,true)==0 && click.buttons==BTN_CIRCLE);
    click=(PadData){0};
    assert(mouse_click_buttons(&click,SDL_BUTTON_LMASK|SDL_BUTTON_RMASK,1,false,true)==0 &&
           click.buttons==BTN_CIRCLE);
    /* Off the agreement screen the left click still confirms. */
    click=(PadData){0};
    assert(mouse_click_buttons(&click,SDL_BUTTON_LMASK,1,false,false)==0 && click.buttons==BTN_CROSS);

    /* Sources: mouse masks, wheel pulses, and keys only inside the scancode range. */
    bool held[SDL_SCANCODE_COUNT]={0};
    held[SDL_SCANCODE_E]=true;
    const bool no_wheel[2]={false,false}, up[2]={true,false};
    assert(source_down(SDL_SCANCODE_E,held,0,no_wheel) && !source_down(SDL_SCANCODE_Q,held,0,no_wheel));
    assert(source_down(MOUSE_LEFT,held,SDL_BUTTON_LMASK,no_wheel));
    assert(!source_down(MOUSE_RIGHT,held,SDL_BUTTON_LMASK,no_wheel));
    assert(source_down(MOUSE_BACK,held,SDL_BUTTON_X1MASK,no_wheel));
    assert(source_down(MOUSE_FORWARD,held,SDL_BUTTON_X2MASK,no_wheel));
    assert(source_down(WHEEL_UP,held,0,up) && !source_down(WHEEL_DOWN,held,0,up));

    /* Two notches up: press, gap, press, then idle; the other direction stays up. */
    SDL_SetAtomicInt(&wheel_ticks[0],2);
    const uint64_t t0=1000;
    assert(wheel_held(0,t0) && wheel_held(0,t0+WHEEL_PRESS_US-1));
    assert(!wheel_held(0,t0+WHEEL_PRESS_US));
    const uint64_t t1=t0+WHEEL_PRESS_US+WHEEL_GAP_US;
    assert(wheel_held(0,t1) && !wheel_held(0,t1+WHEEL_PRESS_US));
    assert(!wheel_held(0,t1+WHEEL_PRESS_US+WHEEL_GAP_US));
    assert(!wheel_held(1,t1));
    /* Notches beyond the limit are dropped, and the menu drops the rest. */
    SDL_Event spin={0};
    spin.type=SDL_EVENT_MOUSE_WHEEL; spin.wheel.integer_y=-10;
    mouse_watch(NULL,&spin);
    assert(SDL_GetAtomicInt(&wheel_ticks[1])==WHEEL_MAX_PENDING);
    drop_wheel();
    assert(SDL_GetAtomicInt(&wheel_ticks[1])==0 && !wheel_held(1,t1));

    /* The pause key tells the window once per press; L1 + touchpad right (photo mode) does not,
     * and neither does a gamepad's Select (the same button, not from the keyboard: #36). */
    PadData menu={0};
    menu.buttons=CLICK_RIGHT; note_pause_key(&menu,CLICK_RIGHT); note_pause_key(&menu,CLICK_RIGHT);
    assert(pause_keys==1);
    menu.buttons=0; note_pause_key(&menu,0);
    menu.buttons=CLICK_RIGHT|BTN_L1; note_pause_key(&menu,CLICK_RIGHT);
    assert(pause_keys==1);
    menu.buttons=0; note_pause_key(&menu,0);
    menu.buttons=CLICK_RIGHT; note_pause_key(&menu,CLICK_RIGHT);
    assert(pause_keys==2);
    menu.buttons=0; note_pause_key(&menu,0);
    menu.buttons=CLICK_RIGHT; note_pause_key(&menu,0);
    assert(pause_keys==2);

    /* L2 aim: the right stick follows the mouse's movement while L2 is held, then lets go. */
    SDL_Event glide={0};
    glide.type=SDL_EVENT_MOUSE_MOTION;
    PadData item={0};
    item.right_x=item.right_y=128; item.timestamp=50000000;
    glide.motion.xrel=500.0f; mouse_watch(NULL,&glide);
    apply_mouse_aim(&item);                                   /* no L2: untouched, motion dropped */
    assert(item.right_x==128 && item.right_y==128);
    item.buttons=BTN_L2; item.timestamp+=16000;
    glide.motion.xrel=10.0f; glide.motion.yrel=-5.0f; mouse_watch(NULL,&glide);
    apply_mouse_aim(&item);                                   /* right and up, partly tilted */
    assert(item.right_x>128 && item.right_x<255 && item.right_y<128 && item.right_y>0);
    const uint8_t tilt=item.right_x;
    item.right_x=item.right_y=128; item.timestamp+=16000;     /* a gap between mouse reports */
    apply_mouse_aim(&item);
    assert(item.right_x==tilt);
    item.right_x=item.right_y=128; item.timestamp+=AIM_HOLD_US; /* stopped: the stick is let go */
    apply_mouse_aim(&item);
    assert(item.right_x==128 && item.right_y==128);
    glide.motion.xrel=-400.0f; glide.motion.yrel=0; mouse_watch(NULL,&glide);
    item.timestamp+=16000;
    apply_mouse_aim(&item);                                   /* fast to the left: full tilt */
    assert(item.right_x==0 && item.right_y==128);

    /* Absolute: the offset from where the mouse was at the L2 press, kept while the mouse rests. */
    aim_style=1;
    item.buttons=0; item.timestamp+=16000;
    apply_mouse_aim(&item);                                   /* L2 released: forget the centre */
    item.buttons=BTN_L2; item.right_x=item.right_y=128;
    glide.motion.xrel=100.0f; glide.motion.yrel=0; mouse_watch(NULL,&glide);
    item.timestamp+=16000;
    apply_mouse_aim(&item);                                   /* half way to full tilt */
    assert(item.right_x==128+63 && item.right_y==128);
    item.right_x=item.right_y=128; item.timestamp+=AIM_HOLD_US*4;
    apply_mouse_aim(&item);                                   /* resting: still pointing there */
    assert(item.right_x==128+63);
    glide.motion.xrel=1000.0f; mouse_watch(NULL,&glide);
    apply_mouse_aim(&item);                                   /* far past the edge: full tilt */
    assert(item.right_x==255);
    item.right_x=128;
    glide.motion.xrel=-200.0f; mouse_watch(NULL,&glide);
    apply_mouse_aim(&item);                                   /* back by the radius: centred, let go */
    assert(item.right_x==128 && item.right_y==128);
    aim_sensitivity=50;                                       /* half: twice the mouse for the same stick */
    glide.motion.xrel=100.0f; mouse_watch(NULL,&glide);
    apply_mouse_aim(&item);
    assert(item.right_x==128+31);
    aim_sensitivity=100;
    aim_style=0;

    /* The title-screen quit prompt: the Circle/B that opens it is consumed, the choice box
     * holds every button while it is open, and B everywhere else stays the game's. */
    title_test=1; choice_result=-1; title_prompt=0; title_circle_down=0; hold_after_capture=0;
    choice_begin_calls=0; choice_wait_release_seen=0; choice_title_seen[0]=0; choice_items_seen[0][0]=0;
    setenv("EXMBO_LANGUAGE","1",1);
    PadData title={0};
    assert(title_prompt_step(&title,title_test,1)==TITLE_STEP_NONE); /* no press yet */
    title.buttons=BTN_CIRCLE;
    assert(title_prompt_step(&title,title_test,1)==TITLE_STEP_HANDLED);
    assert(title_prompt==1 && title.buttons==0 && hold_after_capture==1);
    assert(choice_begin_calls==1 && choice_count_seen==2 && choice_wait_release_seen==1);
    assert(!strcmp(choice_title_seen,"Quit Robot vs exMBO?"));
    assert(!strcmp(choice_items_seen[0],"Yes") && !strcmp(choice_items_seen[1],"No"));
    title.buttons=BTN_CROSS; /* every button is held while the box is up */
    assert(title_prompt_step(&title,1,1)==TITLE_STEP_HANDLED && title.buttons==0);
    choice_result=1; /* No */
    assert(title_prompt_step(&title,1,1)==TITLE_STEP_HANDLED);
    assert(title_prompt==0 && title.buttons==0);
    title.buttons=BTN_CIRCLE; /* the same held B is not a new press */
    assert(title_prompt_step(&title,1,1)==TITLE_STEP_NONE && title_prompt==0);
    assert(title.buttons==BTN_CIRCLE); /* outside the prompt, B is the game's */
    title.buttons=0; assert(title_prompt_step(&title,1,1)==TITLE_STEP_NONE);
    hold_after_capture=0; /* what sample() does once a released pad is seen */
    title.buttons=BTN_CIRCLE; assert(title_prompt_step(&title,1,1)==TITLE_STEP_HANDLED);
    choice_result=0; title.buttons=0; /* Yes */
    assert(title_prompt_step(&title,1,1)==TITLE_STEP_QUIT);
    /* B in every other screen is not consumed and does not open the prompt. */
    title_prompt=0; title_circle_down=0; hold_after_capture=0; title_test=0;
    title.buttons=BTN_CIRCLE;
    assert(title_prompt_step(&title,title_test,1)==TITLE_STEP_NONE);
    assert(title_prompt==0 && title.buttons==BTN_CIRCLE && hold_after_capture==0);
    /* A B already held when the title appears is not a new press. */
    title_test=1;
    assert(title_prompt_step(&title,title_test,1)==TITLE_STEP_NONE && title_prompt==0);
    title.buttons=0; assert(title_prompt_step(&title,title_test,1)==TITLE_STEP_NONE);
    title.buttons=BTN_CIRCLE; assert(title_prompt_step(&title,title_test,1)==TITLE_STEP_HANDLED);
    /* The B that closed another dialog is still held: it does not open the prompt. */
    choice_result=1; title.buttons=0; assert(title_prompt_step(&title,1,1)==TITLE_STEP_HANDLED);
    title_prompt=0; title_circle_down=0; hold_after_capture=1; title.buttons=BTN_CIRCLE;
    assert(title_prompt_step(&title,1,1)==TITLE_STEP_NONE && title_prompt==0);
    assert(title.buttons==BTN_CIRCLE && hold_after_capture==1);
    /* pt-BR follows the overlay's EXMBO_LANGUAGE rule (7/17). */
    title_prompt=0; title_circle_down=0; hold_after_capture=0; title.buttons=0;
    setenv("EXMBO_LANGUAGE","17",1);
    assert(title_prompt_step(&title,1,1)==TITLE_STEP_NONE);
    title.buttons=BTN_CIRCLE;
    assert(title_prompt_step(&title,1,1)==TITLE_STEP_HANDLED);
    assert(!strcmp(choice_title_seen,"Sair do Robot vs exMBO?"));
    assert(!strcmp(choice_items_seen[0],"Sim") && !strcmp(choice_items_seen[1],"Não"));
    choice_result=1; title.buttons=0; assert(title_prompt_step(&title,1,1)==TITLE_STEP_HANDLED);
    unsetenv("EXMBO_LANGUAGE");
    title_prompt=0; title_circle_down=0; hold_after_capture=0; title_test=0;

    /* The wait-for-release decision: gamepad Circle yes, a right-click no, a keyboard Circle
     * only when its key is one of the box's cancel keys (Esc/Backspace). */
    PadData release={0}; release.buttons=BTN_CIRCLE;
    mouse_circle_pressed=false;
    assert(circle_needs_release(&release,0)==1);          /* gamepad */
    assert(circle_needs_release(&release,BTN_CIRCLE)==0); /* default LShift */
    mouse_circle_pressed=true;
    assert(circle_needs_release(&release,BTN_CIRCLE)==0); /* right click */
    mouse_circle_pressed=false;
    ButtonMap saved=key_map;
    assert(apply_button_map(&key_map,"circle=Escape",true)==1);
    assert(circle_needs_release(&release,BTN_CIRCLE)==1);
    key_map=saved;

    /* Stick dead zone and hysteresis: a stick resting near the edge must not chatter, and the
     * configured percentage is a radial distance, not one axis. */
    bool engaged=false;
    assert(exmbo_parse_deadzone(NULL)==0 && exmbo_parse_deadzone("")==0);
    assert(exmbo_parse_deadzone("0")==0 && exmbo_parse_deadzone("12")==12);
    assert(exmbo_parse_deadzone("50")==50);
    assert(exmbo_parse_deadzone("-1")==-1 && exmbo_parse_deadzone("51")==-1 &&
           exmbo_parse_deadzone("12x")==-1);
    assert(!exmbo_stick_engaged(0,0,10,&engaged));
    assert(!exmbo_stick_engaged(1000,1000,10,&engaged));      /* ~4 %: inside */
    assert(exmbo_stick_engaged(3600,0,10,&engaged));          /* ~11 %: leaves */
    assert(exmbo_stick_engaged(3300,0,10,&engaged));          /* ~10 %: still out */
    assert(exmbo_stick_engaged(3000,0,10,&engaged));          /* ~9 %: still out */
    assert(!exmbo_stick_engaged(2500,0,10,&engaged));         /* ~7.6 %: release */
    assert(!exmbo_stick_engaged(3200,0,10,&engaged));         /* ~9.7 %: below enter */
    assert(exmbo_stick_engaged(3600,0,10,&engaged));          /* a real push re-enters */
    /* The same distance diagonally is still outside (radial, not per-axis). */
    bool diagonal=false;
    assert(exmbo_stick_engaged(2600,2600,10,&diagonal));

    /* Direction edges used by EXMBO_INPUT_EDGE_LOG, with the same release gap. */
    bool dirs[4]={false,false,false,false};
    assert(exmbo_stick_directions(0,0,10,dirs)==0);
    assert(exmbo_stick_directions(0,-4000,10,dirs)==EXMBO_DIR_UP);
    assert(exmbo_stick_directions(0,-3000,10,dirs)==EXMBO_DIR_UP);   /* 9 %: held */
    assert(exmbo_stick_directions(0,-2000,10,dirs)==0);              /* 6 %: released */
    assert(exmbo_stick_directions(4000,0,10,dirs)==EXMBO_DIR_RIGHT);
    assert(exmbo_stick_directions(0,4000,10,dirs)==EXMBO_DIR_DOWN);
    assert(exmbo_stick_directions(-4000,0,10,dirs)==EXMBO_DIR_LEFT);
    assert(exmbo_stick_directions(4000,-4000,10,dirs)==(EXMBO_DIR_UP|EXMBO_DIR_RIGHT));
    /* The per-edge log prints a direction only when its whole travel stayed in the drift band. */
    assert(exmbo_stick_is_drift(exmbo_stick_magnitude_sq(1000,0),EXMBO_STICK_DRIFT_LIMIT));
    assert(exmbo_stick_is_drift(exmbo_stick_magnitude_sq(2500,1500),EXMBO_STICK_DRIFT_LIMIT));
    assert(!exmbo_stick_is_drift(exmbo_stick_magnitude_sq(10000,0),EXMBO_STICK_DRIFT_LIMIT));
    /* Privacy: only the mouse, the wheel and the menu pointer get per-edge lines. A player's
     * pad presses and keyboard keys are counted in the exit summary, never printed one by one. */
    assert(edge_per_edge(EDGE_MOUSE) && edge_per_edge(EDGE_WHEEL) && edge_per_edge(EDGE_MENU));
    assert(!edge_per_edge(EDGE_PAD) && !edge_per_edge(EDGE_KEY) && !edge_per_edge(EDGE_INJECT));

    /* L2/R2: a trigger resting around the old fixed 30 threshold does not repeat. */
    bool trigger=false;
    assert(!exmbo_trigger_button(39,&trigger));
    assert(exmbo_trigger_button(40,&trigger));
    assert(exmbo_trigger_button(30,&trigger));   /* hysteresis: still pressed */
    assert(exmbo_trigger_button(21,&trigger));
    assert(!exmbo_trigger_button(20,&trigger));
    assert(!exmbo_trigger_button(39,&trigger));  /* below press again */

    /* The pointer's wheel and hover decisions. */
    assert(!exmbo_wheel_adjusts(true,-1,2));       /* the notch that enters the row */
    assert(exmbo_wheel_adjusts(true,2,2));         /* already resting on the slider */
    assert(!exmbo_wheel_adjusts(false,2,2));       /* a list is not a slider */
    assert(exmbo_hover_item(true,3)==-1);          /* hover only focuses a list */
    assert(exmbo_hover_item(false,3)==3);
    assert(!exmbo_menu_pointer_activates(false,true)); /* a wheel alone does not wake it */
    assert(exmbo_menu_pointer_activates(true,false));
    assert(exmbo_menu_pointer_activates(true,true));

    /* One physical pad reported twice: the Flydigi names, a path, and a harmless pair. */
    assert(exmbo_same_pad("Flydigi Vader 5 Pro","/dev/hidraw17","Flydigi Vader 5 Pro",
                          "Flydigi_Vader_5_Pro","/dev/input/event24","Generic X-Box pad"));
    assert(exmbo_same_pad("","/dev/input/event24","Generic X-Box pad",
                          "","/dev/input/event24","Generic X-Box pad"));
    assert(!exmbo_same_pad("pad A","/dev/input/event1","Controller A",
                           "pad B","/dev/input/event2","Controller B"));
    assert(!exmbo_same_pad("","/dev/input/event1","Pad",
                           "","/dev/input/event2","Pad")); /* too short to guess */

    puts("PASS: pad and key maps");
}
