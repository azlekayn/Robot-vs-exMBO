/* PSN identity for the LAN mode (EXMBO_NP=lan): the console is signed in to a local account.
 *
 * The game's online menus ask the NP system library who is playing before they show a room list;
 * offline, every one of those answers is "not signed in", and the game gives up with "Server
 * communication failed". Here the answers are a real local account, so the menus and the room
 * service (src/runtime_np_rooms.c, later) can work without Sony.
 *
 * The account is made up and stable: its online id comes from EXMBO_PLAYER_NAME (default
 * "Player"), its numeric id from a hash of that name (EXMBO_NP_ACCOUNT overrides it). Nothing
 * here talks to a server.
 *
 * Request semantics follow the system library: sceNpCreateAsyncRequest returns an id, the call it
 * belongs to completes it, and sceNpPollAsync reports its result. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NP_INVALID_ARGUMENT ((int32_t)0x80550003)
#define NP_SIGNED_OUT ((int32_t)0x80550006)
#define NP_REQUEST_NOT_FOUND ((int32_t)0x80550014)
#define NP_USER_NOT_FOUND ((int32_t)0x80550005)
#define NP_AUTH_INVALID_ID ((int32_t)0x80550307) /* ORBIS_NP_AUTH_ERROR_INVALID_ID */
#define NP_REQUEST_ID_OFFSET 0x20000000
#define NP_REQUEST_LIMIT 0x20

/* OrbisNpState / OrbisNpReachabilityState (np_manager.h). */
#define NP_STATE_SIGNED_IN 2
#define NP_REACHABLE 2
#define NP_ONLINE 1

typedef struct { char data[16]; int8_t term; int8_t dummy[3]; } NpOnlineId;
typedef struct { NpOnlineId handle; uint8_t opt[8]; uint8_t reserved[8]; } NpId;

static int np_state = -1;              /* -1 unknown, 0 offline, 1 LAN account */
static char np_id_text[17];
static uint64_t np_account;

static struct { int used, async, result; } requests[NP_REQUEST_LIMIT];
static unsigned request_count;

static void np_init(void) {
    np_state = 0;
    const char *mode = getenv("EXMBO_NP");
    if (!mode || (strcmp(mode, "lan") && strcmp(mode, "1"))) return;
    const char *name = getenv("EXMBO_PLAYER_NAME");
    if (!name || !*name) name = "Player";
    snprintf(np_id_text, sizeof np_id_text, "%s", name);
    const char *account = getenv("EXMBO_NP_ACCOUNT");
    if (account && *account) {
        np_account = strtoull(account, NULL, 0);
    } else {
        uint64_t hash = 0xcbf29ce484222325ull; /* FNV-1a: the same name is the same account. */
        for (const char *c = np_id_text; *c; ++c) hash = (hash ^ (unsigned char)*c) * 0x100000001b3ull;
        np_account = hash | 1;
    }
    if (!np_account) np_account = 1;
    np_state = 1;
    printf("NP: LAN account \"%s\" (%#llx)\n", np_id_text, (unsigned long long)np_account);
}

static int np_on(void) {
    if (np_state < 0) np_init();
    return np_state;
}

int runtime_np_lan_enabled(void) { return np_on(); }

static void set_online_id(NpOnlineId *id, const char *text) {
    memset(id, 0, sizeof *id);
    size_t length = strlen(text);
    if (length > sizeof id->data) length = sizeof id->data;
    memcpy(id->data, text, length);
    id->term = 0;
}

/* Returns a request id, or 0 when the table is full (the game never keeps 32 in flight). */
static int32_t new_request(int async) {
    if (request_count >= NP_REQUEST_LIMIT) {
        /* Reuse a completed slot: the game deletes as it goes, but a leak must not wedge it. */
        for (unsigned i = 0; i < NP_REQUEST_LIMIT; ++i)
            if (!requests[i].used) {
                --request_count;
                break;
            }
        if (request_count >= NP_REQUEST_LIMIT) return 0;
    }
    for (unsigned i = 0; i < NP_REQUEST_LIMIT; ++i) {
        if (requests[i].used) continue;
        requests[i].used = 1;
        requests[i].async = async;
        requests[i].result = 0;
        ++request_count;
        return (int32_t)(NP_REQUEST_ID_OFFSET + i + 1);
    }
    return 0;
}

