// Moon Studios' extra engine API, for the stock Mac Unity 2018.4 player.
//
// Wisps' scripts call ~215 internal calls (icalls) that only exist in Moon's modified Unity
// (list: build/missing_icalls.txt, signatures from Il2CppDumper's dump.cs). They are registered
// here directly with the DLL's il2cpp_add_internal_call, as Windows-convention functions.
//
//  - Aliases / compositions of stock engine icalls (looked up by name in what the Mac player
//    registered): Component.gameObjectNative, batched Transform/Rigidbody/Collider/Joint calls,
//    Material and CommandBuffer variants, AnimationCurve.CopyFrom, Object.BatchDestroy...
//  - Moon object state kept in a side table keyed by the native object (moonFlags, moonReady,
//    moonHidden 1-3, moonOffsetZ, cullingCategoryMask, customBounds, disableSimulation,
//    Animator optimization toggles). moonHidden is applied by switching the renderer off while
//    remembering what the game set through Renderer.enabled (which is wrapped too).
//  - Global toggles (loading/memory/graphics-device/particle knobs, many Xbox/Switch-only) are
//    stored and returned; memory statistics come from the IL2CPP GC or plausible constants.
//  - Not yet implemented for real: AnimationVerletPlayable and SnakeAnimator (Moon's native
//    verlet physics for tails/tentacles/hair): accepted and ignored.
#include <math.h>
#include <spawn.h>
#include <unistd.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "bridge.h"
#include "../loader/quiet_exit.h"

void *bridge_mac_icall(const char *name);   // callbacks.c: what the Mac player registered

typedef uint8_t u8;
typedef struct { float x, y, z; } V3;
typedef struct { float x, y, z, w; } Q4;
typedef struct { void *klass, *monitor, *bounds; uintptr_t length; uint8_t data[]; } Arr;   // Il2CppArray

#define ARRN(a) ((a) ? (int)((Arr *)(a))->length : 0)
#define AREL(a, T, i) (((T *)((Arr *)(a))->data)[i])

// Mac engine icall by name, cached at the call site (SysV function pointer of type T).
#define MAC(var, T, name)                                                                     \
    static __typeof__((T)0) var;                                                                \
    if (!var) {                                                                                 \
        var = (T)bridge_mac_icall("UnityEngine." name);                                       \
        if (!var) { fprintf(stderr, "[moon] engine icall %s missing\n", name); quiet_exit(); }      \
    }

// IL2CPP API in the DLL (Windows convention).
#define DLL(var, T, name) static __typeof__((T)0) var; if (!var) var = (T)bridge_resolve(name)

// ---- per-object state ----------------------------------------------------------------------
enum {
    B_MOON_READY = 1u << 0, B_HIDDEN1 = 1u << 1, B_HIDDEN2 = 1u << 2, B_HIDDEN3 = 1u << 3,
    B_EN_KNOWN = 1u << 4, B_USER_EN = 1u << 5, B_DISABLE_SIM = 1u << 6, B_HAS_BOUNDS = 1u << 7,
    B_CLIP_CACHE = 1u << 8, B_FILTER_JOINTS = 1u << 9, B_OPT_ANIM = 1u << 10, B_OPT_3D = 1u << 11,
    B_ROOT_ONLY = 1u << 12, B_READY_SET = 1u << 13, B_STASH_READ = 1u << 14,
};
#define B_HIDDEN (B_HIDDEN1 | B_HIDDEN2 | B_HIDDEN3)

typedef struct {
    uint64_t key;
    uint32_t bits, moon_flags, culling_mask;
    int32_t no_culling_mask;
    float offset_z, bounds[6];
} props;

static props *tab;
static size_t cap, used;
static os_unfair_lock tab_lock = OS_UNFAIR_LOCK_INIT;

// Native object behind a UnityEngine.Object (m_CachedPtr, the first field after the header).
static uint64_t key_of(void *obj) {
    uint64_t native = obj ? *(uint64_t *)((uint8_t *)obj + 16) : 0;
    return native ? native : (uint64_t)obj;
}

static props *slot(uint64_t k) {
    size_t i = (k * 0x9E3779B97F4A7C15ull) >> 20;
    for (;; i++) {
        props *p = &tab[i & (cap - 1)];
        if (p->key == k || !p->key) return p;
    }
}

// Find (create=0) or create the state for an object. Returned pointer is valid until the next
// create; callers copy what they need while holding no other locks.
static props *state(void *obj, int create) {
    uint64_t k = key_of(obj);
    if (!k) return NULL;
    os_unfair_lock_lock(&tab_lock);
    if (create && (used + 1) * 2 > cap) {
        props *old = tab; size_t oc = cap;
        cap = cap ? cap * 2 : 4096;
        tab = calloc(cap, sizeof *tab);
        for (size_t i = 0; i < oc; i++) if (old[i].key) *slot(old[i].key) = old[i];
        free(old);
    }
    props *p = tab ? slot(k) : NULL;
    if (p && !p->key) {
        if (create) { p->key = k; used++; } else p = NULL;
    }
    os_unfair_lock_unlock(&tab_lock);
    return p;
}

static uint32_t get_bits(void *o, uint32_t mask) { props *p = state(o, 0); return p ? p->bits & mask : 0; }
static void set_bit(void *o, uint32_t mask, int on) {
    props *p = state(o, 1);
    if (p) p->bits = on ? p->bits | mask : p->bits & ~mask;
}

// ---- engine helpers --------------------------------------------------------------------------
typedef void *(*fn_pp)(void *);
typedef void *(*fn_ppp)(void *, void *);
typedef int (*fn_ip)(void *);
typedef void *(*fn_ppi)(void *, int);

static void *go_transform(void *go) { MAC(f, fn_pp, "GameObject::get_transform"); return f(go); }
static void *comp_go(void *c) { MAC(f, fn_pp, "Component::get_gameObject"); return f(c); }
static void *go_component(void *go, void *type) { MAC(f, fn_ppp, "GameObject::GetComponent"); return go ? f(go, type) : NULL; }

static void for_each_go(void *go, void (*fn)(void *go, void *ud), void *ud) {
    if (!go) return;
    fn(go, ud);
    MAC(child_count, fn_ip, "Transform::get_childCount");
    MAC(get_child, fn_ppi, "Transform::GetChild");
    void *t = go_transform(go);
    int n = t ? child_count(t) : 0;
    for (int i = 0; i < n; i++) for_each_go(comp_go(get_child(t, i)), fn, ud);
}

// System.Type object for a UnityEngine class.
static void *type_object(const char *assembly, const char *ns, const char *name) {
    DLL(domain_get, void *(WINAPI *)(void), "il2cpp_domain_get");
    DLL(asm_open, void *(WINAPI *)(void *, const char *), "il2cpp_domain_assembly_open");
    DLL(asm_image, void *(WINAPI *)(void *), "il2cpp_assembly_get_image");
    DLL(class_from_name, void *(WINAPI *)(void *, const char *, const char *), "il2cpp_class_from_name");
    DLL(class_type, void *(WINAPI *)(void *), "il2cpp_class_get_type");
    DLL(type_object_, void *(WINAPI *)(void *), "il2cpp_type_get_object");
    void *a = asm_open(domain_get(), assembly);
    void *k = a ? class_from_name(asm_image(a), ns, name) : NULL;
    if (!k) { fprintf(stderr, "[moon] class %s.%s not found\n", ns, name); return NULL; }
    return type_object_(class_type(k));
}
static void *renderer_type(void) {
    static void *t;
    if (!t) t = type_object("UnityEngine.CoreModule", "UnityEngine", "Renderer");
    return t;
}

static void *managed_string(const char *s) {
    DLL(string_new, void *(WINAPI *)(const char *), "il2cpp_string_new");
    return string_new(s);
}

// ---- Renderer visibility: moonHidden on top of Renderer.enabled ----------------------------
static void (*real_ren_set_enabled)(void *, u8);
static u8 (*real_ren_get_enabled)(void *);

static void apply_hidden(void *r) {
    props *p = state(r, 1);
    if (!p) return;
    if (!(p->bits & B_EN_KNOWN)) {
        if (real_ren_get_enabled(r)) p->bits |= B_USER_EN;
        p->bits |= B_EN_KNOWN;
    }
    real_ren_set_enabled(r, (p->bits & B_USER_EN) && !(p->bits & B_HIDDEN));
}
static WINAPI void ov_ren_set_enabled(void *r, u8 v) {
    props *p = state(r, 0);
    if (!p) { real_ren_set_enabled(r, v); return; }
    p->bits = (p->bits | B_EN_KNOWN) & ~(uint32_t)B_USER_EN;
    if (v) p->bits |= B_USER_EN;
    real_ren_set_enabled(r, v && !(p->bits & B_HIDDEN));
}
static WINAPI u8 ov_ren_get_enabled(void *r) {
    props *p = state(r, 0);
    if (p && (p->bits & B_EN_KNOWN)) return (p->bits & B_USER_EN) != 0;
    return real_ren_get_enabled(r);
}
static void set_hidden(void *r, uint32_t which, u8 v) { set_bit(r, which, v); apply_hidden(r); }
static WINAPI u8 ren_get_hidden1(void *r) { return get_bits(r, B_HIDDEN1) != 0; }
static WINAPI u8 ren_get_hidden2(void *r) { return get_bits(r, B_HIDDEN2) != 0; }
static WINAPI u8 ren_get_hidden3(void *r) { return get_bits(r, B_HIDDEN3) != 0; }
static WINAPI void ren_set_hidden1(void *r, u8 v) { set_hidden(r, B_HIDDEN1, v); }
static WINAPI void ren_set_hidden2(void *r, u8 v) { set_hidden(r, B_HIDDEN2, v); }
static WINAPI void ren_set_hidden3(void *r, u8 v) { set_hidden(r, B_HIDDEN3, v); }

struct hide_ud { uint32_t which; u8 v; };
static void hide_go(void *go, void *ud_) {
    struct hide_ud *ud = ud_;
    void *r = go_component(go, renderer_type());
    if (r) set_hidden(r, ud->which, ud->v);
}
static void hide_hierarchy(void *go, uint32_t which, u8 v) { struct hide_ud ud = {which, v}; for_each_go(go, hide_go, &ud); }
static WINAPI void go_hide1(void *go, u8 v) { hide_hierarchy(go, B_HIDDEN1, v); }
static WINAPI void go_hide2(void *go, u8 v) { hide_hierarchy(go, B_HIDDEN2, v); }
static WINAPI void go_hide3(void *go, u8 v) { hide_hierarchy(go, B_HIDDEN3, v); }

// A renderer's serialized m_CullingCategoryMask and m_OffsetZ: the data converter keeps them in
// the unused dynamic lightmap scale/offset (tools/moonclasses.py, renderer()), x = mask bits,
// y = offset Z, w = 1234.5. Read once into the side table; scripts may change them afterwards.
static props *ren_state(void *r) {
    props *p = state(r, 1);
    if (p && !(p->bits & B_STASH_READ)) {
        p->bits |= B_STASH_READ;
        MAC(get_st, void (*)(void *, int, float *), "Renderer::GetLightmapST_Injected");
        float st[4] = {0};
        get_st(r, 1, st);                        // LightmapType.DynamicLightmap
        if (st[3] == 1234.5f) {
            memcpy(&p->culling_mask, &st[0], 4);
            p->offset_z = st[1];
        }
    }
    return p;
}
static WINAPI float ren_get_offset_z(void *r) { props *p = ren_state(r); return p ? p->offset_z : 0; }
static WINAPI void ren_set_offset_z(void *r, float v) { props *p = ren_state(r); if (p) p->offset_z = v; }
static WINAPI uint32_t ren_get_cull(void *r) { props *p = ren_state(r); return p ? p->culling_mask : 0; }
static int cat_masks_changed;             // a script changed a category mask: rescan (fill_categories)
static WINAPI void ren_set_cull(void *r, uint32_t v) {
    props *p = ren_state(r);
    if (p && p->culling_mask != v) { p->culling_mask = v; cat_masks_changed = 1; }
}
static WINAPI void ren_get_bounds(void *r, float *out) {
    props *p = state(r, 0);
    if (p && (p->bits & B_HAS_BOUNDS)) memcpy(out, p->bounds, 24); else memset(out, 0, 24);
}
static WINAPI void ren_set_bounds(void *r, const float *b) {
    props *p = state(r, 1);
    if (p) { memcpy(p->bounds, b, 24); p->bits |= B_HAS_BOUNDS; }
}

// ---- GameObject / Behaviour / Component ------------------------------------------------------
static WINAPI uint32_t go_get_flags(void *go) { props *p = state(go, 0); return p ? p->moon_flags : 0; }
static WINAPI void go_set_flags(void *go, uint32_t v) { props *p = state(go, 1); if (p) p->moon_flags = v; }
static void add_flag(void *go, void *f) { props *p = state(go, 1); if (p) p->moon_flags |= (uint32_t)(uintptr_t)f; }
static void del_flag(void *go, void *f) { props *p = state(go, 1); if (p) p->moon_flags &= ~(uint32_t)(uintptr_t)f; }
static WINAPI void go_add_flag_h(void *go, uint32_t f) { for_each_go(go, add_flag, (void *)(uintptr_t)f); }
static WINAPI void go_del_flag_h(void *go, uint32_t f) { for_each_go(go, del_flag, (void *)(uintptr_t)f); }
// moonReady: in Moon's engine the native side marks objects ready once they are set up, and
// scripts may clear or set it. Moon's UpdateManager skips behaviours that aren't ready, so an
// object nobody set is ready (otherwise no MonoBehaviour-based update handler ever runs).
static WINAPI u8 obj_get_ready(void *o) {
    uint32_t b = get_bits(o, B_MOON_READY | B_READY_SET);
    return !(b & B_READY_SET) || (b & B_MOON_READY);
}
static WINAPI void obj_set_ready(void *o, u8 v) { set_bit(o, B_READY_SET, 1); set_bit(o, B_MOON_READY, v); }
static void ready_on(void *go, void *v) { set_bit(go, B_READY_SET, 1); set_bit(go, B_MOON_READY, v != NULL); }
static WINAPI void go_ready_h(void *go, u8 v) { for_each_go(go, ready_on, v ? (void *)1 : NULL); }
static WINAPI void go_disable_sim(void *go, u8 v) { set_bit(go, B_DISABLE_SIM, v); }
static void sim_on(void *go, void *v) { set_bit(go, B_DISABLE_SIM, v != NULL); }
static WINAPI void go_disable_sim_h(void *go, u8 v) { for_each_go(go, sim_on, v ? (void *)1 : NULL); }

static WINAPI void *comp_go_native(void *c) { return comp_go(c); }
static WINAPI void *comp_transform_native(void *c) { MAC(f, fn_pp, "Component::get_transform"); return f(c); }
static WINAPI u8 go_has_component(void *go, void *type) { return go_component(go, type) != NULL; }
static WINAPI u8 comp_has_component(void *c, void *type) { return go_component(comp_go(c), type) != NULL; }
static WINAPI void *go_try_get_component(void *go, void *type) { return go_component(go, type); }
static WINAPI void go_try_get_fast(void *go, void *type, void *out_end) {
    MAC(f, void (*)(void *, void *, void *), "GameObject::GetComponentFastPath");
    f(go, type, out_end);
}

// ---- batched Transform / Rigidbody / Collider / Joint ----------------------------------------
typedef void (*fn_pv)(void *, void *);
static void tr_get(void *t, V3 *p, Q4 *r, V3 *s) {
    MAC(gp, fn_pv, "Transform::get_position_Injected");
    MAC(gr, fn_pv, "Transform::get_rotation_Injected");
    MAC(gs, fn_pv, "Transform::get_localScale_Injected");
    if (p) gp(t, p);
    if (r) gr(t, r);
    if (s) gs(t, s);
}
static void tr_set(void *t, V3 *p, Q4 *r, V3 *s) {
    MAC(sp, fn_pv, "Transform::set_position_Injected");
    MAC(sr, fn_pv, "Transform::set_rotation_Injected");
    MAC(ss, fn_pv, "Transform::set_localScale_Injected");
    if (p) sp(t, p);
    if (r) sr(t, r);
    if (s) ss(t, s);
}
static void tr_batch(void *ts, int n, void *pos, void *rot, void *scl, int set) {
    if (n < 0 || n > ARRN(ts)) n = ARRN(ts);
    for (int i = 0; i < n; i++) {
        void *t = AREL(ts, void *, i);
        if (!t) continue;
        V3 *p = i < ARRN(pos) ? &AREL(pos, V3, i) : NULL;
        Q4 *r = i < ARRN(rot) ? &AREL(rot, Q4, i) : NULL;
        V3 *s = i < ARRN(scl) ? &AREL(scl, V3, i) : NULL;
        if (set) tr_set(t, p, r, s); else tr_get(t, p, r, s);
    }
}
static WINAPI void tr_batch_get(void *ts, void *p, void *r, void *s) { tr_batch(ts, -1, p, r, s, 0); }
static WINAPI void tr_batch_set(void *ts, void *p, void *r, void *s) { tr_batch(ts, -1, p, r, s, 1); }
static WINAPI void tr_batch_get_n(void *ts, int n, void *p, void *r, void *s) { tr_batch(ts, n, p, r, s, 0); }
static WINAPI void tr_batch_set_n(void *ts, int n, void *p, void *r, void *s) { tr_batch(ts, n, p, r, s, 1); }

