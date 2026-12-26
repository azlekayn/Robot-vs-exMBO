/* Mobile Suit Gundam Extreme VS. Maxi Boost ON (CUSA18683, CUSA18758, CUSA15006): what its Bandai Namco VDK::FWK engine
 * asks of the system beyond the shared runtime.
 *
 *   - libSceFiber is real (ucontext): the engine starts jobs on fibers, so they must switch.
 *   - libSceRtc helpers (day/month arithmetic, RFC 3339) are exact: a tick is one microsecond
 *     since 0001-01-01, as in runtime_rtc.c.
 *   - USB storage is the player's music folder (EXMBO_MUSIC_DIR), read by the game's own BGM import;
 *     without that folder there is no device.
 *   - PSN (tournaments, scores, TUS, matching, web API), the share and
 *     streaming dialogs and coredump answer as an offline console: no device, not signed in.
 *   - libSceCes string conversion is not implemented yet: it reports an argument error instead of
 *     writing a wrong string.
 * Everything is reached through the name tables (runtime_lookup), like the other modules.
 */
#define _GNU_SOURCE
#include "runtime.h"
#include "fiber.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

/* ------------------------------------------------------------------ fibers --- */
/* The guest's SceFiber is opaque (128 bytes on the console); the first 8 bytes hold our state. */
typedef struct FiberState {
    SanctuaryFiber fiber;
    void *entry, *entry_arg;
    void *resume_arg;
    void *result;
    struct FiberState *next;
    char name[32];
    int finished, used;
} FiberState;

static __thread FiberState *current_fiber;
static FiberState *fibers;
static unsigned long fiber_runs, fiber_switches;
static FiberState **fiber_slot(void *fiber) {
    return fiber ? (FiberState **)fiber : NULL;
}
static FiberState *fiber_state(void *fiber) {
    FiberState **slot = fiber_slot(fiber);
    return slot ? *slot : NULL;
}
static void fiber_boot(void *parameter) {
    FiberState *st = parameter;
    current_fiber = st;
    ((void (ABI *)(void *))st->entry)(st->entry_arg);
    st->finished = 1;
    st->result = NULL;
    sanctuary_fiber_yield(&st->fiber);
    for (;;) { /* a finished fiber must not be resumed */ }
}
static ABI int32_t fiber_initialize(void *fiber, const char *name, void *entry, void *arg,
                                    void *stack, uint64_t stack_size, const void *opt) {
    (void)opt;
    if (!fiber || !entry || !stack || stack_size < 4096) return (int32_t)0x80590001;
    FiberState *st = calloc(1, sizeof(*st));
    if (!st) return (int32_t)0x80590005;
    st->entry = entry; st->entry_arg = arg;
    if (name) snprintf(st->name, sizeof(st->name), "%s", name);
    if (sanctuary_fiber_create(&st->fiber, fiber_boot, st, stack, (size_t)stack_size)) {
        free(st);
        return (int32_t)0x80590005;
    }
    st->next = fibers; fibers = st;
    *fiber_slot(fiber) = st;
    return 0;
}
/* _sceFiberInitializeImpl is the SDK's raw initialiser with the same arguments. */
static ABI int32_t fiber_run(void *fiber, void *arg, void **result) {
    FiberState *st = fiber_state(fiber);
    if (!st || st->finished) return (int32_t)0x80590002;
    st->resume_arg = arg;
    st->result = NULL;
    ++fiber_runs;
    FiberState *previous = current_fiber;
    current_fiber = st;
    sanctuary_fiber_switch(NULL, &st->fiber);
    current_fiber = previous;
    if (result) *result = st->result;
    return 0;
}
static ABI int32_t fiber_switch(void *fiber, void *arg, void **result) {
    FiberState *st = fiber_state(fiber);
    if (!st) return (int32_t)0x80590002;
    FiberState *caller = current_fiber;
    if (!caller) return fiber_run(fiber, arg, result);
    st->resume_arg = arg;
    st->result = NULL;
    ++fiber_switches;
    current_fiber = st;
    sanctuary_fiber_switch(&caller->fiber, &st->fiber);
    current_fiber = caller;
    if (result) *result = st->result;
    return 0;
}
static ABI int32_t fiber_return_to_thread(void *arg) {
    FiberState *st = current_fiber;
    if (!st) return (int32_t)0x80590002;
    st->result = arg;
    sanctuary_fiber_yield(&st->fiber);
    return 0;
}
static ABI int32_t fiber_finalize(void *fiber) {
    FiberState *st = fiber_state(fiber);
    if (!st) return (int32_t)0x80590002;
    FiberState **link = &fibers;
    while (*link && *link != st) link = &(*link)->next;
    if (*link) *link = st->next;
    *fiber_slot(fiber) = NULL;
    sanctuary_fiber_destroy(&st->fiber);
    free(st);
    return 0;
}

