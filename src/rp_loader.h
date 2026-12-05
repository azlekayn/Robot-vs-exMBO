/* rp_loader.h: the host side of recomp_plugin.h, ready to drop into a port.
 *
 * Finds and loads the plugins in a folder, gives each its own rp_host and data folder, and forwards the port's hooks to
 * them. Add rp_loader.c to the build (on Linux, link with -ldl); C99, no other dependencies.
 *
 * Public domain (CC0); copy it into your port.
 */
#ifndef RP_LOADER_H
#define RP_LOADER_H

#include "recomp_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Call once at boot, before the game first reads its saves.
 *   plugins_dir  usually "<executable's folder>/plugins"; a missing folder just means no plugins
 *   data_root    the port's data folder; each plugin gets <data_root>/plugin-data/<library name>, created here
 *   tmpl         what the port provides: port, game_id, game_title, save_format, save_files, lang, log, the optional
 *                save functions and the row functions. abi, size and data_dir are filled in here. save_dir may be NULL.
 * tmpl's strings and function pointers must stay valid until rp_loader_shutdown returns. Returns how many loaded. */
int rp_loader_load(const char *plugins_dir, const char *data_root, const rp_host *tmpl);

int rp_loader_tab_count(void);
const char *rp_loader_tab_label(int tab);   /* "" for a tab that does not exist */
void rp_loader_draw_tab(int tab);           /* on the UI thread, inside the port's frame */

/* Call once per frame on the UI thread. The tab to take the player to, once per request (a plugin has a question, such
 * as a save conflict), or -1. A request that can't be shown yet is lost if you ignore the result, so call this only
 * when your menu can act on it. */
int rp_loader_attention_tab(void);

/* The line saying what needs the player, in the menu's language, or NULL. For a status bar or an in-game notice; valid
 * until the next call. */
const char *rp_loader_attention_text(void);

/* The save hooks: see the save rule in SPEC.md. save_dir may be NULL to keep the folder already set. */
void rp_loader_saves_released(const char *save_dir);
void rp_loader_saves_loading(const char *save_dir);
void rp_loader_saves_committed(void);

/* On clean exit, after the port's last save is on disk. Later calls do nothing. */
void rp_loader_shutdown(int max_ms);

#ifdef __cplusplus
}
#endif

#endif /* RP_LOADER_H */