typedef void (*fn_pvi)(void *, void *, int);
static void rb_range(void *rbs, int *start, int *count) {
    int n = ARRN(rbs);
    if (*start < 0) *start = 0;
    if (*start + *count > n) *count = n - *start;
}
static WINAPI void rb_add_force(void *rbs, int start, int count, void *force, int mode) {
    MAC(af, fn_pvi, "Rigidbody::AddForce_Injected");
    rb_range(rbs, &start, &count);
    for (int i = start; i < start + count; i++)
        if (AREL(rbs, void *, i) && i < ARRN(force)) af(AREL(rbs, void *, i), &AREL(force, V3, i), mode);
}
static WINAPI void rb_add_force_torque(void *rbs, int start, int count, void *force, void *torque, int fm, int tm) {
    MAC(af, fn_pvi, "Rigidbody::AddForce_Injected");
    MAC(at, fn_pvi, "Rigidbody::AddTorque_Injected");
    rb_range(rbs, &start, &count);
    for (int i = start; i < start + count; i++) {
        void *rb = AREL(rbs, void *, i);
        if (!rb) continue;
        if (i < ARRN(force)) af(rb, &AREL(force, V3, i), fm);
        if (i < ARRN(torque)) at(rb, &AREL(torque, V3, i), tm);
    }
}
static WINAPI void rb_set_velocity(void *rbs, int start, int count, void *vel) {
    MAC(sv, fn_pv, "Rigidbody::set_velocity_Injected");
    rb_range(rbs, &start, &count);
    for (int i = start; i < start + count; i++)
        if (AREL(rbs, void *, i) && i < ARRN(vel)) sv(AREL(rbs, void *, i), &AREL(vel, V3, i));
}
static WINAPI void rb_get_props(void *rbs, int start, int count, void *pos, void *rot, void *vel, void *ang, void *ez) {
    MAC(gp, fn_pv, "Rigidbody::get_position_Injected");
    MAC(gr, fn_pv, "Rigidbody::get_rotation_Injected");
    MAC(gv, fn_pv, "Rigidbody::get_velocity_Injected");
    MAC(ga, fn_pv, "Rigidbody::get_angularVelocity_Injected");
    rb_range(rbs, &start, &count);
    for (int i = start; i < start + count; i++) {
        void *rb = AREL(rbs, void *, i);
        if (!rb) continue;
        if (i < ARRN(pos)) gp(rb, &AREL(pos, V3, i));
        Q4 q;
        gr(rb, &q);
        if (i < ARRN(rot)) AREL(rot, Q4, i) = q;
        if (i < ARRN(vel)) gv(rb, &AREL(vel, V3, i));
        if (i < ARRN(ang)) ga(rb, &AREL(ang, V3, i));
        if (i < ARRN(ez)) {                                      // Quaternion.eulerAngles.z, 0..360
            float z = atan2f(2 * (q.w * q.z + q.x * q.y), 1 - 2 * (q.y * q.y + q.z * q.z)) * (180.0f / (float)M_PI);
            AREL(ez, float, i) = z < 0 ? z + 360 : z;
        }
    }
}
static WINAPI u8 rb_get_disable_sim(void *rb) { return get_bits(rb, B_DISABLE_SIM) != 0; }
static WINAPI void rb_set_disable_sim(void *rb, u8 v) { set_bit(rb, B_DISABLE_SIM, v); }

typedef void (*fn_pf)(void *, float);
static WINAPI void capsule_set_rh(void *c, float r, float h) {
    MAC(sr, fn_pf, "CapsuleCollider::set_radius");
    MAC(sh, fn_pf, "CapsuleCollider::set_height");
    sr(c, r);
    sh(c, h);
}
static WINAPI void capsule_batch(void *caps, int count, void *r, void *h) {
    if (count > ARRN(caps)) count = ARRN(caps);
    for (int i = 0; i < count; i++)
        if (AREL(caps, void *, i) && i < ARRN(r) && i < ARRN(h)) capsule_set_rh(AREL(caps, void *, i), AREL(r, float, i), AREL(h, float, i));
}
static WINAPI void collider_fast_resize(void *c, u8 v) { (void)c; (void)v; }
static WINAPI void joint_tentacle_anchors(void *joints, void *anchors) {
    MAC(sa, fn_pv, "Joint::set_connectedAnchor_Injected");
    int n = ARRN(joints) < ARRN(anchors) ? ARRN(joints) : ARRN(anchors);
    for (int i = 0; i < n; i++) if (AREL(joints, void *, i)) sa(AREL(joints, void *, i), &AREL(anchors, V3, i));
}