/* --------------------------------------------------------------------- rtc --- */
typedef struct { uint16_t year, month, day, hour, minute, second; uint32_t microsecond; } RtcDateTime;
#define RTC_TICKS_PER_DAY UINT64_C(86400000000)
static int rtc_leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
static int rtc_days_in_month(int y, int m) {
    static const int d[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    return m == 2 && rtc_leap(y) ? 29 : d[m-1];
}
static int64_t rtc_days_from_civil(int64_t y, int64_t m, int64_t d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 306;
}
static void rtc_civil_from_days(int64_t z, int *y, int *m, int *d) {
    z += 306;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*m <= 2));
}
static uint64_t rtc_tick(const RtcDateTime *v) {
    int64_t days = rtc_days_from_civil(v->year, v->month, v->day);
    return (uint64_t)days * RTC_TICKS_PER_DAY + (uint64_t)v->hour * 3600000000ull +
           (uint64_t)v->minute * 60000000ull + (uint64_t)v->second * 1000000ull + v->microsecond;
}
static void rtc_datetime(uint64_t tick, RtcDateTime *v) {
    uint64_t days = tick / RTC_TICKS_PER_DAY;
    uint64_t rest = tick % RTC_TICKS_PER_DAY;
    rtc_civil_from_days((int64_t)days, (int *)&v->year, (int *)&v->month, (int *)&v->day);
    v->hour = (uint16_t)(rest / 3600000000ull);
    v->minute = (uint16_t)(rest / 60000000ull % 60);
    v->second = (uint16_t)(rest / 1000000ull % 60);
    v->microsecond = (uint32_t)(rest % 1000000ull);
}
static ABI int32_t rtc_check_valid(const RtcDateTime *v) {
    if (!v) return (int32_t)0x80B50002;
    if (v->year < 1 || v->year > 9999) return (int32_t)0x80B50008;
    if (v->month < 1 || v->month > 12) return (int32_t)0x80B50009;
    if (v->day < 1 || v->day > rtc_days_in_month(v->year, v->month)) return (int32_t)0x80B5000A;
    if (v->hour > 23) return (int32_t)0x80B5000B;
    if (v->minute > 59) return (int32_t)0x80B5000C;
    if (v->second > 59) return (int32_t)0x80B5000D;
    if (v->microsecond > 999999) return (int32_t)0x80B5000E;
    return 0;
}
static ABI int32_t rtc_year_days(uint32_t year, uint32_t month, int32_t *out, int leap) {
    if (!out) return (int32_t)0x80B50002;
    if (leap) { if (year < 1 || year > 9999) return (int32_t)0x80B50008; *out = rtc_leap((int)year); return 0; }
    if (month < 1 || month > 12) return (int32_t)0x80B50009;
    *out = rtc_days_in_month((int)year, (int)month);
    return 0;
}
static ABI int32_t rtc_days_in_month_call(uint32_t year, uint32_t month, int32_t *out) {
    return rtc_year_days(year, month, out, 0);
}
static ABI int32_t rtc_is_leap_year(uint32_t year, int32_t *out) {
    return rtc_year_days(year, 0, out, 1);
}
static ABI int32_t rtc_tick_add(uint64_t *tick, const uint64_t *base, int64_t value, int unit) {
    if (!tick || !base) return (int32_t)0x80B50002;
    switch (unit) {
    case 0: *tick = *base + (uint64_t)(value * 1000000ll); break;    /* minutes */
    case 1: *tick = *base + (uint64_t)(value * 3600000000ll); break;  /* hours */
    case 2: *tick = *base + (uint64_t)(value * (int64_t)RTC_TICKS_PER_DAY); break;
    case 3: *tick = *base + (uint64_t)value; break;                   /* microseconds */
    default: {
        RtcDateTime v; rtc_datetime(*base, &v);
        int64_t months = (int64_t)v.year * 12 + (v.month - 1) + value;
        int year = (int)(months / 12), month = (int)(months % 12);
        if (month < 0) { month += 12; --year; }
        v.year = (uint16_t)year; v.month = (uint16_t)(month + 1);
        int dim = rtc_days_in_month(year, month + 1);
        if (v.day > dim) v.day = (uint16_t)dim;
        *tick = rtc_tick(&v);
        break;
    }
    }
    return 0;
}
static ABI int32_t rtc_tick_add_minutes(uint64_t *tick, const uint64_t *base, int64_t v) { return rtc_tick_add(tick, base, v, 0); }
static ABI int32_t rtc_tick_add_hours(uint64_t *tick, const uint64_t *base, int64_t v) { return rtc_tick_add(tick, base, v, 1); }
static ABI int32_t rtc_tick_add_days(uint64_t *tick, const uint64_t *base, int64_t v) { return rtc_tick_add(tick, base, v, 2); }
static ABI int32_t rtc_tick_add_microseconds(uint64_t *tick, const uint64_t *base, int64_t v) { return rtc_tick_add(tick, base, v, 3); }
static ABI int32_t rtc_tick_add_months(uint64_t *tick, const uint64_t *base, int64_t v) { return rtc_tick_add(tick, base, v, 4); }
/* "YYYY-MM-DDThh:mm:ss[.fff](Z|+hh:mm)" */
static ABI int32_t rtc_parse_rfc3339(const char *text, uint64_t *tick) {
    if (!text || !tick) return (int32_t)0x80B50002;
    RtcDateTime v = {0};
    int offset_minutes = 0, n = 0;
    if (sscanf(text, "%4hu-%2hu-%2huT%2hu:%2hu:%2hu%n", &v.year, &v.month, &v.day,
               &v.hour, &v.minute, &v.second, &n) != 6) return (int32_t)0x80B5000F;
    const char *p = text + n;
    if (*p == '.') {
        ++p; uint32_t scale = 100000;
        while (*p >= '0' && *p <= '9') { v.microsecond += (uint32_t)(*p - '0') * scale; scale /= 10; ++p; }
    }
    if (*p == 'Z') ++p;
    else if (*p == '+' || *p == '-') {
        int sign = *p == '-' ? -1 : 1, oh = 0, om = 0;
        sscanf(++p, "%2d:%2d", &oh, &om);
        offset_minutes = sign * (oh * 60 + om);
    }
    if (rtc_check_valid(&v)) return (int32_t)0x80B5000F;
    int64_t t = (int64_t)rtc_tick(&v) - (int64_t)offset_minutes * 60000000ll;
    *tick = (uint64_t)t;
    return 0;
}

