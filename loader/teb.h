// Fake Windows thread environment (TEB/PEB) for running Windows x86-64 code on macOS,
// plus patching of the code's gs-segment loads.
//
// On Windows x64, gs points at the current thread's TEB and code reads fields like
// gs:[0x30] (TEB self) or gs:[0x58] (thread_local array). On macOS x86-64 (and under
// Rosetta), gs points at the pthread TSD array instead. We keep a pointer to our fake TEB
// in one pthread key slot, and patch every `mov reg, gs:[disp32]` in the DLL into
// `call thunk` + NOPs; the thunk does `mov reg, gs:[key*8]` then `mov reg, [reg+disp32]`.
#pragma once
#include <stdint.h>
#include "pe.h"

#define TEB_SIZE 0x2000

// Offsets in the x64 TEB that the game code uses.
enum {
    TEB_EXCEPTION_LIST = 0x00, TEB_STACK_BASE = 0x08, TEB_STACK_LIMIT = 0x10,
    TEB_SELF = 0x30, TEB_CLIENT_ID = 0x40, TEB_TLS_POINTER = 0x58, TEB_PEB = 0x60,
    TEB_LAST_ERROR = 0x68, TEB_TLS_SLOTS = 0x1480,
};

// Call once (main thread) after pe_load: picks the pthread key, builds the PEB, sets up
// the module's TLS template and patches the image's gs loads. Returns sites patched or -1.
int teb_init_process(pe_image *img);
// A module loaded later (a game plugin DLL): its TLS block for every thread, gs loads patched.
int teb_add_module(pe_image *img);
// Create (or return) the calling thread's TEB. Call at the start of every thread that runs
// DLL code, before calling into it.
uint8_t *teb_current(void);
// Every module's TLS callbacks (DLL_THREAD_ATTACH etc.), for the thread shims.
void teb_run_tls_callbacks(uint32_t reason);
// After DllMain: from now on, a thread's first teb_current() also runs DLL_THREAD_ATTACH.
void teb_mark_process_ready(void);
// Patch gs loads in [code, code+len). Exposed for tests. Thunks are placed near `code`.
int teb_patch_gs(uint8_t *code, size_t len, int *unhandled);
