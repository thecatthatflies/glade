// A WASAPI audio endpoint on top of CoreAudio, so Wwise (which looks for WASAPI first on Windows)
// gets an output device: real sound, and an audio clock that moves. Wwise's voices only finish,
// and their end-of-event callbacks only fire, while its audio thread renders; the game's
// narrated cutscenes wait on those callbacks.
//
// What is here is what a shared-mode, event-driven render client needs: the device enumerator
// (one default render device), the device (property store with a name and format), IAudioClient,
// IAudioRenderClient and IAudioClock. The client writes into a ring buffer; a CoreAudio output
// unit plays from it and signals the client's event whenever it consumed a period.
// WISPS_MUTE keeps the clock but outputs silence (automated runs).
#include <AudioToolbox/AudioToolbox.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WINAPI
#define WINAPI __attribute__((ms_abi))
#endif
typedef uint32_t DWORD;
typedef uint16_t WCHAR;
typedef int32_t HRESULT;
typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } GUID;

#define S_OK 0
#define E_NOINTERFACE ((HRESULT)0x80004002)
#define E_POINTER ((HRESULT)0x80004003)
#define E_INVALIDARG ((HRESULT)0x80070057)
#define AUDCLNT_E_NOT_INITIALIZED ((HRESULT)0x88890001)
#define AUDCLNT_E_BUFFER_TOO_LARGE ((HRESULT)0x88890006)
#define AUDCLNT_E_UNSUPPORTED_FORMAT ((HRESULT)0x88890008)

extern WINAPI int s_SetEvent(void *h);              // sync.c
extern WINAPI void *s_CoTaskMemAlloc(size_t n);     // misc.c

static const GUID CLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const GUID IID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID IID_IMMDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const GUID IID_IMMDevice = {0xD666063F, 0x1587, 0x4E43, {0x81, 0xF1, 0xB9, 0x48, 0xE8, 0x07, 0x36, 0x3F}};
static const GUID IID_IAudioClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const GUID IID_IAudioRenderClient = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
static const GUID IID_IAudioClock = {0xCD63314F, 0x3FBA, 0x4A1B, {0x81, 0x2C, 0xEF, 0x96, 0x35, 0x87, 0x28, 0xE7}};
static const GUID KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
static const GUID PKEY_Device_FriendlyName = {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}};
static const GUID PKEY_AudioEngine_DeviceFormat = {0xF19F064D, 0x082C, 0x4E27, {0xBC, 0x73, 0x68, 0x82, 0xA1, 0xBB, 0x8E, 0x4C}};

static int tracing(void) { static int t = -1; if (t < 0) t = getenv("WISPS_TRACE_AUDIO") != NULL; return t; }
#include "pe.h"
const pe_image *plugins_module_for(uint64_t addr);   // plugins.c
static uint64_t caller_va(void *ra) {                 // a return address as the DLL's own address
    const pe_image *m = plugins_module_for((uint64_t)ra);
    return m ? (uint64_t)ra - (uint64_t)m->base + m->preferred : (uint64_t)ra;
}
#define TRACE(...) do { if (tracing()) { fprintf(stderr, "[wasapi] from %#llx: ", (unsigned long long)caller_va(__builtin_return_address(0))); fprintf(stderr, __VA_ARGS__); } } while (0)
static int guid_eq(const GUID *a, const GUID *b) { return !memcmp(a, b, sizeof *a); }
static void log_guid(const char *what, const GUID *g) {
    fprintf(stderr, "[wasapi] %s {%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}\n", what, g->a, g->b, g->c, g->d[0], g->d[1],
            g->d[2], g->d[3], g->d[4], g->d[5], g->d[6], g->d[7]);
}

#pragma pack(push, 1)
typedef struct {
    uint16_t tag, channels;
    uint32_t rate, bytes_per_sec;
    uint16_t block_align, bits, cb_size;
    uint16_t valid_bits;
    uint32_t channel_mask;
    GUID sub_format;
} WAVEFORMATEXTENSIBLE;
#pragma pack(pop)

enum { RATE = 48000, CHANNELS = 2, PERIOD = 480 };   // 10 ms periods

static void mix_format(WAVEFORMATEXTENSIBLE *f) {
    memset(f, 0, sizeof *f);
    f->tag = 0xFFFE; f->channels = CHANNELS; f->rate = RATE;
    f->block_align = CHANNELS * 4; f->bytes_per_sec = RATE * f->block_align; f->bits = 32; f->cb_size = 22;
    f->valid_bits = 32; f->channel_mask = 3; f->sub_format = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
}

