// Load GameAssembly.dylib like the Mac player does (dlopen + dlsym, SysV calls) and boot IL2CPP.
// build: clang -arch x86_64 bridge/test_dylib.c -o bridge/test_dylib
// run:   GLADE_GAMEASSEMBLY_DLL=game-files/GameAssembly.dll bridge/test_dylib bridge/GameAssembly.dylib <il2cpp_data dir>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
    void *h = dlopen(argv[1], RTLD_NOW);
    if (!h) { printf("dlopen: %s\n", dlerror()); return 1; }
    void (*set_data_dir)(const char *) = dlsym(h, "il2cpp_set_data_dir");
    int (*init)(const char *) = dlsym(h, "il2cpp_init");
    void *(*domain_get)(void) = dlsym(h, "il2cpp_domain_get");
    void **(*get_asms)(void *, size_t *) = dlsym(h, "il2cpp_domain_get_assemblies");
    void *(*asm_image)(void *) = dlsym(h, "il2cpp_assembly_get_image");
    const char *(*image_name)(void *) = dlsym(h, "il2cpp_image_get_name");
    void *(*class_from_name)(void *, const char *, const char *) = dlsym(h, "il2cpp_class_from_name");
    int (*class_num_fields)(void *) = dlsym(h, "il2cpp_class_num_fields");
    set_data_dir(argv[2]);
    init("IL2CPP Root Domain");
    size_t n; void **asms = get_asms(domain_get(), &n);
    printf("%zu assemblies through the dylib\n", n);
    for (size_t i = 0; i < n; i++) {
        void *img = asm_image(asms[i]);
        void *k = class_from_name(img, "", "SeinCharacter");
        if (k) printf("found class SeinCharacter in %s (%d fields)\n", image_name(img), class_num_fields(k));
    }
    return 0;
}
