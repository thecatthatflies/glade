// GLADE_MTL_TRACE=<frame>: log every Metal draw the player encodes during that frame, with the
// pipeline it uses (attachment formats, write masks, blending), the counts, the viewport and the
// scissor rectangle. Works by swapping method implementations on the device and render encoder
// classes the player actually gets, found by creating one of each at start-up.
// Debugging only; nothing here runs unless the variable is set.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile int tracing;          // set by glade_mtl_trace_frame for one frame
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// pipeline state -> short description
#define NPIPES 8192
static struct { void *key; char desc[160]; void *vfn, *ffn; } pipes[NPIPES];

static void remember(id state, MTLRenderPipelineDescriptor *d) {
    if (!state) return;
    char desc[160]; int n = 0;
    for (int i = 0; i < 4; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];
        if (c.pixelFormat == MTLPixelFormatInvalid) continue;
        n += snprintf(desc + n, sizeof desc - n, "c%d fmt %lu mask %lu%s", i, (unsigned long)c.pixelFormat, (unsigned long)c.writeMask,
                      c.blendingEnabled ? "" : " ");
        if (c.blendingEnabled)
            n += snprintf(desc + n, sizeof desc - n, " blend %lu/%lu ", (unsigned long)c.sourceRGBBlendFactor,
                          (unsigned long)c.destinationRGBBlendFactor);
        if (n >= (int)sizeof desc) break;
    }
    if (n < (int)sizeof desc)
        snprintf(desc + n, sizeof desc - n, "depth %lu attrs %d", (unsigned long)d.depthAttachmentPixelFormat,
                 d.vertexDescriptor ? (int)[d.vertexDescriptor.layouts[0] stride] : -1);
    pthread_mutex_lock(&lock);
    size_t h = ((uintptr_t)(__bridge void *)state >> 4) % NPIPES;
    for (size_t k = 0; k < NPIPES; k++, h = (h + 1) % NPIPES)
        if (!pipes[h].key || pipes[h].key == (__bridge void *)state) {
            pipes[h].key = (__bridge void *)state;
            snprintf(pipes[h].desc, sizeof pipes[h].desc, "%s", desc);
            pipes[h].vfn = (__bridge void *)d.vertexFunction;
            pipes[h].ffn = (__bridge void *)d.fragmentFunction;
            break;
        }
    pthread_mutex_unlock(&lock);
}

static const char *describe(void *state) {
    size_t h = ((uintptr_t)state >> 4) % NPIPES;
    for (size_t k = 0; k < NPIPES; k++, h = (h + 1) % NPIPES) {
        if (!pipes[h].key) return "?";
        if (pipes[h].key == state) return pipes[h].desc;
    }
    return "?";
}

static void *pipe_fn(void *state, int fragment) {
    size_t h = ((uintptr_t)state >> 4) % NPIPES;
    for (size_t k = 0; k < NPIPES; k++, h = (h + 1) % NPIPES) {
        if (!pipes[h].key) return NULL;
        if (pipes[h].key == state) return fragment ? pipes[h].ffn : pipes[h].vfn;
    }
    return NULL;
}

