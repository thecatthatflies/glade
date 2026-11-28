// Win32 API shims: the Windows functions GameAssembly.dll imports, implemented on macOS.
// Every function here uses the Windows x64 calling convention (WINAPI = ms_abi).
#pragma once
#include <stdint.h>
#include "pe.h"

// Null-terminated table for pe_load.
extern const pe_shim win32_shims[];
// Image the shims treat as "this module" (GetModuleHandle(NULL), GetModuleFileName, ...).
void shims_set_module(const pe_image *img, const char *path);
void shims_set_last_error(uint32_t e);
// Module containing an address: GameAssembly.dll or a real plugin DLL (plugins.c), else NULL.
const pe_image *shims_module_for(uint64_t addr);

// plugins.c: game plugin DLLs loaded for real (Wwise).
void *plugins_load(const char *file);       // module base, NULL (use a stand-in) or (void *)-1 (absent)
void *plugins_export(void *mod, const char *name, int *is_plugin);
void *plugins_handle_by_name(const char *file);
const pe_image *plugins_module_for(uint64_t addr);
const uint16_t *plugins_path_w(const void *mod);
const char *plugins_path_a(const void *mod);