/* ------------------------------------------------------- absent devices / PSN --- */
#define NP_SIGNED_OUT ((int32_t)0x80550006)
#define NP_NOT_SUPPORTED ((int32_t)0x8055000F)
#define DIALOG_UNAVAILABLE ((int32_t)0x80B80004)
static int32_t next_id_state = 0x2000;
static ABI void ok_void(void) {}
static ABI int32_t ok_zero(void) { return 0; }
static ABI int32_t np_signed_out(void) { return NP_SIGNED_OUT; }
static ABI int32_t np_not_supported(void) { return NP_NOT_SUPPORTED; }
/* OrbisNpSignalingNetInfo (0x18): size, local address, mapped address, NAT status. */
typedef struct { uint64_t size; uint32_t localAddr, mappedAddr; int32_t natStatus; uint32_t pad; } NpSignalingNetInfo;
#define NP_MATCHING2_INVALID_ARGUMENT ((int32_t)0x80550C0A)
#define NP_MATCHING2_NOT_INITIALIZED ((int32_t)0x80550C03)
#define NP_SIGNALING_INVALID_ARGUMENT ((int32_t)0x80552715)
#define NP_SIGNALING_NOT_INITIALIZED ((int32_t)0x80552701)
#define NP_SIGNALING_CTX_NOT_FOUND ((int32_t)0x80552705)
/* The P2P client reads this before it opens its socket. On the LAN each instance must report the
 * address it bound, otherwise the two instances on one PC both use 127.0.0.1 and cannot meet. The
 * two entry points have different error codes and NAT answers in the reference: Matching2 reports
 * no NAT, Signaling reports the NetCtl NAT type. */
