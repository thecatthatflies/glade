// GLADE_WATCH: print game state (managed fields) while the game runs, to see what it waits for.
//
//   GLADE_WATCH="<entry>,<entry>,..."   GLADE_WATCH_EVERY=<frames> (default 600)
//   entry:  Class:staticField[.field...]   a static field, then fields of the objects it points to
//           @Class.field[.field...]        fields of the first live object of a UnityEngine.Object
//           @Ns.Class:field[.field...]     the same for a class in a namespace
//           @*Class.field / @*Ns.Class:field   every live object of the type, one line each, by name
//                                          type (found with Object.FindObjectsOfType)
//           float:Time::get_deltaTime      a no-argument engine getter returning float
//   A field may be indexed: Actions[3] (List<T> or array element); $name prints a Unity object's name, $class its class,
//   $pos a Component's world position.
//   Class may carry a namespace ("Grdk.Wrapper"). Values print by type: bools, integers (enums
//   too), floats, strings, object pointers with their class name.
// Called once a frame on the main thread (moon_icalls.c's per-frame hook).
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bridge.h"

void *bridge_mac_icall(const char *name);   // callbacks.c

Il2CppDomain *il2cpp_domain_get(void);
const Il2CppAssembly **il2cpp_domain_get_assemblies(const Il2CppDomain *domain, size_t *size);
const Il2CppImage *il2cpp_assembly_get_image(const Il2CppAssembly *assembly);
Il2CppClass *il2cpp_class_from_name(const Il2CppImage *image, const char *namespaze, const char *name);
FieldInfo *il2cpp_class_get_field_from_name(Il2CppClass *klass, const char *name);
size_t il2cpp_field_get_offset(FieldInfo *field);
const Il2CppType *il2cpp_field_get_type(FieldInfo *field);
void il2cpp_field_static_get_value(FieldInfo *field, void *value);
int il2cpp_type_get_type(const Il2CppType *type);
Il2CppClass *il2cpp_object_get_class(Il2CppObject *obj);
const Il2CppType *il2cpp_class_get_type(Il2CppClass *klass);
Il2CppObject *il2cpp_type_get_object(const Il2CppType *type);
const char *il2cpp_class_get_name(Il2CppClass *klass);

static Il2CppClass *find_class(const char *qualified) {
    char ns[256] = "", name[256];
    const char *dot = strrchr(qualified, '.');
    if (dot) { snprintf(ns, sizeof ns, "%.*s", (int)(dot - qualified), qualified); snprintf(name, sizeof name, "%s", dot + 1); }
    else snprintf(name, sizeof name, "%s", qualified);
    size_t n = 0;
    const Il2CppAssembly **as = il2cpp_domain_get_assemblies(il2cpp_domain_get(), &n);
    for (size_t i = 0; i < n; i++) {
        Il2CppClass *k = il2cpp_class_from_name(il2cpp_assembly_get_image(as[i]), ns, name);
        if (k) return k;
    }
    return NULL;
}

// The UnityEngine.Object name of o, or "?".
static const char *object_name(Il2CppObject *o, char *out, size_t n) {
    static void *(*get_name)(void *);
    if (!get_name) get_name = (void *(*)(void *))bridge_mac_icall("UnityEngine.Object::GetName");
    const uint8_t *s = get_name && o ? get_name(o) : NULL;
    if (!s) { snprintf(out, n, "?"); return out; }
    int len = *(const int32_t *)(s + 16); const uint16_t *c = (const uint16_t *)(s + 20);
    size_t k = 0;
    for (int i = 0; i < len && k + 1 < n; i++) out[k++] = c[i] < 128 ? (char)c[i] : '?';
    out[k] = 0;
    return out;
}

