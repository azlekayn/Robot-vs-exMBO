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

/* Per-match connection class: the small, read-only summary a scheduler (the smart-delay
 * controller) reads before a battle. Counters only: no addresses, ports, peer ids or key
 * material, and it never changes transport behaviour. All times are microseconds.
 *
 * ABI 3 is a distinct symbol (`exmbonet_connection_class_v3`) with an explicit buffer size,
 * so a new runtime never calls an older module's differently-shaped entry point and a short
 * buffer is refused before any write. A caller that sees `valid == 0` must not invent a delay. */
#define SANCTUARYNET_CONNECTION_CLASS_ABI 3
/* reason values, matching P2PConnectionClass::Reason */
#define SANCTUARYNET_CLASS_REASON_NONE 0
#define SANCTUARYNET_CLASS_REASON_NO_PEERS 1
#define SANCTUARYNET_CLASS_REASON_SAMPLES 2
#define SANCTUARYNET_CLASS_REASON_RELAY 3
#define SANCTUARYNET_CLASS_REASON_STALE 4
#define SANCTUARYNET_CLASS_REASON_ABI 5
typedef struct SanctuaryNetConnectionClass {
    uint32_t abi;               /* in: caller's ABI; out: the callee's */
    uint32_t valid;             /* 1 when a usable class exists (reason 0) */
    uint32_t reason;            /* SANCTUARYNET_CLASS_REASON_* when valid == 0 */
    uint32_t samples;           /* fresh RTT samples used (smallest across peers) */
    uint32_t peers;             /* current room peers considered */
    uint32_t peers_missing;     /* of those, fewer than the minimum fresh samples */
    uint32_t rtt_p50_us;
    uint32_t rtt_p95_us;
    uint32_t lateness_p95_us;   /* p95 of (rtt - min rtt): the recoverable jitter */
    uint32_t loss_permille_5s;  /* input keys missed in the last 5 s, per mille */
    uint32_t loss_known;        /* 1 when the loss figure has a 5 s window behind it */
    uint32_t lan;               /* 1 = every peer LAN-like (p95 and lateness under a frame) */
    uint32_t suggested_frames;  /* advisory lookahead, 4..20; the caller clamps and applies it */
    uint32_t max_age_ms;        /* age of the oldest newest-sample across peers */
} SanctuaryNetConnectionClass;

/* Fills `out` when `size >= sizeof(SanctuaryNetConnectionClass)` and `out->abi ==
 * SANCTUARYNET_CONNECTION_CLASS_ABI`; otherwise returns -1 without writing one byte. Returns 0
 * when it filled the struct. The versioned symbol is the only one the runtime resolves: a module
 * without it is treated as having no connection class, never as an older layout. */
typedef int (*SanctuaryNetConnectionClassFn)(SanctuaryNetConnectionClass *out, uint32_t size);
int exmbonet_connection_class_v3(SanctuaryNetConnectionClass *out, uint32_t size);

#ifdef __cplusplus
}
#endif
#endif