// ---- shader sources: library -> source, function -> library (GLADE_MTL_SOURCES=<dir>) ----------
static NSMutableDictionary *lib_source, *fn_library;
static NSMutableArray *keep;          // keeps functions alive so their addresses stay unique
typedef id (*new_lib_fn)(id, SEL, NSString *, MTLCompileOptions *, NSError **);
typedef id (*new_fn_fn)(id, SEL, NSString *);
static new_lib_fn real_new_lib;
static new_fn_fn real_new_fn;
static id my_new_fn(id self, SEL sel, NSString *name) {
    id f = real_new_fn(self, sel, name);
    if (f) @synchronized(keep) {
        [keep addObject:f];
        fn_library[[NSValue valueWithPointer:(__bridge void *)f]] = [NSValue valueWithPointer:(__bridge void *)self];
    }
    return f;
}
static id my_new_lib(id self, SEL sel, NSString *src, MTLCompileOptions *o, NSError **e) {
    id lib = real_new_lib(self, sel, src, o, e);
    if (!lib) return lib;
    @synchronized(keep) {
        [keep addObject:lib];
        lib_source[[NSValue valueWithPointer:(__bridge void *)lib]] = src;
        if (!real_new_fn) {
            Method m = class_getInstanceMethod(object_getClass(lib), @selector(newFunctionWithName:));
            real_new_fn = (new_fn_fn)method_setImplementation(m, (IMP)my_new_fn);
        }
    }
    return lib;
}
static NSString *source_of(void *fn) {
    if (!fn) return nil;
    @synchronized(keep) {
        NSValue *lib = fn_library[[NSValue valueWithPointer:fn]];
        return lib ? lib_source[lib] : nil;
    }
}
static void save_sources(void *state) {
    static NSMutableSet *saved;
    if (!saved) saved = [NSMutableSet new];
    const char *dir = getenv("GLADE_MTL_SOURCES");
    if (!dir) return;
    for (int f = 0; f < 2; f++) {
        void *fn = pipe_fn(state, f);
        NSString *src = source_of(fn);
        NSValue *key = [NSValue valueWithPointer:fn];
        if (!src || [saved containsObject:key]) { if (!src) fprintf(stderr, "[mtl]     no source for %s function\n", f ? "fragment" : "vertex"); continue; }
        [saved addObject:key];
        NSString *path = [NSString stringWithFormat:@"%s/%s_%p.metal", dir, f ? "frag" : "vert", fn];
        [src writeToFile:path atomically:NO encoding:NSUTF8StringEncoding error:nil];
        fprintf(stderr, "[mtl]     %s source -> %s\n", f ? "fragment" : "vertex", path.UTF8String);
    }
}

static __thread int bad_attr_pending;
static NSString *source_of(void *fn);
static void report_bad_pipeline(MTLRenderPipelineDescriptor *d) {
    if (!bad_attr_pending) return;
    bad_attr_pending = 0;
    NSString *src = source_of((__bridge void *)d.vertexFunction);
    const char *dir = getenv("GLADE_MTL_SOURCES") ? getenv("GLADE_MTL_SOURCES") : "/tmp";
    NSString *path = [NSString stringWithFormat:@"%s/badattr_vert_%p.metal", dir, (__bridge void *)d.vertexFunction];
    if (src) [src writeToFile:path atomically:NO encoding:NSUTF8StringEncoding error:nil];
    fprintf(stderr, "[mtl] pipeline with a skipped vertex attribute: vertex source %s\n", src ? path.UTF8String : "unknown");
    for (int k = 0; k < 8; k++)
        if (d.vertexDescriptor.layouts[k].stride) fprintf(stderr, "[mtl]   layout %d stride %lu\n", k, (unsigned long)d.vertexDescriptor.layouts[k].stride);
    for (int k = 0; k < 31; k++)
        if (d.vertexDescriptor.attributes[k].format)
            fprintf(stderr, "[mtl]   attribute %d format %lu buffer %lu offset %lu\n", k, (unsigned long)d.vertexDescriptor.attributes[k].format,
                    (unsigned long)d.vertexDescriptor.attributes[k].bufferIndex, (unsigned long)d.vertexDescriptor.attributes[k].offset);
}

// ---- device: remember pipeline descriptions ---------------------------------------------------
typedef id (*new_pipe1_fn)(id, SEL, MTLRenderPipelineDescriptor *, NSError **);
typedef id (*new_pipe2_fn)(id, SEL, MTLRenderPipelineDescriptor *, MTLPipelineOption, MTLAutoreleasedRenderPipelineReflection *,
                           NSError **);
static new_pipe1_fn real_new_pipe1;
static new_pipe2_fn real_new_pipe2;
static id my_new_pipe1(id self, SEL sel, MTLRenderPipelineDescriptor *d, NSError **e) {
    report_bad_pipeline(d);
    id s = real_new_pipe1(self, sel, d, e);
    remember(s, d);
    return s;
}
static id my_new_pipe2(id self, SEL sel, MTLRenderPipelineDescriptor *d, MTLPipelineOption o,
                       MTLAutoreleasedRenderPipelineReflection *r, NSError **e) {
    report_bad_pipeline(d);
    id s = real_new_pipe2(self, sel, d, o, r, e);
    remember(s, d);
    return s;
}

