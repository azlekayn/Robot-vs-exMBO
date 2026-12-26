/* The mouse on a game's menus. The games draw their menus with Flash-like players that take no
 * pointer input, so the port reads which menu is up and what is under the pointer from the game's
 * own objects, and makes that item the game's selection: hovering an item selects it, a click
 * selects it and presses the enter button (Cross, or Circle when Controls' Menu confirmation says
 * circle confirms), so a click always confirms and the right button always goes back.
 *
 *   - A screen is known by the vtable of its object, found in a small table of the engine's live
 *     tasks (the slot changes between visits, so the table is searched).
 *   - Item boxes are in the game's 1920x1080 picture; the pointer is mapped there through the
 *     presenter's centred 16:9 fit (vk_presenter.cpp FitImage), so any window or render size works.
 *   - The selection moves on the game's thread, through the game's own code: at load the port
 *     points one call in each menu's per-frame input function at a stub (in a page after the
 *     image) that runs menu_hook / dialog_hook first. The hook takes the port's request and does
 *     what the menu does after a d-pad step, for any distance: it writes the cursor and calls the
 *     menu's redraw and move sound. So the selection lands on the item under the pointer at once,
 *     as on a PC menu, with the highlight, help line and sound of a single step.
 *   - Clicks, the right button, the wheel and slider changes are still pad presses (one at a time,
 *     PRESS_US down, GAP_US up), sent once the selection is on the target.
 *   - The mouse becomes a menu pointer when it moves on a known screen (the window lets go of it
 *     and shows the cursor), and gives way when a gamepad button is pressed or the screen closes.
 *   - A build whose code does not match (no hooks) falls back to stepping the d-pad one press at a
 *     time until the cursor is on the target.
 * Guest memory is read from the pad thread with process_vm_readv, so a stale pointer cannot fault.
 *
 * Maxi Boost ON 1.15 (CUSA18683, CUSA18758, CUSA15006), the screens known so far:
 *   - The main menu, (anonymous)::COutHudMainMenu: int tab at +0x528, row at +0x52c. Its input
 *     state 0x5da860 (hud in r15) is hooked at its first call (0x380f10, the held-buttons read).
 *     A row step writes the row, sets the 3-frame cooldown +0x53c and calls 0x5d93d0(hud) (row
 *     highlight, help line); a tab step writes the tab, resets the row, calls 0x5db430(hud, tab,
 *     1 left / 2 right) (slide) and sets the 6-frame cooldown +0x538. Both then play sound
 *     0xfdb96981 through 0x3c60d0. Rows whose bit is clear in *(*(hud+0x550)+0x10+tab*0x30) are
 *     disabled; the row counts are u32[6] at 0xc57e60 (0xc57e80 when [0x1dce7f0]->vt[0x50]()).
 *   - Every dialog (settings, OK, Yes/No): one window class, (anonymous)::CStandardUi_
 *     GeneralPurposeDialogWindow, with active/hidden bytes at +0x528/+0x529 and a list of components
 *     (count int16 at +0x576, pointers from +0x578). A component has focused/selectable/disabled
 *     bytes at +0x8/+0xa/+0xb and its layout y, width and height at +0xc/+0x10/+0x14; up and down
 *     move the focus to the next selectable one. The dialog is centred on the screen: a component
 *     at layout y is at 540 - (bottom + 57) / 2 + y, bottom being the lowest component's end, and
 *     its row 80 px narrower than its width, centred at x 970 (measured on five dialogs); a button
 *     bar (OK) is as wide as the window's content (+0x564), and a list's rows as its width.
 *     Sliders (SpinEdit, ValueEdit) change with left/right; lists (Selector) own up/down, with the
 *     selected item at +0x30, the item count at +0x28, the visible rows at +0x24, the first visible
 *     item at +0x2c and the row height (less 4 px) at +0x1c.
 *     The window's input state 0x5cdbb0 is hooked at its menu-input call (0x0b42d90, window in
 *     rdi). A focus move is what the window does for a component's up/down: listener op 6 with the
 *     old component's id (0xb42a80), setFocus (vt +0x38) true on the new one, false on the old one,
 *     sound 0x7b2d1b2f. A list item is selected by writing +0x30: every Selector notices +0x30 !=
 *     +0x34 (the last drawn item) in its update, scrolls, redraws and reports it (sound, op 6).
 * (Static analysis: ~/mbon-scratch/decomp2/FINDINGS.md of the port's notes.) */
#define _GNU_SOURCE
#include "runtime.h"
#include "input_policy.h"
#include "gpu/exmbogpu.h"
#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/uio.h>
#include <unistd.h>
#endif

enum { BTN_UP=0x10, BTN_RIGHT=0x20, BTN_DOWN=0x40, BTN_LEFT=0x80, BTN_L1=0x400, BTN_R1=0x800,
       BTN_CIRCLE=0x2000, BTN_CROSS=0x4000 };

/* The pad bits behind the mouse's two buttons. The mouse keeps its meaning — a click confirms and
 * the right button goes back — in the layout the game was told: with Controls' "Menu
 * confirmation" on circle the game takes Circle as confirm, so the click sends Circle and the
 * right button Cross. Fixed Cross/Circle would cancel on a click and confirm on a right-click
 * (a quit or delete dialog) under the circle layout. See exmbo_menu_circle_confirms. */
