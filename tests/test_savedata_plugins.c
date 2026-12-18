/* The save hooks a recomp plugin gets (SaveServ, gpu/exmbogpu.h): one `saves_loading` per start of
 * the save data, and `saves_released` when the game stops holding its saves (save data terminated;
 * the quit path calls the same export). Without the release the plugin's only both-way window is
 * the few seconds before the game reads its save at boot (DECK-CONFLICT-20261214.md). A save
 * directory's unmount is not a release: the plugin's folder is the .memory blob, not a mount.
 *
 * Compiles src/runtime_savedata.c with a stand-in host: no game, no GPU, no plugin. */
#define _GNU_SOURCE
#include "runtime.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- the stand-in host ---------------------------------------------------------------- */

static char root[512];
static int loading_calls, released_calls, committed_calls;
static char loading_dir[720], released_dir[720];

void exmbogpu_plugins_start(void) {}
void exmbogpu_plugins_saves_loading(const char *dir) {
    ++loading_calls;
    snprintf(loading_dir, sizeof loading_dir, "%s", dir);
}
void exmbogpu_plugins_saves_released(const char *dir) {
    ++released_calls;
    snprintf(released_dir, sizeof released_dir, "%s", dir ? dir : "(kept)");
}
void exmbogpu_plugins_saves_committed(void) { ++committed_calls; }
void exmbogpu_plugins_shutdown(int max_ms) { (void)max_ms; }

void runtime_profile_dir(int user, char out[RUNTIME_PROFILE_ID_SIZE]) { snprintf(out, RUNTIME_PROFILE_ID_SIZE, "%d", user); }
const char *runtime_file_user_dir(void) { return root; }
int runtime_file_mount(const char *guest, const char *host) { (void)guest; (void)host; return 0; }
void runtime_file_unmount(const char *guest) { (void)guest; }
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    for (size_t i = 0; i < count; i++)
        if (!strcmp(table[i].name, name)) return (uintptr_t)table[i].function;
    return 0;
}

/* The guest layouts of src/runtime_savedata.c, mirrored (they are static there). */
typedef struct { char data[32]; } DirName;
typedef struct { char data[16]; } MountPoint;
typedef struct { int32_t user; int32_t pad; const DirName *dir; uint64_t blocks; uint32_t mode;
                 uint8_t reserved[32]; int32_t pad2; } Mount2;
typedef struct { MountPoint point; uint64_t required_blocks; uint32_t unused, status; uint8_t reserved[28]; int32_t pad; } MountResult;
typedef struct { uint32_t option; int32_t user; uint64_t memory_size, icon_size; const void *param;
                 const void *icon; uint32_t slot; uint8_t reserved[20]; } Setup2;
typedef struct { uint64_t existed; uint8_t reserved[16]; } SetupResult;
typedef struct { void *buf; uint64_t size; int64_t offset; uint8_t reserved[40]; } MemoryData;
typedef struct { int32_t user; int32_t pad; const MemoryData *data; const void *param; const void *icon;
                 uint32_t count, slot; uint8_t reserved[24]; } Set2;

#define OPEN(name) ((void *)runtime_savedata_resolve(name))

int main(void) {
    snprintf(root, sizeof root, "%s/savedata-hooks-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : ".");
    assert(mkdtemp(root));
    printf("savedata hooks: %s\n", root);

    runtime_savedata_configure("CUSA18683");
    int32_t (*init)(const void *) = OPEN("sceSaveDataInitialize");
    int32_t (*setup2)(const Setup2 *, SetupResult *) = OPEN("sceSaveDataSetupSaveDataMemory2");
    int32_t (*set2)(const Set2 *) = OPEN("sceSaveDataSetSaveDataMemory2");
    int32_t (*terminate)(void) = OPEN("sceSaveDataTerminate");
    int32_t (*mount2)(const Mount2 *, MountResult *) = OPEN("sceSaveDataMount2");
    int32_t (*umount)(const MountPoint *) = OPEN("sceSaveDataUmount");
    assert(init && setup2 && set2 && terminate && mount2 && umount);

    /* No save data yet: a terminate must not announce a folder it never had. */
    assert(init(NULL) == 0);
    assert(terminate() == 0);
    assert(released_calls == 0);

    /* Memory setup: the plugin is told the folder once, before the game reads it. */
    assert(init(NULL) == 0);
    Setup2 s = {0};
    s.user = 2;
    s.memory_size = 4096;
    s.slot = 0;
    SetupResult res = {0};
    assert(setup2(&s, &res) == 0);
    assert(loading_calls == 1);
    assert(strstr(loading_dir, "CUSA18683.memory") != NULL);

    /* A completed save. */
    char block[16] = "memory";
    MemoryData d = {.buf = block, .size = sizeof block, .offset = 0};
    Set2 set = {.user = 2, .data = &d, .count = 1, .slot = 0};
    assert(set2(&set) == 0);
    assert(committed_calls == 1);

    /* A second memory setup without a release (another profile) is not a new start: the plugin is
     * not told again, and the folder the release will pass stays the one it was told. */
    char first[720];
    snprintf(first, sizeof first, "%s", loading_dir);
    s.user = 3;
    assert(setup2(&s, &res) == 0);
    assert(loading_calls == 1);

    /* Terminate: the game has let go of the save, so the plugin gets its both-way window with
     * the very folder it loaded from. */
    assert(terminate() == 0);
    assert(released_calls == 1);
    assert(!strcmp(released_dir, first));
    /* A second terminate is not initialized: no second release. */
    assert(terminate() != 0);
    assert(released_calls == 1);

    /* A memory setup after a terminate is a new start: the plugin is told again (a load that
     * used to be skipped for the rest of the process). */
    assert(init(NULL) == 0);
    assert(setup2(&s, &res) == 0);
    assert(loading_calls == 2);

    /* An unmount is not a release: the plugin's folder is the .memory blob, not this save
     * directory, and releasing another folder could download over a save the game holds. */
    assert(init(NULL) == 0);
    DirName dir = {.data = "SAVEDATA01"};
    Mount2 m = {.user = 2, .dir = &dir, .blocks = 1, .mode = 4 /* CREATE */};
    MountResult mr = {0};
    assert(mount2(&m, &mr) == 0);
    assert(umount(&mr.point) == 0);
    assert(released_calls == 1);
    /* An unmount that matches nothing is not a release either. */
    MountPoint bogus = {.data = "/savedata9"};
    assert(umount(&bogus) != 0);
    assert(released_calls == 1);

    runtime_savedata_report();
    char cmd[600];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root);
    assert(system(cmd) == 0);
    puts("savedata hooks: all passed");
    return 0;
}