// ---- the stream: ring buffer + CoreAudio output ----------------------------------------------
static struct {
    float *ring;                       // interleaved frames
    uint32_t frames;                   // ring capacity (= client buffer size)
    _Atomic uint64_t written, played;  // frame counters
    float *staging;                    // what GetBuffer hands out
    uint32_t staged;
    void *event;
    AudioComponentInstance unit;
    int running, initialized, mute;
    uint32_t channels;
} st;

static OSStatus render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus, UInt32 n,
                       AudioBufferList *io) {
    (void)ref; (void)flags; (void)ts; (void)bus;
    float *out = io->mBuffers[0].mData;
    uint64_t w = atomic_load(&st.written), p = atomic_load(&st.played);
    uint32_t avail = (uint32_t)(w - p), take = avail < n ? avail : n;
    for (uint32_t i = 0; i < take; i++) {
        const float *src = st.ring + ((p + i) % st.frames) * st.channels;
        for (uint32_t c = 0; c < st.channels; c++) out[i * st.channels + c] = st.mute ? 0 : src[c];
    }
    memset(out + take * st.channels, 0, (n - take) * st.channels * sizeof(float));
    atomic_store(&st.played, p + take);
    if (st.event) s_SetEvent(st.event);
    return noErr;
}

static int start_output(void) {
    if (st.unit) return 0;
    AudioComponentDescription d = {kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput, kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponent comp = AudioComponentFindNext(NULL, &d);
    if (!comp || AudioComponentInstanceNew(comp, &st.unit)) { fprintf(stderr, "[wasapi] no CoreAudio output\n"); return -1; }
    AudioStreamBasicDescription f = {0};
    f.mSampleRate = RATE; f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    f.mChannelsPerFrame = st.channels; f.mBitsPerChannel = 32; f.mFramesPerPacket = 1;
    f.mBytesPerFrame = f.mBytesPerPacket = 4 * st.channels;
    AudioUnitSetProperty(st.unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f);
    AURenderCallbackStruct cb = {render, NULL};
    AudioUnitSetProperty(st.unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb);
    if (AudioUnitInitialize(st.unit)) { fprintf(stderr, "[wasapi] CoreAudio output failed to initialise\n"); return -1; }
    return 0;
}

// ---- COM plumbing ---------------------------------------------------------------------------
typedef struct { void **vtbl; _Atomic int refs; } com;
static WINAPI DWORD add_ref(com *o) { return (DWORD)++o->refs; }
static WINAPI DWORD release(com *o) { return (DWORD)--o->refs; }   // objects are static singletons

static com enumerator, device, props, client, render_client, clock_obj, collection;

static HRESULT qi_for(com *self, const GUID *iid, const GUID *own, void **out) {
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown) || (own && guid_eq(iid, own))) { *out = self; add_ref(self); return S_OK; }
    log_guid("QueryInterface: no", iid);
    *out = NULL;
    return E_NOINTERFACE;
}

// IMMDeviceEnumerator
static WINAPI HRESULT en_qi(com *s, const GUID *iid, void **out) { TRACE("en_qi\n"); return qi_for(s, iid, &IID_IMMDeviceEnumerator, out); }
static WINAPI HRESULT en_enum(com *s, int flow, DWORD mask, void **out) { TRACE("en_enum\n");
    (void)s; (void)mask;
    if (flow != 0) { *out = NULL; return E_INVALIDARG; }      // eRender only
    *out = &collection; add_ref(&collection); return S_OK;
}
static WINAPI HRESULT en_default(com *s, int flow, int role, void **out) { TRACE("en_default\n");
    (void)s; (void)role;
    if (flow != 0) { *out = NULL; return (HRESULT)0x80070490; }   // E_NOTFOUND: no capture device
    *out = &device; add_ref(&device); return S_OK;
}
static WINAPI HRESULT en_get(com *s, const WCHAR *id, void **out) { TRACE("en_get\n"); (void)s; (void)id; *out = &device; add_ref(&device); return S_OK; }
static WINAPI HRESULT en_notify(com *s, void *cb) { TRACE("en_notify\n"); (void)s; (void)cb; return S_OK; }
static void *en_vtbl[] = {en_qi, add_ref, release, en_enum, en_default, en_get, en_notify, en_notify};

