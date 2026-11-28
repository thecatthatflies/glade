// Win32 API shims: the Windows functions GameAssembly.dll imports, implemented on macOS.
// Every function here uses the Windows x64 calling convention (WINAPI = ms_abi).
#pragma once
#include <stdint.h>
#include "pe.h"

// Null-terminated table for pe_load.
extern const pe_shim win32_shims[];
// Image the shims treat as "this module" (GetModuleHandle(NULL), GetModuleFileName, ...).
void shims_set_module(const pe_image *img, const char *path);
