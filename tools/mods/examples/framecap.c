// Example mod: cap the frame rate.
//
// The game runs uncapped with vsync off by default (its target is 201 fps). This mod holds the
// engine's target frame rate at the value in "<settings>/Mods/framecap.txt" (default 60), and
// turns vsync on instead when the file says "vsync". The game sets its own target when its
// settings change, so the mod re-applies the cap once a second.
//
// Build and install: tools/mods/build_mod.sh --install tools/mods/examples/framecap.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "glade_mod.h"

static void (*set_target_fps)(int);
static int (*get_target_fps)(void);
static void (*set_vsync)(int);
static int cap = 60, vsync;
static void (*say)(const char *, ...);

int glade_mod_init(const glade_mod_api *api) {
    if (api->version < 1) return 1;
    say = api->log;
    set_target_fps = (void (*)(int))api->engine("UnityEngine.Application::set_targetFrameRate");
    get_target_fps = (int (*)(void))api->engine("UnityEngine.Application::get_targetFrameRate");
    set_vsync = (void (*)(int))api->engine("UnityEngine.QualitySettings::set_vSyncCount");
    if (!set_target_fps || !get_target_fps || !set_vsync) { say("engine calls missing"); return 1; }
    char path[1200], line[64] = "";
    snprintf(path, sizeof path, "%s/framecap.txt", api->mods_dir);
    FILE *f = fopen(path, "r");
    if (f) { if (!fgets(line, sizeof line, f)) line[0] = 0; fclose(f); }
    if (!strncmp(line, "vsync", 5)) vsync = 1;
    else if (atoi(line) > 0) cap = atoi(line);
    say(vsync ? "vsync on" : "capping at %d fps", cap);
    return 0;
}

void glade_mod_frame(int frame) {
    if (frame % 60) return;
    if (vsync) { set_vsync(1); set_target_fps(-1); return; }
    if (get_target_fps() != cap) {
        if (frame == 60) say("game asked for %d fps; holding %d", get_target_fps(), cap);
        set_vsync(0);
        set_target_fps(cap);
    }
}