static uint32_t confirm_press(void) {
    return exmbo_menu_circle_confirms(getenv("EXMBO_MENU_CONFIRM_SWAP")) ? BTN_CIRCLE : BTN_CROSS;
}
static uint32_t back_press(void) {
    return exmbo_menu_circle_confirms(getenv("EXMBO_MENU_CONFIRM_SWAP")) ? BTN_CROSS : BTN_CIRCLE;
}
enum { PRESS_US=50000, GAP_US=60000, MOVE_PX=12, MAX_TABS=8, MAX_TABLE=256, MAX_COMPONENTS=64,
       MAX_STEPS=24, /* presses toward one target before giving up (an item it cannot reach) */
       WAIT_US=1000000 /* for a hooked move to show before giving up (a request the game refused) */ };

typedef struct { float x0, y0, x1, y1; } Box;
typedef struct {
    const char *title;
    uint64_t registry, registry_end; /* the engine's live task table */
    /* The main menu */
    uint64_t menu_vtable;
    uint32_t tab_offset, row_offset; /* int32 cursor fields of the HUD object */
    int tabs; float tab_edge[MAX_TABS+1]; float tab_y0, tab_y1; /* tab i spans tab_edge[i..i+1] */
    int rows[MAX_TABS];              /* rows of each tab; the lists wrap */
    Box row0; float row_step;        /* the first row's box, and the distance between rows */
    /* Dialogs */
    uint64_t dialog_vtable;
    /* The title screen: SEQ::CSeqMenuTitleLogo, the same object on all 1.15 releases. */
    uint64_t title_vtable;
    /* The first-run usage agreement: SEQ::CSeqEula (the /riyoukiyaku_mc screen). Its buttons are
     * in the movie and the port cannot hit-test them, a click there acts on Decline (tester
     * 2026-12-09), so the pad thread must not let a blind mouse click press Cross there
     * (runtime_pad.c). */
    uint64_t eula_vtable;
    struct { uint64_t selector[3], slider[3], button[3], icon[2]; } parts; /* component vtables */
} Game;

static const Game games[]={
    /* Main menu tabs: CPU Battle, Online Battle, Free Battle, Briefing Room, Customize, Options;
     * tab and row reset to 0 on a tab change; the tabs do not wrap. */
    {"CUSA18683",0x801dced00,0x801dcf400,
     0x801246948,0x528,0x52c,6,{424,660,890,1110,1344,1580,1840},88,168,{4,6,1,5,8,8},{500,246,1180,318},88,
     0x801246840,0x801205b50,0x801211640,{{0x801246370,0x801246460,0x8012463f8},{0x801246620,0x801246690,0x801246598},
                  {0x801246768,0x801246308,0x801246700},{0x8012464c8,0x801246530}}},
    /* The US release: the 1.15 eboot has the same code and objects at these sites. */
    {"CUSA18758",0x801dced00,0x801dcf400,
     0x801246948,0x528,0x52c,6,{424,660,890,1110,1344,1580,1840},88,168,{4,6,1,5,8,8},{500,246,1180,318},88,
     0x801246840,0x801205b50,0x801211640,{{0x801246370,0x801246460,0x8012463f8},{0x801246620,0x801246690,0x801246598},
                  {0x801246768,0x801246308,0x801246700},{0x8012464c8,0x801246530}}},
    /* The Asia release: the 1.15 eboot has the same code and objects at these sites. */
    {"CUSA15006",0x801dced00,0x801dcf400,
     0x801246948,0x528,0x52c,6,{424,660,890,1110,1344,1580,1840},88,168,{4,6,1,5,8,8},{500,246,1180,318},88,
     0x801246840,0x801205b50,0x801211640,{{0x801246370,0x801246460,0x8012463f8},{0x801246620,0x801246690,0x801246598},
                  {0x801246768,0x801246308,0x801246700},{0x8012464c8,0x801246530}}},
};

/* The game code the hooks use (image offsets, 1.15). A site is the 5-byte call the stub takes the
 * place of; `before` are the bytes just before it, checked with the call's target at install. */
typedef struct {
    uint64_t site, callee; const char *before;
    const char *stub_prefix; /* the guest's object into rdi, before the hook is called */
} HookSite;
static const struct {
    HookSite menu, dialog;
    uint64_t menu_row_redraw, menu_tab_slide, sound, sound_system, row_counts, row_counts_alt, mode;
    uint64_t dialog_notify;
} mbon={
    {0x5da886,0x380f10,"49 89 ff 49 8b 45 00 48 89 45 d0","4c 89 ff" /* mov rdi, r15 */},
    {0x5cdc5a,0xb42d90,"80 bb 29 05 00 00 00 75 16 48 89 df",""},
    0x5d93d0,0x5db430,0x3c60d0,0x1e4cb80,0xc57e60,0xc57e80,0x1dce7f0,
    0xb42a80,
};
enum { SOUND_MENU_MOVE=0xfdb96981u, SOUND_DIALOG_MOVE=0x7b2d1b2fu };

enum Kind { PART_OTHER, PART_SELECTOR, PART_SLIDER, PART_BUTTON, PART_ICON };
typedef struct {
    uint64_t addr;
    enum Kind kind;
    bool focused, selectable, disabled;
    int y, w, h;
    int selected, count, visible, first, row_h; /* lists */
} Part;

/* What a click or hover asked for, carried out one press at a time. */
enum Action { ACT_NONE, ACT_CROSS, ACT_LEFT, ACT_RIGHT, ACT_CIRCLE };

