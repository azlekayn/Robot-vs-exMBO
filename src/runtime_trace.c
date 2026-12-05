/* Import tracing (development): logs the calls a game makes into the runtime.
 *
 * EXMBO_TRACE_IMPORTS=sceNp,sceHttp  (comma-separated name prefixes; a prefix alone matches
 *                                        every import whose name starts with it)
 * EXMBO_TRACE_LIMIT=400              (calls logged per run; the default)
 *
 * Each matched import is bound to a small trampoline instead of the implementation. The trampoline
 * reports the import's name, the first four arguments and the guest return address, then jumps to
 * the real function with every argument register untouched, so behaviour is unchanged and the log
 * shows the exact call order (the answer to "which call does the game give up at?").
 *
 * Only x86-64 SysV is instrumented; elsewhere (Windows) the import is bound unchanged. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/mman.h>

#define TRACE_MAX 2048
#define TRACE_SLOT 32
#define TRACE_PREFIXES 16

static const char *trace_names[TRACE_MAX];
/* Referenced by the trampoline asm: not static. */
__attribute__((used, visibility("hidden"))) uintptr_t sanctuary_trace_targets[TRACE_MAX];
static unsigned trace_count;
static unsigned trace_printed;
static unsigned trace_limit = 400;
static uintptr_t trace_image, trace_image_end;
static int trace_enabled = -1;
static char trace_prefix[TRACE_PREFIXES][64];
static int trace_prefixes;
static unsigned char *trace_pool;
static size_t trace_pool_left;

/* Readable ranges (from /proc/self/maps) so argument strings can be printed safely: a wrong or
 * unmapped pointer is simply not printed. */
#define TRACE_RANGES 512
static struct { uintptr_t lo, hi; } trace_ranges[TRACE_RANGES];
static int trace_range_count;

static void trace_read_maps(void) {
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return;
    char line[256];
    while (fgets(line, sizeof line, maps) && trace_range_count < TRACE_RANGES) {
        unsigned long lo, hi;
        char flags[8];
        if (sscanf(line, "%lx-%lx %7s", &lo, &hi, flags) == 3 && flags[0] == 'r') {
            trace_ranges[trace_range_count].lo = lo;
            trace_ranges[trace_range_count].hi = hi;
            ++trace_range_count;
        }
    }
    fclose(maps);
}

static int trace_readable(uintptr_t address, size_t size) {
    for (int i = 0; i < trace_range_count; ++i)
        if (address >= trace_ranges[i].lo && address + size <= trace_ranges[i].hi) return 1;
    return 0;
}

/* Appends ` "text"` when the argument points at a short printable string. */
static void trace_arg_string(char *out, size_t size, char label, uintptr_t address) {
    if (!address || !trace_readable(address, 1)) return;
    const char *text = (const char *)address;
    size_t length = strnlen(text, 96);
    if (length < 2) return;
    for (size_t i = 0; i < length; ++i)
        if ((unsigned char)text[i] < 0x20 || (unsigned char)text[i] == 0x7f) return;
    size_t used = strlen(out);
    snprintf(out + used, size - used, " %c=\"%.*s\"", label, (int)length, text);
}

static void trace_init(void) {
    trace_enabled = 0;
    const char *list = getenv("EXMBO_TRACE_IMPORTS");
    if (!list || !*list) return;
    while (*list && trace_prefixes < TRACE_PREFIXES) {
        const char *comma = strchr(list, ',');
        size_t len = comma ? (size_t)(comma - list) : strlen(list);
        if (len && len < sizeof trace_prefix[0]) {
            memcpy(trace_prefix[trace_prefixes], list, len);
            trace_prefix[trace_prefixes][len] = 0;
            ++trace_prefixes;
        }
        list = comma ? comma + 1 : list + len;
        if (!comma) break;
    }
    const char *limit = getenv("EXMBO_TRACE_LIMIT");
    if (limit) trace_limit = (unsigned)strtoul(limit, NULL, 0);
    trace_enabled = trace_prefixes != 0;
    if (trace_enabled) {
        trace_read_maps();
        printf("Trace: imports matching those prefixes\n");
    }
}

static int trace_matches(const char *name) {
    for (int i = 0; i < trace_prefixes; ++i)
        if (!strncmp(name, trace_prefix[i], strlen(trace_prefix[i]))) return 1;
    return 0;
}

static unsigned char *trace_thunk(void) {
    if (trace_pool_left < TRACE_SLOT) {
        void *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED) return NULL;
        trace_pool = page;
        trace_pool_left = 4096;
    }
    unsigned char *t = trace_pool;
    trace_pool += TRACE_SLOT;
    trace_pool_left -= TRACE_SLOT;
    return t;
}

