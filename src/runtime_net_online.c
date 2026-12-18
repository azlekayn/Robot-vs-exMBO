/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Online play (EXMBO_ONLINE=1): the game's network and PSN imports go to the online module
 * (gpu/bbnet: libexmbonet.so beside libexmbogpu.so), loaded here on the first such
 * import. Offline, or when the module is missing or fails to start, they stay with the runtime's
 * offline versions (runtime_net.c's LAN layer, runtime_np.c and runtime_services.c).
 * Trophies, voice and the store/profile dialogs always stay in the C runtime.
 *
 * Vendored from MaxiboostPort's src/runtime_net.c (GPL-2.0-or-later): BB_ONLINE/BB_NET_MODULE and
 * the bbnet_* C interface became EXMBO_ONLINE/EXMBO_NET_MODULE and exmbonet_*. */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_net_class.h"
#include "runtime_smart_delay.h"
#include "gpu/bbnet/bbnet.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <wchar.h>
#if defined(__has_include)
#if __has_include("net_module_hash.h")
#include "net_module_hash.h"
#endif
#endif
#ifndef EXMBO_NET_MODULE_SHA256
#define EXMBO_NET_MODULE_SHA256 ""
#endif
#else
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#endif
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static char game_folder[PATH_MAX], game_serial[16], game_title[128], game_version[16];

void runtime_net_configure(const char *app0, const char *serial, const char *title, const char *version) {
    snprintf(game_folder,sizeof(game_folder),"%s",app0 ? app0 : "");
    snprintf(game_serial,sizeof(game_serial),"%s",serial ? serial : "");
    snprintf(game_title,sizeof(game_title),"%s",title ? title : "");
    snprintf(game_version,sizeof(game_version),"%s",version ? version : "");
}

int runtime_net_online_enabled(void) {
    static int enabled=-1;
    if (enabled<0) { const char *v=getenv("EXMBO_ONLINE"); enabled=v && v[0]=='1'; }
    return enabled;
}

/* Imports the module answers: network, HTTP/SSL and NP, except what stays in the runtime. */
int runtime_net_online_symbol(const char *symbol) {
    static const char *const online[]={"sceNet","sceNp","sceHttp","sceSsl"};
    static const char *const local[]={"sceNpTrophy","sceNpCommerce","sceNpProfileDialog"};
    if (!symbol) return 0;
    int match=0;
    for (size_t i=0;i<sizeof(online)/sizeof(*online);++i)
        if (!strncmp(symbol,online[i],strlen(online[i]))) match=1;
    for (size_t i=0;i<sizeof(local)/sizeof(*local);++i)
        if (!strncmp(symbol,local[i],strlen(local[i]))) match=0;
    return match;
}

#ifdef _WIN32
typedef HMODULE ModuleHandle;

static wchar_t *utf8_to_wide(const char *text) {
    if (!text || !text[0]) return NULL;
    const int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *out = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!out) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, text, -1, out, n) <= 0) {
        free(out);
        return NULL;
    }
    return out;
}

static int wide_to_utf8(const wchar_t *text, char *out, size_t size) {
    if (!text || !out || size == 0) return -1;
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, out, (int)size, NULL, NULL);
    if (n <= 0 || (size_t)n > size) return -1;
    return 0;
}

