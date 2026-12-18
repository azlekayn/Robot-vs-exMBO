/* libSceHttp without Sony: the game's own service calls answered locally (EXMBO_HTTP=local).
 *
 * MBON asks its title service for the environment ("get_env") before it records the user
 * agreement and shows the online menus, over HTTPS to a host we cannot reach. Here the HTTP
 * objects exist (templates, connections, requests) and every request completes immediately with a
 * 200 whose body comes from EXMBO_HTTP_BODY (default "{}"), so the game's flow continues and
 * the URL it wanted is printed ("HTTP: GET <url>"). A local service can replace the canned body
 * later without touching the game.
 *
 * The URI parser is real (the two-call protocol with a caller-supplied pool): the game and its
 * network layer use it to split URLs. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#define HTTP_ERROR_INVALID_URL ((int32_t)0x80431061)
#define HTTP_ERROR_INVALID_VALUE ((int32_t)0x80431062)
#define HTTP_ERROR_OUT_OF_MEMORY ((int32_t)0x80431065)
#define HTTP_ERROR_INVALID_ID ((int32_t)0x80431077)

typedef struct {
    uint8_t opaque;
    char *scheme, *username, *password, *hostname, *path, *query, *fragment;
    uint16_t port;
    uint8_t reserved[10];
} UriElement;

_Static_assert(sizeof(UriElement) == 0x50, "OrbisHttpUriElement layout");

#define MAX_OBJECTS 64
static int http_state = -1;
static struct { int id, used; char url[512]; } connections[MAX_OBJECTS];
static struct {
    int id, used, connection, status;
    char url[512], method[8];
    uint64_t offset, length;
    unsigned char *body; /* malloc'd get_env blob; NULL serves EXMBO_HTTP_BODY or "{}" */
} requests[MAX_OBJECTS];
static int next_object = 1;

static int http_local(void) {
    if (http_state < 0) {
        const char *mode = getenv("EXMBO_HTTP");
        http_state = mode && (!strcmp(mode, "local") || !strcmp(mode, "1"));
        if (http_state) printf("HTTP: local responses (%s)\n", getenv("EXMBO_HTTP_BODY") ? "custom body" : "empty JSON");
    }
    return http_state;
}

static int new_object(void) {
    return next_object++;
}

static size_t env_body(unsigned char *out, size_t size, int which);
static size_t encode_game_env(const unsigned char *text, size_t len, unsigned char *out);
static unsigned char *read_game_env(size_t *out_len);

/* --------------------------------------------------------------- uri parse --- */

static int scheme_length(const char *url) {
    int i = 0;
    while (i < 0x20 && url[i] && url[i] != ':') {
        unsigned char c = (unsigned char)url[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '+' || c == '-' || c == '.'))
            return 0;
        ++i;
    }
    return i > 0 && url[i] == ':' ? i : 0;
}

/* Splits a URL. Every part is a slice of `url`; returns 0 when malformed. */
static int split_url(const char *url, UriElement *parts) {
    memset(parts, 0, sizeof *parts);
    int scheme = scheme_length(url);
    const char *at = url;
    if (scheme) {
        parts->scheme = (char *)at;
        at += scheme + 1;
    }
    if (at[0] == '/' && at[1] == '/') {
        at += 2;
        const char *host = at;
        while (*at && *at != '/' && *at != '?' && *at != '#') {
            if (*at == '@') { /* user:password@ */
                parts->username = (char *)host;
                parts->password = NULL;
                host = at + 1;
            }
            ++at;
        }
        parts->hostname = (char *)host;
        /* The hostname slice ends at the port or the path; the port needs its own split. */
        const char *end = at;
        const char *colon = memchr(host, ':', (size_t)(end - host));
        if (colon) {
            parts->hostname = (char *)host;
            parts->port = (uint16_t)atoi(colon + 1);
            /* hostname length is (colon - host); the pool copy fixes the NUL. */
        }
        if (parts->port == 0) parts->port = scheme && !strncmp(url, "https", 5) ? 443 : 80;
    }
    if (*at == '/') {
        const char *path = at;
        while (*at && *at != '?' && *at != '#') ++at;
        parts->path = (char *)path;
    }
    if (*at == '?') {
        const char *query = ++at;
        while (*at && *at != '#') ++at;
        parts->query = (char *)query;
    }
    if (*at == '#') parts->fragment = (char *)++at;
    return parts->hostname != NULL;
}