static ABI int32_t np_matching2_local_net_info(void *info) {
    NpSignalingNetInfo *out=info;
    if (!runtime_np_lan_enabled()) return NP_MATCHING2_NOT_INITIALIZED;
    if (!out || out->size!=sizeof(*out)) return NP_MATCHING2_INVALID_ARGUMENT;
    uint32_t address=0;
    if (!runtime_lan_address(&address) || !address) address=htonl(0x7f000001);
    out->localAddr=address;
    out->mappedAddr=address; /* no NAT */
    out->natStatus=0;
    out->pad=0;
    printf("NP: matching2 local net info %08x\n",address);
    return 0;
}
static ABI int32_t np_signaling_local_net_info(int32_t context, void *info) {
    NpSignalingNetInfo *out=info;
    if (!runtime_np_lan_enabled()) return NP_SIGNALING_NOT_INITIALIZED;
    if (context<0) return NP_SIGNALING_CTX_NOT_FOUND;
    if (!out || out->size!=sizeof(*out)) return NP_SIGNALING_INVALID_ARGUMENT;
    uint32_t address=0, mapped=0; int32_t nat=0;
    if (!runtime_lan_address(&address) || !address) address=htonl(0x7f000001);
    runtime_lan_nat_info(&mapped,&nat);
    out->localAddr=address;
    out->mappedAddr=mapped ? mapped : address;
    out->natStatus=nat;
    out->pad=0;
    printf("NP: signaling local net info %08x nat %d\n",address,nat);
    return 0;
}
static ABI int32_t np_new_request(void) { return ++next_id_state; }
/* sceUsbdGetDeviceList(list, max): no USB bus devices. */
static ABI int32_t usbd_device_list(void *list, int32_t max) { (void)list; (void)max; return 0; }
static ABI int32_t usbd_check_connected(void *device) { (void)device; return 0; }
/* sceUsbdHandleEventsTimeout(timeval): with no USB devices no event ever comes, so wait out the timeout
 * (at least 1 ms, at most 100 ms) as the PS4 does. Returning at once made MBON's api_usbjoystick thread
 * spin a whole core (on the Steam Deck, power the GPU then lacks). */
static ABI int32_t usbd_handle_events_timeout(const int64_t *tv) {
    int64_t us=tv ? tv[0]*1000000+tv[1] : 100000;
    if (us<1000) us=1000;
    if (us>100000) us=100000;
    struct timespec wait={0,(long)us*1000};
    nanosleep(&wait,NULL);
    return 0;
}
/* The game's BGM import copies the MP3s of a USB device's /MBONMUSIC folder to /download0/edit_bgm.
 * The device is EXMBO_MUSIC_DIR, mounted read-only (game_path in runtime_file.c): the folder itself, or
 * its MBONMUSIC folder when it has one, as on a stick made for the PS4. The game asks for the device
 * list when its import screen opens, so a folder made while the game runs is found then. */