static const Game *game;
static int title_checked;
static struct {
    uint64_t screen;   /* the object the targets are for (0: none) */
    bool active, was_down, was_right;
    int target_tab, target_row; bool confirm; /* main menu */
    int target_part, target_item; enum Action action; int adjust; /* dialogs; adjust: left/right presses left */
    int steps;         /* presses toward the current target (without hooks) */
    uint64_t since;    /* when the current target was set (with hooks) */
    int hover_a, hover_b; /* what the pointer was last over (hooks: a request per change) */
    int phase; uint64_t until; uint32_t held; /* phase 0 idle, 1 pressing `held`, 2 gap */
    size_t clicks, presses;
} mp={.target_tab=-1,.target_row=-1,.target_part=-1,.target_item=-1,.hover_a=-1,.hover_b=-1};
static uint64_t title_screen; /* the live title task, 0 when not up */
static int title_logged;
static uint64_t eula_screen; /* the live first-run agreement task, 0 when not up */
static int eula_logged;

/* Same opt-in switch as runtime_pad.c: stdout only, never the net-diag / Collect-logs files. */
static int edge_log(void) {
    static int on=-1;
    if (on<0) { const char *e=getenv("EXMBO_INPUT_EDGE_LOG"); on=e && e[0]=='1'; }
    return on;
}

static struct { bool on, down, right, moved; float x, y; int wheel; } script;
void runtime_menu_pointer_script(int on, float x, float y, int down, int right, int wheel) {
    script.moved=on && (!script.on || x!=script.x || y!=script.y);
    script.on=on; script.x=x; script.y=y; script.down=down; script.right=right;
    script.wheel+=wheel;
}

static bool guest_read(uint64_t addr, void *out, size_t size) {
#ifdef _WIN32
    /* ReadProcessMemory returns FALSE instead of faulting on an unmapped address, like
     * process_vm_readv on Linux: a stale guest pointer is "not read", never a crash. */
    SIZE_T done=0;
    return ReadProcessMemory(GetCurrentProcess(),(const void *)(uintptr_t)addr,out,
                             (SIZE_T)size,&done)==TRUE && done==(SIZE_T)size;
#else
    struct iovec local={out,size}, remote={(void *)(uintptr_t)addr,size};
    return process_vm_readv(getpid(),&local,1,&remote,1,0)==(ssize_t)size;
#endif
}
static uint64_t guest_q(uint64_t addr) { uint64_t v=0; return guest_read(addr,&v,8) ? v : 0; }

/* ------------------------------------------------------------------ hooks --- */
/* The request the pad thread posts and the game's thread carries out (under req_lock; the game's
 * thread only tries the lock, so it never waits on the pad thread). */
enum ReqKind { REQ_TAB, REQ_ROW, REQ_FOCUS };
static pthread_mutex_t req_lock=PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint32_t seq, done;  /* done==seq: nothing to do */
    uint64_t screen;     /* the HUD or window it is for */
    enum ReqKind kind;
    int a, b;            /* tab, row / component index, list item (-1: none) */
    uint64_t component;  /* REQ_FOCUS: the component at index a when posted */
} req;
static unsigned char *base;   /* the image, when the hooks are in */
static bool hooked_menu, hooked_dialog;
static size_t hooked_moves;
/* The title task's vtable and constructor are checked once, at install. A build whose bytes do
 * not match gets no title prompt (the rest of the pointer still works). */
static int title_signature;

static void post(uint64_t screen, enum ReqKind kind, int a, int b, uint64_t component) {
    pthread_mutex_lock(&req_lock);
    req.screen=screen; req.kind=kind; req.a=a; req.b=b; req.component=component;
    ++req.seq;
    pthread_mutex_unlock(&req_lock);
}
static void cancel_request(void) {
    pthread_mutex_lock(&req_lock);
    req.done=req.seq;
    pthread_mutex_unlock(&req_lock);
}

#define AT(type, offset) (*(type *)(base+(offset)))
#define FIELD(type, object, offset) (*(type *)(uintptr_t)((object)+(offset)))
typedef void (ABI *VoidFn)(uint64_t);
typedef void (ABI *TabSlideFn)(uint64_t, uint32_t, int32_t);
typedef uint64_t (ABI *SoundFn)(uint64_t, uint32_t, int32_t, int32_t, int32_t);
typedef bool (ABI *ModeFn)(uint64_t);
typedef void (ABI *NotifyFn)(uint64_t, int32_t, int64_t, int64_t);
typedef int32_t (ABI *IdFn)(uint64_t);
typedef bool (ABI *FocusFn)(uint64_t, bool);
typedef uint32_t (ABI *HeldFn)(void);
typedef struct { uint64_t lo, hi; } MenuInput; /* 16 bytes: rax:rdx */
typedef MenuInput (ABI *MenuInputFn)(uint64_t);

static void play(uint32_t sound) {
    const uint64_t system=AT(uint64_t,mbon.sound_system);
    if (!system) return;
    const uint64_t voice=((SoundFn)(base+mbon.sound))(FIELD(uint64_t,system,0x20),sound,1,3,0);
    if (voice) FIELD(uint8_t,voice,0x13a)|=2;
}