static int request_index(int32_t id) {
    if (id <= NP_REQUEST_ID_OFFSET) return -1;
    int index = id - NP_REQUEST_ID_OFFSET - 1;
    return index < NP_REQUEST_LIMIT && requests[index].used ? index : -1;
}

/* ---------------------------------------------------------------- identity --- */

static ABI int32_t np_get_state(int32_t user, uint32_t *state) {
    (void)user;
    if (!state) return NP_INVALID_ARGUMENT;
    *state = np_on() ? NP_STATE_SIGNED_IN : 1;
    return 0;
}

static ABI int32_t np_get_reachability(int32_t user, uint32_t *state) {
    (void)user;
    if (!state) return NP_INVALID_ARGUMENT;
    *state = np_on() ? NP_REACHABLE : 0;
    return 0;
}

static ABI int32_t np_get_account_id(int32_t user, uint64_t *account) {
    (void)user;
    if (!account) return NP_INVALID_ARGUMENT;
    if (!np_on()) {
        *account = 0;
        return NP_SIGNED_OUT;
    }
    *account = np_account;
    return 0;
}

static ABI int32_t np_get_online_id(int32_t user, NpOnlineId *id) {
    (void)user;
    if (!id) return NP_INVALID_ARGUMENT;
    if (!np_on()) return NP_SIGNED_OUT;
    set_online_id(id, np_id_text);
    return 0;
}

static ABI int32_t np_get_np_id(int32_t user, NpId *id) {
    (void)user;
    if (!id) return NP_INVALID_ARGUMENT;
    if (!np_on()) return NP_SIGNED_OUT;
    memset(id, 0, sizeof *id);
    set_online_id(&id->handle, np_id_text);
    return 0;
}

static ABI int32_t np_get_country(int32_t user, char *country) {
    (void)user;
    if (!country) return NP_INVALID_ARGUMENT;
    if (!np_on()) return NP_SIGNED_OUT;
    const char *code = getenv("EXMBO_NP_COUNTRY");
    if (!code || strlen(code) < 2) code = "us";
    country[0] = code[0];
    country[1] = code[1];
    return 0;
}

static ABI int32_t np_get_presence(int32_t user, uint32_t *status) {
    (void)user;
    if (!status) return NP_INVALID_ARGUMENT;
    *status = np_on() ? NP_ONLINE : 0;
    return 0;
}

static ABI int32_t np_parental(int32_t user, void *info) {
    (void)user;
    if (!info) return NP_INVALID_ARGUMENT;
    memset(info, 0, 8); /* age 0: no restriction */
    return np_on() ? 0 : NP_SIGNED_OUT;
}

static ABI int32_t np_content_restriction(const void *restriction) {
    (void)restriction;
    return 0;
}

static ABI int32_t np_get_user_by_account(uint64_t account, int32_t *user) {
    if (!user || !account) return NP_INVALID_ARGUMENT;
    if (!np_on() || account != np_account) return NP_USER_NOT_FOUND;
    *user = 1;
    return 0;
}

/* ----------------------------------------------------------------- requests --- */

static ABI int32_t np_create_request(void) {
    return np_on() ? new_request(0) : NP_SIGNED_OUT;
}

static ABI int32_t np_create_async_request(const void *param) {
    (void)param; /* OrbisNpCreateAsyncRequestParameter: size checked by the caller's SDK */
    return np_on() ? new_request(1) : NP_SIGNED_OUT;
}

static ABI int32_t np_delete_request(int32_t id) {
    int index = request_index(id);
    if (index < 0) return NP_REQUEST_NOT_FOUND;
    requests[index].used = 0;
    if (request_count) --request_count;
    return 0;
}

static ABI int32_t np_abort_request(int32_t id) {
    return np_delete_request(id);
}

static ABI int32_t np_poll_async(int32_t id, int32_t *result) {
    int index = request_index(id);
    if (index < 0) return NP_REQUEST_NOT_FOUND;
    if (result) *result = requests[index].result; /* the reference allows NULL */
    return 0;
}

static ABI int32_t np_check_availability(int32_t id, int32_t user) {
    (void)user;
    int index = request_index(id);
    if (index < 0) return NP_REQUEST_NOT_FOUND;
    requests[index].result = np_on() ? 0 : NP_SIGNED_OUT;
    return 0;
}

static ABI int32_t np_check_plus(int32_t id, const void *param, void *result) {
    (void)param;
    int index = request_index(id);
    if (index < 0) return NP_REQUEST_NOT_FOUND;
    requests[index].result = 0;
    if (result) memset(result, 0, 8);
    return 0;
}