/* The arguments, then the guest return address, then the import's index. */
void sanctuary_trace_log(unsigned index, uintptr_t caller, uintptr_t a0, uintptr_t a1,
                         uintptr_t a2, uintptr_t a3) {
    if (index >= trace_count || trace_printed >= trace_limit) return;
    ++trace_printed;
    char text[512];
    if (caller >= trace_image && caller < trace_image_end)
        snprintf(text, sizeof text, "Trace: %s(%#lx, %#lx, %#lx, %#lx) from 0x%lx",
                 trace_names[index], a0, a1, a2, a3, (unsigned long)(caller - trace_image));
    else
        snprintf(text, sizeof text, "Trace: %s(%#lx, %#lx, %#lx, %#lx) from %#lx",
                 trace_names[index], a0, a1, a2, a3, (unsigned long)caller);
    trace_arg_string(text, sizeof text, 'A', a0);
    trace_arg_string(text, sizeof text, 'B', a1);
    trace_arg_string(text, sizeof text, 'C', a2);
    trace_arg_string(text, sizeof text, 'D', a3);
    printf("%s\n", text);
    fflush(NULL);
}

/* Save every argument register, report the call, restore, and tail-call the implementation.
 * Stack on entry: [rsp] = guest return address; after the seven pushes the saved slots are
 * r9=0 r8=8 rcx=16 rdx=24 rsi=32 rdi=40 r11=48 and the return address sits at 56. */
__asm__(".text\n"
        ".globl sanctuary_trace_common\n"
        ".hidden sanctuary_trace_common\n"
        ".type sanctuary_trace_common,@function\n"
        "sanctuary_trace_common:\n"
        "  push %r11\n"
        "  push %rdi\n"
        "  push %rsi\n"
        "  push %rdx\n"
        "  push %rcx\n"
        "  push %r8\n"
        "  push %r9\n"
        "  mov %r11d, %edi\n"
        "  mov 56(%rsp), %rsi\n"
        "  mov 40(%rsp), %rdx\n"
        "  mov 32(%rsp), %rcx\n"
        "  mov 24(%rsp), %r8\n"
        "  mov 16(%rsp), %r9\n"
        "  call sanctuary_trace_log\n"
        "  pop %r9\n"
        "  pop %r8\n"
        "  pop %rcx\n"
        "  pop %rdx\n"
        "  pop %rsi\n"
        "  pop %rdi\n"
        "  pop %r11\n"
        "  lea sanctuary_trace_targets(%rip), %rax\n"
        "  jmp *(%rax,%r11,8)\n"
        ".size sanctuary_trace_common, .-sanctuary_trace_common\n");
extern void sanctuary_trace_common(void);

uintptr_t runtime_trace_wrap(const char *name, uintptr_t target) {
    if (!target) return target;
    if (trace_enabled < 0) trace_init();
    /* `name` is the import's NID and library ("kz3+#libSceNpMatching2"): match the symbol the
     * runtime maps it to, and the raw name as well for data-free imports the table does not know. */
    if (!trace_enabled || trace_count >= TRACE_MAX) return target;
    const char *symbol = runtime_import_name(name);
    if (!trace_matches(name) && !trace_matches(symbol)) return target;
    unsigned char *t = trace_thunk();
    const char *copy = strdup(symbol);
    if (!t || !copy) return target;
    unsigned index = trace_count;
    uintptr_t common = (uintptr_t)sanctuary_trace_common;
    t[0] = 0x41; t[1] = 0xbb;                    /* mov r11d, index */
    memcpy(t + 2, &index, 4);
    t[6] = 0x48; t[7] = 0xb8;                    /* movabs rax, common */
    memcpy(t + 8, &common, 8);
    t[16] = 0xff; t[17] = 0xe0;                  /* jmp rax */
    trace_names[index] = copy;
    sanctuary_trace_targets[index] = target;
    trace_count = index + 1;
    return (uintptr_t)t;
}

void runtime_trace_set_image(void *base, size_t size) {
    trace_image = (uintptr_t)base;
    trace_image_end = trace_image + size;
}

void runtime_trace_report(void) {
    if (trace_enabled > 0) printf("Trace: %u imports instrumented, %u calls logged\n", trace_count, trace_printed);
}

#else /* _WIN32: no trampolines */

uintptr_t runtime_trace_wrap(const char *name, uintptr_t target) {
    (void)name;
    return target;
}

void runtime_trace_set_image(void *base, size_t size) {
    (void)base;
    (void)size;
}

void runtime_trace_report(void) {}

#endif