// depth-stencil state -> description
static struct { void *key; char desc[48]; } dss[1024];
typedef id (*new_dss_fn)(id, SEL, MTLDepthStencilDescriptor *);
static new_dss_fn real_new_dss;
static id my_new_dss(id self, SEL sel, MTLDepthStencilDescriptor *d) {
    id s = real_new_dss(self, sel, d);
    pthread_mutex_lock(&lock);
    for (int i = 0; i < 1024; i++)
        if (!dss[i].key || dss[i].key == (__bridge void *)s) {
            dss[i].key = (__bridge void *)s;
            snprintf(dss[i].desc, sizeof dss[i].desc, "ztest %lu zwrite %d stencil %lu", (unsigned long)d.depthCompareFunction,
                     d.depthWriteEnabled, (unsigned long)d.frontFaceStencil.stencilCompareFunction);
            break;
        }
    pthread_mutex_unlock(&lock);
    return s;
}
static const char *describe_dss(void *s) {
    for (int i = 0; i < 1024 && dss[i].key; i++) if (dss[i].key == s) return dss[i].desc;
    return "ds ?";
}

// ---- encoder: state and draws ------------------------------------------------------------------
static __thread void *cur_pipe;
static __thread MTLViewport cur_vp;
static __thread MTLScissorRect cur_sc;
static __thread int have_sc;
static __thread void *cur_dss;
static __thread NSUInteger cur_cull;
typedef void (*set_dss_fn)(id, SEL, id);
typedef void (*set_cull_fn)(id, SEL, MTLCullMode);
static set_dss_fn real_set_dss;
static set_cull_fn real_set_cull;
static id<MTLDepthStencilState> always_dss;     // GLADE_MTL_NO_DEPTHTEST: debugging, every depth test passes
static void my_set_dss(id self, SEL sel, id d) {
    cur_dss = (__bridge void *)d;
    if (always_dss && d && !strstr(describe_dss((__bridge void *)d), "ztest 7")) d = always_dss;
    real_set_dss(self, sel, d);
}
static void my_set_cull(id self, SEL sel, MTLCullMode m) { cur_cull = m; real_set_cull(self, sel, m); }

typedef void (*set_pipe_fn)(id, SEL, id);
typedef void (*set_vp_fn)(id, SEL, MTLViewport);
typedef void (*set_sc_fn)(id, SEL, MTLScissorRect);
static set_pipe_fn real_set_pipe;
static set_vp_fn real_set_vp;
static set_sc_fn real_set_sc;
static void my_set_pipe(id self, SEL sel, id p) { cur_pipe = (__bridge void *)p; real_set_pipe(self, sel, p); }
static void my_set_vp(id self, SEL sel, MTLViewport v) { cur_vp = v; real_set_vp(self, sel, v); }
static void my_set_sc(id self, SEL sel, MTLScissorRect r) { cur_sc = r; have_sc = 1; real_set_sc(self, sel, r); }

// what is bound at fragment/vertex buffer slots 0..7 (contents pointer, or a copy of setBytes data)
typedef struct { const uint8_t *p; size_t len; uint8_t copy[512]; } slot;
static __thread slot fslots[8], vslots[8];
static void bind_buffer(slot *sl, id<MTLBuffer> b, NSUInteger off, NSUInteger i) {
    if (i >= 8) return;
    sl[i].p = b && b.storageMode != MTLStorageModePrivate ? (const uint8_t *)b.contents + off : NULL;
    sl[i].len = b ? b.length - off : 0;
}
static void bind_bytes(slot *sl, const void *bytes, NSUInteger len, NSUInteger i) {
    if (i >= 8) return;
    size_t n = len < sizeof sl[i].copy ? len : sizeof sl[i].copy;
    memcpy(sl[i].copy, bytes, n);
    sl[i].p = sl[i].copy; sl[i].len = n;
}
typedef void (*set_buf_fn)(id, SEL, id, NSUInteger, NSUInteger);
typedef void (*set_bytes_fn)(id, SEL, const void *, NSUInteger, NSUInteger);
typedef void (*set_off_fn)(id, SEL, NSUInteger, NSUInteger);
static set_buf_fn real_fbuf, real_vbuf;
static set_bytes_fn real_fbytes, real_vbytes;
static set_off_fn real_foff, real_voff;
static __thread __unsafe_unretained id fbufs[8], vbufs[8];   // the encoder keeps them alive
static void my_fbuf(id s, SEL c, id b, NSUInteger o, NSUInteger i) { if (i < 8) fbufs[i] = b; bind_buffer(fslots, b, o, i); real_fbuf(s, c, b, o, i); }
static void my_vbuf(id s, SEL c, id b, NSUInteger o, NSUInteger i) { if (i < 8) vbufs[i] = b; bind_buffer(vslots, b, o, i); real_vbuf(s, c, b, o, i); }
static void my_fbytes(id s, SEL c, const void *p, NSUInteger l, NSUInteger i) { bind_bytes(fslots, p, l, i); real_fbytes(s, c, p, l, i); }
static void my_vbytes(id s, SEL c, const void *p, NSUInteger l, NSUInteger i) { bind_bytes(vslots, p, l, i); real_vbytes(s, c, p, l, i); }
static void my_foff(id s, SEL c, NSUInteger o, NSUInteger i) { if (i < 8) bind_buffer(fslots, fbufs[i], o, i); real_foff(s, c, o, i); }
static void my_voff(id s, SEL c, NSUInteger o, NSUInteger i) { if (i < 8) bind_buffer(vslots, vbufs[i], o, i); real_voff(s, c, o, i); }