static V3 qrot(Q4 q, V3 v) {
    V3 u = {q.x, q.y, q.z};
    V3 t = {2 * (u.y * v.z - u.z * v.y), 2 * (u.z * v.x - u.x * v.z), 2 * (u.x * v.y - u.y * v.x)};
    return (V3){v.x + q.w * t.x + (u.y * t.z - u.z * t.y), v.y + q.w * t.y + (u.z * t.x - u.x * t.z),
                v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
}
static WINAPI void ta_set_pos_rot(void *ta, V3 *p, Q4 *r) {
    MAC(sp, fn_pv, "Jobs.TransformAccess::SetPosition");
    MAC(sr, fn_pv, "Jobs.TransformAccess::SetRotation");
    sp(ta, p);
    sr(ta, r);
}
static WINAPI void ta_transform_point(void *ta, V3 *pt, V3 *out) {
    MAC(gp, fn_pv, "Jobs.TransformAccess::GetPosition");
    MAC(gr, fn_pv, "Jobs.TransformAccess::GetRotation");
    MAC(gs, fn_pv, "Jobs.TransformAccess::GetLocalScale");
    V3 p, s; Q4 q;
    gp(ta, &p); gr(ta, &q); gs(ta, &s);                          // (parent scale assumed 1)
    V3 v = qrot(q, (V3){pt->x * s.x, pt->y * s.y, pt->z * s.z});
    *out = (V3){p.x + v.x, p.y + v.y, p.z + v.z};
}

// Frustum culling of many AABBs: planes (normal, distance), bounds (center, extents) -> bool.
static WINAPI void test_planes_aabb_batched(void *planes, const float *bounds, int count, u8 *inside) {
    int np = ARRN(planes);
    for (int b = 0; b < count; b++) {
        const float *c = bounds + 6 * b, *e = c + 3;
        u8 in = 1;
        for (int i = 0; i < np && in; i++) {
            const float *pl = &AREL(planes, float, 4 * i);
            float d = pl[0] * c[0] + pl[1] * c[1] + pl[2] * c[2] + pl[3];
            float r = fabsf(pl[0]) * e[0] + fabsf(pl[1]) * e[1] + fabsf(pl[2]) * e[2];
            if (d + r < 0) in = 0;
        }
        inside[b] = in;
    }
}

// ---- Material / CommandBuffer / Shader / AnimationCurve / Object ------------------------------
static WINAPI void mat_set_alpha(void *m, int name, float a) {
    MAC(gc, void (*)(void *, int, float *), "Material::GetColorImpl_Injected");
    MAC(sc, void (*)(void *, int, float *), "Material::SetColorImpl_Injected");
    float c[4];
    gc(m, name, c);
    c[3] = a;
    sc(m, name, c);
}
static WINAPI void mat_set_int(void *m, int name, int v) { MAC(sf, void (*)(void *, int, float), "Material::SetFloatImpl"); sf(m, name, (float)v); }
static WINAPI void mat_set_vec_array_ex(void *m, int name, void *values, int count, int max) {
    (void)max;
    MAC(sv, void (*)(void *, int, void *, int), "Material::SetVectorArrayImpl");
    sv(m, name, values, count);
}
static WINAPI void cb_set_global_vec_array_ex(void *cb, int name, int count, void *values) {
    (void)count;
    MAC(sv, void (*)(void *, int, void *), "Rendering.CommandBuffer::SetGlobalVectorArray");
    sv(cb, name, values);
}
// ---- shader keywords by ID ----------------------------------------------------------------
// Moon's engine identifies shader keywords by int (Shader.KeywordToID(string), then
// Material/Shader/CommandBuffer Enable/DisableKeyword(int)); stock 2018.4 only takes strings.
// KeywordToID hands out stable IDs and keeps each keyword's managed string pinned (GC handle),
// so the int overloads can call the stock string icalls. The int overloads are registered
// under their full signatures ("...(System.Int32)"), which IL2CPP looks up before the bare
// name the Mac player registered for the string versions.
typedef struct { void *klass, *monitor; int32_t length; uint16_t chars[]; } Str;   // Il2CppString
static void **kw_str;
static int kw_count, kw_cap;
static os_unfair_lock kw_lock = OS_UNFAIR_LOCK_INIT;
static WINAPI int shader_keyword_to_id(void *s) {
    Str *str = s;
    if (!str) return -1;
    DLL(gchandle_new, uint32_t (WINAPI *)(void *, bool), "il2cpp_gchandle_new");
    os_unfair_lock_lock(&kw_lock);
    for (int i = 0; i < kw_count; i++) {
        Str *k = kw_str[i];
        if (k->length == str->length && !memcmp(k->chars, str->chars, (size_t)str->length * 2)) {
            os_unfair_lock_unlock(&kw_lock);
            return i;
        }
    }
    if (kw_count == kw_cap) {
        kw_cap = kw_cap ? kw_cap * 2 : 256;
        kw_str = realloc(kw_str, (size_t)kw_cap * sizeof *kw_str);
    }
    gchandle_new(str, true);   // pinned forever: keywords are a small fixed set
    kw_str[kw_count] = str;
    int id = kw_count++;
    os_unfair_lock_unlock(&kw_lock);
    return id;
}
static void *kw(int id) {
    os_unfair_lock_lock(&kw_lock);
    void *s = id >= 0 && id < kw_count ? kw_str[id] : NULL;
    os_unfair_lock_unlock(&kw_lock);
    if (!s) fprintf(stderr, "[moon] unknown shader keyword id %d\n", id);
    return s;
}
static WINAPI void mat_enable_kw(void *m, int id) {
    MAC(f, void (*)(void *, void *), "Material::EnableKeyword"); void *s = kw(id); if (s) f(m, s);
}
static WINAPI void mat_disable_kw(void *m, int id) {
    MAC(f, void (*)(void *, void *), "Material::DisableKeyword"); void *s = kw(id); if (s) f(m, s);
}
static WINAPI bool mat_is_kw_enabled(void *m, int id) {
    MAC(f, bool (*)(void *, void *), "Material::IsKeywordEnabled"); void *s = kw(id); return s && f(m, s);
}
static WINAPI void shader_enable_kw(int id) {
    MAC(f, void (*)(void *), "Shader::EnableKeyword"); void *s = kw(id); if (s) f(s);
}
static WINAPI void shader_disable_kw(int id) {
    MAC(f, void (*)(void *), "Shader::DisableKeyword"); void *s = kw(id); if (s) f(s);
}
static WINAPI void cb_enable_kw(void *cb, int id) {
    MAC(f, void (*)(void *, void *), "Rendering.CommandBuffer::EnableShaderKeyword"); void *s = kw(id); if (s) f(cb, s);
}
static WINAPI void cb_disable_kw(void *cb, int id) {
    MAC(f, void (*)(void *, void *), "Rendering.CommandBuffer::DisableShaderKeyword"); void *s = kw(id); if (s) f(cb, s);
}
static WINAPI void graph_evaluate_animation(void *graph, float dt) {
    MAC(f, void (*)(void *, float), "Playables.PlayableGraph::Evaluate_Injected");
    f(graph, dt);
}
static WINAPI void curve_copy_from(void *dst, void *src) {
    MAC(gk, fn_pp, "AnimationCurve::GetKeys");
    MAC(sk, fn_pv, "AnimationCurve::SetKeys");
    MAC(gpre, fn_ip, "AnimationCurve::get_preWrapMode");
    MAC(spre, void (*)(void *, int), "AnimationCurve::set_preWrapMode");
    MAC(gpost, fn_ip, "AnimationCurve::get_postWrapMode");
    MAC(spost, void (*)(void *, int), "AnimationCurve::set_postWrapMode");
    if (!src || !dst) return;
    sk(dst, gk(src));
    spre(dst, gpre(src));
    spost(dst, gpost(src));
}
static WINAPI void obj_batch_destroy(void *ids) {
    MAC(find, void *(*)(int), "Object::FindObjectFromInstanceID");
    MAC(destroy, void (*)(void *, float), "Object::Destroy");
    for (int i = 0; i < ARRN(ids); i++) {
        void *o = find(AREL(ids, int32_t, i));
        if (o) destroy(o, 0.0f);
    }
}
static WINAPI void res_unload_unused_immediate(u8 managed) {
    (void)managed;
    MAC(f, void *(*)(void), "Resources::UnloadUnusedAssets");
    f();
}

// ---- Animator per-object toggles -----------------------------------------------------------
#define OBJ_TOGGLE(name, bit)                                                          \
    static WINAPI u8 get_##name(void *o) { return get_bits(o, bit) != 0; }            \
    static WINAPI void set_##name(void *o, u8 v) { set_bit(o, bit, v); }
OBJ_TOGGLE(clip_cache, B_CLIP_CACHE)
OBJ_TOGGLE(filter_joints, B_FILTER_JOINTS)
OBJ_TOGGLE(opt_anim, B_OPT_ANIM)
OBJ_TOGGLE(opt_3d, B_OPT_3D)
OBJ_TOGGLE(root_only, B_ROOT_ONLY)
static WINAPI u8 animator_is_visible(void *a) { (void)a; return 1; }

static WINAPI int32_t cam_get_no_cull(void *c) { props *p = state(c, 0); return p ? p->no_culling_mask : 0; }
static WINAPI void cam_set_no_cull(void *c, int32_t v) { props *p = state(c, 1); if (p) p->no_culling_mask = v; }

// ---- global toggles and statistics ------------------------------------------------------------
#define GLOBAL(T, name, init)                                                    \
    static T g_##name = init;                                                    \
    static WINAPI T get_g_##name(void) { return g_##name; }                     \
    static WINAPI void set_g_##name(T v) { g_##name = v; }
GLOBAL(u8, destroy_not_awoken, 0)
GLOBAL(u8, cleanup_awoken, 0)
GLOBAL(u8, cleanup_not_awoken, 0)
GLOBAL(u8, skip_preload_deps, 0)
GLOBAL(u8, lbuffer_dealloc, 0)
GLOBAL(u8, nvn_usage, 0)
GLOBAL(u8, additive_loop_opt, 0)
GLOBAL(u8, avatar_root_is_animator, 0)
GLOBAL(u8, gui_enabled, 1)
GLOBAL(u8, ps_dealloc_inactive, 0)
GLOBAL(u8, ps_disable_all, 0)
GLOBAL(u8, ps_disable_fixed, 0)
GLOBAL(u8, unfix_fixed_update, 0)
GLOBAL(u8, hdr_allowed, 1)
GLOBAL(float, mip_bias, 0)
GLOBAL(int32_t, jobs_threshold, 0)
GLOBAL(u8, gd0, 0) GLOBAL(u8, gd1, 0) GLOBAL(u8, gd2, 0) GLOBAL(u8, gd3, 0) GLOBAL(u8, gd4, 0)
GLOBAL(u8, gd5, 0) GLOBAL(u8, gd6, 0) GLOBAL(u8, gd7, 0) GLOBAL(u8, gd8, 0) GLOBAL(u8, gd9, 0)
GLOBAL(u8, gd10, 0) GLOBAL(u8, gd11, 0)

static float hdr_values[6];   // HDROutputSettings, kept for the EDR output path (milestone 5b)
static WINAPI void hdr_gamut(float v) { hdr_values[0] = v; }
static WINAPI void hdr_image(float v) { hdr_values[1] = v; }
static WINAPI void hdr_paper(float v) { hdr_values[2] = v; }
static WINAPI void hdr_shoulder(float v) { hdr_values[3] = v; }
static WINAPI void hdr_tvmax(float v) { hdr_values[4] = v; }
static WINAPI void hdr_tvmin(float v) { hdr_values[5] = v; }
// HDR output is not wired to EDR yet: report it as unavailable unless GLADE_HDR is set.
static WINAPI u8 screen_hdr_compatible(void) { return getenv("GLADE_HDR") != NULL; }

static double load_slice[5] = {2, 4, 10, 0, 50};   // ThreadPriority Low, BelowNormal, Normal, -, High (ms)
static double load_slice_default(int p) { static const double d[5] = {2, 4, 10, 10, 50}; return p >= 0 && p < 5 ? d[p] : 10; }
static WINAPI double app_get_slice(int p) { return p >= 0 && p < 5 ? load_slice[p] : 10; }
static WINAPI double app_get_slice_default(int p) { return load_slice_default(p); }
static WINAPI void app_set_slice(int p, double ms) { if (p >= 0 && p < 5) load_slice[p] = ms; }
static WINAPI void app_reset_slice(void) { for (int i = 0; i < 5; i++) load_slice[i] = load_slice_default(i); }
static WINAPI double app_execute_jobs(double ms, int filter) { (void)ms; (void)filter; return 0; }
static WINAPI void *app_locale_name(void) { return managed_string("en-US"); }
static WINAPI int64_t app_geo_nation(void) { return 244; }        // United States
static WINAPI int64_t app_geo_region(void) { return 39070; }      // World
static WINAPI void *app_loading_messages(void) { return managed_string(""); }
static WINAPI u8 app_alloc_info(int i, void **name, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    (void)i; *name = NULL; *a = *b = *c = *d = 0; return 0;
}
static WINAPI void app_nvn_stats(int u, int32_t *a, int32_t *b, int32_t *c) { (void)u; *a = *b = *c = 0; }
static WINAPI u8 app_bucket_for_label(int a, int b, uint32_t *o) { (void)a; (void)b; *o = 0; return 0; }
static WINAPI u8 app_bucket_size(int a, uint32_t *o) { (void)a; *o = 0; return 0; }
static WINAPI u8 app_label_info(int a, uint32_t *o1, uint32_t *o2) { (void)a; *o1 = *o2 = 0; return 0; }
static WINAPI u8 app_label_name(int a, void **o) { (void)a; *o = NULL; return 0; }

static WINAPI uint64_t gc_heap(void) { DLL(f, int64_t(WINAPI *)(void), "il2cpp_gc_get_heap_size"); return (uint64_t)f(); }
static WINAPI uint64_t gc_used(void) { DLL(f, int64_t(WINAPI *)(void), "il2cpp_gc_get_used_size"); return (uint64_t)f(); }
static WINAPI int32_t gc_collect_little(void) { DLL(f, int32_t(WINAPI *)(void), "il2cpp_gc_collect_a_little"); return f(); }
static WINAPI uint64_t mem_big(void) { return 8ull << 30; }       // allocatable / free / reserved: plenty
static WINAPI uint64_t mem_allocated(void) { return 2ull << 30; }
static WINAPI int32_t exe_size_mb(void) { return 120; }
static WINAPI int64_t dying_message(int size) {
    static void *buf;
    if (!buf && size > 0) buf = calloc(1, (size_t)size);
    return (int64_t)buf;
}

// ---- generic no-ops / constants ---------------------------------------------------------------
static WINAPI void nop(void) {}
static WINAPI void nop_p(void *a) { (void)a; }
static WINAPI void nop_pp(void *a, void *b) { (void)a; (void)b; }
static WINAPI u8 ret_false(void) { return 0; }
static WINAPI u8 ret_false_p(void *a) { (void)a; return 0; }
static WINAPI int32_t ret_zero(void) { return 0; }
static WINAPI float ret_zero_f(void) { return 0; }
static WINAPI uint64_t ret_zero_u64(void) { return 0; }

// ---- Moon's native verlet animation (not implemented yet) ---------------------------------
struct playable_handle { void *ptr; uint32_t version; };   // PlayableHandle
static void verlet_remember(const struct playable_handle *h);
// The playable is a plain one with one input, which an animation graph passes through: the pose
// arrives without the verlet secondary motion (cloth, ears, tails) instead of no playable at all,
// which made the game throw "The Playable is null" every frame.
static WINAPI u8 verlet_create(void *graph, void *handle) {
    static u8 (*create)(void *, void *);
    static void (*set_inputs)(void *, int32_t);
    if (!create) create = (u8 (*)(void *, void *))bridge_mac_icall("UnityEngine.Playables.PlayableGraph::CreatePlayableHandle_Injected");
    if (!set_inputs) set_inputs = (void (*)(void *, int32_t))bridge_mac_icall("UnityEngine.Playables.PlayableHandle::SetInputCount_Injected");
    if (!create || !create(graph, handle)) return 0;
    if (set_inputs) set_inputs(handle, 1);
    verlet_remember((const struct playable_handle *)handle);
    return 1;
}
static WINAPI int32_t verlet_begin_group(void *h) { (void)h; return 0; }

// The game checks a playable's type before using it (IsPlayableOfType<AnimationVerletPlayable>,
// through PlayableHandle.GetPlayableType): for the stand-ins above, the engine reports a plain
// Playable, and the game threw InvalidCastException each frame for each verlet chain. Their
// handles (pointer and version) are remembered, and GetPlayableType answers for them.
typedef struct Il2CppAssembly Il2CppAssembly;   // the bridge's own il2cpp exports (il2cpp_forward.c)
typedef struct Il2CppClass Il2CppClass;
const Il2CppAssembly **il2cpp_domain_get_assemblies(const void *domain, size_t *size);
void *il2cpp_domain_get(void);
const void *il2cpp_assembly_get_image(const Il2CppAssembly *assembly);
Il2CppClass *il2cpp_class_from_name(const void *image, const char *namespaze, const char *name);
const void *il2cpp_class_get_type(Il2CppClass *klass);
void *il2cpp_type_get_object(const void *type);
typedef struct playable_handle playable_handle;
#define NVERLET 4096
static playable_handle verlet_handles[NVERLET];
static unsigned nverlet;
static pthread_mutex_t verlet_lock = PTHREAD_MUTEX_INITIALIZER;
static void verlet_remember(const struct playable_handle *h) {
    pthread_mutex_lock(&verlet_lock);
    for (unsigned i = 0; i < nverlet; i++)
        if (verlet_handles[i].ptr == h->ptr) { verlet_handles[i].version = h->version; pthread_mutex_unlock(&verlet_lock); return; }
    if (nverlet < NVERLET) verlet_handles[nverlet++] = *h;
    pthread_mutex_unlock(&verlet_lock);
}
static int verlet_is(const playable_handle *h) {
    unsigned n = __atomic_load_n(&nverlet, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < n; i++)
        if (verlet_handles[i].ptr == h->ptr && verlet_handles[i].version == h->version) return 1;
    return 0;
}
static void *(*real_get_playable_type)(const playable_handle *);
static WINAPI void *ov_get_playable_type(const playable_handle *h) {
    static void *type_obj;
    if (h && verlet_is(h)) {
        if (!type_obj) {
            size_t n = 0;
            const Il2CppAssembly **as = il2cpp_domain_get_assemblies(il2cpp_domain_get(), &n);
            Il2CppClass *k = NULL;
            for (size_t i = 0; i < n && !k; i++)
                k = il2cpp_class_from_name(il2cpp_assembly_get_image(as[i]), "UnityEngine.Animations", "AnimationVerletPlayable");
            if (k) type_obj = il2cpp_type_get_object(il2cpp_class_get_type(k));
        }
        if (type_obj) return type_obj;
    }
    return real_get_playable_type(h);
}

// ---- registration -----------------------------------------------------------------------------
#define E(name, fn) {"UnityEngine." name, (void *)(fn)}
static const struct { const char *name; void *fn; } moon_icalls[] = {
    E("AnimationCurve::CopyFrom", curve_copy_from),
    E("Animations.AnimationVerletPlayable::AddChainInternal", nop),
    E("Animations.AnimationVerletPlayable::BeginGroupInternal", verlet_begin_group),
    E("Animations.AnimationVerletPlayable::CreateHandleInternal_Injected", verlet_create),
    E("Animations.AnimationVerletPlayable::EndGroupInternal", nop),
    E("Animations.AnimationVerletPlayable::SetConfigurationInternal_Injected", nop),
    E("Animations.AnimationVerletPlayable::SetGroupWeightInternal", nop),
    E("Animator::get_additiveLoopingAnimationOptimizationEnabled", get_g_additive_loop_opt),
    E("Animator::set_additiveLoopingAnimationOptimizationEnabled", set_g_additive_loop_opt),
    E("Animator::get_avatarRootIsAnimator", get_g_avatar_root_is_animator),
    E("Animator::set_avatarRootIsAnimator", set_g_avatar_root_is_animator),
    E("Animator::get_clipBindingCacheEnabled", get_clip_cache), E("Animator::set_clipBindingCacheEnabled", set_clip_cache),
    E("Animator::get_filterJointsOptimizationEnabled", get_filter_joints), E("Animator::set_filterJointsOptimizationEnabled", set_filter_joints),
    E("Animator::get_isOptimizeAnimationSystemEnabled", get_opt_anim), E("Animator::set_isOptimizeAnimationSystemEnabled", set_opt_anim),
    E("Animator::get_isOptimizeFor3dCharacters", get_opt_3d), E("Animator::set_isOptimizeFor3dCharacters", set_opt_3d),
    E("Animator::get_processOnlyRootMotion", get_root_only), E("Animator::set_processOnlyRootMotion", set_root_only),
    E("Animator::get_isVisible", animator_is_visible),
    E("Application::ExecuteJobsForDuration", app_execute_jobs),
    E("Application::GetAllocatorDebugInfo", app_alloc_info),
    E("Application::GetAllocatorDebugLock", nop), E("Application::ReleaseAllocatorDebugLock", nop),
    E("Application::GetAllowLBufferDeallocation", get_g_lbuffer_dealloc), E("Application::SetAllowLBufferDeallocation", set_g_lbuffer_dealloc),
    E("Application::GetAllowNvnBufferUsage", get_g_nvn_usage), E("Application::SetAllowNvnBufferUsage", set_g_nvn_usage),
    E("Application::SetAllowNvnPoolSizeOverride", nop_p),
    E("Application::GetAndResetMainThreadLoadingMessages", app_loading_messages),
    E("Application::GetDefaultLoadingIntegrationTimeSlice", app_get_slice_default),
    E("Application::GetLoadingIntegrationTimeSlice", app_get_slice),
    E("Application::SetLoadingIntegrationTimeSlice", app_set_slice),
    E("Application::ResetLoadingIntegrationTimeSlice", app_reset_slice),
    E("Application::GetLargestSingleLBufferAllocation", ret_zero_u64),
    E("Application::GetNumAllocatorsDebug", ret_zero),
    E("Application::GetNvnBufferLock", nop), E("Application::ReleaseNvnBufferLock", nop),
    E("Application::GetNvnPoolStats", app_nvn_stats),
    E("Application::ResetNvnBufferRemapping", nop_p), E("Application::SetNvnBufferRemapping", nop_pp),
    E("Application::SetNvnPoolSize", nop_pp),
    E("Application::MemoryProfileGetBucketCount", ret_zero),
    E("Application::MemoryProfileGetBucketForLabelIndex", app_bucket_for_label),
    E("Application::MemoryProfileGetBucketSize", app_bucket_size),
    E("Application::MemoryProfileGetInfoForLabelIndex", app_label_info),
    E("Application::MemoryProfileGetLabelCount", ret_zero),
    E("Application::MemoryProfileGetLabelName", app_label_name),
    E("Application::SetJobWorkerParameters", nop),
    E("Application::get_callDestroyWhenNotAwoken", get_g_destroy_not_awoken), E("Application::set_callDestroyWhenNotAwoken", set_g_destroy_not_awoken),
    E("Application::get_callMoonCleanupWhenAwoken", get_g_cleanup_awoken), E("Application::set_callMoonCleanupWhenAwoken", set_g_cleanup_awoken),
    E("Application::get_callMoonCleanupWhenNotAwoken", get_g_cleanup_not_awoken), E("Application::set_callMoonCleanupWhenNotAwoken", set_g_cleanup_not_awoken),
    E("Application::get_skipPreloadDependencies", get_g_skip_preload_deps), E("Application::set_skipPreloadDependencies", set_g_skip_preload_deps),
    E("Application::set_reportMainThreadLoading", nop_p),
    E("Application::get_userDefaultLocaleName", app_locale_name),
    E("Application::get_userGeoIDNation", app_geo_nation), E("Application::get_userGeoIDRegion", app_geo_region),
    E("Behaviour::get_moonReady", obj_get_ready), E("Behaviour::set_moonReady", obj_set_ready),
    E("Camera::IncrementMotionVectorFrameIndex", nop_p),
    E("Camera::get_noCullingMask", cam_get_no_cull), E("Camera::set_noCullingMask", cam_set_no_cull),
    E("CapsuleCollider::Internal_BatchedSetRadiusAndHeight", capsule_batch),
    E("CapsuleCollider::SetRadiusAndHeight", capsule_set_rh),
    E("CapsuleCollider::set_moonFastResize", collider_fast_resize),
    E("SphereCollider::set_moonFastResize", collider_fast_resize),
    E("Component::HasComponent", comp_has_component),
    E("Component::get_gameObjectNative", comp_go_native),
    E("Component::get_transformNative", comp_transform_native),
    E("ConfigurableJoint::Internal_SetTentacleAnchorsBatched", joint_tentacle_anchors),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_ClearKeywords", get_g_gd0), E("Experimental.Rendering.GraphicsDeviceSettings::set_ClearKeywords", set_g_gd0),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_ClearSavedProps", get_g_gd1), E("Experimental.Rendering.GraphicsDeviceSettings::set_ClearSavedProps", set_g_gd1),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_EnableGfxJobsQueue", get_g_gd2), E("Experimental.Rendering.GraphicsDeviceSettings::set_EnableGfxJobsQueue", set_g_gd2),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_EnableJobsThreshold", get_g_gd3), E("Experimental.Rendering.GraphicsDeviceSettings::set_EnableJobsThreshold", set_g_gd3),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_EnablePreparePrewarm", get_g_gd4), E("Experimental.Rendering.GraphicsDeviceSettings::set_EnablePreparePrewarm", set_g_gd4),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_EnableRTProfiling", get_g_gd5), E("Experimental.Rendering.GraphicsDeviceSettings::set_EnableRTProfiling", set_g_gd5),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_SetTLCCBOnce", get_g_gd6), E("Experimental.Rendering.GraphicsDeviceSettings::set_SetTLCCBOnce", set_g_gd6),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_SkipStateChanges", get_g_gd7), E("Experimental.Rendering.GraphicsDeviceSettings::set_SkipStateChanges", set_g_gd7),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_enableRenderThreadOptimizations", get_g_gd8), E("Experimental.Rendering.GraphicsDeviceSettings::set_enableRenderThreadOptimizations", set_g_gd8),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_enableSingleCopyCb", get_g_gd9), E("Experimental.Rendering.GraphicsDeviceSettings::set_enableSingleCopyCb", set_g_gd9),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_enableUseLargestCb", get_g_gd10), E("Experimental.Rendering.GraphicsDeviceSettings::set_enableUseLargestCb", set_g_gd10),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_propertyLocCache", get_g_gd11), E("Experimental.Rendering.GraphicsDeviceSettings::set_propertyLocCache", set_g_gd11),
    E("Experimental.Rendering.GraphicsDeviceSettings::get_JobsThreshold", get_g_jobs_threshold), E("Experimental.Rendering.GraphicsDeviceSettings::set_JobsThreshold", set_g_jobs_threshold),
    E("Experimental.Rendering.ScriptableRenderContext::PrepareDrawRenderers_Internal_Injected", nop),
    E("GUI::get_enableGUISystem", get_g_gui_enabled), E("GUI::set_enableGUISystem", set_g_gui_enabled),
    E("GameObject::AddMoonFlagToHierarchy", go_add_flag_h), E("GameObject::RemoveMoonFlagFromHierarchy", go_del_flag_h),
    E("GameObject::HasComponent", go_has_component),
    E("GameObject::SetDisableSimulation", go_disable_sim), E("GameObject::SetDisableSimulationToHierarchy", go_disable_sim_h),
    E("GameObject::SetMoonHiddenToHierarchy", go_hide1), E("GameObject::SetMoonHidden2ToHierarchy", go_hide2),
    E("GameObject::SetMoonHidden3ToHierarchy", go_hide3), E("GameObject::SetMoonReadyToHierarchy", go_ready_h),
    E("GameObject::TryGetComponentFastPath", go_try_get_fast), E("GameObject::TryGetComponentInternal", go_try_get_component),
    E("GameObject::get_moonFlags", go_get_flags), E("GameObject::set_moonFlags", go_set_flags),
    E("GameObject::get_moonReady", obj_get_ready), E("GameObject::set_moonReady", obj_set_ready),
    E("GeometryUtility::Internal_TestPlanesAABBBatched", test_planes_aabb_batched),
    E("HDROutputSettings::SetColorGamutExpansion", hdr_gamut), E("HDROutputSettings::SetImageLuminanceInNits", hdr_image),
    E("HDROutputSettings::SetPaperWhiteInNits", hdr_paper), E("HDROutputSettings::SetSoftShoulderInNits", hdr_shoulder),
    E("HDROutputSettings::SetTvMaxBrightnessInNits", hdr_tvmax), E("HDROutputSettings::SetTvMinBrightnessInNits", hdr_tvmin),
    E("Jobs.TransformAccess::SetPositionAndRotation_Injected", ta_set_pos_rot),
    E("Jobs.TransformAccess::TransformPoint_Injected", ta_transform_point),
    E("Material::SetAlphaFastImpl", mat_set_alpha), E("Material::SetIntImpl", mat_set_int),
    E("Material::SetVectorArrayExImpl", mat_set_vec_array_ex),
    E("Mesh::EditorSetReadable", nop_pp),
    E("Moon.MoonTweaks::get_millisecondsSpentOnTimeslicedIntegration", ret_zero_f),
    E("Moon.MoonTweaks::set_bypassParticleEmitterCollisionChecks", nop_p),
    E("Object::BatchDestroy", obj_batch_destroy),
    E("ParticleSystem::GetDeallocateInactiveParticles", get_g_ps_dealloc_inactive), E("ParticleSystem::SetDeallocateInactiveParticles", set_g_ps_dealloc_inactive),
    E("ParticleSystem::GetDisableAllParticles", get_g_ps_disable_all), E("ParticleSystem::SetDisableAllParticles", set_g_ps_disable_all),
    E("ParticleSystem::GetDisableFixedTimestep", get_g_ps_disable_fixed), E("ParticleSystem::SetDisableFixedTimestep", set_g_ps_disable_fixed),
    E("Playables.PlayableGraph::EvaluateAnimation_Injected", graph_evaluate_animation),
    E("Renderer::get_cullingCategoryMask", ren_get_cull), E("Renderer::set_cullingCategoryMask", ren_set_cull),
    E("Renderer::get_customBounds_Injected", ren_get_bounds), E("Renderer::set_customBounds_Injected", ren_set_bounds),
    E("Renderer::get_moonHidden", ren_get_hidden1), E("Renderer::set_moonHidden", ren_set_hidden1),
    E("Renderer::get_moonHidden2", ren_get_hidden2), E("Renderer::set_moonHidden2", ren_set_hidden2),
    E("Renderer::get_moonHidden3", ren_get_hidden3), E("Renderer::set_moonHidden3", ren_set_hidden3),
    E("Renderer::get_moonOffsetZ", ren_get_offset_z), E("Renderer::set_moonOffsetZ", ren_set_offset_z),
    E("Rendering.CommandBuffer::BeginSampleInternal", nop_pp), E("Rendering.CommandBuffer::EndSampleInternal", nop_pp),
    E("Rendering.CommandBuffer::LoadGlobalProperties", nop_pp),
    E("Rendering.CommandBuffer::SetGlobalVectorArrayEx", cb_set_global_vec_array_ex),
    E("Rendering.CommandBuffer::SetSkinPoseBuffer", nop),
    E("Rendering.CommandBuffer::SuspendJobsThreshold", nop_p),
    E("Rendering.CommandBuffer::SwitchIntoFastMemory", nop), E("Rendering.CommandBuffer::SwitchOutOfFastMemory", nop),
    E("Rendering.CommandBuffer::WakeupRenderThread", nop_p),
    E("Resources::DecrementRefCountersForObjects", nop_p), E("Resources::IncrementRefCountersForObjects", nop_p),
    E("Resources::GetObjectMapUnusedLeft", ret_zero), E("Resources::GetObjectsCount", ret_zero),
    E("Resources::MarkedAssetsPanicCount", ret_zero), E("Resources::MarkedAssetsUnloadQueueSize", ret_zero),
    E("Resources::ReferenceCountCount", ret_zero), E("Resources::SetCleanupMarkedAssetsOperationPriority", nop_p),
    E("Resources::UnloadUnusedAssetsImmediate", res_unload_unused_immediate),
    E("Rigidbody::Internal_AddForceAndTorqueBatched", rb_add_force_torque),
    E("Rigidbody::Internal_AddForceBatched", rb_add_force),
    E("Rigidbody::Internal_GetRigidbodyPropertiesBatched", rb_get_props),
    E("Rigidbody::Internal_SetRigidbodyVelocityBatched", rb_set_velocity),
    E("Rigidbody::get_disableSimulation", rb_get_disable_sim), E("Rigidbody::set_disableSimulation", rb_set_disable_sim),
    E("Screen::get_hdrAllowed", get_g_hdr_allowed), E("Screen::set_hdrAllowed", set_g_hdr_allowed),
    E("Screen::get_hdrCompatible", screen_hdr_compatible),
    E("Shader::KeywordToID", shader_keyword_to_id),
    E("Shader::EnableKeyword(System.Int32)", shader_enable_kw), E("Shader::DisableKeyword(System.Int32)", shader_disable_kw),
    E("Material::EnableKeyword(System.Int32)", mat_enable_kw), E("Material::DisableKeyword(System.Int32)", mat_disable_kw),
    E("Material::IsKeywordEnabled(System.Int32)", mat_is_kw_enabled),
    E("Rendering.CommandBuffer::EnableShaderKeyword(System.Int32)", cb_enable_kw),
    E("Rendering.CommandBuffer::DisableShaderKeyword(System.Int32)", cb_disable_kw),
    E("SkinnedMeshRenderer::IsUsingComputeSkinPoseBuffer", ret_false_p),
    E("SkinnedMeshRenderer::LoadSkinningMatricesIntoComputeBuffer", nop_pp),
    E("SnakeAnimator::AddJoint_Injected", nop_pp), E("SnakeAnimator::BeginChain_Injected", nop_pp),
    E("SnakeAnimator::ResetSimulation", nop_p), E("SnakeAnimator::Simulate", nop_p),
    E("SystemInfo::GCCollectALittle", gc_collect_little),
    E("SystemInfo::GetAllocatableSize", mem_big), E("SystemInfo::GetTotalFreeSize", mem_big),
    E("SystemInfo::GetTotalReservedMemory", mem_big), E("SystemInfo::GetFirmwareFreeSize", mem_big),
    E("SystemInfo::GetFirmwareFreeSizeMinimum", mem_big), E("SystemInfo::GetTotalAllocatedMemory", mem_allocated),
    E("SystemInfo::GetDyingMessagePointerNative", dying_message),
    E("SystemInfo::GetExecutableSizeMB", exe_size_mb),
    E("SystemInfo::GetGCHeapSize", gc_heap), E("SystemInfo::GetGCUsedSize", gc_used),
    E("SystemInfo::GetGlobalMipBias", get_g_mip_bias), E("SystemInfo::SetGlobalMipBias", set_g_mip_bias),
    E("SystemInfo::SetGCFreeSpaceDivisor", nop_p), E("SystemInfo::SetGCHeapSize", nop_p),
    E("SystemInfo::SetGCReservedHeapSize", nop_p), E("SystemInfo::SetGlobalTexFilter", nop_p),
    E("Time::get_unFixFixedUpdate", get_g_unfix_fixed_update), E("Time::set_unFixFixedUpdate", set_g_unfix_fixed_update),
    E("Time::set_deltaTimeOverride", nop),
    E("Time::set_fixedDeltaTimeNoMax", 0),          // filled in at registration (stock set_fixedDeltaTime)
    E("Transform::Internal_BatchedGetTransformValues", tr_batch_get),
    E("Transform::Internal_BatchedGetTransformValuesWithCount", tr_batch_get_n),
    E("Transform::Internal_BatchedSetTransformValues", tr_batch_set),
    E("Transform::Internal_BatchedSetTransformValuesWithCount", tr_batch_set_n),
    {0},
};

