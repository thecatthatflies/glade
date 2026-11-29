// GameAssembly.dylib: the Mac player loads this as if it were native IL2CPP game code.
// Inside, the loader maps the real Windows GameAssembly.dll and every il2cpp_* export here
// forwards to it, converting from the Mac (SysV) to the Windows (MS x64) calling convention.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "il2cpp-api-types.h"   // Unity 2018.4 libil2cpp: exact API types

#ifndef WINAPI
#define WINAPI __attribute__((ms_abi))
#endif
#define BRIDGE_EXPORT __attribute__((visibility("default")))

// Address of an export in the Windows DLL (loads and starts the DLL on first use).
void *bridge_resolve(const char *name);
// Every call from Mac code into the DLL goes through this first: makes sure the calling
// thread has its fake Windows TEB.
void bridge_enter(void);
void bridge_trace(const char *name);         // GLADE_TRACE_IL2CPP
