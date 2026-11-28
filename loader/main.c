// Step 1 test: map GameAssembly.dll, relocate it, bind imports, and look up il2cpp exports.
// Nothing in the DLL is executed yet.
// build: clang -arch x86_64 -O1 -g loader/main.c loader/pe.c loader/teb.c loader/shims.c -o loader/wisps-loader
// run:   loader/wisps-loader game-files/GameAssembly.dll [--dllmain [--init <windows path to il2cpp_data>]]
#include <stdio.h>
#include "pe.h"
#include "teb.h"
#include "shims.h"
#include <string.h>

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "game-files/GameAssembly.dll";
    pe_image img;
    if (pe_load(path, win32_shims, &img)) return 1;
    shims_set_module(&img, path);
    printf("mapped %s\n  at %p (preferred 0x%llx%s), %zu MB\n", path, (void *)img.base,
           (unsigned long long)img.preferred,
           (uintptr_t)img.base == img.preferred ? ", no relocation needed" : ", relocated",
           img.size >> 20);
    printf("  imports bound to not-implemented stubs: %d\n", img.unresolved);
    int patched = teb_init_process(&img);
    uint8_t *teb = teb_current();
    void **tls_array = *(void ***)(teb + TEB_TLS_POINTER);
    printf("  gs loads patched: %d, TEB %p, TLS block %p\n", patched, (void *)teb, tls_array ? tls_array[0] : NULL);
    printf("  unwind table (.pdata): %u entries, TLS directory: %s\n", img.pdata_size / 12,
           img.tls_rva ? "yes" : "no");
    const char *want[] = {"il2cpp_init", "il2cpp_set_data_dir", "il2cpp_domain_get",
                          "il2cpp_domain_get_assemblies", "il2cpp_assembly_get_image",
                          "il2cpp_image_get_name", "il2cpp_runtime_invoke", NULL};
    for (int i = 0; want[i]; i++) {
        void *p = pe_export(&img, want[i]);
        printf("  %-30s %p%s\n", want[i], p, p ? "" : "  MISSING");
    }
    if (argc > 2 && !strcmp(argv[2], "--dllmain")) {
        // Windows runs TLS callbacks, then the entry point (CRT _DllMainCRTStartup -> DllMain).
        typedef int (WINAPI *dllmain_fn)(void *, uint32_t, void *);
        printf("running TLS callbacks + DllMain(DLL_PROCESS_ATTACH)...\n"); fflush(stdout);
        teb_run_tls_callbacks(1);
        int ok = ((dllmain_fn)(img.base + img.entry_rva))(img.base, 1, NULL);
        printf("DllMain returned %d\n", ok);
        teb_mark_process_ready();
        if (argc > 3 && !strcmp(argv[3], "--init")) {
            // Boot the IL2CPP runtime the way UnityPlayer does: data dir, then init.
            typedef void (WINAPI *set_dir_fn)(const char *);
            typedef int (WINAPI *init_fn)(const char *);
            typedef void *(WINAPI *domain_get_fn)(void);
            typedef void **(WINAPI *get_asm_fn)(void *, size_t *);
            typedef void *(WINAPI *asm_image_fn)(void *);
            typedef const char *(WINAPI *image_name_fn)(void *);
            char dir[1100]; snprintf(dir, sizeof dir, "%s", argv[4] ? argv[4] : "");
            printf("il2cpp_set_data_dir(%s)\n", dir); fflush(stdout);
            ((set_dir_fn)pe_export(&img, "il2cpp_set_data_dir"))(dir);
            printf("il2cpp_init...\n"); fflush(stdout);
            int r = ((init_fn)pe_export(&img, "il2cpp_init"))("IL2CPP Root Domain");
            printf("il2cpp_init returned %d\n", r);
            void *domain = ((domain_get_fn)pe_export(&img, "il2cpp_domain_get"))();
            size_t n = 0;
            void **asms = ((get_asm_fn)pe_export(&img, "il2cpp_domain_get_assemblies"))(domain, &n);
            printf("%zu assemblies loaded:\n", n);
            for (size_t i = 0; i < n; i++) {
                void *image = ((asm_image_fn)pe_export(&img, "il2cpp_assembly_get_image"))(asms[i]);
                printf("  %s\n", ((image_name_fn)pe_export(&img, "il2cpp_image_get_name"))(image));
            }
        }
    }
    return 0;
}