typedef void (*set_bufs_fn)(id, SEL, const id __unsafe_unretained *, const NSUInteger *, NSRange);
static set_bufs_fn real_fbufs, real_vbufs;
static void my_fbufs(id s, SEL c, const id __unsafe_unretained *b, const NSUInteger *o, NSRange r) {
    for (NSUInteger k = 0; k < r.length; k++) { NSUInteger i = r.location + k; if (i < 8) fbufs[i] = b[k]; bind_buffer(fslots, b[k], o[k], i); }
    real_fbufs(s, c, b, o, r);
}
static void my_vbufs(id s, SEL c, const id __unsafe_unretained *b, const NSUInteger *o, NSRange r) {
    for (NSUInteger k = 0; k < r.length; k++) { NSUInteger i = r.location + k; if (i < 8) vbufs[i] = b[k]; bind_buffer(vslots, b[k], o[k], i); }
    real_vbufs(s, c, b, o, r);
}

static __thread __unsafe_unretained id<MTLTexture> ftex[16];
typedef void (*set_tex_fn)(id, SEL, id, NSUInteger);
typedef void (*set_texs_fn)(id, SEL, const id __unsafe_unretained *, NSRange);
static set_tex_fn real_ftex;
static set_texs_fn real_ftexs;
static id<MTLTexture> neutral_rg16f;     // GLADE_MTL_NEUTRAL_1X1: debugging, 1x1 RG16Float textures read (0.5, 0.5)
static void my_ftex(id s, SEL c, id t, NSUInteger i) { if (i < 16) ftex[i] = t; real_ftex(s, c, t, i); }
static void my_ftexs(id s, SEL c, const id __unsafe_unretained *t, NSRange r) {
    for (NSUInteger k = 0; k < r.length; k++) if (r.location + k < 16) ftex[r.location + k] = t[k];
    real_ftexs(s, c, t, r);
}
static __thread void *fsmp[16];
typedef void (*set_smp_fn)(id, SEL, id, NSUInteger);
typedef void (*set_smps_fn)(id, SEL, const id __unsafe_unretained *, NSRange);
static set_smp_fn real_fsmp;
static set_smps_fn real_fsmps;
static void my_fsmp(id s, SEL c, id t, NSUInteger i) { if (i < 16) fsmp[i] = (__bridge void *)t; real_fsmp(s, c, t, i); }
static void my_fsmps(id s, SEL c, const id __unsafe_unretained *t, NSRange r) {
    for (NSUInteger k = 0; k < r.length; k++) if (r.location + k < 16) fsmp[r.location + k] = (__bridge void *)t[k];
    real_fsmps(s, c, t, r);
}
static void dump_textures(void) {
    fprintf(stderr, "[mtl]     fragment samplers:");
    for (int i = 0; i < 16; i++) if (fsmp[i]) fprintf(stderr, " %d", i);
    fprintf(stderr, "\n");
    for (int i = 0; i < 16; i++) {
        id<MTLTexture> t = ftex[i];
        if (!t) continue;
        fprintf(stderr, "[mtl]     fragment texture %d: %lux%lu fmt %lu type %lu %s\n", i, (unsigned long)t.width, (unsigned long)t.height,
                (unsigned long)t.pixelFormat, (unsigned long)t.textureType, t.label ? t.label.UTF8String : "");
    }
}