static uint64_t pool_size_for(const char *url, UriElement *parts) {
    (void)url;
    uint64_t size = 1; /* the scheme string is always present, even when empty */
    if (parts->scheme) size += strlen(parts->scheme) + 1;
    if (parts->hostname) size += strlen(parts->hostname) + 1;
    if (parts->path) size += strlen(parts->path) + 1;
    if (parts->query) size += strlen(parts->query) + 1;
    if (parts->fragment) size += strlen(parts->fragment) + 1;
    return size;
}

/* Copies one component into the pool. `length` 0 means NUL-terminated. */
static char *pool_copy(char **pool, const char *start, size_t length) {
    char *out = *pool;
    memcpy(out, start, length);
    out[length] = 0;
    *pool += length + 1;
    return out;
}

static int uri_parse(UriElement *out, const char *url, void *pool, uint64_t *require,
                     uint64_t prepare) {
    if (!url) return HTTP_ERROR_INVALID_URL;
    if (!out && !require) return HTTP_ERROR_INVALID_VALUE;
    UriElement parts;
    if (!split_url(url, &parts)) return HTTP_ERROR_INVALID_URL;
    uint64_t needed = pool_size_for(url, &parts);
    if (!out || !pool || !prepare) {
        if (require) *require = needed;
        return 0;
    }
    if (prepare < needed) return HTTP_ERROR_OUT_OF_MEMORY;
    memset(out, 0, sizeof *out);
    char *cursor = pool;
    out->opaque = parts.opaque;
    if (parts.scheme) {
        int scheme = scheme_length(url);
        out->scheme = pool_copy(&cursor, parts.scheme, (size_t)scheme);
    } else {
        out->scheme = pool_copy(&cursor, "", 0);
    }
    if (parts.hostname) {
        const char *end = parts.hostname;
        while (*end && *end != '/' && *end != '?' && *end != '#' && *end != ':') ++end;
        out->hostname = pool_copy(&cursor, parts.hostname, (size_t)(end - parts.hostname));
    }
    if (parts.path) {
        const char *end = parts.path;
        while (*end && *end != '?' && *end != '#') ++end;
        out->path = pool_copy(&cursor, parts.path, (size_t)(end - parts.path));
    }
    if (parts.query) {
        const char *end = parts.query;
        while (*end && *end != '#') ++end;
        out->query = pool_copy(&cursor, parts.query, (size_t)(end - parts.query));
    }
    if (parts.fragment) out->fragment = pool_copy(&cursor, parts.fragment, strlen(parts.fragment));
    out->port = parts.port;
    return 0;
}

/* ------------------------------------------------------------ http objects --- */

static ABI int32_t http_uri_parse(UriElement *out, const char *url, void *pool, uint64_t *require,
                                  uint64_t prepare) {
    return uri_parse(out, url, pool, require, prepare);
}

static ABI int32_t http_create_template(int32_t ctx, const char *agent, int32_t version, int32_t ssl) {
    (void)ctx; (void)agent; (void)version; (void)ssl;
    return new_object();
}

static ABI int32_t http_create_connection(int32_t tmpl, const char *server, const char *scheme,
                                          uint16_t port, int32_t keepalive) {
    (void)tmpl; (void)keepalive;
    int id = new_object();
    int slot = id % MAX_OBJECTS;
    snprintf(connections[slot].url, sizeof connections[0].url, "%s://%s:%u",
             scheme ? scheme : "http", server ? server : "", port);
    connections[slot].used = 1;
    connections[slot].id = id;
    return id;
}

static ABI int32_t http_create_connection_url(int32_t tmpl, const char *url, int32_t keepalive) {
    (void)tmpl; (void)keepalive;
    int id = new_object();
    int slot = id % MAX_OBJECTS;
    snprintf(connections[slot].url, sizeof connections[0].url, "%s", url ? url : "");
    connections[slot].used = 1;
    connections[slot].id = id;
    return id;
}