static uint32_t menu_rows(uint32_t tab) {
    const uint64_t mode=AT(uint64_t,mbon.mode);
    const uint64_t table=mode && ((ModeFn)FIELD(uint64_t,FIELD(uint64_t,mode,0),0x50))(mode) ? mbon.row_counts_alt : mbon.row_counts;
    return AT(uint32_t,table+tab*4);
}
static bool menu_row_enabled(uint64_t hud, uint32_t tab, uint32_t row) {
    const uint64_t items=FIELD(uint64_t,hud,0x550);
    if (!items) return true;
    const uint64_t bits=FIELD(uint64_t,items,0x10+tab*0x30);
    return FIELD(uint32_t,bits,(row>>5)*4)>>(row&31)&1;
}
/* The main menu's request; false to try again next frame (a step still in its cooldown). */
static bool menu_apply(uint64_t hud) {
    const uint32_t tab=FIELD(uint32_t,hud,0x528), row=FIELD(uint32_t,hud,0x52c);
    if (tab>=6) return true;
    if (req.kind==REQ_TAB) {
        const uint32_t want=(uint32_t)req.a;
        if (want>=6 || want==tab) return true;
        if (FIELD(int32_t,hud,0x538)>1) return false; /* counts down after this call */
        uint32_t first=0;
        const uint32_t n=menu_rows(want);
        while (first<n && !menu_row_enabled(hud,want,first)) ++first;
        if (first>=n) return true;
        FIELD(uint32_t,hud,0x528)=want; FIELD(uint32_t,hud,0x52c)=first;
        ((TabSlideFn)(base+mbon.menu_tab_slide))(hud,want,want<tab ? 1 : 2);
        play(SOUND_MENU_MOVE);
        FIELD(int32_t,hud,0x538)=6;
        ++hooked_moves;
        return true;
    }
    if (req.kind!=REQ_ROW || (uint32_t)req.a!=tab) return true;
    const uint32_t want=(uint32_t)req.b;
    if (want==row || want>=menu_rows(tab) || !menu_row_enabled(hud,tab,want)) return true;
    if (FIELD(int32_t,hud,0x53c)>1) return false;
    FIELD(uint32_t,hud,0x52c)=want;
    FIELD(int32_t,hud,0x53c)=3;
    ((VoidFn)(base+mbon.menu_row_redraw))(hud);
    play(SOUND_MENU_MOVE);
    ++hooked_moves;
    return true;
}
static bool is_selector(uint64_t component) {
    const uint64_t vt=FIELD(uint64_t,component,0);
    for (int i=0;i<3;++i) if (vt==games[0].parts.selector[i]) return true;
    return false;
}
static bool dialog_apply(uint64_t window) {
    if (req.kind!=REQ_FOCUS) return true;
    const int16_t n=FIELD(int16_t,window,0x576);
    if (req.a<0 || req.a>=n) return true;
    const uint64_t target=FIELD(uint64_t,window,0x578+8*req.a);
    if (target!=req.component) return true;
    if (!FIELD(uint8_t,target,0x8)) {
        if (!FIELD(uint8_t,target,0xa) || FIELD(uint8_t,target,0xb)) return true;
        uint64_t old=0;
        for (int i=0;i<n;++i) {
            const uint64_t c=FIELD(uint64_t,window,0x578+8*i);
            if (FIELD(uint8_t,c,0x8)) old=c;
        }
        if (old) {
            const int32_t id=((IdFn)FIELD(uint64_t,FIELD(uint64_t,old,0),0x28))(old);
            ((NotifyFn)(base+mbon.dialog_notify))(window,6,id,0);
        }
        if (!((FocusFn)FIELD(uint64_t,FIELD(uint64_t,target,0),0x38))(target,true)) return true;
        if (old) ((FocusFn)FIELD(uint64_t,FIELD(uint64_t,old,0),0x38))(old,false);
        play(SOUND_DIALOG_MOVE);
        ++hooked_moves;
    }
    /* The list redraws, scrolls and sounds in its own update, this frame. */
    if (req.b>=0 && is_selector(target) && req.b<FIELD(int32_t,target,0x28) && FIELD(int32_t,target,0x30)!=req.b) {
        FIELD(int32_t,target,0x30)=req.b;
        ++hooked_moves;
    }
    return true;
}
static void take_request(uint64_t screen, bool (*apply)(uint64_t)) {
    if (pthread_mutex_trylock(&req_lock)) return;
    if (req.done!=req.seq && req.screen==screen && apply(screen)) req.done=req.seq;
    pthread_mutex_unlock(&req_lock);
}
static ABI uint32_t menu_hook(uint64_t hud) {
    take_request(hud,menu_apply);
    return ((HeldFn)(base+mbon.menu.callee))();
}
static ABI MenuInput dialog_hook(uint64_t window) {
    take_request(window,dialog_apply);
    return ((MenuInputFn)(base+mbon.dialog.callee))(window);
}

static size_t parse_hex(const char *text, unsigned char *out, size_t max) {
    size_t n=0;
    for (const char *p=text;*p && n<max;) {
        if (*p==' ') { ++p; continue; }
        unsigned v;
        if (sscanf(p,"%2x",&v)!=1) break;
        out[n++]=(unsigned char)v; p+=2;
    }
    return n;
}
/* Writes the stub for one site at `stub` and points the site's call at it; false (nothing written)
 * when the code there is not the expected code. */
static bool hook_site(unsigned char *image, size_t size, const HookSite *s, void *hook, unsigned char *stub) {
    unsigned char before[32];
    const size_t nb=parse_hex(s->before,before,sizeof(before));
    if (s->site<nb || s->site+5>size || s->callee>=size || image[s->site]!=0xe8 ||
        memcmp(image+s->site-nb,before,nb)) return false;
    int32_t rel;
    memcpy(&rel,image+s->site+1,4);
    if ((uint64_t)((int64_t)s->site+5+rel)!=s->callee) return false;
    size_t n=parse_hex(s->stub_prefix,stub,8);
    stub[n++]=0x48; stub[n++]=0xb8; /* movabs rax, hook */
    const uint64_t address=(uint64_t)(uintptr_t)hook;
    memcpy(stub+n,&address,8); n+=8;
    stub[n++]=0xff; stub[n++]=0xe0; /* jmp rax */
    const int64_t to=(int64_t)(intptr_t)stub-(int64_t)(intptr_t)(image+s->site+5);
    if (to!=(int32_t)to) return false;
    rel=(int32_t)to;
    memcpy(image+s->site+1,&rel,4);
    return true;
}
/* The title task is built by the `lea rax, [rip+...]` at image 0xd3a24, which names the vtable at
 * 0x1205b50; its typeinfo pointer sits just before it and its first slot is CSeqMenuTitleLogo's
 * destructor. All three are exact on all 1.15 releases (their .text and .rodata are identical).
 * The live object is found by the same task-table scan as the main menu and dialogs. */
