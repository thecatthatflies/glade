// Mod loader: native dylibs from ~/Library/Application Support/Glade/Mods (see
// tools/mods/glade_mod.h for the mod API). Mods load on the first frame, in file name order,
// and get a callback every frame after that (moon_icalls.c calls glade_mods_tick once per
// engine frame, with Time.frameCount).
#include <dirent.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../tools/mods/glade_mod.h"

void *bridge_mac_icall(const char *name);   // callbacks.c

#define MAX_MODS 32
typedef struct { char name[128]; void (*frame)(int); } mod;
static mod mods[MAX_MODS];
static int nmods;
static const char *current;                  // the mod being initialised or ticked, for log()

static void mod_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[mod %s] ", current ? current : "?");
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    size_t n = strlen(fmt);
    if (!n || fmt[n - 1] != '\n') fputc('\n', stderr);
}

static void *api_il2cpp(const char *name) {
    // Only the bridge's own il2cpp_* forwarders: native convention, and they enter the DLL safely.
    return strncmp(name, "il2cpp_", 7) ? NULL : dlsym(RTLD_DEFAULT, name);
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

// Opening happens early (glade_mods_early, from il2cpp_init: the game's code is loaded, none of it
// has run, no other thread runs it), initialising on the first frame.
typedef struct { char name[128]; void *h; } opened;
static opened open_mods[MAX_MODS];
static int nopen, opened_once;
static glade_mod_api api;
static char dir[1024], settings[1024];

static void open_all(void) {
    if (opened_once++) return;
    if (getenv("GLADE_NO_MODS") || getenv("GLADE_ICALL_SIGS")) return;
    extern const char *glade_settings_dir(void);   // loader/misc.c (moves the old folder over)
    snprintf(settings, sizeof settings, "%s", glade_settings_dir());
    if (getenv("GLADE_MODS_DIR")) snprintf(dir, sizeof dir, "%s", getenv("GLADE_MODS_DIR"));
    else snprintf(dir, sizeof dir, "%s/Mods", settings);
    DIR *d = opendir(dir);
    if (!d) return;                          // no Mods folder: nothing to do, nothing said
    char *names[256];
    int n = 0;
    for (struct dirent *e; (e = readdir(d)) && n < 256;) {
        size_t len = strlen(e->d_name);
        if (len > 6 && !strcmp(e->d_name + len - 6, ".dylib") && e->d_name[0] != '.') names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, n, sizeof *names, by_name);
    api = (glade_mod_api){GLADE_MOD_API_VERSION, api_il2cpp, bridge_mac_icall, mod_log, dir, settings};
    fprintf(stderr, "[mods] %d mod%s in %s\n", n, n == 1 ? "" : "s", dir);
    for (int i = 0; i < n; i++) {
        char path[1300];
        snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        current = names[i];
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) fprintf(stderr, "[mods] %s: not loaded: %s\n", names[i], dlerror());
        else if (!dlsym(h, "glade_mod_init")) { fprintf(stderr, "[mods] %s: no glade_mod_init, skipped\n", names[i]); dlclose(h); }
        else if (nopen < MAX_MODS) {
            void (*early)(const glade_mod_api *) = (void (*)(const glade_mod_api *))dlsym(h, "glade_mod_early");
            if (early) early(&api);
            snprintf(open_mods[nopen].name, sizeof open_mods[nopen].name, "%s", names[i]);
            open_mods[nopen++].h = h;
        }
        current = NULL;
        free(names[i]);
    }
}

__attribute__((visibility("default"))) void glade_mods_early(void) { open_all(); }

static void load_all(void) {
    open_all();                              // if il2cpp_init didn't already
    for (int i = 0; i < nopen; i++) {
        current = open_mods[i].name;
        int (*init)(const glade_mod_api *) = (int (*)(const glade_mod_api *))dlsym(open_mods[i].h, "glade_mod_init");
        if (init(&api) != 0) { fprintf(stderr, "[mods] %s: its init failed, unloaded\n", open_mods[i].name); dlclose(open_mods[i].h); }
        else if (nmods < MAX_MODS) {
            mod *m = &mods[nmods++];
            snprintf(m->name, sizeof m->name, "%s", open_mods[i].name);
            m->frame = (void (*)(int))dlsym(open_mods[i].h, "glade_mod_frame");
            fprintf(stderr, "[mods] %s: loaded\n", open_mods[i].name);
        }
        current = NULL;
    }
}

void glade_mods_tick(int frame) {
    static int loaded;
    if (!loaded) { loaded = 1; load_all(); }
    for (int i = 0; i < nmods; i++) {
        if (!mods[i].frame) continue;
        current = mods[i].name;
        mods[i].frame(frame);
    }
    current = NULL;
}
