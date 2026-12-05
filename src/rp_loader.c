/* rp_loader.c: see rp_loader.h. Public domain (CC0); copy it into your port. */
#include "rp_loader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define LIB_SUFFIX ".dll"
#else
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <sys/stat.h>
#if defined(__APPLE__)
#define LIB_SUFFIX ".dylib"
#else
#define LIB_SUFFIX ".so"
#endif
#endif

enum { MAX_PLUGINS = 8, MAX_NAME = 64 };

/* Plugins keep these pointers, and libraries stay loaded until the process ends, so nothing here is freed. */
static struct {
    const rp_plugin *plugin;
    rp_host host;
    int attention; /* its request has been answered */
} g_loaded[MAX_PLUGINS];
static int g_count;
static void (*g_log)(const char *);

static void say(const char *what, const char *file) {
    char line[512];
    if (!g_log) return;
    snprintf(line, sizeof line, "plugins: %s%s%s", file ? file : "", file ? ": " : "", what);
    g_log(line);
}

static char *join(const char *a, const char *b, const char *c) {
    size_t n = strlen(a) + strlen(b) + strlen(c) + 1;
    char *out = (char *)malloc(n);
    if (out) snprintf(out, n, "%s%s%s", a, b, c);
    return out;
}

static char *copy(const char *s) { return join(s, "", ""); }

#ifdef _WIN32

static wchar_t *wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *out = n > 0 ? (wchar_t *)malloc((size_t)n * sizeof(wchar_t)) : NULL;
    if (out) MultiByteToWideChar(CP_UTF8, 0, s, -1, out, n);
    return out;
}

static char *utf8(const wchar_t *s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, NULL, 0, NULL, NULL);
    char *out = n > 0 ? (char *)malloc((size_t)n) : NULL;
    if (out) WideCharToMultiByte(CP_UTF8, 0, s, -1, out, n, NULL, NULL);
    return out;
}

static void make_dir(const char *path) {
    wchar_t *w = wide(path);
    if (w) CreateDirectoryW(w, NULL); /* (it may exist already) */
    free(w);
}

static void *lib_open(const char *path) {
    wchar_t *w = wide(path);
    void *lib = w ? (void *)LoadLibraryW(w) : NULL;
    free(w);
    return lib;
}

static rp_init_fn lib_init(void *lib) {
    return (rp_init_fn)(void (*)(void))GetProcAddress((HMODULE)lib, RP_INIT_SYMBOL);
}

static int list_libraries(const char *dir, char ***names) {
    char *pattern = join(dir, "/*", LIB_SUFFIX);
    wchar_t *w = pattern ? wide(pattern) : NULL;
    WIN32_FIND_DATAW found;
    HANDLE h = w ? FindFirstFileW(w, &found) : INVALID_HANDLE_VALUE;
    int n = 0;
    free(pattern);
    free(w);
    *names = (char **)calloc(MAX_PLUGINS * 4, sizeof(char *));
    if (h == INVALID_HANDLE_VALUE || !*names) return 0;
    do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && n < MAX_PLUGINS * 4) {
            char *name = utf8(found.cFileName);
            if (name) (*names)[n++] = name;
        }
    } while (FindNextFileW(h, &found));
    FindClose(h);
    return n;
}

#else

static void make_dir(const char *path) { mkdir(path, 0777); /* (it may exist already) */ }

static void *lib_open(const char *path) { return dlopen(path, RTLD_NOW | RTLD_LOCAL); }

static rp_init_fn lib_init(void *lib) {
    rp_init_fn init;
    void *sym = dlsym(lib, RP_INIT_SYMBOL);
    memcpy(&init, &sym, sizeof init);
    return init;
}

static int list_libraries(const char *dir, char ***names) {
    DIR *d = opendir(dir);
    struct dirent *e;
    size_t suffix = strlen(LIB_SUFFIX);
    int n = 0;
    *names = (char **)calloc(MAX_PLUGINS * 4, sizeof(char *));
    if (!d || !*names) {
        if (d) closedir(d);
        return 0;
    }
    while ((e = readdir(d)) && n < MAX_PLUGINS * 4) {
        size_t len = strlen(e->d_name);
        if (len > suffix && !strcmp(e->d_name + len - suffix, LIB_SUFFIX)) (*names)[n++] = copy(e->d_name);
    }
    closedir(d);
    return n;
}

#endif