/* ------------------------------------------------------------------- auth --- */

/* OrbisNpAuthorizationCode / OrbisNpIdToken are 129/4097-byte NUL-terminated strings in
 * 136-byte / 4104-byte structures. The game sends the code to its own service as a bearer token;
 * with no Sony in the way, the opaque reference literals below are all it needs. */
static ABI int32_t np_auth_create_request(void) {
    return np_on() ? new_request(0) : NP_SIGNED_OUT;
}

static ABI int32_t np_auth_create_async_request(const void *param) {
    (void)param;
    return np_on() ? new_request(1) : NP_SIGNED_OUT;
}

static ABI int32_t np_auth_get_code(int32_t id, const void *param, char *code, int32_t *issuer) {
    (void)param;
    if (!code) return NP_INVALID_ARGUMENT;
    int index = request_index(id);
    if (index < 0) return NP_REQUEST_NOT_FOUND;
    memset(code, 0, 136);
    /* Same shape as MaxiboostPort's signed-in answer: an opaque code and issuer 100. */
    snprintf(code, 129, "AUTHCODE");
    if (issuer) *issuer = 100;
    requests[index].result = 0;
    return np_on() ? 0 : NP_SIGNED_OUT;
}

static ABI int32_t np_auth_get_id_token(int32_t id, const void *param, char *token) {
    (void)param;
    if (!token) return NP_INVALID_ARGUMENT;
    int index = request_index(id);
    if (index < 0) return NP_REQUEST_NOT_FOUND;
    memset(token, 0, 4104);
    snprintf(token, 4097, "TOKEN");
    requests[index].result = 0;
    return np_on() ? 0 : NP_SIGNED_OUT;
}

static ABI int32_t np_auth_poll(int32_t id, int32_t *result) {
    return np_poll_async(id, result);
}

/* sceNpAuthWaitAsync(req_id, result): wait for an asynchronous auth request and hand back the
 * result the completing call stored. Mirrors the system library's sceNpAuthWaitAsync: a NULL
 * result is an invalid argument, an unknown/removed id is REQUEST_NOT_FOUND, and a synchronous
 * request has no asynchronous wait (INVALID_ID) -- it must not answer with a fabricated success
 * or a forced signed-out status. Without this mapping the request fell through to
 * runtime_services.c's np_poll, which overwrote *result with NP_SIGNED_OUT even after
 * sceNpAuthGetAuthorizationCodeA had completed the request successfully. */
static ABI int32_t np_auth_wait(int32_t id, int32_t *result) {
    if (!result) return NP_INVALID_ARGUMENT;
    int index = request_index(id);
    if (index < 0) return NP_REQUEST_NOT_FOUND;
    if (!requests[index].async) return NP_AUTH_INVALID_ID;
    *result = requests[index].result;
    return 0;
}

/* ------------------------------------------------- PSN title storage (TSS) --- */

/* OrbisNpTssDataStatus (np_tus.h): OrbisRtcTick modified; enum status; padding; content length. */
typedef struct {
    uint64_t modified;   /* RTC ticks: microseconds since 0001-01-01 */
    int32_t status;      /* 0 Ok, 1 Partial, 2 NotModified */
    uint8_t padding[4];
    uint64_t contentLength;
} NpTssDataStatus;
typedef struct {
    uint64_t size;
    uint64_t *offset;
    uint64_t *last;
    void *param;
} NpTssGetDataOpt;
_Static_assert(sizeof(NpTssDataStatus) == 0x18, "OrbisNpTssDataStatus layout");
_Static_assert(sizeof(NpTssGetDataOpt) == 0x20, "OrbisNpTssGetDataOptParam layout");

#define NP_COMMUNITY_INVALID_ARGUMENT ((int32_t)0x80550704)
#define NP_COMMUNITY_TOO_MANY_OBJECTS ((int32_t)0x80550706)
#define NP_COMMUNITY_INVALID_ID ((int32_t)0x8055070E)
#define NP_COMMUNITY_INVALID_ALIGNMENT ((int32_t)0x80550714)
#define NP_COMMUNITY_USER_STORAGE_DATA_NOT_FOUND ((int32_t)0x8055084A)
#define NP_TSS_STATUS_OK 0
#define NP_TSS_STATUS_PARTIAL 1

/* MAXIBOOST ON reads its title-service configuration from this TSS slot after signing in. The
 * slot is disabled (-1) unless EXMBO_GAME_ENV_TSS_SLOT says otherwise; MBON's launch paths set
 * it to 1. */