// IMMDeviceCollection
static WINAPI HRESULT col_qi(com *s, const GUID *iid, void **out) { TRACE("col_qi\n"); return qi_for(s, iid, NULL, out); }
static WINAPI HRESULT col_count(com *s, uint32_t *n) { TRACE("col_count\n"); (void)s; *n = 1; return S_OK; }
static WINAPI HRESULT col_item(com *s, uint32_t i, void **out) { TRACE("col_item\n");
    (void)s;
    if (i) { *out = NULL; return E_INVALIDARG; }
    *out = &device; add_ref(&device); return S_OK;
}
static void *col_vtbl[] = {col_qi, add_ref, release, col_count, col_item};

// IMMDevice
static WINAPI HRESULT dev_qi(com *s, const GUID *iid, void **out) { TRACE("dev_qi\n"); return qi_for(s, iid, &IID_IMMDevice, out); }
static WINAPI HRESULT dev_activate(com *s, const GUID *iid, DWORD ctx, void *params, void **out) { TRACE("dev_activate\n");
    (void)s; (void)ctx; (void)params;
    if (guid_eq(iid, &IID_IAudioClient)) { *out = &client; add_ref(&client); return S_OK; }
    log_guid("Activate: no", iid);
    *out = NULL;
    return E_NOINTERFACE;
}
static WINAPI HRESULT dev_props(com *s, DWORD mode, void **out) { TRACE("dev_props\n"); (void)s; (void)mode; *out = &props; add_ref(&props); return S_OK; }
static const WCHAR device_id[] = {'{', 'm', 'a', 'c', '}', 0};
static WINAPI HRESULT dev_id(com *s, WCHAR **out) { TRACE("dev_id\n");
    (void)s;
    *out = s_CoTaskMemAlloc(sizeof device_id); memcpy(*out, device_id, sizeof device_id); return S_OK;
}
static WINAPI HRESULT dev_state(com *s, DWORD *state) { TRACE("dev_state\n"); (void)s; *state = 1; return S_OK; }   // DEVICE_STATE_ACTIVE
static void *dev_vtbl[] = {dev_qi, add_ref, release, dev_activate, dev_props, dev_id, dev_state};

// IPropertyStore: the device's name and format; everything else is empty
typedef struct { GUID fmtid; DWORD pid; } PROPERTYKEY;
typedef struct { uint16_t vt, r1, r2, r3; union { void *ptr; struct { uint32_t size; uint8_t *data; } blob; }; uint64_t pad; } PROPVARIANT;
static WINAPI HRESULT ps_qi(com *s, const GUID *iid, void **out) { TRACE("ps_qi\n"); return qi_for(s, iid, NULL, out); }
static WINAPI HRESULT ps_count(com *s, DWORD *n) { TRACE("ps_count\n"); (void)s; *n = 0; return S_OK; }
static WINAPI HRESULT ps_at(com *s, DWORD i, PROPERTYKEY *k) { TRACE("ps_at\n"); (void)s; (void)i; (void)k; return E_INVALIDARG; }
static WINAPI HRESULT ps_get(com *s, const PROPERTYKEY *k, PROPVARIANT *v) {
    if (tracing()) { log_guid("ps_get key", &k->fmtid); fprintf(stderr, "[wasapi]   pid %u\n", k->pid); }
    (void)s;
    memset(v, 0, sizeof *v);
    if (guid_eq(&k->fmtid, &PKEY_Device_FriendlyName) && k->pid == 14) {
        static const char name[] = "Mac Speakers";
        WCHAR *w = s_CoTaskMemAlloc(sizeof name * 2);
        for (size_t i = 0; i < sizeof name; i++) w[i] = (WCHAR)name[i];
        v->vt = 31; v->ptr = w;                               // VT_LPWSTR
    } else if (guid_eq(&k->fmtid, &PKEY_AudioEngine_DeviceFormat) && k->pid == 0) {
        WAVEFORMATEXTENSIBLE *f = s_CoTaskMemAlloc(sizeof *f);
        mix_format(f);
        v->vt = 65; v->blob.size = sizeof *f; v->blob.data = (uint8_t *)f;   // VT_BLOB
    }
    return S_OK;
}
static WINAPI HRESULT ps_set(com *s, const PROPERTYKEY *k, const PROPVARIANT *v) { TRACE("ps_set\n"); (void)s; (void)k; (void)v; return E_INVALIDARG; }
static WINAPI HRESULT ps_commit(com *s) { TRACE("ps_commit\n"); (void)s; return S_OK; }
static void *ps_vtbl[] = {ps_qi, add_ref, release, ps_count, ps_at, ps_get, ps_set, ps_commit};