static void make_dirs(const char *path) {
    char *p = copy(path);
    if (!p) return;
    for (char *c = p + 1; *c; c++) {
        if (*c == '/' || *c == '\\') {
            char keep = *c;
            *c = 0;
            make_dir(p);
            *c = keep;
        }
    }
    make_dir(p);
    free(p);
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void load_one(const char *dir, const char *file, const char *data_root, const rp_host *tmpl) {
    char name[MAX_NAME];
    char *path, *data_dir;
    void *lib;
    rp_init_fn init;
    const rp_plugin *plugin;
    rp_host *host;

    if (g_count == MAX_PLUGINS) {
        say("too many plugins, left out", file);
        return;
    }
    snprintf(name, sizeof name, "%.*s", (int)(strlen(file) - strlen(LIB_SUFFIX)), file);
    path = join(dir, "/", file);
    lib = path ? lib_open(path) : NULL;
    free(path);
    if (!lib) {
        say("cannot be loaded", file);
        return;
    }
    init = lib_init(lib);
    if (!init) {
        say("not a plugin (no " RP_INIT_SYMBOL ")", file);
        return; /* left loaded: closing a library that ran its constructors is not always safe */
    }
    data_dir = join(data_root, "/plugin-data/", name);
    if (!data_dir) return;
    make_dirs(data_dir);

    host = &g_loaded[g_count].host;
    *host = *tmpl;
    host->abi = RP_ABI;
    host->size = sizeof *host;
    host->data_dir = data_dir;
    plugin = init(host);
    if (!plugin || plugin->abi != RP_ABI || plugin->size < RP_PLUGIN_MIN_SIZE) {
        say("declined to load, or built for another plugin ABI", file);
        return;
    }
    g_loaded[g_count++].plugin = plugin;
    say("loaded", plugin->name ? plugin->name : file);
}

int rp_loader_load(const char *plugins_dir, const char *data_root, const rp_host *tmpl) {
    char **names = NULL;
    int n;

    g_log = tmpl->log;
    n = list_libraries(plugins_dir, &names);
    if (names) qsort(names, (size_t)n, sizeof *names, by_name); /* the same tab order on every machine */
    for (int i = 0; i < n; i++) {
        if (names[i]) load_one(plugins_dir, names[i], data_root, tmpl);
        free(names[i]);
    }
    free(names);
    return g_count;
}

static int has_tab(int i) { return g_loaded[i].plugin->tab_label && g_loaded[i].plugin->draw_tab; }

static int tab_owner(int tab) {
    for (int i = 0; i < g_count; i++)
        if (has_tab(i) && !tab--) return i;
    return -1;
}

int rp_loader_tab_count(void) {
    int n = 0;
    for (int i = 0; i < g_count; i++) n += has_tab(i);
    return n;
}

const char *rp_loader_tab_label(int tab) {
    int i = tab_owner(tab);
    return i < 0 ? "" : g_loaded[i].plugin->tab_label;
}

void rp_loader_draw_tab(int tab) {
    int i = tab_owner(tab);
    if (i >= 0) g_loaded[i].plugin->draw_tab();
}

static const char *attention_of(int i) {
    const rp_plugin *p = g_loaded[i].plugin;
    const char *text;
    if (p->size < offsetof(rp_plugin, attention) + sizeof p->attention || !p->attention) return NULL;
    text = p->attention();
    return text && *text ? text : NULL;
}

const char *rp_loader_attention_text(void) {
    for (int i = 0; i < g_count; i++) {
        const char *text = attention_of(i);
        if (text) return text;
    }
    return NULL;
}

int rp_loader_attention_tab(void) {
    int tab = -1, t = 0;
    for (int i = 0; i < g_count; i++) {
        if (!attention_of(i)) {
            g_loaded[i].attention = 0;
        } else if (!g_loaded[i].attention && has_tab(i) && tab < 0) {
            g_loaded[i].attention = 1;
            tab = t;
        }
        t += has_tab(i);
    }
    return tab;
}

static void set_save_dir(const char *save_dir) {
    static char *current;
    if (!save_dir || (current && !strcmp(current, save_dir))) return;
    current = copy(save_dir); /* never freed: a plugin's thread may still be reading the old one */
    for (int i = 0; i < g_count; i++) g_loaded[i].host.save_dir = current;
}

void rp_loader_saves_released(const char *save_dir) {
    set_save_dir(save_dir);
    for (int i = 0; i < g_count; i++)
        if (g_loaded[i].plugin->saves_released) g_loaded[i].plugin->saves_released();
}

void rp_loader_saves_loading(const char *save_dir) {
    set_save_dir(save_dir);
    for (int i = 0; i < g_count; i++)
        if (g_loaded[i].plugin->saves_loading) g_loaded[i].plugin->saves_loading();
}

void rp_loader_saves_committed(void) {
    for (int i = 0; i < g_count; i++)
        if (g_loaded[i].plugin->saves_committed) g_loaded[i].plugin->saves_committed();
}

void rp_loader_shutdown(int max_ms) {
    static int done;
    if (done) return;
    done = 1;
    for (int i = 0; i < g_count; i++)
        if (g_loaded[i].plugin->shutdown) g_loaded[i].plugin->shutdown(max_ms);
}