static int request_slot(int32_t id) {
    int slot = id % MAX_OBJECTS;
    return id > 0 && requests[slot].used && requests[slot].id == id ? slot : -1;
}
static int connection_slot(int32_t id) {
    int slot = id % MAX_OBJECTS;
    return id > 0 && connections[slot].used && connections[slot].id == id ? slot : -1;
}
static void request_record(int32_t id, const char *url, const char *method) {
    int slot = id % MAX_OBJECTS;
    /* Ids are reused modulo the table: clear the previous object's cached answer first. */
    free(requests[slot].body);
    requests[slot].body = NULL;
    requests[slot].length = 0;
    requests[slot].used = 1;
    requests[slot].id = id;
    requests[slot].connection = 0;
    requests[slot].status = 200;
    requests[slot].offset = 0;
    snprintf(requests[slot].url, sizeof requests[0].url, "%s", url ? url : "");
    snprintf(requests[slot].method, sizeof requests[0].method, "%s", method);
}

static ABI int32_t http_create_request(int32_t conn, int32_t method, const char *path,
                                       uint64_t length) {
    (void)method; (void)length;
    int id = new_object();
    int conn_slot = connection_slot(conn);
    const char *base = conn_slot >= 0 ? connections[conn_slot].url : "";
    char url[512];
    if (path && *path == '/') snprintf(url, sizeof url, "%s%s", base, path);
    else snprintf(url, sizeof url, "%s/%s", base, path ? path : "");
    request_record(id, url, "GET");
    return id;
}

static ABI int32_t http_create_request_url(int32_t conn, int32_t method, const char *url,
                                           uint64_t length) {
    (void)conn; (void)method; (void)length;
    int id = new_object();
    request_record(id, url, "GET");
    return id;
}

/* The game's sys/get_env reply is not MessagePack: MAXIBOOST ON decodes its title-service
 * configuration (data/maxiboost_env.json, from MaxiboostPort, GPL-2.0) with a little cipher of
 * its own. The reply is, in order: a 4-byte header (its byte sum mod 10 is the number of padding
 * words that follow the text — 0, because the text below is padded), two 4-byte seed words (0:
 * the game's own xorshift128 constants), then the JSON padded with spaces to a word boundary, each
 * 4-byte little-endian word XOR'd with one xorshift128 output word. See docs/online.md. */
static size_t encode_game_env(const unsigned char *text, size_t len, unsigned char *out) {
    uint32_t x = 0x1cd9e3f0u, y = 0x8187ab18u, z = 0xd0cf11e0u, w = 0x2fdu;
    size_t padded = (len + 3) & ~(size_t)3;
    memset(out, 0, 12);
    for (size_t i = 0; i < padded; i += 4) {
        uint32_t t = x ^ (x << 11);
        x = y; y = z; z = w;
        w = w ^ (w >> 19) ^ t ^ (t >> 8);
        unsigned char block[4];
        for (int j = 0; j < 4; ++j) {
            unsigned char c = (i + (size_t)j < len) ? text[i + (size_t)j] : (unsigned char)' ';
            block[j] = (unsigned char)(c ^ (unsigned char)((w >> (8 * j)) & 0xffu));
        }
        memcpy(out + 12 + i, block, 4);
    }
    return 12 + padded;
}

/* The folder of the running executable, without its name. */
static int executable_dir(char *out, size_t size) {
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)size);
    if (!n || n >= size) return -1;
    char *slash = strrchr(out, '\\');
    if (!slash) slash = strrchr(out, '/');
    if (!slash) return -1;
    *slash = 0;
    return 0;
#else
    ssize_t n = readlink("/proc/self/exe", out, size - 1);
    if (n <= 0 || (size_t)n >= size) return -1;
    out[n] = 0;
    char *slash = strrchr(out, '/');
    if (!slash) return -1;
    *slash = 0;
    return 0;
#endif
}

/* The JSON the game service answers, from EXMBO_GAME_ENV, else
 * <exe folder>/../data/maxiboost_env.json, else ./data/maxiboost_env.json. Returns the malloc'd
 * file bytes and their length, or NULL. */