static ModuleHandle module_open(const char *path) {
    wchar_t *wide = utf8_to_wide(path);
    if (!wide) return NULL;
    /* Per-load flags: no current directory, PATH or user-dirs search. Dependencies are in the
     * application directory or SYSTEM32; a DLL-private layout must add DLL_LOAD_DIR. */
    HMODULE module = LoadLibraryExW(wide, NULL,
                                    LOAD_LIBRARY_SEARCH_APPLICATION_DIR |
                                    LOAD_LIBRARY_SEARCH_SYSTEM32);
    free(wide);
    return module;
}
static void *module_symbol(ModuleHandle module, const char *name) {
    return (void *)GetProcAddress(module, name);
}
static int executable_dir(char *out, size_t size) {
    wchar_t exe[PATH_MAX];
    DWORD n = GetModuleFileNameW(NULL, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
    if (!n || n >= (DWORD)(sizeof(exe) / sizeof(exe[0]))) return -1;
    wchar_t *slash = wcsrchr(exe, L'\\');
    if (!slash) slash = wcsrchr(exe, L'/');
    if (!slash) return -1;
    *slash = 0;
    return wide_to_utf8(exe, out, size);
}

static int hex_equal(const char *a, const char *b) {
    if (!a || !b) return 0;
    unsigned char diff = 0;
    for (size_t i = 0; i < 64; ++i) {
        if (!a[i] || !b[i]) return 0;
        diff |= (unsigned char)(a[i] ^ b[i]);
    }
    return a[64] == 0 && b[64] == 0 && diff == 0;
}

/* Hash the final shipped DLL bytes and compare with the pin compiled into the exe. The pin is a
 * corruption/mixing check outside the Program Files installer; see the design's install model. */
static int verify_module_hash(const wchar_t *path) {
    static const char hex[] = "0123456789abcdef";
    if (!EXMBO_NET_MODULE_SHA256[0]) return 0;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    PUCHAR object = NULL;
    DWORD object_len = 0, result_len = 0;
    UCHAR digest[32];
    unsigned char out_hex[65];
    int ok = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) goto done;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&object_len, sizeof(object_len),
                          &result_len, 0) != 0) goto done;
    object = (PUCHAR)malloc(object_len);
    if (!object) goto done;
    if (BCryptCreateHash(alg, &hash, object, object_len, NULL, 0, 0) != 0) goto done;
    for (;;) {
        BYTE buffer[65536];
        DWORD read = 0;
        if (!ReadFile(file, buffer, sizeof(buffer), &read, NULL)) goto done;
        if (!read) break;
        if (BCryptHashData(hash, buffer, read, 0) != 0) goto done;
    }
    if (BCryptFinishHash(hash, digest, sizeof(digest), 0) != 0) goto done;
    for (size_t i = 0; i < sizeof(digest); ++i) {
        out_hex[i * 2] = (unsigned char)hex[digest[i] >> 4];
        out_hex[i * 2 + 1] = (unsigned char)hex[digest[i] & 0xf];
    }
    out_hex[64] = 0;
    ok = hex_equal((const char *)out_hex, EXMBO_NET_MODULE_SHA256);
done:
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    free(object);
    CloseHandle(file);
    return ok;
}

/* Release builds ignore an out-of-tree EXMBO_NET_MODULE; dev/test builds may use it only
 * inside the application directory. */
static int forced_module_allowed(const char *forced, const char *exe_dir) {
    const char *dev = getenv("EXMBO_DEV");
    if (!dev || dev[0] != '1') return 0;
    const size_t n = strlen(exe_dir);
    if (_strnicmp(forced, exe_dir, n) != 0) return 0;
    return forced[n] == '\\' || forced[n] == '/';
}
#else
typedef void *ModuleHandle;
static ModuleHandle module_open(const char *path) { return dlopen(path,RTLD_NOW|RTLD_LOCAL); }
static void *module_symbol(ModuleHandle module, const char *name) { return dlsym(module,name); }
static int executable_dir(char *out, size_t size) {
    ssize_t n=readlink("/proc/self/exe",out,size-1);
    if (n<=0 || (size_t)n>=size) return -1;
    out[n]=0;
    char *slash=strrchr(out,'/');
    if (!slash) return -1;
    *slash=0;
    return 0;
}
#endif

/* The module: EXMBO_NET_MODULE, else gpu/libexmbonet.so beside exmbo (where
 * libexmbogpu.so is). */
static SanctuaryNetResolveFn module_resolve_value;
static SanctuaryNetUserAuthenticatedFn module_user_authenticated;
static SanctuaryNetConnectionClassFn module_connection_class;

/* Called once, by pthread_once/InitOnceExecuteOnce: loads the module and resolves the two
 * non-NID entry points (the NID resolver and the authenticated-user query). */