// Format the value at p of the given IL2CPP type into out.
static void format(const Il2CppType *t, const uint8_t *p, char *out, size_t n) {
    switch (il2cpp_type_get_type(t)) {
    case 0x02: snprintf(out, n, "%s", *p ? "true" : "false"); break;                // bool
    case 0x04: case 0x05: snprintf(out, n, "%d", *(const int8_t *)p); break;
    case 0x06: case 0x07: snprintf(out, n, "%d", *(const int16_t *)p); break;
    case 0x08: case 0x11: snprintf(out, n, "%d", *(const int32_t *)p); break;      // int, enum/struct head
    case 0x09: snprintf(out, n, "%u", *(const uint32_t *)p); break;
    case 0x0A: case 0x0B: snprintf(out, n, "%lld", *(const long long *)p); break;
    case 0x0C: snprintf(out, n, "%g", *(const float *)p); break;
    case 0x0D: snprintf(out, n, "%g", *(const double *)p); break;
    case 0x0E: {                                                                    // string
        const uint8_t *s = *(uint8_t *const *)p;
        if (!s) { snprintf(out, n, "null"); break; }
        int len = *(const int32_t *)(s + 16); const uint16_t *c = (const uint16_t *)(s + 20);
        size_t k = 0; out[k++] = '"';
        for (int i = 0; i < len && k + 2 < n; i++) out[k++] = c[i] < 128 ? (char)c[i] : '?';
        out[k++] = '"'; out[k] = 0;
        break;
    }
    default: {
        Il2CppObject *o = *(Il2CppObject *const *)p;
        if (!o) snprintf(out, n, "null");
        else snprintf(out, n, "%p (%s)", (void *)o, il2cpp_class_get_name(il2cpp_object_get_class(o)));
    }
    }
}

// Follow "a.b.c" from an object and print the last field.
static void follow(Il2CppObject *obj, const char *path, char *out, size_t n) {
    char buf[512]; snprintf(buf, sizeof buf, "%s", path);
    char *parts[16]; int np = 0, save_n;
    char *save = NULL;
    for (char *f = strtok_r(buf, ".", &save); f && np < 16; f = strtok_r(NULL, ".", &save)) parts[np++] = f;
    (void)save_n;
    for (int i = 0; i < np; i++) {
        if (!obj) { snprintf(out, n, "null before .%s", parts[i]); return; }
        if (!strcmp(parts[i], "$name")) { object_name(obj, out, n); return; }   // the object's Unity name
        if (!strcmp(parts[i], "$pos")) {                 // a Component's world position
            void *(*get_tr)(void *) = bridge_mac_icall("UnityEngine.Component::get_transform");
            void (*get_pos)(void *, float *) = bridge_mac_icall("UnityEngine.Transform::get_position_Injected");
            float v[3] = {0};
            void *t = get_tr ? get_tr(obj) : NULL;
            if (t && get_pos) get_pos(t, v);
            snprintf(out, n, "(%.2f %.2f %.2f)", v[0], v[1], v[2]);
            return;
        }
        if (!strcmp(parts[i], "$class")) { snprintf(out, n, "%s", il2cpp_class_get_name(il2cpp_object_get_class(obj))); return; }
        int index = -1;                      // "field[n]": element n of a List<T> or array field
        char *br = strchr(parts[i], '[');
        if (br) { index = atoi(br + 1); *br = 0; }
        Il2CppClass *k = il2cpp_object_get_class(obj);
        FieldInfo *fi = il2cpp_class_get_field_from_name(k, parts[i]);
        if (fi && index >= 0) {
            uint8_t *coll = *(uint8_t **)((uint8_t *)obj + il2cpp_field_get_offset(fi));
            if (!coll) { snprintf(out, n, "null %s", parts[i]); return; }
            FieldInfo *items = il2cpp_class_get_field_from_name(il2cpp_object_get_class((Il2CppObject *)coll), "_items");
            uint8_t *arr = items ? *(uint8_t **)(coll + il2cpp_field_get_offset(items)) : coll;   // List<T> or T[]
            size_t len = arr ? *(size_t *)(arr + 24) : 0;
            if ((size_t)index >= len) { snprintf(out, n, "%s[%d] out of range (%zu)", parts[i], index, len); return; }
            obj = *(Il2CppObject **)(arr + 32 + 8 * (size_t)index);
            if (i == np - 1) {
                snprintf(out, n, "%p (%s)", (void *)obj, obj ? il2cpp_class_get_name(il2cpp_object_get_class(obj)) : "null");
                return;
            }
            continue;
        }
        if (!fi) { snprintf(out, n, "no field %s on %s", parts[i], il2cpp_class_get_name(k)); return; }
        const uint8_t *p = (const uint8_t *)obj + il2cpp_field_get_offset(fi);
        if (i == np - 1) { format(il2cpp_field_get_type(fi), p, out, n); return; }
        obj = *(Il2CppObject *const *)p;
    }
    snprintf(out, n, "%p", (void *)obj);
}