static int title_signature_ok(const unsigned char *image, size_t size) {
    const size_t lea=0xd3a24, vtable=0x1205b50, typeinfo=0x1205b48;
    if (lea+7>size || vtable+8>size || typeinfo+8>size) return 0;
    if (image[lea]!=0x48 || image[lea+1]!=0x8d || image[lea+2]!=0x05) return 0;
    int32_t rel;
    memcpy(&rel,image+lea+3,4);
    if ((uint64_t)((int64_t)lea+7+rel)!=vtable) return 0;
    const uint64_t base=(uint64_t)(uintptr_t)image;
    uint64_t ti=0, slot=0;
    memcpy(&ti,image+typeinfo,8);
    memcpy(&slot,image+vtable,8);
    return ti==base+0x1205c10 && slot==base+0xe6ec0;
}

int runtime_menu_pointer_install(unsigned char *image, size_t size, unsigned char *page, size_t page_size) {
    title_signature=title_signature_ok(image,size);
    if (getenv("EXMBO_MENU_HOOKS") && !strcmp(getenv("EXMBO_MENU_HOOKS"),"0")) return 0;
    if (page_size<64) return 0;
    /* Only the two 32-byte stubs below are ours; bytes 64.. belong to other hook users
     * (runtime_rollback_diag.c's direct-call stub), so do not wipe the whole page. */
    memset(page,0xcc,64);
    hooked_menu=hook_site(image,size,&mbon.menu,(void *)menu_hook,page);
    hooked_dialog=hook_site(image,size,&mbon.dialog,(void *)dialog_hook,page+32);
    if (!hooked_menu && !hooked_dialog) return 0;
    base=image;
    printf("Runtime: menu pointer hooks: main menu %s, dialogs %s\n",hooked_menu ? "on" : "off",hooked_dialog ? "on" : "off");
    return 1;
}

/* ---------------------------------------------------------------- screens --- */
/* The live main menu, active dialog, title task and agreement task (0 when not up). */
static void find_screens(const Game *g, uint64_t *menu, uint64_t *dialog, uint64_t *title,
                         uint64_t *eula) {
    *menu=*dialog=*title=*eula=0;
    uint64_t table[MAX_TABLE];
    const size_t n=(size_t)(g->registry_end-g->registry)/8;
    if (n>MAX_TABLE || !guest_read(g->registry,table,n*8)) return;
    for (size_t i=0;i<n;++i) {
        if (!table[i]) continue;
        const uint64_t vt=guest_q(table[i]);
        if (vt==g->menu_vtable) *menu=table[i];
        else if (vt==g->dialog_vtable) {
            uint8_t flags[2]; /* active, hidden */
            if (guest_read(table[i]+0x528,flags,2) && flags[0] && !flags[1]) *dialog=table[i];
        } else if (title_signature && vt==g->title_vtable) *title=table[i];
        else if (vt==g->eula_vtable) *eula=table[i];
    }
}

/* A task seen behind a live menu/dialog is not the screen in front. The title and the usage
 * agreement are both sequence tasks: the agreement is destroyed (its destructor zeroes its task
 * table slot, 0x35f8e0) before the flow advances, so no separate active flag is needed. */
static uint64_t front_screen(uint64_t task, uint64_t menu, uint64_t dialog) {
    return (task && !menu && !dialog) ? task : 0;
}

/* The live task table, scanned once per frame at most: runtime_pad.c asks for the agreement flag
 * before it samples the pad, then for the title flag, then the pointer asks again; all three see
 * the same scan. The scan cannot wait for the pointer call: a frame's first ask refreshes it, so
 * the click suppression never lags a sample behind the screen (R2 r-fix 2026-12-14). */
static uint64_t front_menu, front_window, screens_at;
static int screens_scanned;
static void refresh_screens_now(void) {
    if (!title_checked) {
        title_checked=1;
        const char *title=runtime_savedata_title();
        for (size_t i=0;i<sizeof(games)/sizeof(*games);++i)
            if (!strcmp(title,games[i].title)) game=&games[i];
        if (!game) hooked_menu=hooked_dialog=false;
    }
    front_menu=front_window=0;
    title_screen=eula_screen=0;
    const Game *g=game;
    if (!g) return;
    uint64_t title, eula;
    find_screens(g,&front_menu,&front_window,&title,&eula);
    eula_screen=front_screen(eula,front_menu,front_window);
    /* The agreement is modal. If both tasks exist while the flow changes screens, it is the one in
     * front, so the title's quit prompt and its left click stay off until it closes (R2 low). */
    title_screen=eula_screen ? 0 : front_screen(title,front_menu,front_window);
}

static void refresh_screens(void) {
    const uint64_t now=SDL_GetTicks();
    if (screens_scanned && now==screens_at) return;
    screens_at=now;
    screens_scanned=1;
    refresh_screens_now();
}

