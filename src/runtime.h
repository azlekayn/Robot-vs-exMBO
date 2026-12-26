#ifndef EXMBO_RUNTIME_H
#define EXMBO_RUNTIME_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#ifdef _WIN32
#include "compat_win.h"
/* No signals on Windows: the exception handler resumes the thread in sanctuary_longjmp
 * (gpu/shim/sanctuary_toggles.h uses the same buffer type). */
typedef sanctuary_jmp_buf sigjmp_buf;
#define sigsetjmp(buffer, save) sanctuary_setjmp(buffer)
#else
#include <setjmp.h>
#endif
/* Recovery point for speculative guest memory reads on this thread (probe.c fault handler). */
extern __thread sigjmp_buf *runtime_fault_recover;
/* Restarts the game (in-game settings menu, render resolution change). */
void runtime_restart(void);
#define ABI __attribute__((sysv_abi))
typedef void (ABI *GuestCallback)(void);
void runtime_start(uint64_t capabilities);
uintptr_t runtime_resolve(const char *name, int is_data);
/* Import tracing (src/runtime_trace.c): EXMBO_TRACE_IMPORTS=prefix,... logs every call. */
uintptr_t runtime_trace_wrap(const char *name, uintptr_t target);
void runtime_trace_set_image(void *base, size_t size);
void runtime_trace_report(void);
void runtime_report(void);
/* Called at the end of runtime_report (the loader adds its own counters). */
void runtime_set_report_hook(void (*hook)(void));
void runtime_finalize(void *dso);
uintptr_t runtime_mutex_resolve(const char *name);
void runtime_mutex_report(void);
uintptr_t runtime_memory_resolve(const char *name);
void runtime_memory_report(void);
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
/* Whether the host's configured add-on scan lists this 16-character entitlement label as
 * installed (the caller passes a validated label). Thread-safe. */
int runtime_content_addon_installed(const char *label);
/* Fault-free copy of guest memory: 0 when all bytes were copied, -1 otherwise. Works for
 * stacks and module images that the guest VMA tracker does not know. */