static WINAPI void time_set_fixed_dt(float v) { MAC(f, void (*)(float), "Time::set_fixedDeltaTime"); f(v); }

// Called once, before the Mac player registers its own icalls.
void moon_register_icalls(void (WINAPI *add)(const char *, void *)) {
    int n = 0;
    for (int i = 0; moon_icalls[i].name; i++, n++) {
        void *fn = moon_icalls[i].fn;
        if (!strcmp(moon_icalls[i].name, "UnityEngine.Time::set_fixedDeltaTimeNoMax")) fn = (void *)time_set_fixed_dt;
        add(moon_icalls[i].name, fn);
    }
    fprintf(stderr, "[moon] registered %d Moon engine icalls\n", n);
}

// Wrap engine icalls whose behaviour Moon's API extends. Returns the replacement (Windows
// convention) or NULL to register the engine's own function as usual.
// Moon's NanoProfiler calls this once a frame, which makes it a handy per-frame hook:
// GLADE_SCREENSHOT=<png path>@<frame>[,<frame>...] saves those frames with
// ScreenCapture.CaptureScreenshot ("%d" in the path becomes the frame number). The window itself
// can be hidden by Stage Manager or another Space; a screenshot from outside can't see it.
void glade_watch_tick(int frame);         // watch.c
void glade_rtdump_tick(int frame);        // rtdump.c
void glade_mtl_trace_frame(int on);       // mtltrace.m
void glade_keys_tick(int frame);          // keys.m
void glade_mods_tick(int frame);          // mods.c
void glade_no_app_nap(void);              // appnap.m
void plugins_wwise_debug(int frame);      // loader/plugins.c
void bridge_dump_icall_sigs(const char *path);   // callbacks.c
static const char *obj_name(void *o, char *buf, size_t n);
static void no_cull_forget_all(void);
static int g_frame;                        // frames seen by frame_timings_capture
static WINAPI void frame_timings_capture(void) {
    static int parsed, frames[64], nframes;
    int frame = g_frame;
    static char path[1024];
    if (!parsed) {
        parsed = 1;
        const char *env = getenv("GLADE_SCREENSHOT");
        const char *sep = env ? strrchr(env, '@') : NULL;
        if (sep && (size_t)(sep - env) < sizeof path) {
            memcpy(path, env, sep - env);
            for (const char *q = sep + 1; *q && nframes < 64; q = strchr(q, ',') ? strchr(q, ',') + 1 : "")
                frames[nframes++] = atoi(q);
        }
    }
    if (getenv("GLADE_TRACE_CAPS") && (frame == 1 || frame == 300)) {
        MAC(fs, bool (*)(int, int), "SystemInfo::IsFormatSupported");
        fprintf(stderr, "[moon] frame %d: IsFormatSupported(R32_UInt, Render) = %d\n", frame, fs(37, 3));
    }
    g_frame = ++frame;
    if (frame == 1) glade_no_app_nap();
    no_cull_forget_all();
    const char *setg = getenv("GLADE_SET_GLOBAL");     // "name=x,y,z,w;...": debugging, force shader globals
    if (setg) {
        MAC(set_vec, void (*)(int, float *), "Shader::SetGlobalVectorImpl_Injected");
        MAC(prop_id, int (*)(void *), "Shader::PropertyToID");
        DLL(string_new, void *(WINAPI *)(const char *), "il2cpp_string_new");
        char list[1024]; snprintf(list, sizeof list, "%s", setg);
        char *save = NULL;
        for (char *e = strtok_r(list, ";", &save); e; e = strtok_r(NULL, ";", &save)) {
            char *eq = strchr(e, '=');
            if (!eq) continue;
            *eq = 0;
            float v[4] = {0};
            sscanf(eq + 1, "%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3]);
            set_vec(prop_id(string_new(e)), v);
        }
    }
    const char *white = getenv("GLADE_WHITE_MAINTEX");  // "renderer,...": debugging, give their materials a white _MainTex
    if (white && frame % 30 == 0) {
        MAC(find_all, void *(*)(void *), "Object::FindObjectsOfType");
        MAC(get_go, void *(*)(void *), "Component::get_gameObject");
        MAC(r_mat, void *(*)(void *), "Renderer::GetSharedMaterial");
        MAC(set_tex, void (*)(void *, int, void *), "Material::SetTextureImpl");
        MAC(white_tex, void *(*)(void), "Texture2D::get_whiteTexture");
        MAC(prop_id, int (*)(void *), "Shader::PropertyToID");
        DLL(string_new, void *(WINAPI *)(const char *), "il2cpp_string_new");
        uint8_t *arr = find_all(renderer_type());
        size_t len = arr ? *(size_t *)(arr + 24) : 0;
        for (size_t i = 0; i < len; i++) {
            void *r = *(void **)(arr + 32 + 8 * i);
            char nm[96];
            obj_name(get_go(r), nm, sizeof nm);
            if (!strstr(white, nm)) continue;
            void *mat = r_mat(r);
            if (mat) set_tex(mat, prop_id(string_new("_MainTex")), white_tex());
        }
    }
    glade_watch_tick(frame);
    glade_rtdump_tick(frame);
    glade_keys_tick(frame);
    if (frame == 1 && getenv("GLADE_ICALL_SIGS")) {     // installer: icall signatures, then quit
        bridge_dump_icall_sigs(getenv("GLADE_ICALL_SIGS"));
        fflush(NULL);
        _exit(0);
    }
    plugins_wwise_debug(frame);
    const char *sample_at = getenv("GLADE_SAMPLE_AT");   // "<frame>[:<seconds>]": profile with macOS sample(1)
    if (sample_at && frame == atoi(sample_at)) {
        char pid[16], secs[16], path[1100];
        snprintf(pid, sizeof pid, "%d", getpid());
        snprintf(secs, sizeof secs, "%d", strchr(sample_at, ':') ? atoi(strchr(sample_at, ':') + 1) : 10);
        snprintf(path, sizeof path, "%s/sample_%d.txt", getenv("GLADE_SAMPLE_DIR") ? getenv("GLADE_SAMPLE_DIR") : "/tmp", frame);
        char *argv[] = {"/usr/bin/sample", pid, secs, "-mayDie", "-file", path, NULL};
        pid_t child;
        extern char **environ;
        if (posix_spawn(&child, argv[0], NULL, NULL, argv, environ) == 0)
            fprintf(stderr, "[moon] frame %d: sampling for %s s into %s\n", frame, secs, path);
    }
    static int mtl_frame = -1;
    if (mtl_frame == -1) mtl_frame = getenv("GLADE_MTL_TRACE") ? atoi(getenv("GLADE_MTL_TRACE")) : 0;
    if (mtl_frame > 0) glade_mtl_trace_frame(frame >= mtl_frame && frame <= mtl_frame + 1);   // two frames: one full frame sits between hooks
    // Moon's profiler hook runs twice a frame once the title screen is up, so the frame rate and
    // the mods' per-frame callback go by the engine's own frame count.
    MAC(unity_frame_count, int (*)(void), "Time::get_frameCount");
    static int last_unity_frame = -1;
    int uf = unity_frame_count();
    if (uf != last_unity_frame) {
        last_unity_frame = uf;
        glade_mods_tick(uf);
        // GLADE_FRAMETIMES=<file>: every frame's time, for tools/bench.py ("<frame> <ms> <unix time>").
        static FILE *ft_file;
        static int ft_state = -1;
        static struct timespec ft_last;
        if (ft_state < 0) {
            const char *p = getenv("GLADE_FRAMETIMES");
            ft_file = p ? fopen(p, "w") : NULL;
            if (ft_file) setvbuf(ft_file, NULL, _IOFBF, 1 << 16);
            ft_state = ft_file != NULL;
        }
        if (ft_state) {
            struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
            if (ft_last.tv_sec) {
                struct timespec wall; clock_gettime(CLOCK_REALTIME, &wall);
                fprintf(ft_file, "%d %.3f %.3f\n", uf, (now.tv_sec - ft_last.tv_sec) * 1e3 + (now.tv_nsec - ft_last.tv_nsec) / 1e6,
                        wall.tv_sec + wall.tv_nsec / 1e9);
                if (uf % 60 == 0) fflush(ft_file);
            }
            ft_last = now;
        }
        static int fps_log = -1;     // read once: getenv takes a lock, and the gc suspends threads anywhere
        if (fps_log < 0) fps_log = getenv("GLADE_FPS") != NULL;
        if (uf % 120 == 0 && fps_log) {           // frame rate, every 120 frames
            static struct timespec last;
            struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
            if (last.tv_sec) {
                double dt = (double)(now.tv_sec - last.tv_sec) + (now.tv_nsec - last.tv_nsec) / 1e9;
                fprintf(stderr, "[moon] frame %d (hook %d): %.1f fps\n", uf, frame, 120 / dt);
            }
            last = now;
        }
    }
    for (int i = 0; i < nframes; i++) {
        if (frames[i] != frame) continue;
        char file[1100];
        snprintf(file, sizeof file, path, frame);
        DLL(string_new, void *(WINAPI *)(const char *), "il2cpp_string_new");
        MAC(capture, void (*)(void *, int, int), "ScreenCapture::CaptureScreenshot");
        capture(string_new(file), 1, 1);       // superSize 1, StereoScreenCaptureMode.LeftEye
        fprintf(stderr, "[moon] screenshot of frame %d -> %s\n", frame, file);
    }
}
static WINAPI uint32_t frame_timings_latest(uint32_t n, void *timings) { (void)n; (void)timings; return 0; }
static bool tracing(void);   // frame trace, below
// ---- culling: Moon's struct layouts <-> stock 2018.4 ---------------------------------------
// Moon's ScriptableCullingParameters inserts int m_NoCullingMask at 0xC8 (everything after moves
// 8 bytes) and appends RendererCullingParameters rendererCulling (0xC8 bytes) at 0x624.
// Moon's CullResults inserts visibleRendererCategories and onRendererCategoriesReady at 0x18, so
// visibleRenderers and cullResults move from 0x18/0x20 to 0x28/0x30. The stock player reads and
// writes its own layouts, so both culling calls go through stock-layout copies.
// TODO: Moon's native culling also sorts visible renderers into rendererCulling's categories
// (by Renderer.m_CullingCategoryMask) and depth slices; categories stay empty for now.
enum { STOCK_CULLPARAMS = 0x620, MOON_NOCULL = 0xC8, MOON_REST = 0xD0, STOCK_REST = 0xC8, REST_LEN = 0x61C - 0xC8,
       MOON_RENDERER_CULLING = 0x624, RENDERER_CULLING_LEN = 0xC8 };
static void params_moon_to_stock(const uint8_t *moon, uint8_t *stock) {
    memset(stock, 0, STOCK_CULLPARAMS);
    memcpy(stock, moon, MOON_NOCULL);
    memcpy(stock + STOCK_REST, moon + MOON_REST, REST_LEN);
}
static bool (*real_get_cull_params)(void *, bool, void *, int);
static WINAPI bool ov_get_cull_params(void *camera, bool stereo, uint8_t *moon, int size) {
    uint8_t stock[STOCK_CULLPARAMS] __attribute__((aligned(16)));
    memset(stock, 0, sizeof stock);
    bool ok = real_get_cull_params(camera, stereo, stock, STOCK_CULLPARAMS);
    if (tracing()) {
        MAC(get_go, void *(*)(void *), "Component::get_gameObject");
        char nm[96];
        fprintf(stderr, "[trace %d] GetCullingParameters('%s') -> %d, noCullingMask %#x\n", g_frame, obj_name(get_go(camera), nm, sizeof nm), ok,
                cam_get_no_cull(camera));
    }
    if (size < MOON_RENDERER_CULLING + RENDERER_CULLING_LEN) {
        fprintf(stderr, "[moon] ScriptableCullingParameters is %d bytes, expected Moon's %d\n", size, MOON_RENDERER_CULLING + RENDERER_CULLING_LEN);
        return false;
    }
    memset(moon, 0, size);
    memcpy(moon, stock, MOON_NOCULL);
    *(int32_t *)(moon + MOON_NOCULL) = cam_get_no_cull(camera);
    memcpy(moon + MOON_REST, stock + STOCK_REST, REST_LEN);
    return ok;
}
// main cull result -> its no-cull companion (see ov_cull), for this frame's DrawRenderers calls
static struct { void *main, *all; int32_t mask; } no_cull_pairs[8];
static int no_cull_next;
static void no_cull_note(void *main, void *all, int32_t mask) {
    for (int i = 0; i < 8; i++)               // a new result at an old address: forget the old pairing
        if (no_cull_pairs[i].main == main) no_cull_pairs[i].main = no_cull_pairs[i].all = NULL;
    if (!all) return;
    no_cull_pairs[no_cull_next].main = main;
    no_cull_pairs[no_cull_next].all = all;
    no_cull_pairs[no_cull_next].mask = mask;
    no_cull_next = (no_cull_next + 1) % 8;
}
static void no_cull_forget_all(void) { memset(no_cull_pairs, 0, sizeof no_cull_pairs); }   // cull results live one frame
static void *no_cull_for(void *main, int32_t layers) {
    if (!main) return NULL;
    for (int i = 0; i < 8; i++)
        if (no_cull_pairs[i].main == main && !(layers & ~no_cull_pairs[i].mask)) return no_cull_pairs[i].all;
    return NULL;
}
// ---- Moon's renderer culling categories ----------------------------------------------------
// Moon's native culling also sorts visible renderers into the categories the pipeline asks for
// in ScriptableCullingParameters.rendererCulling (water, lights, god rays, emissives, ...), per
// depth slice where asked, and hands them over as renderer instance ids through
// CullResults.visibleRendererCategories and onRendererCategoriesReady. Stock culling has no
// categories, so this rebuilds them after the stock cull: renderers with a category mask that are
// enabled, on a culled layer and inside the frustum. The game pre-allocates the result array and
// each category's slice array; the id arrays are allocated here.
typedef struct { int32_t unique, missed; Arr *slices; } cat_result;   // RendererCullingCategoryResults
typedef struct { int32_t count, pad; Arr *ids; } cat_slice;           // .Slice
static int instance_id(void *obj) {
    MAC(id_offset, int (*)(void), "Object::GetOffsetOfInstanceIDInCPlusPlusObject");
    static int off = -1;
    if (off < 0) off = id_offset();
    uint8_t *native = *(uint8_t **)((uint8_t *)obj + 0x10);   // Object.m_CachedPtr
    return native ? *(int32_t *)(native + off) : 0;
}
static Arr *int_array(Arr *old, int n) {
    if (old && (int)old->length >= n) return old;
    DLL(get_corlib, void *(WINAPI *)(void), "il2cpp_get_corlib");
    DLL(class_from_name, void *(WINAPI *)(void *, const char *, const char *), "il2cpp_class_from_name");
    DLL(array_new, Arr *(WINAPI *)(void *, uintptr_t), "il2cpp_array_new");
    static void *int_class;
    if (!int_class) int_class = class_from_name(get_corlib(), "System", "Int32");
    return array_new(int_class, (uintptr_t)(n > 16 ? n : 16));
}
typedef struct { void *r; uint32_t mask; float zmin, zmax; } cat_candidate;
int glade_cat_candidates, glade_cat_renderers;
static void fill_categories(const uint8_t *moon_params, const uint8_t *stock_params, uint8_t *moon_results) {
    Arr *out = *(Arr **)(moon_results + 0x18);
    const uint8_t *rc = moon_params + 0x624;
    int ncat = *(const int32_t *)(rc + 0xA0);
    if (!out || ncat <= 0) return;
    // Candidates: renderers with a category mask. Scanning every renderer is slow (thousands), so
    // the scan runs every 60 frames or after a script changed a mask; in between the candidates
    // are kept as instance ids and looked up again each frame, so destroyed ones drop out.
    static int *cand_ids; static int ncand_ids, cap_cand_ids, scan_frame = -1000;
    static cat_candidate *cand; static int ncand, cap_cand, cand_frame = -1;
    MAC(from_id, void *(*)(int), "Object::FindObjectFromInstanceID");
    if (cand_frame != g_frame) {
        cand_frame = g_frame;
        if (g_frame - scan_frame >= 60 || cat_masks_changed) {
            scan_frame = g_frame;
            cat_masks_changed = 0;
            ncand_ids = 0;
            MAC(find_all, void *(*)(void *), "Object::FindObjectsOfType");
            Arr *all = find_all(renderer_type());
            for (int i = 0; i < ARRN(all); i++) {
                void *r = AREL(all, void *, i);
                if (!ren_get_cull(r)) continue;
                if (ncand_ids == cap_cand_ids) { cap_cand_ids = cap_cand_ids ? 2 * cap_cand_ids : 256; cand_ids = realloc(cand_ids, cap_cand_ids * sizeof *cand_ids); }
                cand_ids[ncand_ids++] = instance_id(r);
            }
            glade_cat_renderers = ARRN(all);
        }
        ncand = 0;
        if (cap_cand < ncand_ids) { cap_cand = ncand_ids; cand = realloc(cand, cap_cand * sizeof *cand); }
        for (int i = 0; i < ncand_ids; i++) {
            void *r = from_id(cand_ids[i]);
            if (r) cand[ncand++] = (cat_candidate){r, ren_get_cull(r), 0, 0};
        }
        glade_cat_candidates = ncand;
    }
    // Visible ones: enabled, not hidden by Moon, layer in the culling mask, bounds in the frustum.
    MAC(r_enabled, u8 (*)(void *), "Renderer::get_enabled");
    MAC(r_bounds, void (*)(void *, float *), "Renderer::get_bounds_Injected");
    MAC(get_go, void *(*)(void *), "Component::get_gameObject");
    MAC(go_layer, int (*)(void *), "GameObject::get_layer");
    uint32_t layers = *(const uint32_t *)(stock_params + 0xC4);
    int nplanes = *(const int32_t *)(stock_params + 0xC0);
    const float *planes = (const float *)(stock_params + 0x20);
    static cat_candidate *vis; static int cap_vis;
    if (cap_vis < ncand) { cap_vis = ncand; vis = realloc(vis, cap_vis * sizeof *vis); }
    int nvis = 0;
    for (int i = 0; i < ncand; i++) {
        void *r = cand[i].r;
        props *p = state(r, 0);
        if (!r_enabled(r) || (p && (p->bits & B_HIDDEN))) continue;
        if (!(layers & (1u << go_layer(get_go(r))))) continue;
        float b[6];
        r_bounds(r, b);                          // center xyz, extents xyz
        int inside = 1;
        for (int k = 0; k < nplanes && inside; k++) {
            const float *pl = planes + 4 * k;
            float d = pl[0] * b[0] + pl[1] * b[1] + pl[2] * b[2] + pl[3];
            float rad = fabsf(pl[0]) * b[3] + fabsf(pl[1]) * b[4] + fabsf(pl[2]) * b[5];
            if (d + rad < 0) inside = 0;
        }
        if (!inside) continue;
        vis[nvis++] = (cat_candidate){r, cand[i].mask, b[2] - b[5], b[2] + b[5]};
    }
    // Slices: z boundaries, far to near; slice k is [z[k+1], z[k]], the last one everything nearer.
    int nz = *(const int32_t *)(rc + 0xA4 + 0x1C);
    const float *z = (const float *)(rc + 0xA4);
    static int *ids; static int cap_ids;
    if (cap_ids < nvis + 1) { cap_ids = nvis + 64; ids = realloc(ids, cap_ids * sizeof *ids); }
    for (int c = 0; c < ncat && c < (int)out->length; c++) {
        cat_result *res = &AREL(out, cat_result, c);
        uint32_t mask = ((const uint32_t *)rc)[c];
        int per_slice = rc[0x50 + c];
        int nslices = ARRN(res->slices);
        int unique = 0;
        for (int s = 0; s < nslices; s++) {
            cat_slice *sl = &AREL(res->slices, cat_slice, s);
            int n = 0;
            float hi = per_slice && s < nz ? z[s] : INFINITY, lo = per_slice && s + 1 < nz ? z[s + 1] : -INFINITY;
            for (int i = 0; i < nvis; i++) {
                if (!(vis[i].mask & mask)) continue;
                if (per_slice && (vis[i].zmax < lo || vis[i].zmin > hi)) continue;
                ids[n++] = instance_id(vis[i].r);
            }
            sl->ids = int_array(sl->ids, n);
            memcpy(sl->ids->data, ids, n * sizeof *ids);
            sl->count = n;
            if (!per_slice || s == 0) unique += 0;
        }
        for (int i = 0; i < nvis; i++) if (vis[i].mask & mask) unique++;
        res->unique = unique;
        res->missed = 0;
        if (tracing())
            fprintf(stderr, "[trace %d]   category %d (%#x): %d visible\n", g_frame, c, mask, unique);
    }
    // onRendererCategoriesReady(visibleRendererCategories)
    void *cb = *(void **)(moon_results + 0x20);
    if (cb) {
        DLL(obj_class, void *(WINAPI *)(void *), "il2cpp_object_get_class");
        DLL(get_method, void *(WINAPI *)(void *, const char *, int), "il2cpp_class_get_method_from_name");
        DLL(invoke, void *(WINAPI *)(void *, void *, void **, void **), "il2cpp_runtime_invoke");
        static void *invoke_method;
        if (!invoke_method) invoke_method = get_method(obj_class(cb), "Invoke", 1);
        void *args[1] = {out}, *exc = NULL;
        if (invoke_method) invoke(invoke_method, cb, args, &exc);
        if (exc) fprintf(stderr, "[moon] onRendererCategoriesReady threw\n");
    }
}

static void (*real_cull)(void *, void *, void *);

// ---- per-slice culling ----------------------------------------------------------------------
// Moon draws its depth slices with FilterRenderersSettings.boundsZMin/Max, so each slice only
// draws the renderers in its depth band. Stock ignores those fields: every slice drew every
// renderer, clipped in the shader, which multiplied the render thread's work. Now a slice's
// DrawRenderers (recognised by the _LayeredRender range the game set
// just before) gets a cull of only that band: the camera frustum plus two planes in z.
// GLADE_NO_SLICE_CULL turns this off.
static struct {
    uint8_t params[STOCK_CULLPARAMS] __attribute__((aligned(16)));
    void *render_loop;                        // ScriptableRenderContext value (its m_Ptr), not the caller's pointer
    void *main, *lists[3];
    int frame;
} slice_main;
static struct { int frame; float zmin, zmax; void *result; } slice_cache[16];
static int slice_cache_next;
static float slice_near, slice_far; static int slice_active;
static void *slice_lists[3];                  // scratch lists, so the band culls leave the main lights alone
static void slice_cull_note(const uint8_t *params, void *render_loop, void **results) {
    memcpy(slice_main.params, params, STOCK_CULLPARAMS);
    slice_main.render_loop = *(void **)render_loop;
    slice_main.main = results[3];
    memcpy(slice_main.lists, results, sizeof slice_main.lists);
    slice_main.frame = g_frame;
}
static void *slice_cull(float zmin, float zmax) {
    for (int i = 0; i < 16; i++)
        if (slice_cache[i].frame == g_frame && slice_cache[i].zmin == zmin && slice_cache[i].zmax == zmax) return slice_cache[i].result;
    if (!slice_lists[0]) {                    // three fresh List<T>s of the same types, kept alive
        DLL(obj_class, void *(WINAPI *)(void *), "il2cpp_object_get_class");
        DLL(object_new, void *(WINAPI *)(void *), "il2cpp_object_new");
        DLL(get_method, void *(WINAPI *)(void *, const char *, int), "il2cpp_class_get_method_from_name");
        DLL(invoke, void *(WINAPI *)(void *, void *, void **, void **), "il2cpp_runtime_invoke");
        DLL(gchandle_new, uint32_t (WINAPI *)(void *, bool), "il2cpp_gchandle_new");
        for (int k = 0; k < 3; k++) {
            void *klass = obj_class(slice_main.lists[k]);
            void *o = object_new(klass), *exc = NULL;
            invoke(get_method(klass, ".ctor", 0), o, NULL, &exc);
            gchandle_new(o, false);
            slice_lists[k] = o;
        }
    }
    uint8_t p[STOCK_CULLPARAMS] __attribute__((aligned(16)));
    memcpy(p, slice_main.params, sizeof p);
    int32_t *count = (int32_t *)(p + 0xC0);
    if (*count > 8) return NULL;
    float *pl = (float *)(p + 0x20) + 4 * *count;
    const float margin = 0.5f;
    pl[0] = 0; pl[1] = 0; pl[2] = 1;  pl[3] = -(zmin - margin);   // z >= zmin
    pl[4] = 0; pl[5] = 0; pl[6] = -1; pl[7] = zmax + margin;      // z <= zmax
    *count += 2;
    void *r[5] = {slice_lists[0], slice_lists[1], slice_lists[2], NULL, NULL};
    real_cull(p, &slice_main.render_loop, r);
    slice_cache[slice_cache_next].frame = g_frame;
    slice_cache[slice_cache_next].zmin = zmin;
    slice_cache[slice_cache_next].zmax = zmax;
    slice_cache[slice_cache_next].result = r[3];
    slice_cache_next = (slice_cache_next + 1) % 16;
    return r[3];
}
static WINAPI void ov_cull(uint8_t *moon_params, void *render_loop, uint8_t *moon_results) {
    uint8_t params[STOCK_CULLPARAMS] __attribute__((aligned(16)));
    params_moon_to_stock(moon_params, params);
    int32_t *cull_flags = (int32_t *)(params + 0x1A4);   // stock m_CullingFlags
    if (tracing()) fprintf(stderr, "[trace %d] cull flags %#x planes %d mask %#x\n", g_frame, *cull_flags,
                           *(int32_t *)(params + 0xC0), *(int32_t *)(params + 0xC4));
    if (tracing()) {                                     // LODParameters camera position, then the planes at 0x20
        const float *cp = (const float *)(params + 4), *pl = (const float *)(params + 0x20);
        fprintf(stderr, "[trace %d]   camera at (%g %g %g) ortho %d\n", g_frame, cp[0], cp[1], cp[2], *(int32_t *)params);
        for (int k = 0; k < *(int32_t *)(params + 0xC0) && k < 10; k++)
            fprintf(stderr, "[trace %d]   plane %d (%g %g %g) %g\n", g_frame, k, pl[4 * k], pl[4 * k + 1], pl[4 * k + 2], pl[4 * k + 3]);
    }
    if (tracing()) {                                     // Moon's rendererCulling: requested categories, slices
        const uint8_t *rc = moon_params + 0x624;
        int n = *(const int32_t *)(rc + 0xA0), ns = *(const int32_t *)(rc + 0xA4 + 0x1C);
        for (int k = 0; k < n && k < 16; k++)
            fprintf(stderr, "[trace %d]   category %d mask %#x list %d perSlice %d slices %d\n", g_frame, k, ((const uint32_t *)rc)[k],
                    rc[0x40 + k], rc[0x50 + k], ((const int32_t *)(rc + 0x60))[k]);
        fprintf(stderr, "[trace %d]   slice z:", g_frame);
        for (int k = 0; k < ns && k < 7; k++) fprintf(stderr, " %g", ((const float *)(rc + 0xA4))[k]);
        fprintf(stderr, "  results array %p callback %p\n", *(void **)(moon_results + 0x18), *(void **)(moon_results + 0x20));
    }
    if (getenv("GLADE_NO_OCCLUSION")) *cull_flags &= ~2;   // debugging: CullFlag.OcclusionCull off
    void *results[5] = {
        *(void **)(moon_results + 0x00), *(void **)(moon_results + 0x08), *(void **)(moon_results + 0x10),
        *(void **)(moon_results + 0x28), *(void **)(moon_results + 0x30),
    };
    // Moon's m_NoCullingMask: layers its culling never frustum-culls (the GUI layer, drawn later
    // with the GUI camera's matrices). Stock culling knows no such thing, so cull those layers a
    // second time with a frustum that holds everything; DrawRenderers calls limited to those layers
    // get that result instead.
    int32_t no_cull = *(int32_t *)(moon_params + MOON_NOCULL);
    void *no_cull_result = NULL;
    if (no_cull) {
        uint8_t all[STOCK_CULLPARAMS] __attribute__((aligned(16)));
        memcpy(all, params, sizeof all);
        float *planes = (float *)(all + 0x20);        // six planes of a huge box, so nothing is culled
        static const float box[6][4] = {{1, 0, 0, 1e9f}, {-1, 0, 0, 1e9f}, {0, 1, 0, 1e9f}, {0, -1, 0, 1e9f}, {0, 0, 1, 1e9f}, {0, 0, -1, 1e9f}};
        memcpy(planes, box, sizeof box);
        *(int32_t *)(all + 0xC0) = 6;                 // m_CullingPlaneCount
        *(int32_t *)(all + 0xC4) = no_cull;           // m_CullingMask
        *(int32_t *)(all + 0x1A4) &= ~2;              // no occlusion culling
        void *r2[5] = {results[0], results[1], results[2], results[3], results[4]};
        real_cull(all, render_loop, r2);               // first: the main cull below refills the light lists
        no_cull_result = r2[3];
    }
    real_cull(params, render_loop, results);
    no_cull_note(results[3], no_cull_result, no_cull);
    slice_cull_note(params, render_loop, results);
    if (!getenv("GLADE_NO_CATEGORIES")) {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        fill_categories(moon_params, params, moon_results);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        static double total; static int calls;
        total += (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        static int fps_log = -1;
        if (fps_log < 0) fps_log = getenv("GLADE_FPS") != NULL;
        if (++calls % 600 == 0 && fps_log) {
            extern int glade_cat_candidates, glade_cat_renderers;
            fprintf(stderr, "[moon] culling categories: %.2f ms per cull (%d of %d renderers have categories)\n", total / 600,
                    glade_cat_candidates, glade_cat_renderers);
            total = 0;
        }
    }
    memcpy(moon_results, results, 3 * sizeof(void *));
    *(void **)(moon_results + 0x28) = results[3];
    *(void **)(moon_results + 0x30) = results[4];
}

// ---- frame trace ----------------------------------------------------------------------------
// GLADE_TRACE_FRAME=<n>: log the blits and draws issued during frame n (and n+1): material and
// shader names and render targets, to see which pass produces what reaches the screen.
static int trace_frame = -2;
static bool tracing(void) {
    if (trace_frame == -2) { const char *e = getenv("GLADE_TRACE_FRAME"); trace_frame = e ? atoi(e) : -1; }
    return trace_frame >= 0 && (g_frame == trace_frame || g_frame == trace_frame + 1);
}
static void utf16_to(const void *str, char *out, size_t n) {
    size_t i = 0;
    if (str) {
        int len = *(const int32_t *)((const uint8_t *)str + 16);
        const uint16_t *c = (const uint16_t *)((const uint8_t *)str + 20);
        for (; i + 1 < n && (int)i < len; i++) out[i] = c[i] < 128 ? (char)c[i] : '?';
    }
    out[i] = 0;
}
static const char *obj_name(void *o, char *buf, size_t n) {
    MAC(get_name, void *(*)(void *), "Object::GetName");
    if (!o) { snprintf(buf, n, "null"); return buf; }
    utf16_to(get_name(o), buf, n);
    return buf;
}
static const char *mat_desc(void *m, char *buf, size_t n) {
    MAC(get_shader, void *(*)(void *), "Material::get_shader");
    char a[128], b[160];
    if (!m) { snprintf(buf, n, "no material"); return buf; }
    snprintf(buf, n, "%s [%s]", obj_name(m, a, sizeof a), obj_name(get_shader(m), b, sizeof b));
    return buf;
}
static const char *rtid_desc(const int32_t *id, char *buf, size_t n) {   // RenderTargetIdentifier
    if (!id) { snprintf(buf, n, "null"); return buf; }
    if (id[0] == -2 && id[2]) {                // a RenderTexture by instance ID: name, size, format
        MAC(find, void *(*)(int), "Object::FindObjectFromInstanceID");
        MAC(fmt, int (*)(void *), "RenderTexture::get_format");
        MAC(w, int (*)(void *), "Texture::GetDataWidth");
        MAC(h, int (*)(void *), "Texture::GetDataHeight");
        void *rt = find(id[2]);
        char nm[96];
        if (rt) { snprintf(buf, n, "rt %d '%s' %dx%d format %d", id[2], obj_name(rt, nm, sizeof nm), w(rt), h(rt), fmt(rt)); return buf; }
    }
    snprintf(buf, n, "rt(type %d name %d inst %d)", id[0], id[1], id[2]);
    return buf;
}
static void (*real_cb_blit_tex)(void *, void *, void *, void *, int, void *, void *);
static WINAPI void tr_cb_blit_tex(void *cb, void *tex, int32_t *dst, void *mat, int pass, void *scale, void *offset) {
    if (tracing()) { char a[128], b[64], c[300];
        fprintf(stderr, "[trace %d] cb.Blit tex %s -> %s with %s pass %d\n", g_frame, obj_name(tex, a, sizeof a), rtid_desc(dst, b, sizeof b), mat_desc(mat, c, sizeof c), pass); }
    real_cb_blit_tex(cb, tex, dst, mat, pass, scale, offset);
}
static void (*real_cb_blit_id)(void *, void *, void *, void *, int, void *, void *);
static WINAPI void tr_cb_blit_id(void *cb, int32_t *src, int32_t *dst, void *mat, int pass, void *scale, void *offset) {
    if (tracing()) { char a[64], b[64], c[300];
        fprintf(stderr, "[trace %d] cb.Blit %s -> %s with %s pass %d\n", g_frame, rtid_desc(src, a, sizeof a), rtid_desc(dst, b, sizeof b), mat_desc(mat, c, sizeof c), pass); }
    real_cb_blit_id(cb, src, dst, mat, pass, scale, offset);
}
static void (*real_blit_mat)(void *, void *, void *, int, bool);
static WINAPI void tr_blit_mat(void *src, void *dst, void *mat, int pass, bool set_rt) {
    if (tracing()) { char a[128], b[128], c[300];
        fprintf(stderr, "[trace %d] Graphics.Blit %s -> %s with %s pass %d\n", g_frame, obj_name(src, a, sizeof a), obj_name(dst, b, sizeof b), mat_desc(mat, c, sizeof c), pass); }
    real_blit_mat(src, dst, mat, pass, set_rt);
}
static void (*real_blit2)(void *, void *);
static WINAPI void tr_blit2(void *src, void *dst) {
    if (tracing()) { char a[128], b[128];
        fprintf(stderr, "[trace %d] Graphics.Blit %s -> %s\n", g_frame, obj_name(src, a, sizeof a), obj_name(dst, b, sizeof b)); }
    real_blit2(src, dst);
}
static void (*real_cb_draw_mesh)(void *, void *, void *, void *, int, int, void *);
static WINAPI void tr_cb_draw_mesh(void *cb, void *mesh, void *m4, void *mat, int sub, int pass, void *props) {
    if (tracing()) { char a[128], c[300];
        fprintf(stderr, "[trace %d] cb.DrawMesh %s with %s pass %d\n", g_frame, obj_name(mesh, a, sizeof a), mat_desc(mat, c, sizeof c), pass); }
    real_cb_draw_mesh(cb, mesh, m4, mat, sub, pass, props);
}
static void (*real_cb_draw_proc)(void *, void *, void *, int, int, int, int, void *);
static WINAPI void tr_cb_draw_proc(void *cb, void *m4, void *mat, int pass, int topo, int vc, int ic, void *props) {
    const char *skip = getenv("GLADE_SKIP_PASS");      // "<shader>:<pass>[,...]": debugging, drop those draws
    if (skip && mat) {
        char c[300], want[300];
        MAC(get_shader, void *(*)(void *), "Material::get_shader");
        obj_name(get_shader(mat), c, sizeof c);
        snprintf(want, sizeof want, "%s:%d", c, pass);
        for (const char *q = skip; q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : NULL)   // comma list
            if (!strncmp(q, want, strlen(want)) && (q[strlen(want)] == ',' || !q[strlen(want)])) return;
    }
    const char *show = getenv("GLADE_SHOW_RT");        // "<RenderTexture instance id>": debugging
    if (show && mat) {                                  // show that render texture in the final blit
        char c[160];
        MAC(get_shader, void *(*)(void *), "Material::get_shader");
        obj_name(get_shader(mat), c, sizeof c);
        if (!strcmp(c, "Hidden/BlitCopyTriFinal") || !strcmp(c, "Hidden/Uber Sein Post Processing")) {
            MAC(find, void *(*)(int), "Object::FindObjectFromInstanceID");
            MAC(prop_id, int (*)(void *), "Shader::PropertyToID");
            MAC(set_tex, void (*)(void *, int, void *), "Material::SetTextureImpl");
            DLL(string_new, void *(WINAPI *)(const char *), "il2cpp_string_new");
            void *rt = NULL;
            if (show[0] == '-' || (show[0] >= '0' && show[0] <= '9')) rt = find(atoi(show));
            else {                                      // a render texture name (substring)
                MAC(find_incl, void *(*)(void *), "Resources::FindObjectsOfTypeAll");
                static void *rt_type;
                if (!rt_type) rt_type = type_object("UnityEngine.CoreModule", "UnityEngine", "RenderTexture");
                uint8_t *arr = rt_type ? find_incl(rt_type) : NULL;
                size_t len = arr ? *(size_t *)(arr + 24) : 0;
                for (size_t i = 0; i < len && !rt; i++) {
                    char nm[128];
                    void *o = *(void **)(arr + 32 + 8 * i);
                    if (strstr(obj_name(o, nm, sizeof nm), show)) rt = o;
                }
            }
            if (rt) set_tex(mat, prop_id(string_new("_MainTex")), rt);
            static int said;
            if (!said++) { char rn[96]; fprintf(stderr, "[moon] GLADE_SHOW_RT: %s '%s' into %s\n", rt ? "showing" : "no object", rt ? obj_name(rt, rn, sizeof rn) : show, c); }
        }
    }
    if (tracing()) { char c[300];
        fprintf(stderr, "[trace %d] cb.DrawProcedural %d verts with %s pass %d\n", g_frame, vc, mat_desc(mat, c, sizeof c), pass); }
    real_cb_draw_proc(cb, m4, mat, pass, topo, vc, ic, props);
}
static void (*real_cb_set_rt)(void *, void *, int, int, int, int);
static WINAPI void tr_cb_set_rt(void *cb, int32_t *rt, int a1, int a2, int a3, int a4) {
    if (tracing()) { char b[64]; fprintf(stderr, "[trace %d] cb.SetRenderTarget %s\n", g_frame, rtid_desc(rt, b, sizeof b)); }
    real_cb_set_rt(cb, rt, a1, a2, a3, a4);
}
static void (*real_cb_set_gvec)(void *, int, float *);
static WINAPI void tr_cb_set_gvec(void *cb, int id, float *v) {   // CommandBuffer.SetGlobalVector: Moon's slice params
    static int layered = -1;
    if (layered == -1) {
        MAC(prop_id, int (*)(void *), "Shader::PropertyToID");
        DLL(string_new, void *(WINAPI *)(const char *), "il2cpp_string_new");
        layered = prop_id(string_new("_LayeredRender"));
    }
    const char *force = getenv("GLADE_CB_SET_GLOBAL");   // "name=x,y,z,w;...": debugging, replace these values
    float forced[4];
    if (force) {
        MAC(prop_id, int (*)(void *), "Shader::PropertyToID");
        DLL(string_new, void *(WINAPI *)(const char *), "il2cpp_string_new");
        char list[1024]; snprintf(list, sizeof list, "%s", force);
        char *save = NULL;
        for (char *e = strtok_r(list, ";", &save); e; e = strtok_r(NULL, ";", &save)) {
            char *eq = strchr(e, '=');
            if (!eq) continue;
            *eq = 0;
            if (prop_id(string_new(e)) != id) continue;
            memset(forced, 0, sizeof forced);
            sscanf(eq + 1, "%f,%f,%f,%f", &forced[0], &forced[1], &forced[2], &forced[3]);
            v = forced;
        }
    }
    if (id == layered) {                      // (zFar - zNear, zNear, zFar, expand); expand 0 = slicing off
        slice_active = v[3] != 0;
        slice_near = v[1]; slice_far = v[2];
    }
    if (tracing() && id == layered)
        fprintf(stderr, "[trace %d] cb.SetGlobalVector _LayeredRender (%g %g %g %g)\n", g_frame, v[0], v[1], v[2], v[3]);
    real_cb_set_gvec(cb, id, v);
}
static void (*real_draw_renderers)(void *, void *, void *, void *);
// GLADE_OVERRIDE_SHADER=<shader name>: debugging, draw every DrawRenderers call with a material of
// that shader (pass 0), to tell a shader that outputs nothing from a draw that never happens.
static int override_material_id(void) {
    static int id = -1;
    if (id != -1) return id;
    id = 0;
    DLL(string_new, void *(WINAPI *)(const char *), "il2cpp_string_new");
    DLL(domain_get, void *(WINAPI *)(void), "il2cpp_domain_get");
    DLL(asm_open, void *(WINAPI *)(void *, const char *), "il2cpp_domain_assembly_open");
    DLL(asm_image, void *(WINAPI *)(void *), "il2cpp_assembly_get_image");
    DLL(class_from_name, void *(WINAPI *)(void *, const char *, const char *), "il2cpp_class_from_name");
    DLL(object_new, void *(WINAPI *)(void *), "il2cpp_object_new");
    MAC(find_shader, void *(*)(void *), "Shader::Find");
    MAC(create, void (*)(void *, void *), "Material::CreateWithShader");
    MAC(id_offset, int (*)(void), "Object::GetOffsetOfInstanceIDInCPlusPlusObject");
    void *shader = find_shader(string_new(getenv("GLADE_OVERRIDE_SHADER")));
    void *klass = class_from_name(asm_image(asm_open(domain_get(), "UnityEngine.CoreModule")), "UnityEngine", "Material");
    if (!shader || !klass) { fprintf(stderr, "[moon] GLADE_OVERRIDE_SHADER: no shader %s\n", getenv("GLADE_OVERRIDE_SHADER")); return 0; }
    void *mat = object_new(klass);
    create(mat, shader);
    uint8_t *native = *(uint8_t **)((uint8_t *)mat + 0x10);   // Object.m_CachedPtr
    id = native ? *(int32_t *)(native + id_offset()) : 0;
    fprintf(stderr, "[moon] GLADE_OVERRIDE_SHADER: material %d\n", id);
    return id;
}
static WINAPI void tr_draw_renderers(void *ctx, void *filter, void *draw, void *fsettings) {
    if (getenv("GLADE_OVERRIDE_SHADER")) {
        *(int32_t *)((uint8_t *)draw + 0x128) = override_material_id();   // m_OverrideMaterialInstanceId
        *(int32_t *)((uint8_t *)draw + 0x12C) = 0;                        // m_OverrideMaterialPassIdx
    }
    if (getenv("GLADE_SKIP_LAYERS"))           // debugging: "<hex mask>", leave those layers out of every draw
        ((int32_t *)fsettings)[2] &= ~(int32_t)strtoul(getenv("GLADE_SKIP_LAYERS"), NULL, 16);
    if (getenv("GLADE_NO_SRP_BATCHER")) *(int32_t *)((uint8_t *)draw + 0x130) = 0;   // DrawRendererSettings.useSRPBatcher
    if (getenv("GLADE_DRAW_ALL")) {           // debugging: no layer / rendering-layer filtering
        ((int32_t *)fsettings)[2] = -1;
        ((int32_t *)fsettings)[3] = -1;
    }
    static int counted = -1;
    if (tracing() && counted != g_frame) {    // Moon renderer state in the side table
        counted = g_frame;
        size_t n = 0, hidden = 0, user_off = 0;
        os_unfair_lock_lock(&tab_lock);
        for (size_t i = 0; i < cap; i++) {
            if (!tab || !tab[i].key) continue;
            n++;
            if (tab[i].bits & B_HIDDEN) hidden++;
            if ((tab[i].bits & B_EN_KNOWN) && !(tab[i].bits & B_USER_EN)) user_off++;
        }
        os_unfair_lock_unlock(&tab_lock);
        fprintf(stderr, "[trace %d] side table: %zu objects, %zu moon-hidden, %zu disabled by scripts\n", g_frame, n, hidden, user_off);
        if (getenv("GLADE_TRACE_RENDERERS")) {   // every live renderer: name, state, bounds
            MAC(find_all, void *(*)(void *), "Object::FindObjectsOfType");
            MAC(get_go, void *(*)(void *), "Component::get_gameObject");
            MAC(go_layer, int (*)(void *), "GameObject::get_layer");
            MAC(go_active, u8 (*)(void *), "GameObject::get_activeInHierarchy");
            MAC(r_enabled, u8 (*)(void *), "Renderer::get_enabled");
            MAC(r_visible, u8 (*)(void *), "Renderer::get_isVisible");
            MAC(r_rlm, uint32_t (*)(void *), "Renderer::get_renderingLayerMask");
            MAC(r_bounds, void (*)(void *, float *), "Renderer::get_bounds_Injected");
            void *type = type_object("UnityEngine.CoreModule", "UnityEngine", "Renderer");
            MAC(find_incl, void *(*)(void *), "Resources::FindObjectsOfTypeAll");    // inactive ones too
            const char *only = getenv("GLADE_TRACE_RENDERERS");                     // "1" or a,b,c names
            uint8_t *arr = type ? (strcmp(only, "1") ? find_incl(type) : find_all(type)) : NULL;
            size_t len = arr ? *(size_t *)(arr + 24) : 0;
            fprintf(stderr, "[trace %d] %zu live renderers\n", g_frame, len);
            for (size_t i = 0; i < len; i++) {
                void *r = *(void **)(arr + 32 + 8 * i);
                void *go = get_go(r);
                if (strcmp(only, "1")) {               // name filter
                    char nm0[96]; obj_name(go, nm0, sizeof nm0);
                    int hit = 0;
                    char list[512]; snprintf(list, sizeof list, "%s", only);
                    for (char *q = strtok(list, ","); q; q = strtok(NULL, ",")) if (!strcmp(q, nm0)) hit = 1;
                    if (!hit) continue;
                }
                MAC(go_self, u8 (*)(void *), "GameObject::get_activeSelf");
                fprintf(stderr, "[trace %d] activeSelf %d ", g_frame, go_self(go));
                float bb[6] = {0};
                r_bounds(r, bb);
                char nm[96];
                DLL(obj_class, void *(WINAPI *)(void *), "il2cpp_object_get_class");
                DLL(class_name, const char *(WINAPI *)(void *), "il2cpp_class_get_name");
                fprintf(stderr, "[trace %d] %s", g_frame, class_name(obj_class(r)));
                fprintf(stderr, " renderer '%s' layer %d active %d enabled %d visible %d rlm %#x center (%.1f %.1f %.1f) extents (%.1f %.1f %.1f)\n",
                        obj_name(go, nm, sizeof nm), go_layer(go), go_active(go), r_enabled(r), r_visible(r), r_rlm(r),
                        bb[0], bb[1], bb[2], bb[3], bb[4], bb[5]);
                MAC(r_mat, void *(*)(void *), "Renderer::GetSharedMaterial");
                MAC(m_queue, int (*)(void *), "Material::get_renderQueue");
                MAC(m_shader, void *(*)(void *), "Material::get_shader");
                MAC(m_passes, int (*)(void *), "Material::get_passCount");
                void *mat = r_mat(r);
                if (mat) {
                    char mn[96], sn[128];
                    fprintf(stderr, "[trace %d]   material '%s' shader '%s' queue %d passes %d\n", g_frame, obj_name(mat, mn, sizeof mn),
                            obj_name(m_shader(mat), sn, sizeof sn), m_queue(mat), m_passes(mat));
                    MAC(m_float, float (*)(void *, int), "Material::GetFloatImpl");
                    MAC(m_has, u8 (*)(void *, int), "Material::HasProperty");
                    MAC(prop_id, int (*)(void *), "Shader::PropertyToID");
                    DLL(string_new, void *(WINAPI *)(const char *), "il2cpp_string_new");
                    static const char *const props[] = {"_UberShaderColorMask", "_UberShaderAlphaMask", "_UberShaderCulling",
                                                        "_UberShaderBlendModeDst"};
                    fprintf(stderr, "[trace %d]  ", g_frame);
                    for (int k = 0; k < 4; k++) {
                        int pid = prop_id(string_new(props[k]));
                        if (m_has(mat, pid)) fprintf(stderr, " %s %g", props[k] + 11, m_float(mat, pid));
                    }
                    fprintf(stderr, "\n");
                    MAC(m_color, void (*)(void *, int, float *), "Material::GetColorImpl_Injected");
                    MAC(m_tex, void *(*)(void *, int), "Material::GetTextureImpl");
                    static const char *const vecs[] = {"_MainTex_US_ATLAS", "_MainTex_US_ATLAS_ST", "_Color", "_Screen", "_ScreenMask",
                                                       "_DepthFlipScreen", "_UberShaderParams2"};
                    for (int k = 0; k < 7; k++) {
                        int pid = prop_id(string_new(vecs[k]));
                        float c[4] = {0};
                        if (!m_has(mat, pid)) { fprintf(stderr, "[trace %d]   %s missing\n", g_frame, vecs[k]); continue; }
                        m_color(mat, pid, c);
                        fprintf(stderr, "[trace %d]   %s (%g %g %g %g)\n", g_frame, vecs[k], c[0], c[1], c[2], c[3]);
                    }
                    char tn[96];
                    void *tex = m_tex(mat, prop_id(string_new("_MainTex")));
                    int (*t_fmt)(void *) = (int (*)(void *))bridge_mac_icall("UnityEngine.Texture2D::get_format");
                    int (*t_w)(void *) = (int (*)(void *))bridge_mac_icall("UnityEngine.Texture::GetDataWidth");
                    fprintf(stderr, "[trace %d]   _MainTex '%s' format %d width %d\n", g_frame, tex ? obj_name(tex, tn, sizeof tn) : "null",
                            tex && t_fmt ? t_fmt(tex) : -1, tex && t_w ? t_w(tex) : -1);
                    static int globals_once;
                    void *(*gvec)(int, float *) = (void *(*)(int, float *))bridge_mac_icall("UnityEngine.Shader::GetGlobalVectorImpl_Injected");
                    if (gvec && !globals_once++) {
                        static const char *const g[] = {"_GlobalAlphaCutoff", "_UberShaderGlobalParams", "_UberShaderGlobalParams2"};
                        for (int k = 0; k < 3; k++) {
                            float c[4] = {0};
                            gvec(prop_id(string_new(g[k])), c);
                            fprintf(stderr, "[trace %d]   global %s (%g %g %g %g)\n", g_frame, g[k], c[0], c[1], c[2], c[3]);
                        }
                        float (*gflt)(int) = (float (*)(int))bridge_mac_icall("UnityEngine.Shader::GetGlobalFloatImpl");
                        static const char *const gf[] = {"_GlobalDebugScale", "_GameTime"};
                        for (int k = 0; gflt && k < 2; k++)
                            fprintf(stderr, "[trace %d]   global %s %g\n", g_frame, gf[k], gflt(prop_id(string_new(gf[k]))));
                        if (!gflt) fprintf(stderr, "[trace %d]   no global float getter\n", g_frame);
                    } else if (!gvec) fprintf(stderr, "[trace %d]   no global vector getter\n", g_frame);
                } else fprintf(stderr, "[trace %d]   no material\n", g_frame);
                if (!go_active(go)) {                  // which ancestor is switched off
                    MAC(get_tr, void *(*)(void *), "Component::get_transform");
                    MAC(tr_parent, void *(*)(void *), "Transform::GetParent");
                    char path[1024] = ""; size_t pl = 0;
                    for (void *t = tr_parent(get_tr(r)); t && pl < sizeof path - 128; t = tr_parent(t)) {
                        void *pgo = get_go(t); char pn[96];
                        pl += (size_t)snprintf(path + pl, sizeof path - pl, " < %s%s", obj_name(pgo, pn, sizeof pn), go_self(pgo) ? "" : " (OFF)");
                    }
                    fprintf(stderr, "[trace %d]   parents%s\n", g_frame, path);
                }
            }
        }
        if (getenv("GLADE_TRACE_RENDERERS")) {   // every live MeshFilter: its mesh, vertex count, bounds
            MAC(find_all, void *(*)(void *), "Object::FindObjectsOfType");
            MAC(get_go, void *(*)(void *), "Component::get_gameObject");
            MAC(mf_mesh, void *(*)(void *), "MeshFilter::get_sharedMesh");
            MAC(mesh_vc, int (*)(void *), "Mesh::get_vertexCount");
            MAC(mesh_bounds, void (*)(void *, float *), "Mesh::get_bounds_Injected");
            void *type = type_object("UnityEngine.CoreModule", "UnityEngine", "MeshFilter");
            uint8_t *arr = type ? find_all(type) : NULL;
            size_t len = arr ? *(size_t *)(arr + 24) : 0;
            for (size_t i = 0; i < len; i++) {
                void *mf = *(void **)(arr + 32 + 8 * i);
                void *mesh = mf_mesh(mf);
                float bb[6] = {0};
                if (mesh) mesh_bounds(mesh, bb);
                char a1[96], a2[96];
                fprintf(stderr, "[trace %d] meshfilter '%s' mesh '%s' %d verts extents (%.2f %.2f %.2f)\n", g_frame,
                        obj_name(get_go(mf), a1, sizeof a1), obj_name(mesh, a2, sizeof a2), mesh ? mesh_vc(mesh) : -1, bb[3], bb[4], bb[5]);
            }
        }
        {                                        // every live camera
            MAC(find_all, void *(*)(void *), "Object::FindObjectsOfType");
            MAC(get_go, void *(*)(void *), "Component::get_gameObject");
            MAC(get_tr, void *(*)(void *), "Component::get_transform");
            MAC(tr_pos, void (*)(void *, float *), "Transform::get_position_Injected");
            MAC(c_mask, int (*)(void *), "Camera::get_cullingMask");
            MAC(c_depth, float (*)(void *), "Camera::get_depth");
            MAC(c_ortho, u8 (*)(void *), "Camera::get_orthographic");
            MAC(c_osize, float (*)(void *), "Camera::get_orthographicSize");
            MAC(c_target, void *(*)(void *), "Camera::get_targetTexture");
            MAC(b_enabled, u8 (*)(void *), "Behaviour::get_enabled");
            MAC(b_active, u8 (*)(void *), "Behaviour::get_isActiveAndEnabled");
            void *type = type_object("UnityEngine.CoreModule", "UnityEngine", "Camera");
            uint8_t *arr = type ? find_all(type) : NULL;
            size_t len = arr ? *(size_t *)(arr + 24) : 0;
            for (size_t i = 0; i < len; i++) {
                void *c = *(void **)(arr + 32 + 8 * i);
                float pos[3] = {0};
                tr_pos(get_tr(c), pos);
                char nm[96], tn[96];
                void *tt = c_target(c);
                fprintf(stderr, "[trace %d] camera '%s' enabled %d active %d mask %#x depth %g ortho %d size %g at (%g %g %g) target %s\n",
                        g_frame, obj_name(get_go(c), nm, sizeof nm), b_enabled(c), b_active(c), c_mask(c), c_depth(c), c_ortho(c), c_osize(c),
                        pos[0], pos[1], pos[2], tt ? obj_name(tt, tn, sizeof tn) : "screen");
            }
        }
        if (getenv("GLADE_TRACE_PARTICLES")) {   // every live particle system: playback state
            MAC(find_all, void *(*)(void *), "Object::FindObjectsOfType");
            MAC(get_go, void *(*)(void *), "Component::get_gameObject");
            MAC(ps_playing, u8 (*)(void *), "ParticleSystem::get_isPlaying");
            MAC(ps_emitting, u8 (*)(void *), "ParticleSystem::get_isEmitting");
            MAC(ps_paused, u8 (*)(void *), "ParticleSystem::get_isPaused");
            MAC(ps_count, int (*)(void *), "ParticleSystem::get_particleCount");
            MAC(ps_time, float (*)(void *), "ParticleSystem::get_time");
            void *type = type_object("UnityEngine.ParticleSystemModule", "UnityEngine", "ParticleSystem");
            uint8_t *arr = type ? find_all(type) : NULL;
            size_t len = arr ? *(size_t *)(arr + 24) : 0;
            for (size_t i = 0; i < len; i++) {
                void *ps = *(void **)(arr + 32 + 8 * i);
                char nm[96];
                fprintf(stderr, "[trace %d] particles '%s' playing %d emitting %d paused %d count %d time %g\n", g_frame,
                        obj_name(get_go(ps), nm, sizeof nm), ps_playing(ps), ps_emitting(ps), ps_paused(ps), ps_count(ps), ps_time(ps));
            }
        }
        MAC(scene_count, int (*)(void), "SceneManagement.SceneManager::get_sceneCount");
        MAC(scene_at, void (*)(int, int32_t *), "SceneManagement.SceneManager::GetSceneAt_Injected");
        MAC(scene_name, void *(*)(int), "SceneManagement.Scene::GetNameInternal");
        MAC(scene_roots, int (*)(int), "SceneManagement.Scene::GetRootCountInternal");
        int sc = scene_count();
        for (int i = 0; i < sc; i++) {
            int32_t handle = 0; char nm[128];
            scene_at(i, &handle);
            utf16_to(scene_name(handle), nm, sizeof nm);
            fprintf(stderr, "[trace %d] scene %d: %s (%d root objects)\n", g_frame, i, nm, scene_roots(handle));
        }
    }
    if (tracing()) {
        const int32_t *f = fsettings;          // FilterRenderersSettings: queue min/max, layerMask, renderingLayerMask
        const int32_t *passes = (const int32_t *)((const uint8_t *)draw + 0xE0);   // DrawRendererSettings.shaderPassNames
        const uint8_t *cr = *(uint8_t **)filter;   // native CullResults: sceneCullingOutput.visible[6] at +0x40
        int vis[6] = {0};
        for (int i = 0; cr && i < 6; i++) vis[i] = *(const int32_t *)(cr + 0x40 + 0x10 * i + 8);
        fprintf(stderr, "[trace %d] ctx.DrawRenderers cull %p visible %d/%d/%d/%d/%d/%d queue %d..%d layers %#x renderingLayers %#x passes %d %d %d flags %#x srpBatcher %d\n",
                g_frame, (void *)cr, vis[0], vis[1], vis[2], vis[3], vis[4], vis[5], f[0], f[1], f[2], f[3],
                passes[0], passes[1], passes[2], *(const int32_t *)((const uint8_t *)draw + 0x124),
                *(const int32_t *)((const uint8_t *)draw + 0x130));
    }
    void *all = no_cull_for(*(void **)filter, ((const int32_t *)fsettings)[2]);   // FilterRenderersSettings.layerMask
    if (all) filter = &all;                    // FilterResults: a single native pointer
    void *band = NULL;
    if (!all && slice_active && !getenv("GLADE_NO_SLICE_CULL") && slice_main.frame == g_frame && *(void **)filter == slice_main.main)
        band = slice_cull(slice_near, slice_far);
    if (band) filter = &band;
    real_draw_renderers(ctx, filter, draw, fsettings);
}
static void (*real_exec_cb)(void *, void *, bool);
static WINAPI void tr_exec_cb(void *ctx, void *cb, bool flag) {
    if (tracing()) { char a[128]; fprintf(stderr, "[trace %d] ctx.ExecuteCommandBuffer %s\n", g_frame, obj_name(NULL, a, sizeof a)); }
    real_exec_cb(ctx, cb, flag);
}

// Moon's CommandBuffer.ClearRenderTarget_Injected takes (ClearFlags flags, ref Color, float depth);
// the stock 2018.4 one takes (bool clearDepth, bool clearColor, ref Color, float depth). Passed
// through unchanged, the colour pointer landed in clearColor, so every depth-only clear (the
// overlay pass after post-processing) also wiped the colour target and the screen stayed black.
// ClearFlags: Color 1, Depth 2, Stencil 4 (stock clears stencil along with depth).
static void (*real_cb_clear_rt)(void *, bool, bool, float *, float);
static WINAPI void cb_clear_rt(void *cb, int flags, float *color, float depth) {
    real_cb_clear_rt(cb, (flags & 6) != 0, (flags & 1) != 0, color, depth);
}

void glade_fix_metal_format_caps(void);   // bridge.c
static void (*real_rt_create)(void *);
static WINAPI void ov_rt_create(void *rt) {
    glade_fix_metal_format_caps();             // once, now that the graphics device exists
    real_rt_create(rt);
}
#define TRACE_WRAP(n, real, fn) \
    if ((getenv("GLADE_TRACE_FRAME") || getenv("GLADE_SKIP_PASS") || getenv("GLADE_SHOW_RT") || getenv("GLADE_DRAW_ALL") || getenv("GLADE_NO_SRP_BATCHER") || getenv("GLADE_OVERRIDE_SHADER") || getenv("GLADE_CB_SET_GLOBAL")) && !strcmp(name, n)) { real = mac_fn; return (void *)fn; }
static float (*real_get_dt)(void);
static WINAPI float tr_get_dt(void) {         // debugging: GLADE_TRACE_DT logs Time.deltaTime as the game sees it
    static int n;
    float v = real_get_dt();
    static float cap = -1;
    if (cap < 0) { const char *e = getenv("GLADE_MAX_DT"); cap = e ? (float)atof(e) : 0; }   // debugging: clamp it
    if (getenv("GLADE_TRACE_DT") && (++n % 600 == 0 || v > 0.1f)) fprintf(stderr, "[moon] Time.deltaTime call %d -> %g (frame %d)\n", n, v, g_frame);
    if (cap > 0 && v > cap) v = cap;
    return v;
}
static void (*real_mf_set_mesh)(void *, void *);
static WINAPI void tr_mf_set_mesh(void *mf, void *mesh) {   // GLADE_TRACE_SETMESH: who assigns meshes
    extern uint8_t *pe_image_base_for_diag;
    MAC(get_go, void *(*)(void *), "Component::get_gameObject");
    char a1[96], a2[96];
    fprintf(stderr, "[moon] MeshFilter.sharedMesh of '%s' = '%s' from GameAssembly.dll+%#lx\n", obj_name(get_go(mf), a1, sizeof a1),
            obj_name(mesh, a2, sizeof a2), (unsigned long)((uint8_t *)__builtin_return_address(0) - pe_image_base_for_diag));
    real_mf_set_mesh(mf, mesh);
}
static void (*real_mf_set_mesh2)(void *, void *);
static WINAPI void tr_mf_set_mesh2(void *mf, void *mesh) {
    extern uint8_t *pe_image_base_for_diag;
    MAC(get_go, void *(*)(void *), "Component::get_gameObject");
    char a1[96], a2[96];
    fprintf(stderr, "[moon] MeshFilter.mesh of '%s' = '%s' from GameAssembly.dll+%#lx\n", obj_name(get_go(mf), a1, sizeof a1),
            obj_name(mesh, a2, sizeof a2), (unsigned long)((uint8_t *)__builtin_return_address(0) - pe_image_base_for_diag));
    real_mf_set_mesh2(mf, mesh);
}
static int (*real_pass_name_init)(void *);
static WINAPI int tr_pass_name_init(void *name) {   // GLADE_TRACE_PASSNAMES: shader pass tag names and their ids
    char a[128];
    int id = real_pass_name_init(name);
    utf16_to(name, a, sizeof a);
    fprintf(stderr, "[moon] ShaderPassName '%s' = %d\n", a, id);
    return id;
}
// Screen.resolutions: the Mac player lists only the desktop's current mode, in points. The game is
// laid out for 16:9 (wider is fine, narrower is boxed to 16:9 and its UI isn't built for it), so
// offer 16:9 sizes: the widest that fits the fullscreen area (below the notch, in backing pixels:
// 3600x2025 on a 14" MacBook Pro in "more space", drawn 1:1 with bars above and below), one as wide
// as the panel's native pixels, and the standard ones that fit. The game adds its own 21:9 sizes.
int glade_display_sizes(int (*sizes)[2], int max, int *native_w, int *native_h);   // display.m
void glade_fullscreen_size(int *pt_w, int *pt_h, int *px_w, int *px_h);            // display.m
static void *(*real_get_resolutions)(void);
static WINAPI void *ov_get_resolutions(void) {
    uint8_t *arr = real_get_resolutions();
    if (!arr) return arr;
    DLL(get_class, void *(WINAPI *)(void *), "il2cpp_object_get_class");
    DLL(elem_class, void *(WINAPI *)(void *), "il2cpp_class_get_element_class");
    DLL(array_new, uint8_t *(WINAPI *)(void *, uintptr_t), "il2cpp_array_new");
    static const int std_sizes[][2] = {{3840, 2160}, {3200, 1800}, {2560, 1440}, {1920, 1080}, {1600, 900}, {1366, 768}, {1280, 720}};
    int32_t hz = arr && *(size_t *)(arr + 24) ? ((int32_t *)(arr + 32))[2] : 0;
    int modes[96][2], native_w = 0, native_h = 0, fs_pt_w, fs_pt_h, fs_px_w, fs_px_h;
    glade_display_sizes(modes, 96, &native_w, &native_h);
    glade_fullscreen_size(&fs_pt_w, &fs_pt_h, &fs_px_w, &fs_px_h);
    int maxw = fs_px_w > native_w ? fs_px_w : native_w, maxh = fs_px_h > native_h ? fs_px_h : native_h;
    enum { MAX = 32 };
    int32_t out[MAX][3];
    size_t m = 0;
#define ADD(w, h) do { int dup_ = 0; for (size_t j_ = 0; j_ < m; j_++) dup_ |= out[j_][0] == (w) && out[j_][1] == (h); \
                       if (!dup_ && m < MAX && (w) >= 1024 && (w) <= maxw && (h) <= maxh) { out[m][0] = (w); out[m][1] = (h); out[m][2] = hz; m++; } } while (0)
    if (fs_px_w % 16 == 0) ADD(fs_px_w, fs_px_w / 16 * 9);            // the fullscreen width, 1:1
    if (native_w % 16 == 0) ADD(native_w, native_w / 16 * 9);         // the panel's width
    for (size_t k = 0; k < sizeof std_sizes / sizeof *std_sizes; k++) ADD(std_sizes[k][0], std_sizes[k][1]);
#undef ADD
    if (!m) return arr;
    uint8_t *res = array_new(elem_class(get_class(arr)), m);
    if (!res) return arr;
    for (size_t i = 0; i < m; i++)                  // smallest first, as Unity lists them
        for (size_t j = i + 1; j < m; j++)
            if ((int64_t)out[j][0] * out[j][1] < (int64_t)out[i][0] * out[i][1]) {
                int32_t t[3]; memcpy(t, out[i], 12); memcpy(out[i], out[j], 12); memcpy(out[j], t, 12);
            }
    memcpy(res + 32, out, 12 * m);
    return res;
}

void *moon_wrap_icall(const char *name, void *mac_fn) {
    if (!strcmp(name, "UnityEngine.Screen::get_resolutions")) { real_get_resolutions = mac_fn; return (void *)ov_get_resolutions; }
    if (getenv("GLADE_TRACE_PASSNAMES") && !strcmp(name, "UnityEngine.Experimental.Rendering.ShaderPassName::Init")) {
        real_pass_name_init = mac_fn; return (void *)tr_pass_name_init;
    }
    if (getenv("GLADE_TRACE_SETMESH") && !strcmp(name, "UnityEngine.MeshFilter::set_sharedMesh")) { real_mf_set_mesh = mac_fn; return (void *)tr_mf_set_mesh; }
    if (getenv("GLADE_TRACE_SETMESH") && !strcmp(name, "UnityEngine.MeshFilter::set_mesh")) { real_mf_set_mesh2 = mac_fn; return (void *)tr_mf_set_mesh2; }
    if ((getenv("GLADE_TRACE_DT") || getenv("GLADE_MAX_DT")) && !strcmp(name, "UnityEngine.Time::get_deltaTime")) { real_get_dt = mac_fn; return (void *)tr_get_dt; }
    if (!strcmp(name, "UnityEngine.Rendering.CommandBuffer::SetGlobalVector_Injected")) {
        real_cb_set_gvec = mac_fn; return (void *)tr_cb_set_gvec;   // always: slice ranges (per-slice culling)
    }
    TRACE_WRAP("UnityEngine.Rendering.CommandBuffer::Blit_Texture_Injected", real_cb_blit_tex, tr_cb_blit_tex)
    TRACE_WRAP("UnityEngine.Rendering.CommandBuffer::Blit_Identifier_Injected", real_cb_blit_id, tr_cb_blit_id)
    TRACE_WRAP("UnityEngine.Graphics::Internal_BlitMaterial", real_blit_mat, tr_blit_mat)
    TRACE_WRAP("UnityEngine.Graphics::Blit2", real_blit2, tr_blit2)
    TRACE_WRAP("UnityEngine.Rendering.CommandBuffer::Internal_DrawMesh_Injected", real_cb_draw_mesh, tr_cb_draw_mesh)
    TRACE_WRAP("UnityEngine.Rendering.CommandBuffer::Internal_DrawProcedural_Injected", real_cb_draw_proc, tr_cb_draw_proc)
    TRACE_WRAP("UnityEngine.Rendering.CommandBuffer::SetRenderTargetSingle_Internal_Injected", real_cb_set_rt, tr_cb_set_rt)
    if (!strcmp(name, "UnityEngine.Experimental.Rendering.ScriptableRenderContext::DrawRenderers_Internal_Injected")) {
        real_draw_renderers = mac_fn; return (void *)tr_draw_renderers;   // always: no-cull layers (ov_cull)
    }
    TRACE_WRAP("UnityEngine.Experimental.Rendering.ScriptableRenderContext::ExecuteCommandBuffer_Internal_Injected", real_exec_cb, tr_exec_cb)
    if (!strcmp(name, "UnityEngine.RenderTexture::Internal_Create")) { real_rt_create = mac_fn; return (void *)ov_rt_create; }
    if (!strcmp(name, "UnityEngine.Rendering.CommandBuffer::ClearRenderTarget_Injected")) {
        real_cb_clear_rt = mac_fn; return (void *)cb_clear_rt;
    }
    if (!strcmp(name, "UnityEngine.Experimental.Rendering.CullResults::GetCullingParameters_Internal")) {
        real_get_cull_params = mac_fn; return (void *)ov_get_cull_params;
    }
    if (!strcmp(name, "UnityEngine.Experimental.Rendering.CullResults::Internal_Cull_Injected")) {
        real_cull = mac_fn; return (void *)ov_cull;
    }
    // FrameTimingManager has no Metal backend in 2018.4 (CaptureFrameTimings does nothing there,
    // GetLatestTimings returns 0) and with -nographics the stock calls dereference a null device
    // object. Moon's NanoProfiler calls both every frame, so report "no timings".
    if (!strcmp(name, "UnityEngine.FrameTimingManager::CaptureFrameTimings")) return (void *)frame_timings_capture;
    if (!strcmp(name, "UnityEngine.FrameTimingManager::GetLatestTimings")) return (void *)frame_timings_latest;
    // Off by default: with the stand-ins reported as verlet playables, the game puts them in Ori's
    // animation graph, where they leave the verlet chains (the tail) in their rest pose: a stiff
    // rod. Without it the game's IsPlayableOfType check throws and it animates them as before.
    if (getenv("GLADE_VERLET_TYPE") && !strcmp(name, "UnityEngine.Playables.PlayableHandle::GetPlayableType_Injected")) {
        real_get_playable_type = mac_fn; return (void *)ov_get_playable_type;
    }
    if (!strcmp(name, "UnityEngine.Renderer::set_enabled")) { real_ren_set_enabled = mac_fn; return (void *)ov_ren_set_enabled; }
    if (!strcmp(name, "UnityEngine.Renderer::get_enabled")) { real_ren_get_enabled = mac_fn; return (void *)ov_ren_get_enabled; }
    return NULL;
}
