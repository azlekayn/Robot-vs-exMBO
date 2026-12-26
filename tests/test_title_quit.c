/* The title screen signature, the usage agreement task and the task-table entries they are found
 * by, and the pad bits the menu pointer's mouse buttons send (runtime_menu_pointer.c). */
#define _GNU_SOURCE
#include "runtime.h"
#include "gpu/exmbogpu.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The menu pointer only needs these two from the rest of the port. */
void exmbogpu_menu_pointer(int on) { (void)on; }
const char *runtime_savedata_title(void) { return "CUSA18758"; }

#include "../src/runtime_menu_pointer.c"

static void put32(unsigned char *p, uint32_t v) { memcpy(p,&v,4); }
static void put64(unsigned char *p, uint64_t v) { memcpy(p,&v,8); }

int main(void) {
    /* The mouse's two buttons keep their meaning in the layout the game was told: a click confirms
     * and the right button goes back, so under Controls' circle layout the click sends Circle and
     * the right button Cross. Fixed Cross/Circle would cancel on a click and confirm on a
     * right-click (a quit dialog) once the swap is on (#2). */
    unsetenv("EXMBO_MENU_CONFIRM_SWAP");
    assert(confirm_press()==BTN_CROSS && back_press()==BTN_CIRCLE);
    setenv("EXMBO_MENU_CONFIRM_SWAP","1",1);
    assert(confirm_press()==BTN_CIRCLE && back_press()==BTN_CROSS);
    setenv("EXMBO_MENU_CONFIRM_SWAP","0",1);
    assert(confirm_press()==BTN_CROSS && back_press()==BTN_CIRCLE);
    setenv("EXMBO_MENU_CONFIRM_SWAP","",1);
    assert(confirm_press()==BTN_CROSS && back_press()==BTN_CIRCLE);
    unsetenv("EXMBO_MENU_CONFIRM_SWAP");

    /* A synthetic prepared image with exactly the bytes the title signature checks. */
    const size_t size=0x1205c20;
    unsigned char *image=calloc(1,size);
    assert(image);
    const uint64_t base=(uint64_t)(uintptr_t)image;
    const size_t lea=0xd3a24, vtable=0x1205b50, typeinfo=0x1205b48;
    image[lea]=0x48; image[lea+1]=0x8d; image[lea+2]=0x05;
    put32(image+lea+3,(uint32_t)((int64_t)vtable-(int64_t)(lea+7)));
    put64(image+typeinfo,base+0x1205c10);
    put64(image+vtable,base+0xe6ec0);
    assert(title_signature_ok(image,size));

    /* Every part is checked: the call, its target, the typeinfo and the first vtable slot. */
    image[lea]=0; assert(!title_signature_ok(image,size)); image[lea]=0x48;
    image[lea+2]=0; assert(!title_signature_ok(image,size)); image[lea+2]=0x05;
    put32(image+lea+3,0); assert(!title_signature_ok(image,size));
    put32(image+lea+3,(uint32_t)((int64_t)vtable-(int64_t)(lea+7)));
    put64(image+typeinfo,0); assert(!title_signature_ok(image,size));
    put64(image+typeinfo,base+0x1205c10);
    put64(image+vtable,0); assert(!title_signature_ok(image,size));
    put64(image+vtable,base+0xe6ec0);
    assert(title_signature_ok(image,size));
    assert(!title_signature_ok(image,0xd3a24)); /* truncated image */

    /* Both 1.15 releases carry the same title task vtable; it is not a menu or dialog vtable. */
    assert(!strcmp(games[0].title,"CUSA18683") && games[0].title_vtable==0x801205b50);
    assert(!strcmp(games[1].title,"CUSA18758") && games[1].title_vtable==0x801205b50);
    assert(games[0].title_vtable!=games[0].menu_vtable);
    assert(games[0].title_vtable!=games[0].dialog_vtable);

    /* The usage agreement is SEQ::CSeqEula, the /riyoukiyaku_mc screen; its parent
     * SEQ::CSeqAgreement is only the controller that spawns it (no HUD, no movie, no buttons).
     * Both 1.15 releases carry the same CSeqEula vtable. */
    assert(games[0].eula_vtable==0x801211640 && games[1].eula_vtable==0x801211640);
    assert(games[0].eula_vtable!=games[0].menu_vtable);
    assert(games[0].eula_vtable!=games[0].dialog_vtable);
    assert(games[0].eula_vtable!=games[0].title_vtable);

    /* The scan path itself, on a synthetic task table in this process's memory (guest_read is a
     * plain read of our own process here). */
    enum { SLOTS=8 };
    static uint64_t task[3][0x540/8];
    uint64_t table[SLOTS]={0};
    Game g=games[1];
    g.registry=(uint64_t)(uintptr_t)table;
    g.registry_end=g.registry+sizeof(table);
    uint64_t menu, dialog, title, eula;
    find_screens(&g,&menu,&dialog,&title,&eula);
    assert(!menu && !dialog && !title && !eula);
    put64((unsigned char *)task[0],g.eula_vtable);
    table[0]=(uint64_t)(uintptr_t)task[0];
    find_screens(&g,&menu,&dialog,&title,&eula);
    assert(eula==(uint64_t)(uintptr_t)task[0] && !menu && !dialog && !title);
    assert(front_screen(eula,0,0)==eula);
    /* A menu in front hides it, by the same front-most rule the title uses. */
    put64((unsigned char *)task[1],g.menu_vtable);
    table[1]=(uint64_t)(uintptr_t)task[1];
    find_screens(&g,&menu,&dialog,&title,&eula);
    assert(menu==(uint64_t)(uintptr_t)task[1] && eula==(uint64_t)(uintptr_t)task[0]);
    assert(front_screen(eula,menu,0)==0);
    /* Closed: the task's destructor zeroes its table slot (CTaskEntityAbstract dtor 0x35f8e0), so
     * the scan reports no agreement and the click suppression ends with the screen. */
    table[0]=0;
    find_screens(&g,&menu,&dialog,&title,&eula);
    assert(!eula && !title);
    /* A dialog is in front too, and is reported only while active and not hidden. */
    put64((unsigned char *)task[2],g.dialog_vtable);
    table[2]=(uint64_t)(uintptr_t)task[2];
    find_screens(&g,&menu,&dialog,&title,&eula);
    assert(!dialog); /* inactive: +0x528 == 0 */
    ((unsigned char *)task[2])[0x528]=1;
    find_screens(&g,&menu,&dialog,&title,&eula);
    assert(dialog==(uint64_t)(uintptr_t)task[2] && !eula);
    ((unsigned char *)task[2])[0x529]=1;
    find_screens(&g,&menu,&dialog,&title,&eula);
    assert(!dialog); /* hidden */

    /* Both tasks alive while the flow changes screens: the agreement is modal and is the screen
     * in front, so the title's left click/quit prompt stay off until it closes (R2 low). */
    table[1]=0; table[2]=0;
    put64((unsigned char *)task[0],g.eula_vtable);
    put64((unsigned char *)task[2],g.title_vtable);
    table[0]=(uint64_t)(uintptr_t)task[0];
    table[2]=(uint64_t)(uintptr_t)task[2];
    title_signature=1;
    game=&g; title_checked=1; screens_scanned=0;
    refresh_screens_now();
    assert(eula_screen==(uint64_t)(uintptr_t)task[0] && !title_screen);
    /* The pad thread asks for the agreement flag before it samples (runtime_pad.c): the scan is
     * refreshed by that ask, not by the later pointer call, so it is never a sample behind. */
    screens_scanned=0;
    assert(runtime_menu_pointer_eula());
    assert(!runtime_menu_pointer_title());
    /* The agreement's destructor zeroes its slot: the title becomes the front screen again. */
    table[0]=0;
    screens_scanned=0;
    refresh_screens_now();
    assert(!eula_screen && title_screen==(uint64_t)(uintptr_t)task[2]);

    free(image);
    puts("PASS: title screen signature");
    return 0;
}
