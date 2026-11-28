// WISPS_DUMP_RT: save render textures as PNG files, to see what each rendering stage produced.
//
//   WISPS_DUMP_RT="<dir>@<frame>[,<frame>...]"   WISPS_DUMP_RT_NAMES="<substring>[,...]" (optional)
//
// At each listed frame, every live RenderTexture (or those whose name contains one of the
// substrings) is read back with RenderTexture.active + Texture2D.ReadPixels and written as two
// files: <dir>/f<frame>_<name>.png (RGB) and <dir>/f<frame>_<name>_a.png (alpha as grey), because
// many of the game's targets keep masks in alpha. HDR targets are clamped to 0..1.
// Runs from the per-frame hook (moon_icalls.c), so it sees what the previous frame left behind.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "bridge.h"

void *bridge_mac_icall(const char *name);   // callbacks.c

Il2CppDomain *il2cpp_domain_get(void);
const Il2CppAssembly *il2cpp_domain_assembly_open(Il2CppDomain *domain, const char *name);
const Il2CppImage *il2cpp_assembly_get_image(const Il2CppAssembly *assembly);
Il2CppClass *il2cpp_class_from_name(const Il2CppImage *image, const char *namespaze, const char *name);
const Il2CppType *il2cpp_class_get_type(Il2CppClass *klass);
Il2CppObject *il2cpp_type_get_object(const Il2CppType *type);
Il2CppObject *il2cpp_object_new(const Il2CppClass *klass);

typedef struct { void *klass, *monitor, *bounds; uintptr_t length; uint8_t data[]; } Arr;

static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = (uint8_t)v; }

static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len) {
    uint8_t h[8];
    put32(h, len); memcpy(h + 4, type, 4);
    fwrite(h, 1, 8, f);
    if (len) fwrite(data, 1, len, f);
    uLong crc = crc32(0, (const Bytef *)type, 4);
    if (len) crc = crc32(crc, data, len);
    put32(h, (uint32_t)crc);
    fwrite(h, 1, 4, f);
}

// Write w x h pixels with `channels` bytes each (1 grey, 3 RGB), rows top to bottom.
static int write_png(const char *path, const uint8_t *px, int w, int h, int channels) {
    size_t row = (size_t)w * channels + 1, raw_len = row * h;
    uint8_t *raw = malloc(raw_len);
    for (int y = 0; y < h; y++) { raw[y * row] = 0; memcpy(raw + y * row + 1, px + (size_t)y * w * channels, row - 1); }
    uLongf zlen = compressBound(raw_len);
    uint8_t *z = malloc(zlen);
    compress2(z, &zlen, raw, raw_len, 6);
    FILE *f = fopen(path, "wb");
    if (!f) { free(raw); free(z); return -1; }
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    uint8_t ihdr[13];
    put32(ihdr, (uint32_t)w); put32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; ihdr[9] = channels == 1 ? 0 : 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    chunk(f, "IHDR", ihdr, 13);
    chunk(f, "IDAT", z, (uint32_t)zlen);
    chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(raw); free(z);
    return 0;
}

static void utf8_name(const uint8_t *s, char *out, size_t n) {
    size_t k = 0;
    if (s) {
        int len = *(const int32_t *)(s + 16); const uint16_t *c = (const uint16_t *)(s + 20);
        for (int i = 0; i < len && k + 1 < n; i++) {
            char ch = c[i] < 128 ? (char)c[i] : '_';
            out[k++] = (ch == '/' || ch == ' ' || ch == '[' || ch == ']') ? '_' : ch;
        }
    }
    out[k] = 0;
}

static Il2CppClass *core_class(const char *name) {
    const Il2CppAssembly *a = il2cpp_domain_assembly_open(il2cpp_domain_get(), "UnityEngine.CoreModule");
    return a ? il2cpp_class_from_name(il2cpp_assembly_get_image(a), "UnityEngine", name) : NULL;
}

static bool wanted(const char *name) {
    const char *only = getenv("WISPS_DUMP_RT_NAMES");
    if (!only) return true;
    char list[1024]; snprintf(list, sizeof list, "%s", only);
    char *save = NULL;
    for (char *q = strtok_r(list, ",", &save); q; q = strtok_r(NULL, ",", &save))
        if (strstr(name, q)) return true;
    return false;
}