static void watch_entry(const char *e, char *out, size_t n) {
    if (!strncmp(e, "float:", 6)) {                         // a no-argument engine getter returning float
        char name[256]; snprintf(name, sizeof name, "UnityEngine.%s", e + 6);
        float (*get)(void) = (float (*)(void))bridge_mac_icall(name);
        if (get) snprintf(out, n, "%g", get()); else snprintf(out, n, "no icall %s", name);
        return;
    }
    if (e[0] == '@') {                                     // first (or every) live object of a type
        // "@Class.field..." or, for a namespaced class, "@Ns.Class:field..."
        bool all = e[1] == '*';
        const char *c0 = e + 1 + all;
        char cls[256]; const char *colon = strchr(c0, ':');
        const char *dot = colon ? colon : strchr(c0, '.');
        snprintf(cls, sizeof cls, "%.*s", dot ? (int)(dot - c0) : (int)strlen(c0), c0);
        Il2CppClass *k = find_class(cls);
        if (!k) { snprintf(out, n, "no class %s", cls); return; }
        void *(*find)(void *) = (void *(*)(void *))bridge_mac_icall("UnityEngine.Object::FindObjectsOfType");
        uint8_t *arr = find ? find(il2cpp_type_get_object(il2cpp_class_get_type(k))) : NULL;
        size_t len = arr ? *(size_t *)(arr + 24) : 0;
        if (!len) { snprintf(out, n, "no live %s", cls); return; }
        Il2CppObject *obj = *(Il2CppObject **)(arr + 32);
        if (!dot) { snprintf(out, n, "%zu live, first %p", len, (void *)obj); return; }
        if (!all) { follow(obj, dot + 1, out, n); return; }
        size_t w = (size_t)snprintf(out, n, "%zu live", len);
        for (size_t i = 0; i < len && w + 64 < n; i++) {
            char v[256], nm[96];
            Il2CppObject *o = *(Il2CppObject **)(arr + 32 + 8 * i);
            follow(o, dot + 1, v, sizeof v);
            w += (size_t)snprintf(out + w, n - w, "\n    %s: %s", object_name(o, nm, sizeof nm), v);
        }
        return;
    }
    const char *colon = strchr(e, ':');
    if (!colon) { snprintf(out, n, "bad entry"); return; }
    char cls[256]; snprintf(cls, sizeof cls, "%.*s", (int)(colon - e), e);
    Il2CppClass *k = find_class(cls);
    if (!k) { snprintf(out, n, "no class %s", cls); return; }
    char field[256]; const char *dot = strchr(colon + 1, '.');
    snprintf(field, sizeof field, "%.*s", dot ? (int)(dot - colon - 1) : (int)strlen(colon + 1), colon + 1);
    FieldInfo *fi = il2cpp_class_get_field_from_name(k, field);
    if (!fi) { snprintf(out, n, "no static %s", field); return; }
    uint8_t v[64] = {0};
    il2cpp_field_static_get_value(fi, v);
    if (!dot) { format(il2cpp_field_get_type(fi), v, out, n); return; }
    follow(*(Il2CppObject **)v, dot + 1, out, n);
}