static enum Kind part_kind(const Game *g, uint64_t vt) {
    for (int i=0;i<3;++i) {
        if (vt==g->parts.selector[i]) return PART_SELECTOR;
        if (vt==g->parts.slider[i]) return PART_SLIDER;
        if (vt==g->parts.button[i]) return PART_BUTTON;
    }
    for (int i=0;i<2;++i) if (vt==g->parts.icon[i]) return PART_ICON;
    return PART_OTHER;
}

/* The dialog's components; -1 when it cannot be read. */
static int read_dialog(const Game *g, uint64_t dialog, Part *parts) {
    int16_t count; int32_t window_w;
    uint64_t pointers[MAX_COMPONENTS];
    if (!guest_read(dialog+0x564,&window_w,4) || !guest_read(dialog+0x576,&count,2) || count<0 || count>MAX_COMPONENTS ||
        !guest_read(dialog+0x578,pointers,(size_t)count*8)) return -1;
    for (int i=0;i<count;++i) {
        Part *p=&parts[i];
        memset(p,0,sizeof(*p));
        uint8_t flags[4]; int32_t box[3];
        if (!guest_read(pointers[i]+0x8,flags,4) || !guest_read(pointers[i]+0xc,box,12)) return -1;
        p->addr=pointers[i];
        p->kind=part_kind(g,guest_q(pointers[i]));
        p->focused=flags[0]; p->selectable=flags[2]; p->disabled=flags[3];
        p->y=box[0]; p->w=box[1]; p->h=box[2];
        /* A button bar (OK) keeps its label's width: the bar spans the window's (+0x564). A list's
         * width is its rows' (the 80 px the others have aside included). */
        if (p->kind==PART_BUTTON && guest_q(pointers[i])==g->parts.button[1]) p->w=window_w;
        if (p->kind==PART_SELECTOR) p->w+=80;
        if (p->kind==PART_SELECTOR) {
            int32_t list[6]; /* +0x1c row height, +0x20 flags, +0x24 visible, +0x28 count, +0x2c first, +0x30 selected */
            if (!guest_read(pointers[i]+0x1c,list,sizeof(list))) return -1;
            p->row_h=list[0]+4; p->visible=list[2]; p->count=list[3]; p->first=list[4]; p->selected=list[5];
        } else if (p->kind==PART_SLIDER) {
            int32_t value; /* kept for the log: +0x28 */
            if (guest_read(pointers[i]+0x28,&value,4)) p->selected=value;
        }
    }
    return count;
}

/* Screen y of layout y 0 (the dialog is centred on its components). */
static float dialog_top(const Part *parts, int n) {
    int bottom=0;
    for (int i=0;i<n;++i)
        if (parts[i].kind!=PART_ICON && parts[i].h>0 && parts[i].y+parts[i].h>bottom) bottom=parts[i].y+parts[i].h;
    return 540.0f-(bottom+57)/2.0f;
}
static Box part_box(const Part *p, float top) {
    const float half=(p->w-80)/2.0f;
    return (Box){970-half,top+p->y,970+half,top+p->y+p->h};
}
/* The component (and list item) under x, y; -1 for none. */
static int hit_part(const Part *parts, int n, float x, float y, int *item) {
    const float top=dialog_top(parts,n);
    *item=-1;
    for (int i=0;i<n;++i) {
        const Part *p=&parts[i];
        if (!p->selectable || p->disabled) continue;
        const Box b=part_box(p,top);
        if (x<b.x0 || x>=b.x1 || y<b.y0 || y>=b.y1) continue;
        if (p->kind==PART_SELECTOR && p->row_h>0) {
            const int row=(int)((y-b.y0)/p->row_h);
            if (row<p->visible && p->first+row<p->count) *item=p->first+row;
        }
        return i;
    }
    return -1;
}

static void clear_targets(void) {
    mp.target_tab=mp.target_row=mp.target_part=mp.target_item=-1;
    mp.confirm=false; mp.action=ACT_NONE; mp.adjust=0; mp.steps=0; mp.since=0;
}
static void set_active(bool on) {
    if (mp.active==on) return;
    mp.active=on;
    exmbogpu_menu_pointer(on);
    if (!on) { clear_targets(); mp.hover_a=mp.hover_b=-1; cancel_request(); }
}

/* The pointer in the game's 1920x1080 picture; false outside the window. */
static bool pointer(float *gx, float *gy) {
    if (script.on) { *gx=script.x; *gy=script.y; return true; }
    SDL_Window *w=SDL_GetMouseFocus();
    int ww, wh;
    if (!w || !SDL_GetWindowSize(w,&ww,&wh) || ww<=0 || wh<=0) return false;
    float x, y;
    SDL_GetMouseState(&x,&y);
    const float scale=SDL_min(ww/1920.0f,wh/1080.0f);
    *gx=(x-(ww-1920.0f*scale)/2)/scale;
    *gy=(y-(wh-1080.0f*scale)/2)/scale;
    return *gx>=0 && *gy>=0 && *gx<1920 && *gy<1080;
}

static int hit_tab(const Game *g, float x, float y) {
    if (y<g->tab_y0 || y>=g->tab_y1) return -1;
    for (int i=0;i<g->tabs;++i) if (x>=g->tab_edge[i] && x<g->tab_edge[i+1]) return i;
    return -1;
}
static int hit_row(const Game *g, int tab, float x, float y) {
    if (tab<0 || tab>=g->tabs || x<g->row0.x0 || x>=g->row0.x1 || y<g->row0.y0) return -1;
    const int row=(int)((y-g->row0.y0)/g->row_step);
    const float top=g->row0.y0+row*g->row_step;
    return row<g->rows[tab] && y<top+(g->row0.y1-g->row0.y0) ? row : -1;
}

