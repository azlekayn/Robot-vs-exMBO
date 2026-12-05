/* SPDX-License-Identifier: GPL-2.0-or-later */
/* sanctuary online module (libexmbonet.so, gpu/bbnet): the PS4 network and PSN libraries
 * with the shadNet client. A separate library the runtime loads only for online play
 * (EXMBO_ONLINE=1, src/runtime_net_online.c); offline the port never touches it, and a
 * build without it runs offline. Its C++ inside is private (hidden symbols, -Bsymbolic):
 * the calls below are all it exports.
 *
 * Vendored from MaxiboostPort's gpu/bbnet/bbnet.h (GPL-2.0-or-later); the C names carry this
 * port's sanctuary prefix, the ABI (version 1, the host callbacks) is unchanged. */
#ifndef BBNET_H
#define BBNET_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SANCTUARYNET_ABI_VERSION 1

/* What the runtime gives the module: the game's identity (param.sfo, its folder for
 * sce_sys/npbind.dat) and guest threads for the NP libraries' callbacks into the game. */
typedef struct SanctuaryNetHost {
    uint32_t abi;           /* SANCTUARYNET_ABI_VERSION */
    const char *app0;       /* the game's folder */
    const char *serial;     /* TITLE_ID */
    const char *title;      /* TITLE */
    const char *app_ver;    /* APP_VER */
    /* 0 or a positive errno value; entry has the System V ABI (the game's code calls it). */
    int32_t (*thread_spawn)(void **thread, void *(__attribute__((sysv_abi)) *entry)(void *),
                            void *argument, uint64_t stack_size, const char *name);
    int32_t (*thread_join)(void *thread, void **result);
} SanctuaryNetHost;

/* Registers the libraries; 0 on success, else the module cannot run (the game stays offline). */
typedef int (*SanctuaryNetInitFn)(const SanctuaryNetHost *host);
int exmbonet_init(const SanctuaryNetHost *host);

/* The module's function for an imported NID ("NID#lib#mod"), or 0. */
typedef uintptr_t (*SanctuaryNetResolveFn)(const char *scoped_nid);
uintptr_t exmbonet_resolve(const char *scoped_nid);

/* Whether the given PS4 user id is authenticated to the shadNet server right now (the same
 * state sceNpGetState reports): 1 signed in, 0 signed out/unreachable/refused. Thread-safe.
 * The runtime uses it to answer the system sign-in dialog; it is not a resolver symbol. */
typedef int (*SanctuaryNetUserAuthenticatedFn)(int32_t user_id);
int exmbonet_user_authenticated(int32_t user_id);

#ifdef __cplusplus
}
#endif
#endif