static int np_tss_env_slot(void) {
    static int slot = -2;
    if (slot == -2) {
        const char *value = getenv("EXMBO_GAME_ENV_TSS_SLOT");
        slot = value && *value ? atoi(value) : -1; /* disabled unless the MBON launch sets it */
    }
    return slot;
}

static uint64_t np_tss_now_ticks(void) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (uint64_t)now.tv_sec * 1000000ull + (uint64_t)now.tv_nsec / 1000ull +
           62135596800ull * 1000000ull;
}

static ABI int32_t np_ok(void) { return 0; }

static ABI int32_t np_tss_create_ctx(int32_t service_label, int32_t user) {
    (void)service_label;
    (void)user; /* the A and non-A forms both pass two words; the id is ours */
    static int32_t contexts;
    return ++contexts;
}

static ABI int32_t np_tss_create_request(int32_t context) {
    (void)context;
    if (!np_on()) return NP_SIGNED_OUT;
    int32_t id = new_request(0);
    return id ? id : NP_COMMUNITY_TOO_MANY_OBJECTS;
}

/* Fills the caller's buffer and status exactly as np_tus.cpp's sceNpTssGetDataAsync does. */
static ABI int32_t np_tss_get_data_async(int32_t id, int32_t slot, NpTssDataStatus *status,
                                         uint64_t status_size, void *data, uint64_t data_size,
                                         NpTssGetDataOpt *option) {
    if (option && option->size != 0x20) return NP_COMMUNITY_INVALID_ALIGNMENT;
    if (status && status_size != 0x18) return NP_COMMUNITY_INVALID_ALIGNMENT;
    if (slot < 0 || slot > 15) return NP_COMMUNITY_INVALID_ARGUMENT;
    int index = request_index(id);
    if (index < 0) return NP_COMMUNITY_INVALID_ID;

    unsigned char *content = NULL;
    uint64_t total = 0;
    if (slot == np_tss_env_slot()) {
        size_t blob_len = 0;
        content = runtime_game_env_blob(&blob_len);
        total = blob_len;
    }
    uint64_t offset = option && option->offset ? *option->offset : 0;
    uint64_t from = offset < total ? offset : total;
    uint64_t count = data ? (data_size < total - from ? data_size : total - from) : 0;
    if (count) memcpy(data, content + from, (size_t)count);
    if (status) {
        status->modified = total ? np_tss_now_ticks() : 0;
        status->status = from + count < total && data ? NP_TSS_STATUS_PARTIAL : NP_TSS_STATUS_OK;
        status->contentLength = total;
    }
    if (option && option->last) *option->last = total ? from + count - (count ? 1 : 0) : 0;
    printf("NP: TSS slot %d: %llu bytes (%llu copied)\n", slot, (unsigned long long)total,
           (unsigned long long)count);
    free(content);
    requests[index].result = (int32_t)count;
    return 0;
}

static ABI int32_t np_tss_get_data(int32_t id, int32_t slot, NpTssDataStatus *status,
                                   uint64_t status_size, void *data, uint64_t data_size,
                                   NpTssGetDataOpt *option) {
    int32_t ret = np_tss_get_data_async(id, slot, status, status_size, data, data_size, option);
    if (ret < 0) return ret;
    int32_t result = 0;
    np_poll_async(id, &result);
    return result;
}

static ABI int32_t np_tus_wait_async(int32_t id, int32_t *result) {
    return np_poll_async(id, result);
}

/* The rest of the TUS data family (slot files under a TUS directory in the reference) is an empty
 * store here: a request completes with USER_STORAGE_DATA_NOT_FOUND, so it shares the same request
 * table as TSS instead of returning ids from another namespace. MBON fetches cloud records with
 * these calls and treats "not found" as "no cloud record"; a fabricated empty success would be
 * parsed as a record, so the not-found answer is the safer one. */
static ABI int32_t np_tus_get_data_async(int32_t id) {
    int index = request_index(id);
    if (index < 0) return NP_COMMUNITY_INVALID_ID;
    requests[index].result = NP_COMMUNITY_USER_STORAGE_DATA_NOT_FOUND;
    return 0;
}

static ABI int32_t np_tus_get_data(int32_t id) {
    int32_t ret = np_tus_get_data_async(id);
    if (ret < 0) return ret;
    int32_t result = 0;
    np_poll_async(id, &result);
    return result;
}