static void dump_slots(const char *stage, slot *sl) {
    for (int i = 0; i < 8; i++) {
        if (!sl[i].p) continue;
        size_t lim = getenv("GLADE_MTL_FLOATS") ? (size_t)atoi(getenv("GLADE_MTL_FLOATS")) : 24;
        size_t n = sl[i].len / 4 < lim ? sl[i].len / 4 : lim;
        fprintf(stderr, "[mtl]     %s buffer %d (%zu bytes):", stage, i, sl[i].len);
        for (size_t k = 0; k < n; k++) fprintf(stderr, " %g", ((const float *)sl[i].p)[k]);
        fprintf(stderr, "\n");
    }
}

static const char *describe(void *state);
// Before a draw: the final post pass (full-size RG11B10 target, no blending) gets the neutral
// texture in slot 0 if a 1x1 RG16Float is bound there.
static void fixup(id enc) {
    id<MTLTexture> t = ftex[0];
    if (!neutral_rg16f || !t || t.width != 1 || t.height != 1 || t.pixelFormat != MTLPixelFormatRG16Float) return;
    if (!strcmp(describe(cur_pipe), "c0 fmt 92 mask 15 depth 0 attrs 0") && (int)cur_vp.width >= 1280)
        real_ftex(enc, @selector(setFragmentTexture:atIndex:), neutral_rg16f, 0);
}

static void log_draw(const char *kind, unsigned long count, unsigned long inst) {
    if (!tracing) return;
    char sc[64] = "none";
    if (have_sc) snprintf(sc, sizeof sc, "%lu,%lu %lux%lu", (unsigned long)cur_sc.x, (unsigned long)cur_sc.y,
                          (unsigned long)cur_sc.width, (unsigned long)cur_sc.height);
    fprintf(stderr, "[mtl] %s %lu x%lu vp %.0f,%.0f %.0fx%.0f z %.2f..%.2f sc %s cull %lu %s | %s\n", kind, count, inst, cur_vp.originX,
            cur_vp.originY, cur_vp.width, cur_vp.height, cur_vp.znear, cur_vp.zfar, sc, (unsigned long)cur_cull, describe_dss(cur_dss),
            describe(cur_pipe));
    if (getenv("GLADE_MTL_BUFFERS") && strstr(describe(cur_pipe), getenv("GLADE_MTL_BUFFERS")) &&
        (int)count == (getenv("GLADE_MTL_COUNT") ? atoi(getenv("GLADE_MTL_COUNT")) : 6) &&
        (!getenv("GLADE_MTL_WIDTH") || (int)cur_vp.width == atoi(getenv("GLADE_MTL_WIDTH")))) {
        dump_slots("vertex", vslots);
        dump_slots("fragment", fslots);
        dump_textures();
        save_sources(cur_pipe);
    }
}

typedef void (*draw3_fn)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger);
typedef void (*draw4_fn)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger);
typedef void (*draw5_fn)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger, NSUInteger);
typedef void (*idx5_fn)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger);
typedef void (*idx6_fn)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger, NSUInteger);
typedef void (*idx8_fn)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger, NSUInteger, NSInteger, NSUInteger);
static draw3_fn real_draw3; static draw4_fn real_draw4; static draw5_fn real_draw5;
static idx5_fn real_idx5; static idx6_fn real_idx6; static idx8_fn real_idx8;
static void my_draw3(id s, SEL c, MTLPrimitiveType t, NSUInteger a, NSUInteger n) { fixup(s); log_draw("draw", n, 1); real_draw3(s, c, t, a, n); }
static void my_draw4(id s, SEL c, MTLPrimitiveType t, NSUInteger a, NSUInteger n, NSUInteger i) { fixup(s); log_draw("draw", n, i); real_draw4(s, c, t, a, n, i);
}
static void my_draw5(id s, SEL c, MTLPrimitiveType t, NSUInteger a, NSUInteger n, NSUInteger i, NSUInteger b) { fixup(s); log_draw("draw", n, i); real_draw5(s, c, t, a, n, i, b);
}
static void my_idx5(id s, SEL c, MTLPrimitiveType t, NSUInteger n, MTLIndexType it, id ib, NSUInteger o) { fixup(s); log_draw("indexed", n, 1); real_idx5(s, c, t, n, it, ib, o);
}
static void my_idx6(id s, SEL c, MTLPrimitiveType t, NSUInteger n, MTLIndexType it, id ib, NSUInteger o, NSUInteger i) { fixup(s); log_draw("indexed", n, i); real_idx6(s, c, t, n, it, ib, o, i);
}
static void my_idx8(id s, SEL c, MTLPrimitiveType t, NSUInteger n, MTLIndexType it, id ib, NSUInteger o, NSUInteger i, NSInteger bv,
                    NSUInteger bi) { fixup(s); log_draw("indexed", n, i); real_idx8(s, c, t, n, it, ib, o, i, bv, bi);
}