static unsigned char *read_game_env(size_t *out_len) {
    const char *explicit = getenv("EXMBO_GAME_ENV");
    char exe[4096];
    char path[sizeof exe + 32];
    const char *candidates[3];
    int count = 0;
    if (explicit && *explicit) candidates[count++] = explicit;
    if (executable_dir(exe, sizeof exe) == 0) {
        snprintf(path, sizeof path, "%s/../data/maxiboost_env.json", exe);
        if (count < 3) candidates[count++] = path;
    }
    if (count < 3) candidates[count++] = "data/maxiboost_env.json";
    for (int i = 0; i < count; ++i) {
        FILE *f = fopen(candidates[i], "rb");
        if (!f) continue;
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); continue; }
        long end = ftell(f);
        if (end < 0) { fclose(f); continue; }
        rewind(f);
        unsigned char *buf = malloc((size_t)end + 1);
        if (!buf) { fclose(f); return NULL; }
        size_t got = fread(buf, 1, (size_t)end, f);
        fclose(f);
        if (got != (size_t)end) { free(buf); continue; }
        printf("HTTP: game config %s (%zu bytes)\n", candidates[i], (size_t)end);
        *out_len = (size_t)end;
        return buf;
    }
    printf("HTTP: no game config at EXMBO_GAME_ENV, <exe>/../data or ./data\n");
    return NULL;
}

/* The same encoded reply, for the PSN title-storage path (np_tus): the game reads its
 * configuration from TSS after signing in. Returns malloc'd bytes and their length, or NULL. */
unsigned char *runtime_game_env_blob(size_t *length) {
    if (length) *length = 0;
    size_t text_len = 0;
    unsigned char *text = read_game_env(&text_len);
    if (!text) return NULL;
    size_t total = 12 + ((text_len + 3) & ~(size_t)3);
    unsigned char *blob = malloc(total);
    if (blob) {
        encode_game_env(text, text_len, blob);
        if (length) *length = total;
    }
    free(text);
    return blob;
}

static ABI int32_t http_send(int32_t id, const void *data, uint64_t size) {
    (void)data;
    int slot = request_slot(id);
    if (slot < 0) return HTTP_ERROR_INVALID_ID;
    const char *status = getenv("EXMBO_HTTP_STATUS");
    requests[slot].status = status ? atoi(status) : 200;
    requests[slot].offset = 0;
    free(requests[slot].body);
    requests[slot].body = NULL;
    const char *body = getenv("EXMBO_HTTP_BODY");
    if (!body && strstr(requests[slot].url, "sys/get_env")) {
        /* "file" (or unset, the new default) reads and encodes the JSON; a number keeps the old
         * MessagePack candidate (env_body). */
        const char *mode = getenv("EXMBO_HTTP_ENV");
        int legacy = 0, which = 1;
        if (mode && *mode) {
            char *end = NULL;
            long parsed = strtol(mode, &end, 10);
            if (end && end != mode && *end == '\0') { legacy = 1; which = (int)parsed; }
        }
        if (legacy) {
            unsigned char legacy_body[512];
            requests[slot].length = env_body(legacy_body, sizeof legacy_body, which);
            requests[slot].body = malloc(requests[slot].length ? requests[slot].length : 1u);
            if (requests[slot].body && requests[slot].length)
                memcpy(requests[slot].body, legacy_body, requests[slot].length);
        } else {
            size_t text_len = 0;
            unsigned char *text = read_game_env(&text_len);
            if (!text) {
                requests[slot].status = 404;
                requests[slot].length = 0;
            } else {
                requests[slot].body = malloc(12 + ((text_len + 3) & ~(size_t)3));
                if (!requests[slot].body) {
                    free(text);
                    requests[slot].status = 500;
                    requests[slot].length = 0;
                } else {
                    requests[slot].length = encode_game_env(text, text_len, requests[slot].body);
                    free(text);
                }
            }
        }
    } else {
        if (!body) body = "{}";
        requests[slot].length = strlen(body);
    }
    printf("HTTP: %s %s%s (%d, %llu bytes)\n", requests[slot].method, requests[slot].url,
           size ? " with a body" : "", requests[slot].status,
           (unsigned long long)requests[slot].length);
    fflush(NULL);
    /* Development: keep the request in flight long enough to attach a debugger to the guest. */
    const char *delay = getenv("EXMBO_HTTP_DELAY_MS");
    if (delay) {
        struct timespec wait = { 0, (long)(atof(delay) * 1e6) }, left;
        while (nanosleep(&wait, &left)) wait = left;
    }
    if (data && size) {
        size_t shown = size < 300 ? (size_t)size : 300;
        char preview[320];
        char hex[1024];
        size_t hex_at = 0;
        for (size_t i = 0; i < shown; ++i) {
            unsigned char c = ((const unsigned char *)data)[i];
            preview[i] = (char)(c >= 0x20 && c < 0x7f ? c : '.');
            int n = snprintf(hex + hex_at, sizeof(hex) - hex_at, " %02x", c);
            if (n > 0) hex_at += (size_t)n;
        }
        preview[shown] = '\0';
        /* One printf for both lines: another thread's line cannot land in the middle of a
         * request body (issue #8). */
        printf("HTTP: request body: %s%s\nHTTP: body hex:%s\n", preview,
               size > shown ? "..." : "", hex);
    }
    fflush(NULL);
    return 0;
}