// IAudioClient
static WINAPI HRESULT ac_qi(com *s, const GUID *iid, void **out) { TRACE("ac_qi\n"); return qi_for(s, iid, &IID_IAudioClient, out); }
static WINAPI HRESULT ac_init(com *s, int share, DWORD flags, int64_t duration, int64_t period, const WAVEFORMATEXTENSIBLE *f,
                              const GUID *session) { TRACE("ac_init\n");
    (void)s; (void)period; (void)session;
    int is_float = f->tag == 3 || (f->tag == 0xFFFE && guid_eq(&f->sub_format, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
    fprintf(stderr, "[wasapi] Initialize: %s mode, flags %#x, %u Hz, %u channels, %u-bit %s, buffer %lld us\n", share ? "exclusive" : "shared",
            flags, f->rate, f->channels, f->bits, is_float ? "float" : "int", (long long)duration / 10);
    if (share || !is_float || f->bits != 32 || f->rate != RATE || f->channels < 1 || f->channels > 8) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    st.channels = f->channels;
    uint32_t frames = (uint32_t)(duration * RATE / 10000000);
    if (frames < 2 * PERIOD) frames = 2 * PERIOD;
    st.frames = frames;
    st.ring = calloc((size_t)frames * st.channels, sizeof(float));
    st.staging = calloc((size_t)frames * st.channels, sizeof(float));
    st.mute = getenv("WISPS_MUTE") != NULL;
    st.initialized = 1;
    return start_output() ? (HRESULT)0x88890004 : S_OK;   // AUDCLNT_E_DEVICE_INVALIDATED
}
static WINAPI HRESULT ac_bufsize(com *s, uint32_t *n) { TRACE("ac_bufsize\n"); (void)s; if (!st.initialized) return AUDCLNT_E_NOT_INITIALIZED; *n = st.frames; return S_OK; }
static WINAPI HRESULT ac_latency(com *s, int64_t *t) { TRACE("ac_latency\n"); (void)s; *t = (int64_t)PERIOD * 10000000 / RATE; return S_OK; }
static WINAPI HRESULT ac_padding(com *s, uint32_t *n) {
    (void)s;
    if (!st.initialized) return AUDCLNT_E_NOT_INITIALIZED;
    *n = (uint32_t)(atomic_load(&st.written) - atomic_load(&st.played));
    return S_OK;
}
static WINAPI HRESULT ac_supported(com *s, int share, const WAVEFORMATEXTENSIBLE *f, WAVEFORMATEXTENSIBLE **closest) { TRACE("ac_supported\n");
    (void)s;
    if (closest) *closest = NULL;
    int is_float = f->tag == 3 || (f->tag == 0xFFFE && guid_eq(&f->sub_format, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
    if (!share && is_float && f->bits == 32 && f->rate == RATE) return S_OK;
    if (closest && !share) { *closest = s_CoTaskMemAlloc(sizeof **closest); mix_format(*closest); return 1; }   // S_FALSE
    return AUDCLNT_E_UNSUPPORTED_FORMAT;
}
static WINAPI HRESULT ac_mixformat(com *s, WAVEFORMATEXTENSIBLE **out) { TRACE("ac_mixformat\n");
    (void)s;
    *out = s_CoTaskMemAlloc(sizeof **out); mix_format(*out); return S_OK;
}
static WINAPI HRESULT ac_period(com *s, int64_t *def, int64_t *min) { TRACE("ac_period\n");
    (void)s;
    if (def) *def = (int64_t)PERIOD * 10000000 / RATE;
    if (min) *min = (int64_t)PERIOD * 10000000 / RATE;
    return S_OK;
}
static WINAPI HRESULT ac_start(com *s) { TRACE("ac_start\n");
    (void)s;
    if (!st.initialized) return AUDCLNT_E_NOT_INITIALIZED;
    if (!st.running && st.unit) { AudioOutputUnitStart(st.unit); st.running = 1; fprintf(stderr, "[wasapi] started%s\n", st.mute ? " (muted)" : ""); }
    return S_OK;
}
static WINAPI HRESULT ac_stop(com *s) { TRACE("ac_stop\n"); (void)s; if (st.running) { AudioOutputUnitStop(st.unit); st.running = 0; } return S_OK; }
static WINAPI HRESULT ac_reset(com *s) { TRACE("ac_reset\n"); (void)s; atomic_store(&st.played, atomic_load(&st.written)); return S_OK; }
static WINAPI HRESULT ac_event(com *s, void *h) { TRACE("ac_event\n"); (void)s; st.event = h; return S_OK; }
static WINAPI HRESULT ac_service(com *s, const GUID *iid, void **out) { TRACE("ac_service\n");
    (void)s;
    if (guid_eq(iid, &IID_IAudioRenderClient)) { *out = &render_client; add_ref(&render_client); return S_OK; }
    if (guid_eq(iid, &IID_IAudioClock)) { *out = &clock_obj; add_ref(&clock_obj); return S_OK; }
    log_guid("GetService: no", iid);
    *out = NULL;
    return E_NOINTERFACE;
}
static void *ac_vtbl[] = {ac_qi, add_ref, release, ac_init, ac_bufsize, ac_latency, ac_padding, ac_supported, ac_mixformat, ac_period,
                          ac_start, ac_stop, ac_reset, ac_event, ac_service};

// IAudioRenderClient
static WINAPI HRESULT rc_qi(com *s, const GUID *iid, void **out) { TRACE("rc_qi\n"); return qi_for(s, iid, &IID_IAudioRenderClient, out); }
static WINAPI HRESULT rc_get(com *s, uint32_t n, uint8_t **data) {
    (void)s;
    uint32_t padding = (uint32_t)(atomic_load(&st.written) - atomic_load(&st.played));
    if (n > st.frames - padding) return AUDCLNT_E_BUFFER_TOO_LARGE;
    st.staged = n;
    *data = (uint8_t *)st.staging;
    return S_OK;
}
static WINAPI HRESULT rc_release(com *s, uint32_t n, DWORD flags) {
    (void)s;
    uint64_t w = atomic_load(&st.written);
    for (uint32_t i = 0; i < n && i < st.staged; i++) {
        float *dst = st.ring + ((w + i) % st.frames) * st.channels;
        for (uint32_t c = 0; c < st.channels; c++) dst[c] = (flags & 2) ? 0 : st.staging[i * st.channels + c];   // BUFFERFLAGS_SILENT
    }
    atomic_store(&st.written, w + n);
    if (getenv("WISPS_AUDIO_LEVELS")) {          // peak level of what the client renders, about once a second
        static float peak; static uint64_t since;
        for (uint32_t i = 0; i < n * st.channels && !(flags & 2); i++) {
            float v = st.staging[i] < 0 ? -st.staging[i] : st.staging[i];
            if (v > peak) peak = v;
        }
        if ((since += n) >= RATE) { fprintf(stderr, "[wasapi] peak %.3f\n", peak); peak = 0; since = 0; }
    }
    st.staged = 0;
    return S_OK;
}
static void *rc_vtbl[] = {rc_qi, add_ref, release, rc_get, rc_release};

// IAudioClock
static WINAPI HRESULT ck_qi(com *s, const GUID *iid, void **out) { TRACE("ck_qi\n"); return qi_for(s, iid, &IID_IAudioClock, out); }
static WINAPI HRESULT ck_freq(com *s, uint64_t *f) { TRACE("ck_freq\n"); (void)s; *f = RATE; return S_OK; }
static WINAPI HRESULT ck_pos(com *s, uint64_t *pos, uint64_t *qpc) { TRACE("ck_pos\n"); (void)s; *pos = atomic_load(&st.played); if (qpc) *qpc = 0; return S_OK; }
static WINAPI HRESULT ck_chars(com *s, DWORD *c) { TRACE("ck_chars\n"); (void)s; *c = 0; return S_OK; }
static void *ck_vtbl[] = {ck_qi, add_ref, release, ck_freq, ck_pos, ck_chars};

// CoCreateInstance(CLSID_MMDeviceEnumerator): our enumerator, else not handled here (returns 0).
int wasapi_create(const void *clsid, const void *iid, void **out) {
    if (getenv("WISPS_TRACE_PLUGINS")) { log_guid("CoCreateInstance clsid", clsid); log_guid("  iid", iid); }
    if (getenv("WISPS_NO_AUDIO") || !guid_eq(clsid, &CLSID_MMDeviceEnumerator)) return 0;
    static int setup;
    if (!setup) {
        setup = 1;
        enumerator.vtbl = en_vtbl; device.vtbl = dev_vtbl; props.vtbl = ps_vtbl; client.vtbl = ac_vtbl;
        render_client.vtbl = rc_vtbl; clock_obj.vtbl = ck_vtbl; collection.vtbl = col_vtbl;
    }
    if (!guid_eq(iid, &IID_IMMDeviceEnumerator) && !guid_eq(iid, &IID_IUnknown)) { log_guid("CoCreateInstance: no", iid); return 0; }
    *out = &enumerator;
    add_ref(&enumerator);
    return 1;
}