// render passes: attachments with load/store actions
typedef id (*new_enc_fn)(id, SEL, MTLRenderPassDescriptor *);
static new_enc_fn real_new_enc;
static id my_new_enc(id self, SEL sel, MTLRenderPassDescriptor *rp) {
    if (tracing) {
        fprintf(stderr, "[mtl] pass:");
        for (int i = 0; i < 4; i++) {
            MTLRenderPassColorAttachmentDescriptor *c = rp.colorAttachments[i];
            if (!c.texture) continue;
            fprintf(stderr, " c%d '%s' %lux%lu load %lu store %lu", i, c.texture.label ? c.texture.label.UTF8String : "", (unsigned long)c.texture.width,
                    (unsigned long)c.texture.height, (unsigned long)c.loadAction, (unsigned long)c.storeAction);
        }
        if (rp.depthAttachment.texture)
            fprintf(stderr, " depth load %lu store %lu", (unsigned long)rp.depthAttachment.loadAction, (unsigned long)rp.depthAttachment.storeAction);
        fprintf(stderr, "\n");
    }
    return real_new_enc(self, sel, rp);
}

// vertex descriptor attributes: an index past the end asserts inside Metal; log who did it, skip it
#include <execinfo.h>
#include <dlfcn.h>
typedef void (*set_attr_fn)(id, SEL, id, NSUInteger);
static set_attr_fn real_set_attr;
static void my_set_attr(id self, SEL sel, id obj, NSUInteger i) {
    if (i >= 31) {
        bad_attr_pending = 1;
        void *bt[12];
        int n = backtrace(bt, 12);
        fprintf(stderr, "[mtl] vertex attribute index %ld skipped; callers:", (long)i);
        for (int k = 1; k < n; k++) {
            Dl_info info;
            if (dladdr(bt[k], &info) && info.dli_fname) {
                const char *base = strrchr(info.dli_fname, '/');
                fprintf(stderr, " %s+%#lx", base ? base + 1 : info.dli_fname, (unsigned long)((uintptr_t)bt[k] - (uintptr_t)info.dli_fbase));
            } else fprintf(stderr, " %p", bt[k]);
        }
        fprintf(stderr, "\n");
        return;
    }
    real_set_attr(self, sel, obj, i);
}

static void swap(Class k, SEL sel, IMP mine, void **real) {
    Method m = class_getInstanceMethod(k, sel);
    if (!m) { fprintf(stderr, "[mtl] %s has no %s\n", class_getName(k), sel_getName(sel)); return; }
    *real = (void *)method_setImplementation(m, mine);
}

void glade_mtl_trace_frame(int on) { tracing = on; }