/* The game's title service speaks MessagePack (its request carries "titleCd", "userId",
 * "session", "platform" as fixstr keys). sys/get_env is answered with the keys the game reads:
 * session, result, date. */
static size_t env_body(unsigned char *out, size_t size, int which) {
    /* Legacy: the game's messages are MessagePack. The request is [ {titleCd,userId,session,
     * platform}, [0,""] ]; the reply shape is tried here (EXMBO_HTTP_ENV=<number> picks a
     * candidate). The numbering continues below; each candidate is its own small program. */
    static const char *const session = "SANCTUARYLAN0001";
    static const char *const date = "2026-11-24T12:00:00Z";
    size_t at = 0;
    #define PUT(byte) do { if (at >= size) return 0; out[at++] = (unsigned char)(byte); } while (0)
    #define PUTSTR(text) do { size_t n = strlen(text); if (at + 1 + n > size) return 0; \
        out[at++] = (unsigned char)(0xa0 | n); memcpy(out + at, text, n); at += n; } while (0)
    if (which == 1) {
        PUT(0x92); PUT(0x00);                      /* [0, {session, date}] */
        PUT(0x82); PUTSTR("session"); PUTSTR(session); PUTSTR("date"); PUTSTR(date);
    } else if (which == 2) {
        PUT(0x82); PUTSTR("session"); PUTSTR(session); PUTSTR("date"); PUTSTR(date);
    } else if (which == 3) {
        PUT(0x92); PUT(0x00); PUT(0x80);           /* [0, {}] */
    } else if (which == 4) {
        PUT(0x92); PUTSTR("SUCCESS"); PUT(0x80);
    } else if (which == 5) {
        PUT(0x83); PUTSTR("result"); PUT(0x00); PUTSTR("session"); PUTSTR(session);
        PUTSTR("date"); PUTSTR(date);
    } else if (which == 6) {
        PUT(0x83); PUTSTR("result"); PUTSTR("SUCCESS"); PUTSTR("session"); PUTSTR(session);
        PUTSTR("date"); PUTSTR(date);
    } else if (which == 7) {
        PUT(0x91); PUT(0x83); PUTSTR("result"); PUT(0x00); PUTSTR("session"); PUTSTR(session);
        PUTSTR("date"); PUTSTR(date);
    } else if (which == 8) {
        PUT(0x92); PUT(0x91); PUT(0x00); PUT(0x82);
        PUTSTR("session"); PUTSTR(session); PUTSTR("date"); PUTSTR(date);
    } else if (which == 11) {
        PUT(0x92); PUT(0x82); PUTSTR("session"); PUTSTR(session); PUTSTR("date"); PUTSTR(date);
        PUT(0x92); PUT(0x00); PUTSTR("");
    } else if (which == 12) {
        PUT(0x92); PUT(0x83); PUTSTR("result"); PUT(0x00); PUTSTR("session"); PUTSTR(session);
        PUTSTR("date"); PUTSTR(date); PUT(0x92); PUT(0x00); PUTSTR("");
    } else if (which == 13) {
        PUT(0x92); PUT(0x80); PUT(0x92); PUT(0x00); PUTSTR("");
    } else if (which == 14) {
        PUT(0x83); PUTSTR("result"); PUT(0x01); PUTSTR("session"); PUTSTR(session);
        PUTSTR("date"); PUTSTR(date);
    } else if (which == 15) {
        PUT(0x84); PUTSTR("result"); PUT(0x00); PUTSTR("session"); PUTSTR(session);
        PUTSTR("date"); PUTSTR(date); PUTSTR("titleCd"); PUTSTR("025324");
    } else if (which == 17) {
        PUT(0x92); PUT(0x83); PUTSTR("result"); PUTSTR("SUCCESS"); PUTSTR("session"); PUTSTR(session);
        PUTSTR("date"); PUTSTR(date); PUT(0x92); PUT(0x00); PUTSTR("");
    } else if (which == 18) {
        PUT(0x92); PUT(0x84);
        PUTSTR("titleCd"); PUTSTR("025324");
        PUTSTR("userId"); PUTSTR("");
        PUTSTR("session"); PUTSTR(session);
        PUTSTR("platform"); PUT(0x01);
        PUT(0x92); PUT(0x00); PUTSTR("");
    } else if (which == 19) {
        PUT(0x83); PUTSTR("result"); PUTSTR("SUCCESS"); PUTSTR("session"); PUTSTR(session);
        PUTSTR("date"); PUTSTR(date);
    } else if (which == 20) {
        PUT(0x83); PUTSTR("session"); PUTSTR(session); PUTSTR("date"); PUTSTR(date);
        PUTSTR("result"); PUTSTR("SUCCESS");
    } else if (which == 23) {
        PUT(0x83); PUTSTR("result"); PUT(0xce); PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00);
        PUTSTR("session"); PUTSTR(session);
        PUTSTR("date"); PUT(0xce); PUT(0x6a); PUT(0x00); PUT(0x00); PUT(0x00);
    } else if (which == 24) {
        PUT(0x92); PUT(0x83); PUTSTR("result"); PUT(0xce); PUT(0x00); PUT(0x00); PUT(0x00); PUT(0x00);
        PUTSTR("session"); PUTSTR(session);
        PUTSTR("date"); PUT(0xce); PUT(0x6a); PUT(0x00); PUT(0x00); PUT(0x00);
        PUT(0x92); PUT(0x00); PUTSTR("");
    } else if (which == 27) {
        PUT(0x92); PUT(0x82); PUTSTR("session"); PUTSTR(session); PUTSTR("date"); PUTSTR(date);
        PUT(0x92); PUT(0x01); PUTSTR("");
    } else if (which == 28) {
        PUT(0x92); PUT(0x82); PUTSTR("session"); PUTSTR(session); PUTSTR("date"); PUTSTR(date);
        PUT(0x92); PUT(0x00); PUTSTR("OK");
    } else if (which == 29) {
        PUT(0x92); PUT(0x83); PUTSTR("result"); PUT(0x00); PUTSTR("session"); PUTSTR(session);
        PUTSTR("date"); PUTSTR(date); PUT(0x92); PUT(0x01); PUTSTR("");
    } else if (which >= 30 && which <= 39) {
        /* [ {date, result, session}, [code:int, message:str] ] */
        const char *result = which == 32 ? "" : which == 34 ? "OK" : "SUCCESS";
        const char *message = which == 31 ? "OK" : "";
        PUT(0x92); PUT(0x83);
        PUTSTR("date"); PUTSTR(date);
        PUTSTR("result");
        if (which == 33) PUT(0x00); else PUTSTR(result);
        PUTSTR("session"); PUTSTR(session);
        PUT(0x92); PUT(0x00); PUTSTR(message);
    } else {
        PUT(0x92); PUT(0x00); PUT(0x90);           /* [0, []] */
    }
    #undef PUTSTR
    #undef PUT
    return at;
}

