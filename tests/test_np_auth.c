/* sceNpAuthWaitAsync contract (src/runtime_np.c).
 *
 * The offline/LAN NP layer answers the game's auth requests. A request id from
 * sceNpAuthCreateAsyncRequest completes with sceNpAuthGetAuthorizationCodeA, and
 * sceNpAuthWaitAsync must then report that stored result. It used to have no mapping here, so
 * the import fell through to runtime_services.c's np_poll, which forces NP_SIGNED_OUT into
 * *result even after the authorization code had been produced -- a signed-in title was told it
 * was signed out. This guards the faithful answer: the stored result for an asynchronous
 * request, the SDK's INVALID_ID for a synchronous one, and REQUEST_NOT_FOUND for an unknown id,
 * never a blanket success or a forced signed-out. */
#undef NDEBUG /* the checks are asserts; release builds define NDEBUG */
#include "../src/runtime_np.c"
#include <assert.h>

/* runtime_np.c's host dependencies: none of them matter for the auth request table. */
const char *runtime_symbol(const char *nid) { (void)nid; return 0; }
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid) {
    (void)table; (void)count; (void)nid; return 0;
}
int runtime_net_online_active(void) { return 0; }
int runtime_net_online_symbol(const char *symbol) { (void)symbol; return 0; }
unsigned char *runtime_game_env_blob(size_t *length) {
    if (length) *length = 0;
    return NULL;
}

int main(void) {
    char code[136];
    int32_t issuer = 0, result = 0x7fffffff;

    /* The LAN account is on, as EXMBO_NP=lan would make it. */
    setenv("EXMBO_NP", "lan", 1);
    setenv("EXMBO_PLAYER_NAME", "AuthWaitTester", 1);

    /* Asynchronous request: create, complete with the authorization code, then wait. The wait
     * returns success and the stored result (0), not NP_SIGNED_OUT. */
    int32_t async_id = np_auth_create_async_request(NULL);
    assert(async_id > NP_REQUEST_ID_OFFSET);
    assert(np_auth_get_code(async_id, NULL, code, &issuer) == 0);
    assert(strcmp(code, "AUTHCODE") == 0);
    assert(issuer == 100);
    result = 0x7fffffff;
    assert(np_auth_wait(async_id, &result) == 0);
    assert(result == 0);
    assert(result != NP_SIGNED_OUT);

    /* A NULL result pointer is an invalid argument, as in the system library. */
    assert(np_auth_wait(async_id, NULL) == NP_INVALID_ARGUMENT);

    /* An unknown / removed id is REQUEST_NOT_FOUND, not a signed-out answer. */
    result = 0x7fffffff;
    assert(np_auth_wait(NP_REQUEST_ID_OFFSET, &result) == NP_REQUEST_NOT_FOUND);
    assert(np_auth_wait(NP_REQUEST_ID_OFFSET + NP_REQUEST_LIMIT + 1, &result) ==
           NP_REQUEST_NOT_FOUND);
    assert(result == 0x7fffffff); /* the out parameter is untouched on error */

    /* A synchronous request has no asynchronous wait: the SDK's INVALID_ID (0x80550307). It must
     * not be handed the stored value as if an async request had completed. */
    int32_t sync_id = np_auth_create_request();
    assert(sync_id > NP_REQUEST_ID_OFFSET);
    assert(np_auth_get_code(sync_id, NULL, code, &issuer) == 0);
    result = 0x7fffffff;
    assert(np_auth_wait(sync_id, &result) == NP_AUTH_INVALID_ID);
    assert(result == 0x7fffffff);

    /* Deleting the async request makes the wait report it gone. */
    assert(np_delete_request(async_id) == 0);
    assert(np_auth_wait(async_id, &result) == NP_REQUEST_NOT_FOUND);

    /* Signed out (no EXMBO_NP): creating an async request fails, as the LAN layer intends;
     * the wait never fabricates a signed-in success. */
    np_state = 0; /* reset the cached mode to the signed-out state */
    assert(np_auth_create_async_request(NULL) == NP_SIGNED_OUT);

    return 0;
}