#define USB_UNAVAILABLE ((int32_t)0x802A0003)
#define USB_MOUNT "/usb0"
enum { USB_DEVICE=1, DIALOG_NONE=0, DIALOG_FINISHED=3 };
static int music_mounted, usb_dialog_status;
static int mount_music(const char *folder, const char *below) {
    char host[512], path[1024];
    struct stat s;
    if ((size_t)snprintf(host,sizeof(host),"%s%s",folder,below)>=sizeof(host)) return 0;
    if (runtime_file_mount(USB_MOUNT,host)) return 0;
    if (!runtime_file_translate(USB_MOUNT,path,sizeof(path)) && !stat(path,&s) && S_ISDIR(s.st_mode)) return 1;
    runtime_file_unmount(USB_MOUNT);
    return 0;
}
/* (list, count): the count is an output. The caller's list is 40 bytes and it reads only the count. */
static ABI int32_t usb_storage_list(uint32_t *list, int32_t *count) {
    const char *folder=getenv("EXMBO_MUSIC_DIR");
    runtime_file_unmount(USB_MOUNT); /* the folder may be gone or changed since the last time */
    music_mounted=folder && *folder && (mount_music(folder,"/MBONMUSIC") || mount_music(folder,""));
    printf("Runtime: music import: %s\n",music_mounted ? "music folder connected" : "no music folder");
    if (list && music_mounted) *list=USB_DEVICE;
    if (count) *count=music_mounted;
    return 0;
}
/* The mount point is the folder with the MP3s; the caller has 144 bytes for it and appends a '/'. */
static ABI int32_t usb_storage_map(int32_t device, const char *path, uint32_t a, uint32_t b, char *mount_point) {
    (void)path; (void)a; (void)b;
    if (!music_mounted || device!=USB_DEVICE || !mount_point) return USB_UNAVAILABLE;
    memcpy(mount_point,USB_MOUNT,sizeof(USB_MOUNT));
    return 0;
}
static ABI int32_t usb_storage_unmap(int32_t device) { return music_mounted && device==USB_DEVICE ? 0 : USB_UNAVAILABLE; }
/* The system dialog asks which device to use; there is one, so it is finished as soon as it opens. */
static ABI int32_t usb_dialog_open(const void *param) {
    (void)param;
    if (!music_mounted) return DIALOG_UNAVAILABLE;
    usb_dialog_status=DIALOG_FINISHED;
    return 0;
}
static ABI int32_t usb_dialog_status_call(void) { return usb_dialog_status; }
static ABI int32_t usb_dialog_result(uint32_t *result) {
    if (!result || usb_dialog_status!=DIALOG_FINISHED) return DIALOG_UNAVAILABLE;
    result[2]=0;          /* +0x08: no error */
    result[3]=USB_DEVICE; /* +0x0C: the chosen device */
    return 0;
}
static ABI int32_t usb_dialog_terminate(void) { usb_dialog_status=DIALOG_NONE; return 0; }
/* scePadGetHandle: the pad the engine opens later is the one it reads; -1 when none is set up. */
#define PAD_HANDLE 0x100
static ABI int32_t pad_get_handle(int32_t user, int32_t type, int32_t index) {
    (void)user; (void)type; (void)index; return PAD_HANDLE;
}
/* SaveData v2 memory calls use the same blob as v1 (runtime_savedata.c). */
static ABI int32_t save_transferring_mount(const void *mount, void *result, uint64_t size) {
    (void)mount; (void)result; (void)size; return (int32_t)0x808F0003; /* no transfer in progress */
}
/* AppContent (mount point, KiB): the BGM import asks before each file and turns the answer into bytes in 32 bits, so
 * 4 GiB or more reads as no room. 1 GiB, as the console's limit for download data. */