static ABI int32_t http_status(int32_t id, int32_t *status) {
    if (!status) return HTTP_ERROR_INVALID_VALUE;
    int slot = request_slot(id);
    *status = slot >= 0 ? requests[slot].status : 0;
    return slot >= 0 ? 0 : HTTP_ERROR_INVALID_ID;
}

static ABI int32_t http_length(int32_t id, uint64_t *length) {
    if (!length) return HTTP_ERROR_INVALID_VALUE;
    int slot = request_slot(id);
    *length = slot >= 0 ? requests[slot].length : 0;
    return slot >= 0 ? 0 : HTTP_ERROR_INVALID_ID;
}

static ABI int32_t http_headers(int32_t id, char **headers, uint64_t *size) {
    /* Status line and Content-Type as before, plus the length the title service needs. */
    static char canned[192];
    int slot = request_slot(id);
    int status = slot >= 0 ? requests[slot].status : 0;
    uint64_t length = slot >= 0 ? requests[slot].length : 0;
    int at = snprintf(canned, sizeof canned,
                      "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %llu\r\n\r\n",
                      status, status == 200 ? "OK" : "Error", (unsigned long long)length);
    if (at < 0) at = 0;
    if ((size_t)at >= sizeof canned) at = (int)sizeof canned - 1;
    if (size) *size = (uint64_t)at;
    if (headers) *headers = canned;
    return 0;
}

