/* The title screen's signature and the task-table entry it is found by (runtime_menu_pointer.c). */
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

    free(image);
    puts("PASS: title screen signature");
    return 0;
}
