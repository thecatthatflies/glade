// Objective-C for an x86 image in an arm64 process (roadmap step 5, stage 4). dyld and the runtime
// would register the image's classes and unique its selectors at load; here that is done by hand
// from its metadata (the objc2 x86-64 layout):
// - selector references become registered selectors, message references ({imp, sel}, the old
//   objc_msgSend_fixup calls) get registered selectors too;
// - each class in __objc_classlist is made with the runtime's API (superclass first): ivars,
//   instance and class methods whose IMPs are reverse trampolines into the lifted methods (with
//   the method's type encoding for the arguments), protocols the runtime knows;
// - the image's ivar offset variables get the offsets the runtime chose, and class and super
//   references to the image's classes point at the new classes.
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "a64.h"

typedef struct { uint64_t isa, superclass, cache, vtable, data; } x_class;
typedef struct { uint32_t flags, instance_start, instance_size, reserved; uint64_t ivar_layout, name, methods, protocols, ivars, weak_layout, properties; } x_class_ro;
typedef struct { uint32_t entsize_flags, count; } x_list;
typedef struct { uint64_t name, types, imp; } x_method;
typedef struct { uint64_t offset, name, type; uint32_t alignment, size; } x_ivar;

static const x_image *img;
static int in_image(uint64_t p) { return p - img->base < img->size; }

typedef struct { uint64_t x86; Class cls; } made_t;
static made_t made[256];
static unsigned nmade;

static Class lookup_made(uint64_t p) {
    for (unsigned i = 0; i < nmade; i++) if (made[i].x86 == p) return made[i].cls;
    return Nil;
}

static void add_methods(Class cls, uint64_t list, const char *cname, int meta) {
    if (!list) return;
    const x_list *l = (const x_list *)(uintptr_t)list;
    const x_method *m = (const x_method *)(l + 1);
    for (uint32_t i = 0; i < l->count; i++) {
        const char *name = (const char *)(uintptr_t)m[i].name, *types = (const char *)(uintptr_t)m[i].types;
        SEL sel = sel_registerName(name);
        IMP imp = (IMP)a64_native_entry_typed(m[i].imp, types, meta ? "class method" : "method");
        if (!class_addMethod(cls, sel, imp, types)) class_replaceMethod(cls, sel, imp, types);
        (void)cname;
    }
}

static Class make_class(uint64_t xc);

static Class native_or_made(uint64_t p) {
    if (!p) return Nil;
    if (in_image(p)) return make_class(p);
    return (Class)(void *)(uintptr_t)p;    // bound to a native class
}

static Class make_class(uint64_t xc) {
    Class done = lookup_made(xc);
    if (done) return done;
    const x_class *c = (const x_class *)(uintptr_t)xc;
    const x_class_ro *ro = (const x_class_ro *)(uintptr_t)(c->data & ~7ull);
    const char *name = (const char *)(uintptr_t)ro->name;
    Class super = native_or_made(c->superclass);
    Class cls = objc_getClass(name);
    if (cls) {
        fprintf(stderr, "[objc] class %s exists natively: using that one\n", name);
    } else {
        cls = objc_allocateClassPair(super, name, 0);
        if (ro->ivars) {
            const x_list *l = (const x_list *)(uintptr_t)ro->ivars;
            const x_ivar *v = (const x_ivar *)(l + 1);
            for (uint32_t i = 0; i < l->count; i++)
                class_addIvar(cls, (const char *)(uintptr_t)v[i].name, v[i].size, (uint8_t)(v[i].alignment == ~0u ? 3 : v[i].alignment),
                              (const char *)(uintptr_t)v[i].type);
        }
        add_methods(cls, ro->methods, name, 0);
        const x_class *meta = (const x_class *)(uintptr_t)c->isa;
        if (in_image(c->isa)) {
            const x_class_ro *mro = (const x_class_ro *)(uintptr_t)(meta->data & ~7ull);
            add_methods(object_getClass((id)cls), mro->methods, name, 1);
        }
        if (ro->protocols) {
            const uint64_t *pl = (const uint64_t *)(uintptr_t)ro->protocols;
            for (uint64_t i = 0; i < pl[0]; i++) {
                const char *pname = (const char *)(uintptr_t)((const uint64_t *)(uintptr_t)pl[1 + i])[1];
                Protocol *proto = objc_getProtocol(pname);
                if (proto) class_addProtocol(cls, proto);
            }
        }
        objc_registerClassPair(cls);
    }
    // The image's ivar offset variables: what the runtime chose (lifted code reads them).
    if (ro->ivars) {
        const x_list *l = (const x_list *)(uintptr_t)ro->ivars;
        const x_ivar *v = (const x_ivar *)(l + 1);
        for (uint32_t i = 0; i < l->count; i++) {
            Ivar iv = class_getInstanceVariable(cls, (const char *)(uintptr_t)v[i].name);
            if (iv && v[i].offset) *(int64_t *)(uintptr_t)v[i].offset = (int64_t)ivar_getOffset(iv);   // `long` in the x86-64 ABI
        }
    }
    if (nmade + 2 <= sizeof made / sizeof *made) {
        made[nmade++] = (made_t){xc, cls};
        made[nmade++] = (made_t){c->isa, object_getClass((id)cls)};
    }
    return cls;
}

