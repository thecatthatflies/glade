// Mods for the macOS port: native dylibs the game loads at startup.
//
// Put a built mod (an x86-64 .dylib) in ~/Library/Application Support/Ori WotW/Mods/ and start
// the game. Build one with tools/mods/build_mod.sh <mod.c>. WISPS_NO_MODS=1 starts without mods;
// WISPS_MODS_DIR=<folder> loads them from another folder.
//
// A mod exports:
//   int  wisps_mod_init(const wisps_mod_api *api);   required; return 0 to stay loaded
//   void wisps_mod_frame(int frame);                  optional; called once a frame on the main thread
//
// wisps_mod_init runs on the main thread after the first frame, when the game's code and the
// engine are up. Every pointer the API hands out uses the native (SysV) calling convention.
#pragma once
#include <stdint.h>

#define WISPS_MOD_API_VERSION 1

typedef struct wisps_mod_api {
    int version;                                   // WISPS_MOD_API_VERSION
    // An IL2CPP API function of the game ("il2cpp_class_from_name", "il2cpp_runtime_invoke",
    // ...), with the signatures of Unity 2018.4's il2cpp-api-functions.h. NULL if unknown.
    void *(*il2cpp)(const char *name);
    // An engine call as the Mac player registered it ("UnityEngine.Application::set_targetFrameRate").
    // These are the player's own functions: injected structs by pointer, managed objects as
    // IL2CPP object pointers. NULL if the player has no such call.
    void *(*engine)(const char *name);
    // printf to the game's log, prefixed with the mod's file name.
    void (*log)(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
    const char *mods_dir;                          // the folder the mod was loaded from
    const char *settings_dir;                      // ~/Library/Application Support/Ori WotW
} wisps_mod_api;
