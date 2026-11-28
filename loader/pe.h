// Minimal PE32+ (x86-64 Windows DLL) loader for macOS: maps the image, applies base
// relocations, resolves imports against our Win32 shims, and finds exports.
// Built as x86-64 and run under Rosetta 2, because the DLL contains x86-64 code.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define WINAPI __attribute__((ms_abi))

typedef struct {
    const char *dll;   // e.g. "KERNEL32.dll" (case-insensitive match)
    const char *name;  // import name
    void *fn;          // ms_abi implementation
} pe_shim;

typedef struct {
    uint8_t *base;          // where the image is mapped
    size_t size;            // SizeOfImage
    uint64_t preferred;     // ImageBase from the headers
    uint32_t entry_rva;     // AddressOfEntryPoint (DllMain via the CRT)
    uint32_t export_rva, export_size;
    uint32_t pdata_rva, pdata_size;   // exception directory (unwind info)
    uint32_t tls_rva;                 // TLS directory, 0 if none
    int unresolved;                   // imports bound to "not implemented" stubs
} pe_image;

// Shim table supplied by the caller, terminated by {0}.
int pe_load(const char *path, const pe_shim *shims, pe_image *out);
void *pe_export(const pe_image *img, const char *name);
// Name of the import an unimplemented stub stands for (for logging).
const char *pe_unimplemented_name(int index);
