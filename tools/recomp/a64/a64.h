// Running lifted x86-64 code in an arm64 process (roadmap step 5, stage 4): the x86 image loader
// (xload.c), import thunks (thunk.c) and the arm64 call trampoline (a64call.S).
#pragma once
#include <stdint.h>

#include "recomp.h"

typedef struct {
    const char *path;
    uint64_t base, size;                     // mapped at base + vmaddr: base is the slide
    uint64_t seg_addr[16];                   // vmaddr of each segment, by index
    uint64_t text_lo, text_hi;               // its code (slid)
    uint64_t symtab, nsyms, strtab;          // its symbol table, mapped (slid addresses)
} x_image;
uint64_t x_symbol(const x_image *img, const char *name);   // a defined symbol's slid address, 0 if none
int a64_section(const x_image *im, const char *seg, const char *sect, uint64_t *lo, uint64_t *size);
int x_load(const char *path, x_image *img);
int x_is_native_code(const void *p);       // in an executable segment of a loaded image

enum { IMP_GENERIC, IMP_VARIADIC, IMP_VALIST, IMP_MISSING };
typedef struct {
    const char *name;                        // with the leading underscore
    void *fn;                                // the native function (NULL: not found)
    int kind, nfixed, fmt;                   // IMP_*; fixed arguments (va_list: its position); format position
    int plain;                               // nothing special about it: straight to the generic call
    int objc;                                // objc_msgSend and friends (thunk.c's call_objc)
    void (*fast)(cpu_t *);                   // a hand-written thunk for a hot simple import (thunk.c)
    int may_block;                           // could take a block (dispatch, CF/NS, ...): arguments are checked for one
    uint64_t calls;
} x_import;
extern x_import *x_imports;
extern unsigned x_nimports;
extern uint64_t x_marker_base;               // import i is called at x_marker_base + 16 * i
void a64_classify(x_import *im);

// The register file for a native arm64 call (layout used by a64call.S).
typedef struct {
    uint64_t x[9];                           // 0: x0-x7, x8 (indirect result)
    uint64_t pad;
    uint8_t v[8][16];                        // 80: q0-q7
    uint64_t nstack;                         // 208: stack arguments, 8-byte slots
    uint64_t stack[32];                      // 216
} a64_regs;
void a64_call(const a64_regs *in, void *fn, a64_regs *out);

lifted_fn rt_lookup(uint64_t va);          // rt_arm64.c
int rt_add_image(uint64_t slide, const lifted_entry *t, unsigned count, const unsigned char *enabled);

// Calls from lifted code to addresses with no lifted function (rt_arm64.c's rt_native_call).
void a64_native_call(cpu_t *c, uint64_t target);
extern x_image *a64_main_image;              // the first x86 image (UnityPlayer)
extern x_image *a64_images[8];               // every x86 image loaded (xload.c adds them)
extern unsigned a64_nimages;
extern uint64_t a64_code_lo, a64_code_hi;   // the span of all images' code (xload.c)
x_image *a64_image_at(uint64_t addr);        // the x86 image holding addr, or NULL

// Native code calling lifted code (reverse.c, tramp.S): a native entry point for lifted target
// (an address in the image, slid), made once per target.
void *a64_native_entry(uint64_t target, const char *what);
uint64_t a64_tramp_target(const void *p);    // a trampoline's target, 0 if p isn't one
void a64_set_guest_sp(uint64_t sp);          // the guest stack native code was called from
uint64_t a64_guest_sp(void);
void *a64_native_entry_typed(uint64_t target, const char *types, const char *what);   // types: objc encoding
// marshal.c: calls by Objective-C type encoding (structs by value, large results).
int a64_call_typed(cpu_t *c, void *fn, const char *types);
int a64_enter_typed(lifted_fn f, a64_regs *r, const char *types, uint64_t sp);
void a64_objc_setup(const x_image *im);     // objc.c
void a64_intercept(uint64_t addr, void (*fn)(cpu_t *));   // calls to addr go to fn (thunk.c)
int a64_unwind_import(cpu_t *c, const char *name);
extern int a64_x86_fp;                       // lifted code runs with FPCR.AH (x86 NaNs, min/max)
void a64_wrap_args_mask(a64_regs *in, unsigned mask);   // the same, for the x registers in mask
void a64_wrap_args(a64_regs *in);           // x86 code pointers and blocks among the arguments, made callable (thunk.c)       // the unw_* imports, for x86 frames (unwind.c)
