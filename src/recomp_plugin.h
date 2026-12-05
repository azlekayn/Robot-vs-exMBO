/* recomp_plugin.h: menu tabs and save hooks for recompiled game ports. ABI 1.
 *
 * A port (the host) loads every shared library in its plugins folder (plugins/ next to the executable: *.so on Linux,
 * *.dll on Windows, *.dylib on macOS) and calls its recomp_plugin_init with an rp_host. The plugin returns an
 * rp_plugin, or NULL to stay unloaded. The host then:
 *   - shows draw_tab's rows where it fits: a tab named tab_label in its in-game menu, a panel on a start screen;
 *   - calls saves_released while the game does not hold its saves (a start screen opened, the game stopped), and
 *     saves_loading just before the game reads them; in between the plugin must not change save_dir;
 *   - calls saves_committed after each save the game completes;
 *   - calls shutdown when the process exits normally.
 *
 * The plugin never touches the host's UI library: it draws through the row functions of rp_host, which the host
 * renders in its own style, so its controller navigation, fonts and scaling apply. That keeps one plugin binary usable
 * in ports with different Dear ImGui versions, or with no ImGui at all.
 *
 * Versioning: abi changes only for incompatible changes. New fields are added at the end of a struct; each side checks
 * the other's size before reading a field past the ones listed here.
 *
 * Threads: draw_tab runs on the host's UI thread, inside its frame, and must not block. saves_loading runs on the
 * thread that starts the game and may block (a few seconds at most). The other hooks may come from any host thread
 * and return at once, except shutdown. The host's functions may be called from any thread, except the row functions
 * (draw_tab only).
 *
 * Strings are UTF-8. Every pointer in rp_host stays valid until shutdown returns.
 *
 * Public domain (CC0); copy it into your port.
 */
#ifndef RECOMP_PLUGIN_H
#define RECOMP_PLUGIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RP_ABI 1
#define RP_INIT_SYMBOL "recomp_plugin_init"

#if defined(_WIN32)
#define RP_EXPORT __declspec(dllexport)
#else
#define RP_EXPORT __attribute__((visibility("default")))
#endif

typedef struct rp_host {
    uint32_t abi;               /* RP_ABI the host was built with */
    uint32_t size;              /* sizeof(rp_host) in the host */
    const char *port;           /* the port and its version: "XC2 Recomp 0.1.11" */
    const char *game_id;        /* short stable id of the game, the same in every port of it: "xc2" */
    const char *game_title;     /* "Xenoblade Chronicles 2" */
    const char *data_dir;       /* a folder for this plugin's own files, created by the host */
    /* The game's committed save folder; may be NULL until the first saves_released or saves_loading. The plugin
     * writes to it (a temporary file renamed over the old one) only between saves_released and saves_loading. */
    const char *save_dir;
    /* The files of save_dir that make up the save, relative to it with '/' separators, NULL-terminated; the rest of the
     * folder is not the plugin's. NULL: every regular file below save_dir whose name does not start with '.'. */
    const char *const *save_files;
    const char *lang;           /* the menu's language, a BCP 47 tag ("en", "pt-BR"); NULL: English */

    void (*log)(const char *msg);
    /* Before the plugin replaces the save with another copy: the host keeps the current one in its own backups (where
     * its players restore saves from). reason: a word for the backup's name ("sync"). NULL: the plugin keeps a copy
     * in data_dir itself. */
    void (*backup_saves)(const char *reason);

    /* While held, the game does not change save_dir, so the plugin can read a consistent save while the game runs.
     * Hold it briefly: a save the game makes meanwhile waits. NULL (both): the host has no such lock and calls
     * saves_committed only once the game has finished writing. */
    void (*save_lock)(void);
    void (*save_unlock)(void);

    /* ---- menu rows, inside draw_tab only. id: unique on the tab, stable across frames. desc: the row's help text,
     * shown where the host shows descriptions (NULL for none). */
    void (*heading)(const char *text);
    void (*text)(const char *text, int warn);            /* warn: in the host's warning colour */
    /* A row that runs an action; value is shown on its right ("" or NULL for none). 1 on the frame it is activated. */
    int (*button)(const char *id, const char *label, const char *value, const char *desc);
    /* An on / off row; the plugin keeps the state. 1 on the frame it is flipped. */
    int (*toggle)(const char *id, const char *label, int on, const char *desc);
    /* A row showing buf; activating it lets the user edit the text (the host's text field, an on-screen keyboard on a
     * handheld). 1 on the frame the user confirms: buf (NUL-terminated, at most cap bytes) then holds the new text. */
    int (*text_input)(const char *id, const char *label, char *buf, size_t cap, const char *desc);

    /* ---- added after the first ports shipped: a plugin checks size before reading these. */
    /* Which layout this build's save has: letters, digits, '.', '-', '_' (32 at most). NULL or "": the game's default.
     * Change it only when this build's saves can't be used by builds that have the old value, or when another port of
     * the game lays out its saves differently. Plugins must never exchange saves of different formats. */
    const char *save_format;
} rp_host;

typedef struct rp_plugin {
    uint32_t abi;               /* RP_ABI the plugin was built with */
    uint32_t size;              /* sizeof(rp_plugin) in the plugin */
    const char *name;           /* "SaveServ" */
    const char *tab_label;      /* the menu tab's name; NULL: no tab */
    void (*draw_tab)(void);
    void (*saves_released)(void);   /* may return before its work is done */
    void (*saves_loading)(void);    /* returns once save_dir is final; may block a few seconds */
    void (*saves_committed)(void);  /* returns at once */
    void (*shutdown)(int max_ms);   /* finishes pending work for at most max_ms, then stops */

    /* ---- added after the first ports shipped: a host checks size before reading these. */
    /* NULL, or a NULL return: nothing needs the player. Otherwise one short line in the menu's language saying what does
     * (a save conflict to settle). When it goes from NULL to a message the host takes the player to this plugin's tab,
     * once, at the first moment it can, and may show the line. The string stays valid until the next call. Any host
     * thread; returns at once. */
    const char *(*attention)(void);
} rp_plugin;

/* The smallest structs the other side may hand over: everything before the fields added later. Check size against these,
 * not sizeof, or a plugin or host built with an earlier header is turned away. */
#define RP_HOST_MIN_SIZE offsetof(rp_host, save_format)
#define RP_PLUGIN_MIN_SIZE offsetof(rp_plugin, attention)

/* Exported by the plugin as RP_INIT_SYMBOL. NULL: not loaded (wrong abi, unsupported game). */
typedef const rp_plugin *(*rp_init_fn)(const rp_host *host);

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_PLUGIN_H */