typedef struct { bool have; float x, y; bool clicked, right, moved; int wheel; uint64_t now; } Input;

/* A hooked target not reached in WAIT_US (the game refused it: a disabled row, a closed list). */
static bool waited_out(uint64_t now) {
    if (!mp.since) mp.since=now;
    if (now-mp.since<WAIT_US) return false;
    clear_targets(); cancel_request();
    return true;
}

/* The main menu: targets from the pointer (input), or the next press toward them (in NULL). */
static uint32_t main_menu(const Game *g, uint64_t hud, const Input *in, uint64_t now) {
    int32_t cursor[2];
    if (!guest_read(hud+g->tab_offset,&cursor[0],4) || !guest_read(hud+g->row_offset,&cursor[1],4)) return 0;
    const int tab=cursor[0], row=cursor[1];
    if (in) {
        if (!in->have) return 0;
        const int t=hit_tab(g,in->x,in->y), r=hit_row(g,tab,in->x,in->y);
        if (in->clicked && t>=0) {
            clear_targets(); mp.target_tab=t; ++mp.clicks;
            if (hooked_menu) post(hud,REQ_TAB,t,-1,0);
        } else if (in->clicked && r>=0) {
            clear_targets(); mp.target_row=r; mp.confirm=true; ++mp.clicks;
            if (hooked_menu) post(hud,REQ_ROW,tab,r,0);
        } else if (in->moved && r>=0 && !mp.confirm && mp.target_tab<0 && (tab!=mp.hover_a || r!=mp.hover_b)) { /* hover */
            mp.hover_a=tab; mp.hover_b=r;
            if (hooked_menu) post(hud,REQ_ROW,tab,r,0);
            else { mp.target_row=r; mp.steps=0; }
        }
        return 0;
    }
    if (hooked_menu) {
        if (mp.target_tab>=0) {
            if (tab==mp.target_tab) clear_targets(); else waited_out(now);
            return 0;
        }
        if (mp.target_row>=0 && mp.confirm) {
            if (row!=mp.target_row) { waited_out(now); return 0; }
            clear_targets();
            return confirm_press();
        }
        return 0;
    }
    /* Without hooks: one d-pad press at a time. */
    if (++mp.steps>MAX_STEPS) { clear_targets(); return 0; }
    if (mp.target_tab>=0 && tab!=mp.target_tab) return tab<mp.target_tab ? BTN_R1 : BTN_L1;
    mp.target_tab=-1;
    if (mp.target_row>=0 && tab>=0 && tab<g->tabs && row!=mp.target_row) {
        const int n=g->rows[tab], ahead=((mp.target_row-row)%n+n)%n;
        return ahead<=n-ahead ? BTN_DOWN : BTN_UP;
    }
    if (mp.target_row>=0 && mp.confirm) { clear_targets(); return confirm_press(); }
    clear_targets();
    return 0;
}

/* A dialog: targets from the pointer (input), or the next press toward them (in NULL). */
static uint32_t dialog(const Game *g, uint64_t window, const Input *in, uint64_t now) {
    Part parts[MAX_COMPONENTS];
    const int n=read_dialog(g,window,parts);
    if (n<=0) return 0;
    int focus=-1;
    for (int i=0;i<n;++i) if (parts[i].focused) focus=i;
    if (in) {
        if (!in->have) return 0;
        int item=-1;
        const int hit=hit_part(parts,n,in->x,in->y,&item);
        const Part *p=hit>=0 ? &parts[hit] : NULL;
        const Box b=p ? part_box(p,dialog_top(parts,n)) : (Box){0};
        bool aim=false; /* the selection should go to hit/item */
        int post_item=item;
        if (in->clicked && p) {
            clear_targets(); mp.target_part=hit; mp.target_item=item; ++mp.clicks; aim=true;
            /* A slider's right arrow (the last 70 px of its row) raises it; elsewhere a click focuses it. */
            if (p->kind==PART_SLIDER) { if (in->x>=b.x1-70) { mp.action=ACT_RIGHT; mp.adjust=1; } }
            else if (p->kind!=PART_SELECTOR || item>=0) mp.action=ACT_CROSS;
        } else if (in->right) {
            clear_targets(); ++mp.clicks;
            if (p && p->kind==PART_SLIDER) { mp.target_part=hit; mp.action=ACT_LEFT; mp.adjust=1; aim=true; } /* lowers it */
            else mp.action=ACT_CIRCLE; /* back */
        } else if (in->wheel && p && p->kind==PART_SLIDER &&
                   exmbo_wheel_adjusts(true,mp.hover_a,hit)) {
            /* The wheel adjusts a SpinEdit (the room type, a volume) only once the pointer is
             * already resting on it: a notch that arrives while the cursor enters the row, or a
             * stray notch while the mouse is hidden, must not move a game setting. */
            if (mp.target_part!=hit || (mp.action!=ACT_LEFT && mp.action!=ACT_RIGHT)) { clear_targets(); mp.adjust=0; }
            mp.target_part=hit; aim=true;
            /* Notches the other way cancel those not yet played. */
            int adjust=(mp.action==ACT_LEFT ? -mp.adjust : mp.adjust)+in->wheel;
            mp.action=adjust<0 ? ACT_LEFT : ACT_RIGHT; mp.adjust=adjust<0 ? -adjust : adjust;
            if (!mp.adjust) mp.action=ACT_NONE;
        } else if (in->moved && p && mp.action==ACT_NONE && (hit!=mp.hover_a || item!=mp.hover_b)) { /* hover */
            mp.hover_a=hit; mp.hover_b=item; aim=true;
            /* Hovering a list focuses it for the help line; its value changes on a click, not
             * because the pointer crossed the rows (a room setting must not toggle by itself). */
            post_item=exmbo_hover_item(p->kind==PART_SELECTOR,item);
            if (!hooked_dialog) { mp.target_part=hit; mp.target_item=post_item; mp.steps=0; }
        }
        if (aim && hooked_dialog) post(window,REQ_FOCUS,hit,post_item,parts[hit].addr);
        return 0;
    }
    if (mp.action==ACT_CIRCLE) { clear_targets(); return back_press(); }
    if (mp.target_part<0 || mp.target_part>=n) { clear_targets(); return 0; }
    const Part *t=&parts[mp.target_part];
    if (hooked_dialog) {
        if (focus!=mp.target_part || (t->kind==PART_SELECTOR && mp.target_item>=0 && t->selected!=mp.target_item)) {
            waited_out(now);
            return 0;
        }
    } else {
        if (++mp.steps>MAX_STEPS) { clear_targets(); return 0; }
        if (focus!=mp.target_part) {
            /* A list keeps up/down for its items: the focus cannot leave it that way. */
            if (focus<0 || parts[focus].kind==PART_SELECTOR) { clear_targets(); return 0; }
            return mp.target_part>focus ? BTN_DOWN : BTN_UP;
        }
        if (t->kind==PART_SELECTOR && mp.target_item>=0 && t->selected!=mp.target_item)
            return mp.target_item>t->selected ? BTN_DOWN : BTN_UP;
    }
    uint32_t press=0;
    if ((mp.action==ACT_LEFT || mp.action==ACT_RIGHT) && mp.adjust>0) {
        press=mp.action==ACT_LEFT ? BTN_LEFT : BTN_RIGHT;
        if (--mp.adjust>0) { mp.steps=0; return press; }
    } else if (mp.action==ACT_CROSS) press=confirm_press();
    clear_targets();
    return press;
}