__attribute__((constructor)) static void install(void) {
    if (!getenv("GLADE_MTL_TRACE")) return;
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return;
        Class dk = object_getClass(dev);
        swap(dk, @selector(newRenderPipelineStateWithDescriptor:error:), (IMP)my_new_pipe1, (void **)&real_new_pipe1);
        swap(dk, @selector(newRenderPipelineStateWithDescriptor:options:reflection:error:), (IMP)my_new_pipe2, (void **)&real_new_pipe2);
        swap(dk, @selector(newDepthStencilStateWithDescriptor:), (IMP)my_new_dss, (void **)&real_new_dss);
        lib_source = [NSMutableDictionary new]; fn_library = [NSMutableDictionary new]; keep = [NSMutableArray new];
        swap(dk, @selector(newLibraryWithSource:options:error:), (IMP)my_new_lib, (void **)&real_new_lib);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        Class ek = object_getClass(enc);
        swap(object_getClass(cb), @selector(renderCommandEncoderWithDescriptor:), (IMP)my_new_enc, (void **)&real_new_enc);
        [enc endEncoding];
        swap(ek, @selector(setRenderPipelineState:), (IMP)my_set_pipe, (void **)&real_set_pipe);
        swap(ek, @selector(setViewport:), (IMP)my_set_vp, (void **)&real_set_vp);
        swap(ek, @selector(setScissorRect:), (IMP)my_set_sc, (void **)&real_set_sc);
        swap(ek, @selector(setDepthStencilState:), (IMP)my_set_dss, (void **)&real_set_dss);
        swap(ek, @selector(setFragmentBuffer:offset:atIndex:), (IMP)my_fbuf, (void **)&real_fbuf);
        swap(ek, @selector(setVertexBuffer:offset:atIndex:), (IMP)my_vbuf, (void **)&real_vbuf);
        swap(ek, @selector(setFragmentBytes:length:atIndex:), (IMP)my_fbytes, (void **)&real_fbytes);
        swap(ek, @selector(setVertexBytes:length:atIndex:), (IMP)my_vbytes, (void **)&real_vbytes);
        swap(ek, @selector(setFragmentBufferOffset:atIndex:), (IMP)my_foff, (void **)&real_foff);
        swap(ek, @selector(setFragmentBuffers:offsets:withRange:), (IMP)my_fbufs, (void **)&real_fbufs);
        swap(ek, @selector(setFragmentTexture:atIndex:), (IMP)my_ftex, (void **)&real_ftex);
        swap(ek, @selector(setFragmentSamplerState:atIndex:), (IMP)my_fsmp, (void **)&real_fsmp);
        swap(ek, @selector(setFragmentSamplerStates:withRange:), (IMP)my_fsmps, (void **)&real_fsmps);
        swap(ek, @selector(setFragmentTextures:withRange:), (IMP)my_ftexs, (void **)&real_ftexs);
        swap(ek, @selector(setVertexBuffers:offsets:withRange:), (IMP)my_vbufs, (void **)&real_vbufs);
        swap(ek, @selector(setVertexBufferOffset:atIndex:), (IMP)my_voff, (void **)&real_voff);
        swap(ek, @selector(setCullMode:), (IMP)my_set_cull, (void **)&real_set_cull);
        swap(ek, @selector(drawPrimitives:vertexStart:vertexCount:), (IMP)my_draw3, (void **)&real_draw3);
        swap(ek, @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:), (IMP)my_draw4, (void **)&real_draw4);
        swap(ek, @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:), (IMP)my_draw5, (void **)&real_draw5);
        swap(ek, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:), (IMP)my_idx5, (void **)&real_idx5);
        swap(ek, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:), (IMP)my_idx6,
             (void **)&real_idx6);
        swap(ek, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:),
             (IMP)my_idx8, (void **)&real_idx8);
        if (getenv("GLADE_MTL_NO_DEPTHTEST")) {
            MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
            dd.depthCompareFunction = MTLCompareFunctionAlways;
            dd.depthWriteEnabled = NO;
            always_dss = [dev newDepthStencilStateWithDescriptor:dd];
        }
        if (getenv("GLADE_MTL_NEUTRAL_1X1")) {
            MTLTextureDescriptor *nd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Float width:1 height:1
                                                                                      mipmapped:NO];
            neutral_rg16f = [dev newTextureWithDescriptor:nd];
            uint16_t half_05[2] = {0x3800, 0x3800};
            [neutral_rg16f replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:half_05 bytesPerRow:4];
        }
        Class ak = objc_getClass("MTLVertexAttributeDescriptorArrayInternal");
        if (ak) swap(ak, @selector(setObject:atIndexedSubscript:), (IMP)my_set_attr, (void **)&real_set_attr);
        fprintf(stderr, "[mtl] tracing draws on %s / %s\n", class_getName(dk), class_getName(ek));
    }
}