static ABI int32_t appcontent_space(const void *mount, uint64_t *kb) {
    if (!mount || !kb) return (int32_t)0x80D90002; /* SCE_APP_CONTENT_ERROR_PARAMETER */
    *kb = 1024 * 1024;
    return 0;
}
/* libkernel odds and ends. */
static ABI void kernel_sync(void) {}
static ABI int32_t kernel_get_gpi(void) { return 1; }
static ABI int32_t kernel_set_gpo(int32_t value) { (void)value; return 0; }
static ABI int32_t pthread_attr_set_stack(void *attr, void *addr, uint64_t size) { (void)attr; (void)addr; (void)size; return 0; }
static ABI int32_t pthread_attr_get_stack(void *attr, uint64_t *size) { (void)attr; if (size) *size = 0; return 0; }
/* ScePthreadRwlockattr is a runtime-allocated object (as the mutex attributes are). */
static ABI int32_t pthread_rwlockattr_init(void **out) {
    if (!out) return (int32_t)0x80020016;
    uint32_t *attr = calloc(1, sizeof(*attr));
    if (!attr) return (int32_t)0x8002000c;
    *out = attr;
    return 0;
}
static ABI int32_t pthread_rwlockattr_destroy(void **attr) {
    if (!attr || !*attr) return (int32_t)0x80020016;
    free(*attr); *attr = NULL;
    return 0;
}
/* Ces: not implemented; an argument error is better than a wrong conversion. */
static ABI int32_t ces_unimplemented(void) { return (int32_t)0x80B90001; }