int runtime_host_read(uintptr_t address, void *dst, uint64_t size);
/* As runtime_host_read, but returns the byte count copied (0..size) or -1. */
int64_t runtime_host_read_some(uintptr_t address, void *dst, uint64_t size);
const char *runtime_import_name(const char *name);
uintptr_t runtime_rwlock_resolve(const char *name);
void runtime_rwlock_report(void);
void runtime_set_libc_tls(const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_module_tls(uint64_t module, const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_procparam(void *param);
/* Loaded images and their unwind tables, for sceKernelGetModuleInfoForUnwind: the game's C++
 * runtime (LLVM libunwind in libc.prx) asks which image an address is in and where that image's
 * .eh_frame/.eh_frame_hdr are. Without an answer it cannot unwind at all and the first exception
 * the game throws aborts the port ("Fatal error during phase 1 unwinding"). */
typedef struct {
    uintptr_t start, end;            /* the image's mapped range, as guest addresses */
    uintptr_t eh_frame, eh_frame_hdr;
    uint64_t eh_frame_size;     /* length of .eh_frame */
} RuntimeUnwindImage;
void runtime_set_unwind_images(const RuntimeUnwindImage *images, unsigned count);
void **runtime_application_heap_api(void);
uintptr_t runtime_thread_resolve(const char *name);
void runtime_thread_report(void);
void runtime_set_main_tls(const void *data, uint64_t filesz, uint64_t memsz, uint64_t align);
void runtime_thread_attach_main(void);
/* The console's MXCSR (flush-to-zero and denormals-are-zero on): the exact-FP stubs reproduce the
 * console's 1/x and 1/sqrt(x) only under it. EXMBO_GUEST_MXCSR=<hex> picks another value and 0
 * keeps the host's; `env` is that variable's value (src/runtime_thread.c). */
enum { RUNTIME_GUEST_MXCSR_CONSOLE = 0x9fc0 };
uint32_t runtime_guest_mxcsr_value(const char *env);
int32_t *runtime_errno(void);
uintptr_t runtime_sema_resolve(const char *name);
void runtime_sema_report(void);
unsigned runtime_sema_waiters(uint32_t id);
uintptr_t runtime_time_resolve(const char *name);
void runtime_content_configure(const uint32_t values[5]);
uintptr_t runtime_content_resolve(const char *name);
void runtime_content_report(void);
typedef struct { const char *name; void *function; } RuntimeExport;
#define RUNTIME_LOOKUP(table, nid) runtime_lookup(table, sizeof(table)/sizeof(*(table)), nid)
const char *runtime_symbol(const char *nid);
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid);
uintptr_t runtime_kernel_resolve(const char *name);
uintptr_t runtime_file_resolve(const char *name);
uintptr_t runtime_services_resolve(const char *name);
/* PSN identity for the LAN mode (EXMBO_NP=lan). */
uintptr_t runtime_np_resolve(const char *name);
int runtime_np_lan_enabled(void);
/* Local HTTP responses for the game's service calls (EXMBO_HTTP=local). */
uintptr_t runtime_http_resolve(const char *name);
/* The encoded get_env blob (12-byte header + xorshift128 JSON), malloc'd; NULL on failure.
 * Shared by the HTTP title service and the PSN title-storage (TSS) answer. */
unsigned char *runtime_game_env_blob(size_t *length);
uintptr_t runtime_net_resolve(const char *name);
/* The address the net module reports to the game, in network byte order. */
int runtime_lan_address(uint32_t *address);
/* The NAT answer NetCtl gives (mapped address, NAT type) for the signaling NetInfo. */
int runtime_lan_nat_info(uint32_t *mapped, int32_t *nat_type);
/* Online module (EXMBO_ONLINE=1): the game's network/PSN imports, answered by
 * gpu/libexmbonet.so. Returns 0 when disabled or the module cannot start, so the caller
 * falls through to the LAN/offline versions. */
int runtime_net_online_enabled(void);
int runtime_net_online_active(void);
int runtime_net_online_user_authenticated(int32_t user_id);
/* Advisory input lookahead (4..20 frames) from the module's connection class; 0 when absent. */
int runtime_net_online_suggested_frames(void);
int runtime_net_online_symbol(const char *symbol);
uintptr_t runtime_net_online_resolve(const char *name);
void runtime_net_configure(const char *app0, const char *serial, const char *title, const char *version);
/* Guest threads for the online module's NP callbacks (runtime_thread.c). */
int32_t runtime_thread_spawn(void **thread, void *(ABI *entry)(void *), void *argument,
                             uint64_t stack_size, const char *name);
int32_t runtime_thread_join_spawned(void *thread, void **result);
void runtime_file_report(void);
void runtime_file_configure(const char *app0, const char *user);
int runtime_file_mount(const char *guest, const char *host);
void runtime_file_unmount(const char *guest);
int runtime_file_translate(const char *guest, char *out, size_t size);
/* A host path the file APIs can take on this platform. After the Windows extended-length
 * "\\?\" prefix (a game on a network share arrives as \\?\UNC\host\share\...) a '/' is a
 * literal character, not a separator, so a guest path appended with '/' names nothing. Only
 * "\\"-rooted paths are rewritten; a normal path keeps its '/' (Windows accepts it) and other
 * platforms (no POSIX path starts with a double backslash) are untouched. Inline: the standalone
 * contract tests include one source file each. */
static inline void runtime_host_path(char *path) {
    if (!path || path[0]!='\\' || path[1]!='\\') return;
    for (char *p=path; *p; ++p) if (*p=='/') *p='\\';
}
/* Length of a host path's root prefix ("/", "C:", "\\server\share\", "\\?\C:\" or
 * "\\?\UNC\server\share\"): the part runtime_savedata.c's make_dirs must not create. */
static inline size_t runtime_host_root(const char *path) {
    if (!path || !path[0]) return 0;
    const char *p=path;
    if (p[0]=='/') return 1;
    if (p[0]=='\\' && p[1]=='\\') {
        const char *at=p+2;
        if (at[0]=='?' && at[1]=='\\') at+=2;
        /* "UNC\" is case-insensitive: Windows also accepts \\?\unc\server\share. */
        if ((at[0]=='U'||at[0]=='u') && (at[1]=='N'||at[1]=='n') &&
            (at[2]=='C'||at[2]=='c') && at[3]=='\\') {
            at+=4;
            at=strchr(at,'\\'); if (!at) return strlen(p); ++at;   /* server */
            at=strchr(at,'\\'); if (!at) return strlen(p); ++at;   /* share */
            return (size_t)(at-p);
        }
        at=strchr(at,'\\'); if (!at) return strlen(p); ++at;                  /* C: or \\server */
        if (p[2]!='?') { at=strchr(at,'\\'); if (!at) return strlen(p); ++at; } /* share */
        return (size_t)(at-p);
    }
    if (p[0] && p[1]==':') return 2;
    return 0;
}
int64_t runtime_file_open(const char *path, int flags, int mode);
int64_t runtime_file_close(int fd);
int64_t runtime_file_read(int fd, void *buffer, uint64_t size);
int64_t runtime_file_pread(int fd, void *buffer, uint64_t size, int64_t offset);
int64_t runtime_file_write(int fd, const void *buffer, uint64_t size);
int64_t runtime_file_lseek(int fd, int64_t offset, int whence);
int64_t runtime_file_stat(const char *path, void *guest_stat);
int64_t runtime_file_fstat(int fd, void *guest_stat);
int64_t runtime_file_getdents(int fd, char *buffer, uint64_t size, int64_t *base);
void runtime_thread_keys_cleanup(void);
/* Guest-visible errno values are FreeBSD's. */
int32_t runtime_guest_errno(int host_errno);
void *runtime_low_map(size_t size, int prot);
/* Windows: reserves the PS4 user address range as a placeholder (no-op elsewhere). */
void runtime_memory_reserve(void);
uintptr_t runtime_ajm_resolve(const char *name);
void runtime_ajm_report(void);
/* AjmDecMp3ParseFrame (guest layout). */
typedef struct {
    uint64_t frame_size;
    uint32_t num_channels, samples_per_channel, bitrate, sample_rate, encoder_delay, num_frames, total_samples, ofl_type;
} Mp3Frame;
typedef struct Mp3Decoder Mp3Decoder;
int runtime_mp3_parse(const unsigned char *data, uint32_t size, int parse_ofl, int layer3_only, Mp3Frame *frame);
Mp3Decoder *runtime_mp3_open(void);
void runtime_mp3_close(Mp3Decoder *decoder);
void runtime_mp3_reset(Mp3Decoder *decoder);
int runtime_mp3_decode(Mp3Decoder *decoder, const unsigned char *data, int size, float *pcm, int max_samples, int *channels);
uintptr_t runtime_videodec_resolve(const char *name);
uintptr_t runtime_audio_resolve(const char *name);
void runtime_audio_report(void);
uintptr_t runtime_pad_resolve(const char *name);
void runtime_pad_report(void);
extern volatile int runtime_pad_opened; /* the game read the pad 30 times: it got past its start (start watch) */
/* probe --gamepad: prints one "Gamepad:" line for the first pad found (returns 1) or none (0). */
int runtime_pad_describe(void);
unsigned runtime_pad_users(void); /* bit N: user N (2..4) logged in */
void runtime_user_events(void);
unsigned runtime_pad_seated(void); /* bit N: seat N (2..4) has a gamepad, with or without its profile */
uint32_t runtime_pad_seat_device(int user); /* SDL joystick id of seat N's gamepad, 0: none */
void runtime_pad_unseat(int user); /* seat N's gamepad waits for a button press again */
int runtime_dialog_busy(void); /* the game's save list or text dialog is open */
/* Player profiles (runtime_profiles.c): a named save folder per seat (user 1..4). */
#define RUNTIME_PROFILE_ID_SIZE 16
#define RUNTIME_PROFILE_NAME_SIZE 17
size_t runtime_profile_clean_name(const char *in, char *out);
void runtime_profile_dir(int user, char out[RUNTIME_PROFILE_ID_SIZE]);
void runtime_profile_name(int user, char out[RUNTIME_PROFILE_NAME_SIZE]);
int runtime_profile_seat_ready(int user);
void runtime_profile_seat_left(int user);
/* A controller took seat `user`: its identity (any may be NULL; the keyboard's guid "keyboard"). */
void runtime_profile_device(int user, const char *serial, const char *path, const char *guid);
int runtime_profile_create(const char *name, char out[RUNTIME_PROFILE_ID_SIZE]);
void runtime_profile_prompts(void);
void runtime_profile_yield(void);
unsigned runtime_content_addons_ready(void); /* add-ons listed, once AppContent is up */
uintptr_t runtime_rtc_resolve(const char *name);
const char *runtime_file_user_dir(void);
void runtime_savedata_configure(const char *title);
/* The title ID set by runtime_savedata_configure ("UNKNOWN" before). */
const char *runtime_savedata_title(void);
uintptr_t runtime_savedata_resolve(const char *name);
void runtime_savedata_report(void);
/* OrbisSaveDataParam (1328 bytes) of a save directory of the current title. */
#define RUNTIME_SAVE_PARAM_SIZE 1328
int runtime_savedata_param(int32_t user, const char *dir, void *param);
int runtime_savedata_icon(int32_t user, const char *dir, char *out, size_t size);
void runtime_thread_attach_host(const char *name);
/* Offline contracts added for MediEvil and WipEout (runtime_extra.c). */
uintptr_t runtime_extra_resolve(const char *name);
void runtime_extra_report(void);
/* libSceNgs2 (src/ngs2, AnyPS5's implementation). */
uintptr_t runtime_ngs2_resolve(const char *name);
/* libSceJson2 (runtime_json.c). */
uintptr_t runtime_json_resolve(const char *name);
uintptr_t runtime_exvs_resolve(const char *name);
void runtime_exvs_report(void);
/* Mouse clicks on game menus (runtime_menu_pointer.c): buttons to add to player 1's pad. */
uint32_t runtime_menu_pointer(uint64_t now, uint32_t gamepad, float moved, int wheel);
int runtime_menu_pointer_active(void);
/* 1 while the title screen is up (runtime_menu_pointer.c). */
int runtime_menu_pointer_title(void);
/* 1 while the first-run usage agreement (SEQ::CSeqEula) is up (runtime_menu_pointer.c). The mouse
 * cannot hit-test its buttons and a click there acts on Decline, so a blind click must not press
 * Cross there (runtime_pad.c). */
int runtime_menu_pointer_eula(void);
/* A scripted pointer (EXMBO_PAD_FILE mx= my= mclick mrclick mwheel=) at x, y of the 1920x1080
 * picture, its buttons and wheel notches (up positive); on=0 gives the pointer back to the mouse. */
void runtime_menu_pointer_script(int on, float x, float y, int down, int right, int wheel);
void runtime_menu_pointer_report(void);
/* Before the image is protected: hooks the menus of a game it knows (by their code) so the port can
 * set their selection on the game's thread; stubs go in `page` (page_size bytes, made executable
 * by the caller when this returns nonzero). */
int runtime_menu_pointer_install(unsigned char *image, size_t size, unsigned char *page, size_t page_size);
void runtime_json_report(void);
const char *runtime_thread_name(void *handle);
uint64_t runtime_memory_flexible_available(void);
unsigned char *runtime_image_base(void);
/* Phase 2 input timing (runtime_rollback_diag.c). See runtime_rollback_diag.h. */
int runtime_rollback_diag_install(unsigned char *image, size_t size, const char *serial);
int runtime_rollback_diag_install_site(unsigned char *image, size_t size,
                                       unsigned char *stub, size_t stub_size);
void runtime_rollback_diag_pad_sample(int player, int connected);
void runtime_rollback_diag_shutdown(void);
#endif