static ABI int32_t http_read(int32_t id, void *data, uint64_t size) {
    int slot = request_slot(id);
    if (slot < 0) return HTTP_ERROR_INVALID_ID;
    uint64_t length = requests[slot].length;
    const unsigned char *body = requests[slot].body;
    if (!body && length) {
        const char *text = getenv("EXMBO_HTTP_BODY");
        body = (const unsigned char *)(text ? text : "{}");
        length = strlen((const char *)body);
    }
    if (!length) return 0; /* a 404/500 has no body, not the "{}" fallback */
    uint64_t left = requests[slot].offset < length ? length - requests[slot].offset : 0;
    if (size > left) size = left;
    if (data && size) memcpy(data, body + requests[slot].offset, size);
    requests[slot].offset += size;
    if (size && requests[slot].offset >= length)
        printf("HTTP: response body read (%llu bytes)\n", (unsigned long long)length);
    return (int32_t)size;
}

static ABI void delete_template(int32_t id) {
    (void)id; /* templates hold no state; deleting one must not touch another kind's body */
}
static ABI void delete_connection(int32_t id) {
    int slot = connection_slot(id);
    if (slot >= 0) { connections[slot].used = 0; connections[slot].id = 0; }
}
static ABI void delete_request(int32_t id) {
    int slot = request_slot(id);
    if (slot < 0) return;
    free(requests[slot].body);
    requests[slot].body = NULL;
    requests[slot].length = 0;
    requests[slot].used = 0;
    requests[slot].id = 0;
}

static ABI int32_t http_last_error(int32_t id, int32_t *error) {
    (void)id;
    if (error) *error = 0;
    return 0;
}

static ABI int32_t http_epoll_create(int32_t ctx, void **handle) {
    (void)ctx;
    if (handle) *handle = (void *)(uintptr_t)1;
    return 0;
}

static ABI int32_t http_wait(void *handle, void *events, int32_t maximum, int64_t timeout) {
    (void)handle; (void)events; (void)maximum; (void)timeout;
    return 0; /* every request finishes inside sceHttpSendRequest */
}

static const RuntimeExport exports[] = {
    {"sceHttpUriParse", http_uri_parse},
    {"sceHttpCreateTemplate", http_create_template},
    {"sceHttpDeleteTemplate", delete_template},
    {"sceHttpCreateConnection", http_create_connection},
    {"sceHttpCreateConnectionWithURL", http_create_connection_url},
    {"sceHttpDeleteConnection", delete_connection},
    {"sceHttpCreateRequest", http_create_request},
    {"sceHttpCreateRequestWithURL", http_create_request_url},
    {"sceHttpCreateRequest2", http_create_request},
    {"sceHttpCreateRequestWithURL2", http_create_request_url},
    {"sceHttpDeleteRequest", delete_request},
    {"sceHttpSendRequest", http_send},
    {"sceHttpGetStatusCode", http_status},
    {"sceHttpGetResponseContentLength", http_length},
    {"sceHttpGetAllResponseHeaders", http_headers},
    {"sceHttpReadData", http_read},
    {"sceHttpGetLastErrno", http_last_error},
    {"sceHttpCreateEpoll", http_epoll_create},
    {"sceHttpWaitRequest", http_wait},
};

uintptr_t runtime_http_resolve(const char *name) {
    if (!http_local()) return 0;
    return RUNTIME_LOOKUP(exports, name);
}