static int section(const x_image *im, const char *seg, const char *sect, uint64_t *lo, uint64_t *size);

void a64_objc_setup(const x_image *im) {
    img = im;
    uint64_t lo, n;
    unsigned sels = 0, msgs = 0, classes = 0, refs = 0;
    if (!section(im, "__DATA", "__objc_selrefs", &lo, &n))
        for (uint64_t a = lo; a < lo + n; a += 8, sels++)
            *(uint64_t *)(uintptr_t)a = (uint64_t)(uintptr_t)sel_registerName((const char *)(uintptr_t)*(uint64_t *)(uintptr_t)a);
    if (!section(im, "__DATA", "__objc_msgrefs", &lo, &n))
        for (uint64_t a = lo; a < lo + n; a += 16, msgs++)
            *(uint64_t *)(uintptr_t)(a + 8) = (uint64_t)(uintptr_t)sel_registerName((const char *)(uintptr_t)*(uint64_t *)(uintptr_t)(a + 8));
    if (!section(im, "__DATA", "__objc_classlist", &lo, &n))
        for (uint64_t a = lo; a < lo + n; a += 8, classes++) make_class(*(uint64_t *)(uintptr_t)a);
    const char *refsects[] = {"__objc_classrefs", "__objc_superrefs"};
    for (int k = 0; k < 2; k++)
        if (!section(im, "__DATA", refsects[k], &lo, &n))
            for (uint64_t a = lo; a < lo + n; a += 8) {
                Class cls = lookup_made(*(uint64_t *)(uintptr_t)a);
                if (cls) { *(uint64_t *)(uintptr_t)a = (uint64_t)(uintptr_t)(void *)cls; refs++; }
            }
    fprintf(stderr, "[objc] %u selectors, %u message refs, %u classes, %u class refs\n", sels, msgs, classes, refs);
}

// ---- sections of the mapped image (from its own load commands, mapped with __TEXT) -------------
#include <mach-o/loader.h>
static int section(const x_image *im, const char *seg, const char *sect, uint64_t *lo, uint64_t *size) {
    const struct mach_header_64 *mh = (const struct mach_header_64 *)(uintptr_t)(im->base + im->seg_addr[0]);
    const struct load_command *lc = (const struct load_command *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const char *)lc + lc->cmdsize)) {
        if (lc->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *sg = (const void *)lc;
        const struct section_64 *s = (const struct section_64 *)(sg + 1);
        for (uint32_t k = 0; k < sg->nsects; k++)
            if (!strncmp(s[k].segname, seg, 16) && !strncmp(s[k].sectname, sect, 16)) {
                *lo = im->base + s[k].addr;
                *size = s[k].size;
                return 0;
            }
    }
    return -1;
}