static void module_load_once(void) {
    char path[PATH_MAX];
    char exe[PATH_MAX-32];
    if (executable_dir(exe,sizeof(exe))) return;
    const char *forced=getenv("EXMBO_NET_MODULE");
    if (forced && forced[0]) {
#ifdef _WIN32
        if (!forced_module_allowed(forced,exe)) {
            printf("Online: EXMBO_NET_MODULE is restricted to dev/test builds inside the application directory; using the default module\n");
            snprintf(path,sizeof(path),"%s/gpu/exmbonet.dll",exe);
        } else
#endif
        snprintf(path,sizeof(path),"%s",forced);
    } else {
#ifdef _WIN32
        snprintf(path,sizeof(path),"%s/gpu/exmbonet.dll",exe);
#else
        snprintf(path,sizeof(path),"%s/gpu/libexmbonet.so",exe);
#endif
    }
    runtime_host_path(path);
#ifdef _WIN32
    wchar_t *wide_path=utf8_to_wide(path);
    if (!wide_path || !verify_module_hash(wide_path)) {
        free(wide_path);
        printf("Online: the online module failed its hash pin (%s): offline play\n",path);
        return;
    }
    free(wide_path);
#endif
    /* RTLD_LOCAL: its C++ (network and NP libraries) stays out of the process's symbol scope. */
    ModuleHandle module=module_open(path);
    if (!module) {
#ifndef _WIN32
        printf("Online: the online module is not available (%s): offline play\n",dlerror());
#else
        printf("Online: the online module is not available (%s): offline play\n",path);
#endif
        return;
    }
    const SanctuaryNetInitFn init=(SanctuaryNetInitFn)module_symbol(module,"exmbonet_init");
    const SanctuaryNetResolveFn found=(SanctuaryNetResolveFn)module_symbol(module,"exmbonet_resolve");
    const SanctuaryNetHost host={
        .abi=SANCTUARYNET_ABI_VERSION, .app0=game_folder, .serial=game_serial, .title=game_title,
        .app_ver=game_version, .thread_spawn=runtime_thread_spawn,
        .thread_join=runtime_thread_join_spawned,
    };
    if (!init || !found || init(&host)!=0) {
        printf("Online: %s did not start: offline play\n",path);
        return;
    }
    module_user_authenticated=(SanctuaryNetUserAuthenticatedFn)module_symbol(
        module,"exmbonet_user_authenticated");
    if (!module_user_authenticated)
        printf("Online: module has no authenticated-user query; sign-in will report not signed in\n");
    /* Optional: an older module simply has no connection class; the smart-delay controller then
     * stays inert. Only the versioned entry point is resolved: a module that only implements an
     * older layout is never called with the new struct. */
    module_connection_class=(SanctuaryNetConnectionClassFn)module_symbol(
        module,"exmbonet_connection_class_v3");
    printf("Online: module %s\n",path);
    module_resolve_value=found;
}

#ifdef _WIN32
static INIT_ONCE module_once=INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK module_load_cb(PINIT_ONCE once, PVOID param, PVOID *context) {
    (void)once; (void)param; (void)context;
    module_load_once();
    return TRUE;
}
static SanctuaryNetResolveFn module_resolve(void) {
    InitOnceExecuteOnce(&module_once,module_load_cb,NULL,NULL);
    return module_resolve_value;
}
#else
static pthread_once_t module_once=PTHREAD_ONCE_INIT;
static SanctuaryNetResolveFn module_resolve(void) {
    pthread_once(&module_once,module_load_once);
    return module_resolve_value;
}
#endif

/* Module loaded and initialized (used for resolver routing and for its exported functions).
 * This says nothing about PSN sign-in: use runtime_net_online_user_authenticated for that. */
int runtime_net_online_active(void) {
    return runtime_net_online_enabled() && module_resolve()!=NULL;
}

/* Actual PSN sign-in state for one user, from the module's NpHandler (which keys its clients by
 * the user-service id and only keeps a client after WaitForAuthenticated succeeded). 0 when the
 * module is off/missing/old, when that user is logged out, or when shadNet is unreachable or
 * refused the login. The sign-in dialog uses this at completion; it is not a resolver symbol, so
 * there is no recursion through runtime_net_online_resolve. */
int runtime_net_online_user_authenticated(int32_t user_id) {
    if (!runtime_net_online_enabled() || module_resolve()==NULL) return 0;
    const SanctuaryNetUserAuthenticatedFn query=module_user_authenticated;
    return query && query(user_id)==1;
}

/* Advisory lookahead for the smart-delay controller, from the transport's own repeated
 * pre-battle probes (RTT p95, lateness p95, 5 s loss). 0 when the module is off/missing/old,
 * a negative -(SANCTUARYNET_CLASS_REASON_*) when the transport says the class is unusable (no
 * peers, too few or stale samples, relayed traffic), otherwise 4..20 frames. Read-only and
 * thread-safe in the module; the caller uses it once per battle. */
int runtime_net_online_suggested_frames(void) {
    if (!runtime_net_online_enabled() || module_resolve()==NULL) return 0;
    SanctuaryNetConnectionClass cls;
    return runtime_net_class_query(module_connection_class,&cls,(uint32_t)sizeof(cls));
}

uintptr_t runtime_net_online_resolve(const char *name) {
    if (!runtime_net_online_enabled()) return 0;
    const char *symbol=runtime_symbol(name);
    if (!runtime_net_online_symbol(symbol)) return 0;
    const SanctuaryNetResolveFn resolve=module_resolve();
    const uintptr_t address=resolve ? resolve(name) : 0;
    if (resolve && !address) printf("Online: %s has no online version; the offline one is used\n",symbol);
    return address;
}