static const RuntimeExport exports[] = {
    /* fibers */
    {"_sceFiberInitializeImpl", fiber_initialize}, {"sceFiberInitializeImpl", fiber_initialize},
    {"sceFiberRun", fiber_run}, {"sceFiberSwitch", fiber_switch},
    {"sceFiberReturnToThread", fiber_return_to_thread}, {"sceFiberFinalize", fiber_finalize},
    /* rtc */
    {"sceRtcCheckValid", rtc_check_valid},
    {"sceRtcGetDaysInMonth", rtc_days_in_month_call}, {"sceRtcIsLeapYear", rtc_is_leap_year},
    {"sceRtcTickAddMinutes", rtc_tick_add_minutes}, {"sceRtcTickAddHours", rtc_tick_add_hours},
    {"sceRtcTickAddDays", rtc_tick_add_days}, {"sceRtcTickAddMicroseconds", rtc_tick_add_microseconds},
    {"sceRtcTickAddMonths", rtc_tick_add_months}, {"sceRtcParseRFC3339", rtc_parse_rfc3339},
    /* usb: no bus devices; storage is the music folder */
    {"sceUsbdInit", ok_zero}, {"sceUsbdExit", ok_void}, {"sceUsbdGetDeviceList", usbd_device_list},
    {"sceUsbdFreeDeviceList", ok_void}, {"sceUsbdCheckConnected", usbd_check_connected},
    {"sceUsbdOpen", np_not_supported}, {"sceUsbdClose", ok_void},
    {"sceUsbdGetDeviceDescriptor", np_not_supported}, {"sceUsbdGetConfigDescriptor", np_not_supported},
    {"sceUsbdFreeConfigDescriptor", ok_void},
    {"sceUsbStorageInit", ok_zero}, {"sceUsbStorageTerm", ok_zero},
    {"sceUsbStorageGetDeviceList", usb_storage_list},
    {"sceUsbStorageRequestMap", usb_storage_map}, {"sceUsbStorageRequestUnmap", usb_storage_unmap},
    {"sceUsbStorageDialogInitialize", ok_zero}, {"sceUsbStorageDialogOpen", usb_dialog_open},
    {"sceUsbStorageDialogGetResult", usb_dialog_result},
    {"sceUsbStorageDialogUpdateStatus", usb_dialog_status_call},
    {"sceUsbStorageDialogTerminate", usb_dialog_terminate},
    /* pad */
    {"scePadGetHandle", pad_get_handle},
    /* coredump: never written */
    {"sceCoredumpRegisterCoredumpHandler", np_new_request},
    {"sceCoredumpSetUserDataType", ok_zero}, {"sceCoredumpAttachUserFile", ok_zero},
    {"sceCoredumpAttachMemoryRegionAsUserFile", ok_zero}, {"sceCoredumpWriteUserData", ok_zero},
    /* ime keyboard: no on-screen keyboard */
    {"sceImeKeyboardOpen", np_not_supported}, {"sceImeKeyboardClose", ok_zero},
    {"sceImeKeyboardGetInfo", np_not_supported},
    /* share / streaming / screenshot */
    {"sceScreenShotSetOverlayImageWithOrigin", ok_zero},
    {"sceSharePlayGetCurrentConnectionInfoA", np_not_supported},
    {"sceRemoteplayProhibitStreaming", ok_zero},
    {"sceGameLiveStreamingPermitLiveStreaming", ok_zero},
    {"sceSystemServiceLaunchTournamentList", np_not_supported},
    {"sceSystemServiceLaunchEventDetails", np_not_supported},
    /* app content */
    {"sceAppContentDownloadDataGetAvailableSpaceKb", appcontent_space},
    /* save data v2 */
    {"sceSaveDataTransferringMount", save_transferring_mount},
    /* PSN: offline console */
    {"sceNpGetAccountCountryA", np_signed_out}, {"sceNpGetAccountIdA", np_signed_out},
    {"sceNpGetOnlineId", np_signed_out}, {"sceNpGetState", np_signed_out},
    {"sceNpCheckNpAvailabilityA", np_signed_out}, {"sceNpRegisterNpReachabilityStateCallback", ok_zero},
    {"sceNpUnregisterNpReachabilityStateCallback", ok_zero},
    {"sceNpSignalingCreateContextA", np_new_request}, {"sceNpSignalingGetLocalNetInfo", np_signaling_local_net_info},
    {"sceNpMatching2SignalingGetLocalNetInfo", np_matching2_local_net_info},
    {"sceNpSignalingCreateContext", np_new_request},
    {"sceNpWebApiSetMaxConnection", ok_zero},
    {"sceNpScoreGetBoardInfoAsync", np_new_request}, {"sceNpScoreGetFriendsRankingAAsync", np_new_request},
    {"sceNpScoreGetGameDataByAccountIdAsync", np_new_request},
    {"sceNpScoreGetRankingByAccountIdPcIdAsync", np_new_request},
    {"sceNpScoreGetRankingByRangeAAsync", np_new_request},
    {"sceNpScoreRecordGameDataAsync", np_new_request}, {"sceNpScoreRecordScoreAsync", np_new_request},
    {"sceNpTusGetDataAAsync", np_new_request}, {"sceNpTusGetMultiSlotVariableAAsync", np_new_request},
    {"sceNpTusPollAsync", np_signed_out}, {"sceNpTusSetDataAAsync", np_new_request},
    {"sceNpTusSetMultiSlotVariableAAsync", np_new_request},
    {"sceNpTusGetDataAsync", np_new_request}, {"sceNpTusGetMultiSlotVariableAsync", np_new_request},
    {"sceNpTusSetDataAsync", np_new_request}, {"sceNpTusSetMultiSlotVariableAsync", np_new_request},
    {"sceNpTssGetDataAsync", np_new_request},
    {"sceNpMatching2CreateJoinRoomA", np_new_request}, {"sceNpMatching2JoinRoomA", np_new_request},
    {"sceNpMatching2SignalingGetConnectionInfoA", np_signed_out},
    {"sceNpProfileDialogClose", ok_zero},
    /* sceSigninDialog* lives in runtime_services.c (resolved before this table). */
    /* libkernel leftovers */
    {"sceKernelSync", kernel_sync}, {"sceKernelGetGPI", kernel_get_gpi},
    {"sceKernelSetGPO", kernel_set_gpo},
    {"scePthreadAttrSetstack", pthread_attr_set_stack}, {"scePthreadAttrGetstack", pthread_attr_get_stack},
    {"scePthreadRwlockattrInit", pthread_rwlockattr_init},
    {"scePthreadRwlockattrDestroy", pthread_rwlockattr_destroy},
    /* usbd: the rest of the bus API, all "no device" */
    {"sceUsbdAllocTransfer", np_not_supported}, {"sceUsbdAttachKernelDriver", np_not_supported},
    {"sceUsbdDetachKernelDriver", np_not_supported}, {"sceUsbdClaimInterface", np_not_supported},
    {"sceUsbdReleaseInterface", np_not_supported}, {"sceUsbdControlTransfer", np_not_supported},
    {"sceUsbdSubmitTransfer", np_not_supported}, {"sceUsbdFillInterruptTransfer", np_not_supported},
    {"sceUsbdGetBusNumber", ok_zero}, {"sceUsbdGetDeviceAddress", ok_zero},
    {"sceUsbdGetMaxPacketSize", ok_zero}, {"sceUsbdHandleEventsTimeout", usbd_handle_events_timeout},
    {"sceUsbdKernelDriverActive", ok_zero},
    /* NpTus: every variant reports "not signed in" / an accepted async request */
    {"sceNpTusGetFriendsDataStatusA", np_new_request}, {"sceNpTusGetFriendsDataStatusForCrossSave", np_new_request},
    {"sceNpTusGetFriendsVariableA", np_new_request},
    {"sceNpTusGetFriendsVariableForCrossSave", np_new_request},
    {"sceNpTusGetMultiUserDataStatusA", np_new_request},
    {"sceNpTusGetMultiUserDataStatusAVUser", np_new_request},
    {"sceNpTusGetMultiUserDataStatusForCrossSave", np_new_request},
    {"sceNpTusGetMultiUserDataStatusForCrossSaveVUser", np_new_request},
    {"sceNpTusGetMultiUserVariableA", np_new_request},
    {"sceNpTusGetMultiUserVariableAVUser", np_new_request},
    {"sceNpTusGetMultiUserVariableForCrossSave", np_new_request},
    {"sceNpTusGetMultiUserVariableForCrossSaveVUser", np_new_request},
    {"sceNpTusTryAndSetVariableA", np_new_request}, {"sceNpTusTryAndSetVariableAVUser", np_new_request},
    {"sceNpTusTryAndSetVariableForCrossSave", np_new_request},
    {"sceNpTusTryAndSetVariableForCrossSaveVUser", np_new_request},
    {"sceNpMatching2GetRoomPasswordLocal", np_signed_out},
    {"sceNpWebApiAddHttpRequestHeader", np_not_supported},
    /* Ces: see the note at the top */
    {"sceCesMbcsUcsContextInit", ces_unimplemented}, {"sceCesUcsProfileInitSJis1997Cp932", ces_unimplemented},
    {"sceCesUtf8StrToMbcsStr", ces_unimplemented}, {"sceCesMbcsStrToUtf8Str", ces_unimplemented},
    {"sceCesUcs2StrToMbcsStr", ces_unimplemented}, {"sceCesMbcsStrToUcs2Str", ces_unimplemented},
    {"sceCesUtf8StrGetMbcsLen", ces_unimplemented}, {"sceCesMbcsStrGetUtf8Len", ces_unimplemented},
    {"sceCesUcs2StrGetMbcsLen", ces_unimplemented}, {"sceCesMbcsStrGetUcs2Len", ces_unimplemented},
};

uintptr_t runtime_exvs_resolve(const char *name) { return RUNTIME_LOOKUP(exports, name); }
void runtime_exvs_report(void) {
    if (fiber_runs || fiber_switches)
        printf("Runtime: fibers runs=%lu, switches=%lu\n", fiber_runs, fiber_switches);
}
