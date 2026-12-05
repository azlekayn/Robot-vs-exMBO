/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "env_compat.h"
#include "env_compat_names.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define LEGACY_PREFIX "SANCTUARY_"
#define LEGACY_LEN (sizeof(LEGACY_PREFIX) - 1)
#define NEW_PREFIX "EXMBO_"
#define NEW_LEN (sizeof(NEW_PREFIX) - 1)

/* The fixed list: never iterate `environ` while setenv may reallocate it. */
#define EXMBO_STRINGIFY(name) #name
#define EXMBO_LIST(name) EXMBO_STRINGIFY(name),
static const char* const kNames[] = {EXMBO_ENV_NAMES(EXMBO_LIST)};
#undef EXMBO_LIST
#undef EXMBO_STRINGIFY

static int is_empty(const char* value) { return value == NULL || value[0] == '\0'; }

static int is_zero(const char* value) {
    if (is_empty(value)) return 0;
    while (*value && isspace((unsigned char)*value)) value++;
    if (*value != '0') return 0;
    value++;
    while (*value && isspace((unsigned char)*value)) value++;
    return *value == '\0';
}

static int is_exclusive(const char* name) {
    /* The security paths this runtime reads. SECRET_DIR/ROOM_CODE* are handled by the
     * launcher/Python before a game starts; they have no C getenv literal. */
    static const char* const kExclusive[] = {
        "EXMBO_MODS_DIR",
        "EXMBO_PLUGINS_DIR",
    };
    size_t index;
    for (index = 0; index < sizeof(kExclusive) / sizeof(kExclusive[0]); index++) {
        if (strcmp(name, kExclusive[index]) == 0) return 1;
    }
    return 0;
}

static int ends_with(const char* name, const char* suffix) {
    size_t name_len = strlen(name);
    size_t suffix_len = strlen(suffix);
    return name_len >= suffix_len && strcmp(name + name_len - suffix_len, suffix) == 0;
}

static int set_new(const char* name, const char* value) {
#ifdef _WIN32
    return _putenv_s(name, value);
#else
    return setenv(name, value, 1);
#endif
}

static int unset_new(const char* name) {
#ifdef _WIN32
    return _putenv_s(name, "");
#else
    return unsetenv(name);
#endif
}

/* Copy one known name's legacy value to the new name under the shared rules. */
static int copy_one(const char* name, int* noted) {
    char legacy[256];
    const char* suffix;
    const char* new_value;
    const char* old_value;
    const char* effective = NULL;
    size_t suffix_len;

    if (strncmp(name, NEW_PREFIX, NEW_LEN) != 0) return 0;
    suffix = name + NEW_LEN;
    suffix_len = strlen(suffix);
    if (LEGACY_LEN + suffix_len + 1 > sizeof(legacy)) return 0;
    memcpy(legacy, LEGACY_PREFIX, LEGACY_LEN);
    memcpy(legacy + LEGACY_LEN, suffix, suffix_len + 1);

    new_value = getenv(name);
    old_value = getenv(legacy);
    if (old_value != NULL) *noted = 1;

    if (is_exclusive(name)) {
        if (!is_empty(new_value) && !is_empty(old_value) &&
            strcmp(new_value, old_value) != 0) {
            fprintf(stderr,
                    "error: %s and %s are both set to different values; refusing "
                    "to choose one. Unset one of them.\n",
                    name, legacy);
            exit(2);
        }
        effective = !is_empty(new_value) ? new_value : old_value;
    } else if (ends_with(name, "_LAN")) {
        if (is_zero(new_value) || is_zero(old_value)) {
            effective = "0";
        } else {
            effective = !is_empty(new_value) ? new_value : old_value;
        }
    } else if (ends_with(name, "_UPNP")) {
        if (is_zero(new_value) || is_zero(old_value)) {
            effective = "0";
        } else if (!is_empty(new_value) || !is_empty(old_value)) {
            effective = "1";
        } else {
            effective = NULL;
        }
    } else {
        effective = !is_empty(new_value) ? new_value : old_value;
    }

    if (effective == NULL) {
        if (new_value != NULL) return unset_new(name);
        return 0;
    }
    if (new_value != NULL && strcmp(new_value, effective) == 0) return 0;
    return set_new(name, effective);
}

void exmbo_env_compat(void) {
    static int done;
    int noted = 0;
    size_t index;
    if (done) return;
    done = 1;
    for (index = 0; index < sizeof(kNames) / sizeof(kNames[0]); index++) {
        copy_one(kNames[index], &noted);
    }
    if (noted) {
        fprintf(stderr,
                "Note: SANCTUARY_* environment variables are deprecated; use EXMBO_* "
                "(old names still work).\n");
    }
}