int runtime_menu_pointer_active(void) { return mp.active; }
int runtime_menu_pointer_title(void) { refresh_screens(); return title_screen!=0; }
int runtime_menu_pointer_eula(void) { refresh_screens(); return eula_screen!=0; }

/* Buttons to add to player 1's pad at `now`. gamepad: buttons pressed on a gamepad this read;
 * moved: mouse movement since the last call, in px; wheel: notches since then (up positive). */
uint32_t runtime_menu_pointer(uint64_t now, uint32_t gamepad, float moved, int wheel) {
    refresh_screens();
    if (title_screen && !title_logged) {
        title_logged=1;
        printf("Runtime: title screen detected (Circle/B opens the quit prompt)\n");
    }
    if (eula_screen && !eula_logged) {
        eula_logged=1;
        printf("Runtime: usage agreement detected (a blind mouse click does not confirm Decline)\n");
    }
    const uint64_t menu=front_menu, window=front_window;
    const Game *g=game;
    if (!g) return 0;
    const uint64_t screen=window ? window : menu; /* a dialog is in front */
    if (!screen) {
        if (mp.screen) { set_active(false); mp.phase=0; mp.held=0; }
        mp.screen=0;
        return 0;
    }
    if (screen!=mp.screen) { mp.screen=screen; clear_targets(); mp.hover_a=mp.hover_b=-1; cancel_request(); }
    if (script.moved) { moved+=MOVE_PX; script.moved=false; }
    wheel+=script.wheel; script.wheel=0;
    if (gamepad) {
        set_active(false);
    } else if (!mp.active && exmbo_menu_pointer_activates(moved>=MOVE_PX,wheel!=0)) {
        set_active(true);
        if (edge_log()) printf("Runtime: menu pointer active (movement %.0f px, wheel %d)\n",moved,wheel);
    }
    const SDL_MouseButtonFlags buttons=script.on ? 0 : SDL_GetMouseState(NULL,NULL);
    const bool down=script.on ? script.down : (buttons & SDL_BUTTON_LMASK)!=0;
    const bool right=script.on ? script.right : (buttons & SDL_BUTTON_RMASK)!=0;
    Input in={.clicked=down && !mp.was_down, .right=right && !mp.was_right, .moved=moved>0, .wheel=wheel, .now=now};
    mp.was_down=down; mp.was_right=right;
    if (!mp.active) {
        /* A wheel notch alone no longer wakes the pointer; say so once, so a stray notch in the
         * reproduction log is accounted for instead of looking like a missing event. */
        if (wheel && edge_log()) puts("Runtime: menu pointer idle; wheel notch ignored (no movement)");
        return 0;
    }
    in.have=pointer(&in.x,&in.y);
    if (!in.have) in.clicked=in.right=false, in.wheel=0;

    /* Targets are taken on every call (a click during a press is not lost); presses are paced. */
    if (window) dialog(g,window,&in,now); else main_menu(g,menu,&in,now);
    if (mp.phase==1 && now>=mp.until) { mp.phase=2; mp.until=now+GAP_US; mp.held=0; }
    if (mp.phase==2 && now>=mp.until) mp.phase=0;
    if (mp.phase) return mp.held;
    const uint32_t press=window ? dialog(g,window,NULL,now) : main_menu(g,menu,NULL,now);
    if (!press) return 0;
    ++mp.presses;
    mp.phase=1; mp.until=now+PRESS_US; mp.held=press;
    return press;
}

void runtime_menu_pointer_report(void) {
    if (game && (mp.clicks || mp.presses || hooked_moves))
        printf("Runtime: menu pointer clicks=%zu, presses=%zu, selections moved=%zu\n",mp.clicks,mp.presses,hooked_moves);
}