static const RuntimeExport exports[] = {
    {"sceNpAuthCreateRequest", np_auth_create_request},
    {"sceNpAuthCreateAsyncRequest", np_auth_create_async_request},
    {"sceNpAuthGetAuthorizationCodeA", np_auth_get_code},
    {"sceNpAuthGetAuthorizationCode", np_auth_get_code},
    {"sceNpAuthGetIdTokenA", np_auth_get_id_token},
    {"sceNpAuthGetIdToken", np_auth_get_id_token},
    {"sceNpAuthPollAsync", np_auth_poll},
    {"sceNpAuthWaitAsync", np_auth_wait},
    {"sceNpAuthDeleteRequest", np_delete_request},
    {"sceNpAuthAbortRequest", np_abort_request},
    {"sceNpGetState", np_get_state},
    {"sceNpGetNpReachabilityState", np_get_reachability},
    {"sceNpGetAccountIdA", np_get_account_id},
    {"sceNpGetAccountId", np_get_account_id},
    {"sceNpGetOnlineId", np_get_online_id},
    {"sceNpGetNpId", np_get_np_id},
    {"sceNpGetAccountCountryA", np_get_country},
    {"sceNpGetAccountCountry", np_get_country},
    {"sceNpGetGamePresenceStatus", np_get_presence},
    {"sceNpGetParentalControlInfoA", np_parental},
    {"sceNpGetParentalControlInfo", np_parental},
    {"sceNpSetContentRestriction", np_content_restriction},
    {"sceNpGetUserIdByAccountId", np_get_user_by_account},
    {"sceNpCreateRequest", np_create_request},
    {"sceNpCreateAsyncRequest", np_create_async_request},
    {"sceNpDeleteRequest", np_delete_request},
    {"sceNpAbortRequest", np_abort_request},
    {"sceNpPollAsync", np_poll_async},
    {"sceNpCheckNpAvailabilityA", np_check_availability},
    {"sceNpCheckNpAvailability", np_check_availability},
    {"sceNpCheckPlus", np_check_plus},
    /* PSN title storage: the game's configuration is answered here, everything else is empty. */
    {"sceNpTssCreateNpTitleCtx", np_tss_create_ctx},  /* A and non-A pass two words */
    {"sceNpTssCreateNpTitleCtxA", np_tss_create_ctx},
    {"sceNpTusCreateNpTitleCtx", np_tss_create_ctx},
    {"sceNpTusCreateNpTitleCtxA", np_tss_create_ctx},
    {"sceNpTusDeleteNpTitleCtx", np_ok},
    {"sceNpTusCreateRequest", np_tss_create_request},
    {"sceNpTusDeleteRequest", np_delete_request},
    {"sceNpTusAbortRequest", np_ok}, /* reference: a no-op */
    {"sceNpTssGetDataAsync", np_tss_get_data_async},
    {"sceNpTssGetData", np_tss_get_data},
    {"sceNpTusPollAsync", np_poll_async},
    {"sceNpTusWaitAsync", np_tus_wait_async},
    {"sceNpTusGetDataAsync", np_tus_get_data_async},
    {"sceNpTusGetDataAAsync", np_tus_get_data_async},
    {"sceNpTusGetData", np_tus_get_data},
    {"sceNpTusGetDataA", np_tus_get_data},
    {"sceNpTusGetDataVUser", np_tus_get_data},
    {"sceNpTusGetDataAVUser", np_tus_get_data},
    {"sceNpTusGetDataForCrossSave", np_tus_get_data},
    {"sceNpTusGetDataForCrossSaveVUser", np_tus_get_data},
    {"sceNpTusGetDataVUserAsync", np_tus_get_data_async},
    {"sceNpTusGetDataAVUserAsync", np_tus_get_data_async},
    {"sceNpTusGetDataForCrossSaveAsync", np_tus_get_data_async},
    {"sceNpTusGetDataForCrossSaveVUserAsync", np_tus_get_data_async},
};

uintptr_t runtime_np_resolve(const char *name) {
    /* Online play wins: when the module is loaded it answers these imports with the real PSN
     * identity, so the local LAN account must not shadow it. Without the module this keeps the
     * old EXMBO_NP behaviour. */
    if (runtime_net_online_active() && runtime_net_online_symbol(runtime_symbol(name))) return 0;
    if (!np_on()) return 0;
    return RUNTIME_LOOKUP(exports, name);
}