// GLADE_INVOKE="<frame>:<Class>:<staticField>[.field...]:<Method>[=<arg>][;...]": debugging, call a
// method on the object reached, at that frame (e.g. a save, or a settings setter). The optional
// argument is an int (also bools and enums), a float ("0.5") or a Vector2 ("1920,1080").
Il2CppObject *il2cpp_runtime_invoke(const MethodInfo *method, void *obj, void **params, Il2CppException **exc);
const MethodInfo *il2cpp_class_get_method_from_name(Il2CppClass *klass, const char *name, int argsCount);
static void invoke_one(int frame, char *buf) {
    char *method = strrchr(buf, ':');
    if (!method) return;
    *method++ = 0;
    char *arg = strchr(method, '=');
    if (arg) *arg++ = 0;
    char *colon = strchr(buf, ':');
    if (!colon) return;
    *colon = 0;
    Il2CppClass *k = find_class(buf);
    if (!k) { fprintf(stderr, "[invoke] no class %s\n", buf); return; }
    char *save = NULL, *f = strtok_r(colon + 1, ".", &save);
    FieldInfo *fi = f ? il2cpp_class_get_field_from_name(k, f) : NULL;
    if (!fi) { fprintf(stderr, "[invoke] no static %s\n", f ? f : ""); return; }
    Il2CppObject *obj = NULL;
    il2cpp_field_static_get_value(fi, &obj);
    for (f = strtok_r(NULL, ".", &save); f && obj; f = strtok_r(NULL, ".", &save)) {
        FieldInfo *g = il2cpp_class_get_field_from_name(il2cpp_object_get_class(obj), f);
        obj = g ? *(Il2CppObject **)((uint8_t *)obj + il2cpp_field_get_offset(g)) : NULL;
    }
    if (!obj) { fprintf(stderr, "[invoke] null object\n"); return; }
    const MethodInfo *m = il2cpp_class_get_method_from_name(il2cpp_object_get_class(obj), method, arg ? 1 : 0);
    if (!m) { fprintf(stderr, "[invoke] no method %s on %s\n", method, il2cpp_class_get_name(il2cpp_object_get_class(obj))); return; }
    union { int32_t i; float f; float v2[2]; } value = {0};
    void *params[1] = {&value};
    if (arg && strchr(arg, ',')) sscanf(arg, "%f,%f", &value.v2[0], &value.v2[1]);
    else if (arg && strchr(arg, '.')) value.f = strtof(arg, NULL);
    else if (arg) value.i = atoi(arg);
    Il2CppException *exc = NULL;
    il2cpp_runtime_invoke(m, obj, arg ? params : NULL, &exc);
    fprintf(stderr, "[invoke] frame %d: %s.%s(%s)%s\n", frame, il2cpp_class_get_name(il2cpp_object_get_class(obj)), method, arg ? arg : "", exc ? " threw" : "");
}

static void invoke_tick(int frame) {
    const char *spec = getenv("GLADE_INVOKE");
    if (!spec) return;
    char all[2048]; snprintf(all, sizeof all, "%s", spec);
    char *save = NULL;
    for (char *one = strtok_r(all, ";", &save); one; one = strtok_r(NULL, ";", &save)) {
        if (atoi(one) != frame || !strchr(one, ':')) continue;
        char buf[512]; snprintf(buf, sizeof buf, "%s", strchr(one, ':') + 1);
        invoke_one(frame, buf);
    }
}

void glade_watch_tick(int frame) {
    invoke_tick(frame);
    static const char *spec;
    static int every = -1;
    if (every < 0) {
        spec = getenv("GLADE_WATCH");
        const char *e = getenv("GLADE_WATCH_EVERY");
        every = e ? atoi(e) : 600;
        if (every <= 0) every = 600;
    }
    if (!spec || frame % every) return;
    static char buf[65536]; snprintf(buf, sizeof buf, "%s", spec);
    char *save = NULL;
    for (char *e = strtok_r(buf, ",", &save); e; e = strtok_r(NULL, ",", &save)) {
        static char out[16384];
        watch_entry(e, out, sizeof out);
        fprintf(stderr, "[watch %d] %s = %s\n", frame, e, out);
    }
}