static void dump_all(const char *dir, int frame) {
    void *(*find_all)(void *) = bridge_mac_icall("UnityEngine.Resources::FindObjectsOfTypeAll");
    void *(*get_name)(void *) = bridge_mac_icall("UnityEngine.Object::GetName");
    int (*rt_w)(void *) = bridge_mac_icall("UnityEngine.RenderTexture::get_width");
    int (*rt_h)(void *) = bridge_mac_icall("UnityEngine.RenderTexture::get_height");
    void *(*get_active)(void) = bridge_mac_icall("UnityEngine.RenderTexture::GetActive");
    void (*set_active)(void *) = bridge_mac_icall("UnityEngine.RenderTexture::SetActive");
    bool (*create)(void *, int, int, int, int, void *) = bridge_mac_icall("UnityEngine.Texture2D::Internal_CreateImpl");
    void (*read_px)(void *, float *, int, int, bool) = bridge_mac_icall("UnityEngine.Texture2D::ReadPixelsImpl_Injected");
    void *(*get_px)(void *, int) = bridge_mac_icall("UnityEngine.Texture2D::GetPixels32");
    void (*destroy)(void *, float) = bridge_mac_icall("UnityEngine.Object::Destroy");
    Il2CppClass *rt_class = core_class("RenderTexture"), *tex_class = core_class("Texture2D");
    if (!find_all || !get_name || !rt_w || !rt_h || !get_active || !set_active || !create || !read_px || !get_px || !rt_class ||
        !tex_class) {
        fprintf(stderr, "[rtdump] engine functions missing\n");
        return;
    }
    Arr *rts = find_all(il2cpp_type_get_object(il2cpp_class_get_type(rt_class)));
    void *prev = get_active();
    int n = 0;
    for (uintptr_t i = 0; rts && i < rts->length; i++) {
        void *rt = ((void **)rts->data)[i];
        char name[160];
        utf8_name(get_name(rt), name, sizeof name);
        if (!wanted(name)) continue;
        int w = rt_w(rt), h = rt_h(rt);
        if (w <= 0 || h <= 0 || w > 8192 || h > 8192) continue;
        Il2CppObject *tex = il2cpp_object_new(tex_class);
        if (!create(tex, w, h, 8 /* GraphicsFormat.R8G8B8A8_UNorm */, 0, NULL)) continue;
        set_active(rt);
        float rect[4] = {0, 0, (float)w, (float)h};
        read_px(tex, rect, 0, 0, false);
        Arr *px = get_px(tex, 0);             // Color32[], bottom row first
        if (px && px->length == (uintptr_t)w * h) {
            uint8_t *rgb = malloc((size_t)w * h * 3), *a = malloc((size_t)w * h);
            unsigned amin = 255, amax = 0, cmax = 0;
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    const uint8_t *s = px->data + ((size_t)(h - 1 - y) * w + x) * 4;
                    size_t d = (size_t)y * w + x;
                    memcpy(rgb + d * 3, s, 3); a[d] = s[3];
                    if (s[3] < amin) amin = s[3];
                    if (s[3] > amax) amax = s[3];
                    for (int c = 0; c < 3; c++) if (s[c] > cmax) cmax = s[c];
                }
            char path[1400];
            snprintf(path, sizeof path, "%s/f%d_%s.png", dir, frame, name);
            write_png(path, rgb, w, h, 3);
            snprintf(path, sizeof path, "%s/f%d_%s_a.png", dir, frame, name);
            write_png(path, a, w, h, 1);
            fprintf(stderr, "[rtdump] frame %d: '%s' %dx%d max rgb %u, alpha %u..%u\n", frame, name, w, h, cmax, amin, amax);
            free(rgb); free(a);
            n++;
        }
        if (destroy) destroy(tex, 0);
    }
    set_active(prev);
    fprintf(stderr, "[rtdump] frame %d: %d render textures saved to %s\n", frame, n, dir);
}

void wisps_rtdump_tick(int frame) {
    static int parsed, frames[64], nframes;
    static char dir[1024];
    if (!parsed) {
        parsed = 1;
        const char *env = getenv("WISPS_DUMP_RT");
        const char *sep = env ? strrchr(env, '@') : NULL;
        if (sep && (size_t)(sep - env) < sizeof dir) {
            memcpy(dir, env, sep - env);
            for (const char *q = sep + 1; *q && nframes < 64; q = strchr(q, ',') ? strchr(q, ',') + 1 : "")
                frames[nframes++] = atoi(q);
        }
    }
    for (int i = 0; i < nframes; i++)
        if (frames[i] == frame) dump_all(dir, frame);
}
