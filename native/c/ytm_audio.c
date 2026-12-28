#include "ytm_native.h"

#include <windows.h>
#include <winhttp.h>
#include <objbase.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ks.h>
#include <ksmedia.h>
#include <avrt.h>
#include <mmsystem.h>

extern void ytm_os_wake_ui(void);

// Local static GUIDs for WASAPI, KSDATAFORMAT, MF AAC Decoder MFT, and MS Opus Decoder MFT
static const GUID YTM_CLSID_MMDeviceEnumerator =
    { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID YTM_IID_IMMDeviceEnumerator =
    { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID YTM_IID_IAudioClient =
    { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const GUID YTM_IID_IAudioRenderClient =
    { 0xF294ACFC, 0x3146, 0x4483, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 } };
static const GUID YTM_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT =
    { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static const GUID YTM_KSDATAFORMAT_SUBTYPE_PCM =
    { 0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static const GUID YTM_CLSID_CMSAACDecMFT =
    { 0x32D186A7, 0x218F, 0x4C75, { 0x88, 0x76, 0xDD, 0x77, 0x27, 0x3A, 0x89, 0x99 } };
static const GUID YTM_CLSID_MSOpusDecoder =
    { 0x63E17C10, 0x2D43, 0x4C42, { 0x8F, 0xE3, 0x8D, 0x8B, 0x63, 0xE4, 0x6A, 0x6A } };
static const GUID YTM_MFAudioFormat_Opus =
    { 0x0000704F, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static const GUID YTM_IID_IMFTransform =
    { 0xBF94C121, 0x5B05, 0x4E6F, { 0x80, 0x00, 0xBA, 0x59, 0x89, 0x61, 0x41, 0x4D } };

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stddef.h>
#include <limits.h>

// ============================================================================
// Constants & Safe Numeric / String Helpers
// ============================================================================

#define YTM_FIRST_CHUNK_SIZE      (256u * 1024u)               // 256 KiB (~13s Opus) initial chunk for instant, stutter-free start
#define YTM_CHUNK_SIZE            (1024u * 1024u)              // 1 MiB (~52s Opus) chunks for minimal HTTP/2 roundtrips
#define YTM_MAX_STREAM_BYTES      (512ULL * 1024ULL * 1024ULL) // 512 MiB cap
#define YTM_MAX_CHUNK_READ_BYTES  (4u * YTM_CHUNK_SIZE)        // 4 MiB hard cap per chunk fetch
#define YTM_MAX_CACHED_CHUNKS     (32u)                        // ~32 MiB bounded RAM cache
#define YTM_PREFETCH_AHEAD_CHUNKS (4u)                         // ~4 MiB (~3.5 min) sliding prefetch window ahead of reader

static inline size_t chunk_count_for_total(uint64_t total_len) {
    if (total_len == 0) return 0;
    if (total_len <= (uint64_t)YTM_FIRST_CHUNK_SIZE) return 1;
    uint64_t rem = total_len - (uint64_t)YTM_FIRST_CHUNK_SIZE;
    return 1u + (size_t)(((rem - 1ULL) / (uint64_t)YTM_CHUNK_SIZE) + 1ULL);
}

static inline int chunk_byte_range(size_t chunk_idx, uint64_t total_len, uint64_t *out_start, uint64_t *out_end) {
    uint64_t start = 0;
    uint64_t size = 0;
    if (chunk_idx == 0) {
        start = 0;
        size = (uint64_t)YTM_FIRST_CHUNK_SIZE;
    } else {
        start = (uint64_t)YTM_FIRST_CHUNK_SIZE + (uint64_t)(chunk_idx - 1u) * (uint64_t)YTM_CHUNK_SIZE;
        size = (uint64_t)YTM_CHUNK_SIZE;
    }
    if (start >= total_len) return 0;
    uint64_t end = start + size - 1ULL;
    if (end >= total_len) end = total_len - 1ULL;
    *out_start = start;
    *out_end = end;
    return 1;
}

static inline void chunk_locate_offset(uint64_t pos, size_t *out_idx, size_t *out_off) {
    if (pos < (uint64_t)YTM_FIRST_CHUNK_SIZE) {
        *out_idx = 0;
        *out_off = (size_t)pos;
    } else {
        uint64_t rel = pos - (uint64_t)YTM_FIRST_CHUNK_SIZE;
        *out_idx = 1u + (size_t)(rel / (uint64_t)YTM_CHUNK_SIZE);
        *out_off = (size_t)(rel % (uint64_t)YTM_CHUNK_SIZE);
    }
}

// 1,048,576 stereo f32 samples = 524,288 frames (~10.92s at 48 kHz), power-of-2
#define YTM_RING_CAP              (1048576u)
#define YTM_RING_MASK             (YTM_RING_CAP - 1u)

#define YTM_MAX_ACTIVE_HTTP_REQS  8

static inline uint32_t f32_to_bits(float v) {
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static inline float bits_to_f32(uint32_t u) {
    float v = 0.0f;
    memcpy(&v, &u, sizeof(v));
    return v;
}

static inline float clamp_f32(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline double audio_clamp_secs(double x) {
    if (!isfinite(x) || x < 0.0) return 0.0;
    if (x > 31536000.0) return 31536000.0;
    return x;
}

static int slice_has_crlf_or_nul(const uint8_t *ptr, size_t len) {
    if (!ptr || len == 0) return 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = ptr[i];
        if (c == '\0' || c == '\r' || c == '\n') {
            return 1;
        }
    }
    return 0;
}

static int cstr_has_crlf(const char *s) {
    if (!s) return 0;
    for (const char *p = s; *p != '\0'; p++) {
        if (*p == '\r' || *p == '\n') return 1;
    }
    return 0;
}

static char *dup_slice_cstr(const uint8_t *ptr, size_t len) {
    char *s = (char *)malloc(len + 1);
    if (!s) return NULL;
    if (len > 0 && ptr) {
        memcpy(s, ptr, len);
    }
    s[len] = '\0';
    return s;
}

static wchar_t *audio_utf8_to_wide(const char *src, int *out_wlen) {
    if (!src || src[0] == '\0') {
        wchar_t *w = (wchar_t *)calloc(1, sizeof(wchar_t));
        if (out_wlen) *out_wlen = 0;
        return w;
    }
    size_t slen = strlen(src);
    if (slen > (size_t)INT_MAX) return NULL;
    int len = (int)slen;
    int needed = MultiByteToWideChar(CP_UTF8, 0, src, len, NULL, 0);
    if (needed <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(((size_t)needed + 1) * sizeof(wchar_t));
    if (!w) return NULL;
    int written = MultiByteToWideChar(CP_UTF8, 0, src, len, w, needed);
    if (written <= 0) {
        free(w);
        return NULL;
    }
    w[written] = L'\0';
    if (out_wlen) *out_wlen = written;
    return w;
}

static int audio_host_matches_suffix_w(const wchar_t *host, size_t host_len, const wchar_t *suffix) {
    size_t slen = wcslen(suffix);
    if (host_len == slen) {
        return _wcsnicmp(host, suffix, slen) == 0;
    }
    if (host_len > slen && host[host_len - slen - 1] == L'.') {
        return _wcsnicmp(host + host_len - slen, suffix, slen) == 0;
    }
    return 0;
}

static int audio_host_is_allowed_w(const wchar_t *host, size_t host_len) {
    if (!host || host_len == 0 || host_len > 255) return 0;
    if (host[0] == L'.' || host[host_len - 1] == L'.') return 0;
    for (size_t i = 0; i < host_len; i++) {
        wchar_t c = host[i];
        if (c == L'@' || c == L'\\' || c <= L' ') return 0;
        if (i + 1 < host_len && c == L'.' && host[i + 1] == L'.') return 0;
    }
    return audio_host_matches_suffix_w(host, host_len, L"googlevideo.com") ||
           audio_host_matches_suffix_w(host, host_len, L"youtube.com");
}

// ============================================================================
// One-Time Media Foundation & Audio WinHTTP Session Init
// ============================================================================

static INIT_ONCE g_mf_once = INIT_ONCE_STATIC_INIT;
static HRESULT g_mf_init_hr = E_FAIL;

static BOOL CALLBACK mf_startup_once_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    g_mf_init_hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    return SUCCEEDED(g_mf_init_hr);
}

static HRESULT ensure_mf_started(void) {
    if (!InitOnceExecuteOnce(&g_mf_once, mf_startup_once_cb, NULL, NULL)) {
        return FAILED(g_mf_init_hr) ? g_mf_init_hr : E_FAIL;
    }
    return S_OK;
}

static INIT_ONCE g_audio_http_once = INIT_ONCE_STATIC_INIT;
static HINTERNET g_audio_http_session = NULL;

static BOOL CALLBACK audio_http_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;

    HINTERNET sess = WinHttpOpen(
        L"Heartbeat-Audio/0.1",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );
    if (!sess) {
        sess = WinHttpOpen(
            L"Heartbeat-Audio/0.1",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0
        );
    }
    if (!sess) return FALSE;

#ifdef WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL
    {
        DWORD proto = WINHTTP_PROTOCOL_FLAG_HTTP2;
        WinHttpSetOption(sess, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &proto, sizeof(proto));
    }
#endif
    // Note: intentionally do NOT enable automatic decompression for binary audio byte-range streams
    WinHttpSetTimeouts(sess, 10000, 10000, 20000, 20000);
    g_audio_http_session = sess;
    return TRUE;
}

static HINTERNET audio_http_session(void) {
    if (!InitOnceExecuteOnce(&g_audio_http_once, audio_http_init_cb, NULL, NULL)) {
        return NULL;
    }
    return g_audio_http_session;
}

// ============================================================================
// Thread-Safe Ref-Counted WinHTTP hConnect Pool for Audio CDN HTTP/2 Reuse
// ============================================================================

#define YTM_AUDIO_CONN_POOL_SIZE 8

typedef struct AudioConnEntry {
    wchar_t host[260];
    INTERNET_PORT port;
    HINTERNET hConnect;
    volatile LONG ref_count;
    uint64_t last_used;
} AudioConnEntry;

static SRWLOCK g_audio_conn_lock = SRWLOCK_INIT;
static AudioConnEntry *g_audio_conn_pool[YTM_AUDIO_CONN_POOL_SIZE] = {0};
static uint64_t g_audio_conn_tick = 0;

static void audio_conn_release(AudioConnEntry *e) {
    if (!e) return;
    if (InterlockedDecrement(&e->ref_count) == 0) {
        if (e->hConnect) {
            WinHttpCloseHandle(e->hConnect);
        }
        free(e);
    }
}

static AudioConnEntry *audio_conn_acquire(HINTERNET sess, const wchar_t *whost, INTERNET_PORT port) {
    if (!sess || !whost) return NULL;
    size_t hlen = wcslen(whost);
    if (hlen == 0 || hlen >= 260) {
        HINTERNET hConn = WinHttpConnect(sess, whost, port, 0);
        if (!hConn) return NULL;
        AudioConnEntry *e = (AudioConnEntry *)calloc(1, sizeof(AudioConnEntry));
        if (!e) {
            WinHttpCloseHandle(hConn);
            return NULL;
        }
        e->port = port;
        e->hConnect = hConn;
        e->ref_count = 1;
        return e;
    }

    AcquireSRWLockExclusive(&g_audio_conn_lock);
    for (int i = 0; i < YTM_AUDIO_CONN_POOL_SIZE; i++) {
        AudioConnEntry *e = g_audio_conn_pool[i];
        if (e && e->port == port && _wcsicmp(e->host, whost) == 0) {
            e->last_used = ++g_audio_conn_tick;
            InterlockedIncrement(&e->ref_count);
            ReleaseSRWLockExclusive(&g_audio_conn_lock);
            return e;
        }
    }
    ReleaseSRWLockExclusive(&g_audio_conn_lock);

    HINTERNET hConn = WinHttpConnect(sess, whost, port, 0);
    if (!hConn) return NULL;

    AudioConnEntry *fresh = (AudioConnEntry *)calloc(1, sizeof(AudioConnEntry));
    if (!fresh) {
        WinHttpCloseHandle(hConn);
        return NULL;
    }
    memcpy(fresh->host, whost, (hlen + 1) * sizeof(wchar_t));
    fresh->port = port;
    fresh->hConnect = hConn;
    fresh->ref_count = 2;

    AudioConnEntry *evicted = NULL;
    AcquireSRWLockExclusive(&g_audio_conn_lock);
    for (int i = 0; i < YTM_AUDIO_CONN_POOL_SIZE; i++) {
        AudioConnEntry *e = g_audio_conn_pool[i];
        if (e && e->port == port && _wcsicmp(e->host, whost) == 0) {
            e->last_used = ++g_audio_conn_tick;
            InterlockedIncrement(&e->ref_count);
            ReleaseSRWLockExclusive(&g_audio_conn_lock);
            WinHttpCloseHandle(fresh->hConnect);
            free(fresh);
            return e;
        }
    }

    int slot = -1;
    uint64_t oldest_tick = UINT64_MAX;
    for (int i = 0; i < YTM_AUDIO_CONN_POOL_SIZE; i++) {
        if (!g_audio_conn_pool[i]) {
            slot = i;
            break;
        }
        if (g_audio_conn_pool[i]->last_used < oldest_tick) {
            oldest_tick = g_audio_conn_pool[i]->last_used;
            slot = i;
        }
    }
    fresh->last_used = ++g_audio_conn_tick;
    evicted = g_audio_conn_pool[slot];
    g_audio_conn_pool[slot] = fresh;
    ReleaseSRWLockExclusive(&g_audio_conn_lock);

    if (evicted) {
        audio_conn_release(evicted);
    }
    return fresh;
}

// ============================================================================
// Ref-Counted Cancellation Flag + Active WinHTTP Handle Abort Tracking (H2)
// ============================================================================

typedef struct TrackCancel {
    volatile LONG ref_count;
    volatile LONG cancelled;
    SRWLOCK req_lock;
    HINTERNET active_reqs[YTM_MAX_ACTIVE_HTTP_REQS];
} TrackCancel;

static TrackCancel *track_cancel_new(void) {
    TrackCancel *tc = (TrackCancel *)calloc(1, sizeof(TrackCancel));
    if (!tc) return NULL;
    tc->ref_count = 1;
    tc->cancelled = 0;
    InitializeSRWLock(&tc->req_lock);
    return tc;
}

static TrackCancel *track_cancel_addref(TrackCancel *tc) {
    if (tc) InterlockedIncrement(&tc->ref_count);
    return tc;
}

static void track_cancel_release(TrackCancel *tc) {
    if (tc && InterlockedDecrement(&tc->ref_count) == 0) {
        free(tc);
    }
}

static inline int track_cancel_is_set(const TrackCancel *tc) {
    return tc && __atomic_load_n(&tc->cancelled, __ATOMIC_ACQUIRE) != 0;
}

// Returns 1 if registered (not cancelled); returns 0 if already cancelled (caller must close hReq)
static int track_cancel_register_req(TrackCancel *tc, HINTERNET hReq) {
    if (!tc || !hReq) return 1;
    AcquireSRWLockExclusive(&tc->req_lock);
    if (__atomic_load_n(&tc->cancelled, __ATOMIC_ACQUIRE) != 0) {
        ReleaseSRWLockExclusive(&tc->req_lock);
        return 0;
    }
    for (int i = 0; i < YTM_MAX_ACTIVE_HTTP_REQS; i++) {
        if (tc->active_reqs[i] == NULL) {
            tc->active_reqs[i] = hReq;
            ReleaseSRWLockExclusive(&tc->req_lock);
            return 1;
        }
    }
    ReleaseSRWLockExclusive(&tc->req_lock);
    return 1;
}

// Unregisters hReq; returns 1 if caller still owns closing hReq, 0 if track_cancel_set already closed it
static int track_cancel_unregister_req(TrackCancel *tc, HINTERNET hReq) {
    if (!tc || !hReq) return 1;
    int caller_owns_close = 0;
    AcquireSRWLockExclusive(&tc->req_lock);
    for (int i = 0; i < YTM_MAX_ACTIVE_HTTP_REQS; i++) {
        if (tc->active_reqs[i] == hReq) {
            tc->active_reqs[i] = NULL;
            caller_owns_close = 1;
            break;
        }
    }
    ReleaseSRWLockExclusive(&tc->req_lock);
    return caller_owns_close;
}

static void track_cancel_set(TrackCancel *tc) {
    if (!tc) return;
    __atomic_store_n(&tc->cancelled, 1, __ATOMIC_SEQ_CST);

    HINTERNET to_close[YTM_MAX_ACTIVE_HTTP_REQS];
    int count = 0;
    AcquireSRWLockExclusive(&tc->req_lock);
    for (int i = 0; i < YTM_MAX_ACTIVE_HTTP_REQS; i++) {
        if (tc->active_reqs[i] != NULL) {
            to_close[count++] = tc->active_reqs[i];
            tc->active_reqs[i] = NULL;
        }
    }
    ReleaseSRWLockExclusive(&tc->req_lock);

    for (int i = 0; i < count; i++) {
        WinHttpCloseHandle(to_close[i]);
    }
}

// ============================================================================
// Chunked HTTP/2 Bounded-RAM-Cached Stream Source (H2, H3, M1, M2)
// ============================================================================

static void audio_set_buffered_ratio(float ratio);

typedef struct ChunkedStream {
    volatile LONG ref_count;
    char *url;
    char *ua;
    int is_local_file;
    HANDLE local_file;
    uint64_t total_len;
    size_t num_chunks;
    uint8_t **chunks;
    size_t *chunk_lens;
    uint8_t *in_flight;
    size_t cached_chunks;
    size_t last_read_chunk;
    int has_failed;
    char failed_err[256];
    SRWLOCK lock;
    CONDITION_VARIABLE cv;
    TrackCancel *cancel_ref;
    volatile LONG local_cancel;
} ChunkedStream;

static void chunked_stream_update_buffered_ratio_locked(const ChunkedStream *cs) {
    if (!cs || cs->total_len == 0 || cs->num_chunks == 0) return;
    if (cs->is_local_file) {
        audio_set_buffered_ratio(1.0f);
        return;
    }
    size_t idx = cs->last_read_chunk;
    if (idx >= cs->num_chunks) idx = cs->num_chunks - 1u;
    uint64_t contiguous_end = 0;
    for (size_t i = idx; i < cs->num_chunks; i++) {
        if (cs->chunks[i] == NULL) break;
        uint64_t s = 0, e = 0;
        if (chunk_byte_range(i, cs->total_len, &s, &e)) {
            contiguous_end = e + 1ULL;
        }
    }
    float ratio = (contiguous_end >= cs->total_len)
        ? 1.0f
        : clamp_f32((float)((double)contiguous_end / (double)cs->total_len), 0.0f, 1.0f);
    audio_set_buffered_ratio(ratio);
}

static ChunkedStream *chunked_stream_addref(ChunkedStream *cs) {
    if (cs) InterlockedIncrement(&cs->ref_count);
    return cs;
}

static void chunked_stream_release(ChunkedStream *cs) {
    if (!cs) return;
    if (InterlockedDecrement(&cs->ref_count) == 0) {
        if (cs->local_file && cs->local_file != INVALID_HANDLE_VALUE) {
            CloseHandle(cs->local_file);
            cs->local_file = INVALID_HANDLE_VALUE;
        }
        if (cs->chunks) {
            for (size_t i = 0; i < cs->num_chunks; i++) {
                free(cs->chunks[i]);
            }
            free(cs->chunks);
        }
        free(cs->chunk_lens);
        free(cs->in_flight);
        free(cs->url);
        free(cs->ua);
        track_cancel_release(cs->cancel_ref);
        free(cs);
    }
}

static inline int chunked_stream_is_cancelled(const ChunkedStream *cs) {
    if (!cs) return 1;
    if (__atomic_load_n(&cs->local_cancel, __ATOMIC_ACQUIRE) != 0) return 1;
    return track_cancel_is_set(cs->cancel_ref);
}

// Must be called while holding cs->lock exclusively.
// Enforces YTM_MAX_CACHED_CHUNKS (64 MiB) sliding-window budget around last_read_chunk.
static void chunked_stream_evict_if_needed_locked(ChunkedStream *cs, size_t protect_idx) {
    while (cs->cached_chunks >= YTM_MAX_CACHED_CHUNKS) {
        size_t best_idx = (size_t)-1;
        size_t best_score = 0;
        size_t cur = cs->last_read_chunk;

        for (size_t i = 1; i < cs->num_chunks; i++) { // Keep chunk 0 pinned (container headers / sidx)
            if (i == protect_idx || i == cur) continue;
            if (cs->chunks[i] == NULL || cs->in_flight[i] != 0) continue;

            // Prefer evicting chunks behind the reader first, then farthest away
            size_t dist = (i < cur) ? (cur - i) : (i - cur);
            size_t score = (i + 2 < cur) ? (dist + 100000u) : dist;
            if (best_idx == (size_t)-1 || score > best_score) {
                best_idx = i;
                best_score = score;
            }
        }
        if (best_idx == (size_t)-1) {
            break;
        }
        free(cs->chunks[best_idx]);
        cs->chunks[best_idx] = NULL;
        cs->chunk_lens[best_idx] = 0;
        if (cs->cached_chunks > 0) {
            cs->cached_chunks--;
        }
    }
}

static char *append_range_query(const char *url, uint64_t start, uint64_t end) {
    size_t ulen = strlen(url);
    char suffix[80];
    int slen = snprintf(
        suffix,
        sizeof(suffix),
        "%crange=%llu-%llu",
        strchr(url, '?') ? '&' : '?',
        (unsigned long long)start,
        (unsigned long long)end
    );
    if (slen <= 0) return NULL;
    char *out = (char *)malloc(ulen + (size_t)slen + 1);
    if (!out) return NULL;
    memcpy(out, url, ulen);
    memcpy(out + ulen, suffix, (size_t)slen + 1);
    return out;
}

static int parse_content_range_total_w(const wchar_t *cr, uint64_t *out_total) {
    if (!cr || !out_total) return 0;
    const wchar_t *slash = wcschr(cr, L'/');
    if (!slash || slash[1] == L'\0' || slash[1] == L'*') return 0;
    wchar_t *endp = NULL;
    unsigned long long val = wcstoull(slash + 1, &endp, 10);
    if (endp == slash + 1 || val == 0) return 0;
    *out_total = (uint64_t)val;
    return 1;
}

static int audio_http_fetch_once(
    const char *url,
    const char *ua,
    const char *range_header,
    size_t initial_cap,
    TrackCancel *cancel_ref,
    uint8_t **out_data,
    size_t *out_len,
    uint64_t *out_discovered_total,
    char *err_buf,
    size_t err_sz
) {
    if (!url || cstr_has_crlf(url) || cstr_has_crlf(ua)) {
        snprintf(err_buf, err_sz, "Invalid audio URL or User-Agent");
        return 0;
    }
    if (track_cancel_is_set(cancel_ref)) {
        snprintf(err_buf, err_sz, "Cancelled");
        return 0;
    }

    HINTERNET sess = audio_http_session();
    if (!sess) {
        snprintf(err_buf, err_sz, "WinHTTP session unavailable");
        return 0;
    }

    int wurl_len = 0;
    wchar_t *wurl = audio_utf8_to_wide(url, &wurl_len);
    if (!wurl || wurl_len == 0) {
        free(wurl);
        snprintf(err_buf, err_sz, "Invalid audio URL");
        return 0;
    }

    URL_COMPONENTSW uc;
    memset(&uc, 0, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    uc.dwUserNameLength = (DWORD)-1;
    uc.dwPasswordLength = (DWORD)-1;

    if (!WinHttpCrackUrl(wurl, (DWORD)wurl_len, 0, &uc) ||
        uc.dwHostNameLength == 0 ||
        uc.nScheme != INTERNET_SCHEME_HTTPS ||
        uc.dwUserNameLength > 0 ||
        uc.dwPasswordLength > 0 ||
        !audio_host_is_allowed_w(uc.lpszHostName, uc.dwHostNameLength)) {
        free(wurl);
        snprintf(err_buf, err_sz, "Blocked non-HTTPS or unauthorized audio host");
        return 0;
    }

    wchar_t *whost = (wchar_t *)malloc(((size_t)uc.dwHostNameLength + 1) * sizeof(wchar_t));
    size_t plen = uc.dwUrlPathLength;
    size_t elen = uc.dwExtraInfoLength;
    wchar_t *wpath = (wchar_t *)malloc(((plen > 0 ? plen : 1) + elen + 1) * sizeof(wchar_t));
    if (!whost || !wpath) {
        free(whost);
        free(wpath);
        free(wurl);
        snprintf(err_buf, err_sz, "Out of memory");
        return 0;
    }
    memcpy(whost, uc.lpszHostName, uc.dwHostNameLength * sizeof(wchar_t));
    whost[uc.dwHostNameLength] = L'\0';

    size_t wp = 0;
    if (plen > 0) {
        memcpy(wpath, uc.lpszUrlPath, plen * sizeof(wchar_t));
        wp = plen;
    } else {
        wpath[0] = L'/';
        wp = 1;
    }
    if (elen > 0 && uc.lpszExtraInfo) {
        memcpy(wpath + wp, uc.lpszExtraInfo, elen * sizeof(wchar_t));
        wp += elen;
    }
    wpath[wp] = L'\0';

    AudioConnEntry *conn = audio_conn_acquire(sess, whost, uc.nPort);
    free(whost);
    if (!conn) {
        free(wpath);
        free(wurl);
        snprintf(err_buf, err_sz, "WinHttpConnect failed (%lu)", GetLastError());
        return 0;
    }

    HINTERNET hReq = WinHttpOpenRequest(
        conn->hConnect, L"GET", wpath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE
    );
    free(wpath);
    free(wurl);
    if (!hReq) {
        audio_conn_release(conn);
        snprintf(err_buf, err_sz, "WinHttpOpenRequest failed (%lu)", GetLastError());
        return 0;
    }

    // Register request handle so shutdown/cancel aborts blocked reads immediately
    if (!track_cancel_register_req(cancel_ref, hReq)) {
        WinHttpCloseHandle(hReq);
        audio_conn_release(conn);
        snprintf(err_buf, err_sz, "Cancelled");
        return 0;
    }

    DWORD disable_cookies = WINHTTP_DISABLE_COOKIES;
    WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disable_cookies, sizeof(disable_cookies));

    DWORD redir_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redir_policy, sizeof(redir_policy));

    if (ua && ua[0] != '\0') {
        size_t hdr_len = strlen(ua) + 16;
        char *ua_hdr = (char *)malloc(hdr_len);
        if (ua_hdr) {
            snprintf(ua_hdr, hdr_len, "User-Agent: %s", ua);
            int wlen = 0;
            wchar_t *wua = audio_utf8_to_wide(ua_hdr, &wlen);
            if (wua && wlen > 0) {
                WinHttpAddRequestHeaders(hReq, wua, (DWORD)wlen, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
            }
            free(wua);
            free(ua_hdr);
        }
    }

    static const wchar_t ORIGIN_REFERER[] =
        L"Origin: https://music.youtube.com\r\n"
        L"Referer: https://music.youtube.com/\r\n";
    WinHttpAddRequestHeaders(
        hReq,
        ORIGIN_REFERER,
        (DWORD)(sizeof(ORIGIN_REFERER) / sizeof(wchar_t) - 1),
        WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE
    );

    if (range_header && range_header[0] != '\0') {
        int wrlen = 0;
        wchar_t *wrange = audio_utf8_to_wide(range_header, &wrlen);
        if (wrange && wrlen > 0) {
            WinHttpAddRequestHeaders(hReq, wrange, (DWORD)wrlen, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }
        free(wrange);
    }

    BOOL ok = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (ok) {
        ok = WinHttpReceiveResponse(hReq, NULL);
    }
    if (!ok) {
        DWORD err = GetLastError();
        if (track_cancel_unregister_req(cancel_ref, hReq)) {
            WinHttpCloseHandle(hReq);
        }
        audio_conn_release(conn);
        snprintf(err_buf, err_sz, "HTTP request error (%lu)", err);
        return 0;
    }

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    if (!WinHttpQueryHeaders(
            hReq,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status,
            &status_sz,
            WINHTTP_NO_HEADER_INDEX
        ) || status < 200 || status >= 300) {
        if (track_cancel_unregister_req(cancel_ref, hReq)) {
            WinHttpCloseHandle(hReq);
        }
        audio_conn_release(conn);
        snprintf(err_buf, err_sz, "Audio CDN returned HTTP %lu", status);
        return 0;
    }

    if (out_discovered_total) {
        uint64_t total = 0;
        wchar_t cr_buf[128];
        DWORD cr_sz = sizeof(cr_buf);
        if (WinHttpQueryHeaders(
                hReq,
                WINHTTP_QUERY_CONTENT_RANGE,
                WINHTTP_HEADER_NAME_BY_INDEX,
                cr_buf,
                &cr_sz,
                WINHTTP_NO_HEADER_INDEX
            )) {
            parse_content_range_total_w(cr_buf, &total);
        }
        if (total == 0) {
            wchar_t cl_buf[64];
            DWORD cl_sz = sizeof(cl_buf);
            if (WinHttpQueryHeaders(
                    hReq,
                    WINHTTP_QUERY_CONTENT_LENGTH,
                    WINHTTP_HEADER_NAME_BY_INDEX,
                    cl_buf,
                    &cl_sz,
                    WINHTTP_NO_HEADER_INDEX
                )) {
                total = (uint64_t)wcstoull(cl_buf, NULL, 10);
            }
        }
        *out_discovered_total = total;
    }

    size_t cap = (initial_cap > 0 && initial_cap <= YTM_MAX_CHUNK_READ_BYTES) ? initial_cap : YTM_CHUNK_SIZE;
    size_t total_read = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) {
        if (track_cancel_unregister_req(cancel_ref, hReq)) {
            WinHttpCloseHandle(hReq);
        }
        audio_conn_release(conn);
        snprintf(err_buf, err_sz, "Out of memory reading audio chunk");
        return 0;
    }

    for (;;) {
        if (track_cancel_is_set(cancel_ref)) {
            ok = FALSE;
            break;
        }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hReq, &avail)) {
            ok = FALSE;
            break;
        }
        if (avail == 0) {
            break;
        }
        // Hard per-chunk byte cap (2 MiB) with overflow-checked buffer growth (H3)
        if ((size_t)avail > YTM_MAX_CHUNK_READ_BYTES - total_read) {
            ok = FALSE;
            break;
        }
        size_t needed = total_read + (size_t)avail;
        if (needed > cap) {
            size_t new_cap = cap;
            while (new_cap < needed) {
                if (new_cap >= YTM_MAX_CHUNK_READ_BYTES / 2) {
                    new_cap = YTM_MAX_CHUNK_READ_BYTES;
                    break;
                }
                new_cap *= 2;
            }
            if (new_cap > YTM_MAX_CHUNK_READ_BYTES) {
                new_cap = YTM_MAX_CHUNK_READ_BYTES;
            }
            uint8_t *nb = (uint8_t *)realloc(buf, new_cap);
            if (!nb) {
                ok = FALSE;
                break;
            }
            buf = nb;
            cap = new_cap;
        }
        DWORD got = 0;
        if (!WinHttpReadData(hReq, buf + total_read, avail, &got)) {
            ok = FALSE;
            break;
        }
        if (got == 0) {
            break;
        }
        if ((size_t)got > YTM_MAX_CHUNK_READ_BYTES - total_read) {
            ok = FALSE;
            break;
        }
        total_read += (size_t)got;
    }

    if (track_cancel_unregister_req(cancel_ref, hReq)) {
        WinHttpCloseHandle(hReq);
    }
    audio_conn_release(conn);

    if (!ok) {
        free(buf);
        snprintf(err_buf, err_sz, track_cancel_is_set(cancel_ref) ? "Cancelled" : "Chunk body read error");
        return 0;
    }

    *out_data = buf;
    *out_len = total_read;
    return 1;
}

static int fetch_chunk_with_retries(
    const ChunkedStream *cs,
    size_t chunk_idx,
    uint8_t **out_data,
    size_t *out_len,
    char *err_buf,
    size_t err_sz
) {
    uint64_t start = 0, end = 0;
    if (!chunk_byte_range(chunk_idx, cs->total_len, &start, &end)) {
        *out_data = (uint8_t *)malloc(1);
        *out_len = 0;
        return (*out_data != NULL) ? 1 : 0;
    }
    size_t req_cap = (size_t)(end - start + 1ULL);

    char *ranged_url = append_range_query(cs->url, start, end);
    if (!ranged_url) {
        snprintf(err_buf, err_sz, "Out of memory building range URL");
        return 0;
    }

    int success = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (chunked_stream_is_cancelled(cs)) {
            snprintf(err_buf, err_sz, "Cancelled");
            break;
        }
        if (audio_http_fetch_once(ranged_url, cs->ua, NULL, req_cap, cs->cancel_ref, out_data, out_len, NULL, err_buf, err_sz)) {
            success = 1;
            break;
        }
        if (attempt < 2) {
            DWORD delay = (DWORD)(120 * (attempt + 1));
            DWORD slept = 0;
            while (slept < delay && !chunked_stream_is_cancelled(cs)) {
                DWORD step = (delay - slept < 25) ? (delay - slept) : 25;
                Sleep(step);
                slept += step;
            }
        }
    }

    free(ranged_url);
    return success;
}

static DWORD WINAPI song_prefetch_thread(LPVOID param) {
    ChunkedStream *cs = (ChunkedStream *)param;
    for (;;) {
        if (chunked_stream_is_cancelled(cs)) {
            break;
        }

        // Choose next uncached chunk within sliding window ahead of reader
        size_t next_idx = (size_t)-1;
        AcquireSRWLockExclusive(&cs->lock);
        if (cs->has_failed) {
            ReleaseSRWLockExclusive(&cs->lock);
            break;
        }
        size_t win_start = cs->last_read_chunk;
        size_t win_end = win_start + YTM_PREFETCH_AHEAD_CHUNKS;
        if (win_end > cs->num_chunks) win_end = cs->num_chunks;

        for (size_t i = win_start; i < win_end; i++) {
            if (i == 0) continue;
            if (cs->chunks[i] == NULL && cs->in_flight[i] == 0) {
                next_idx = i;
                cs->in_flight[i] = 1;
                break;
            }
        }
        if (next_idx == (size_t)-1) {
            // If entire file fits within cache budget and is cached, we're done!
            int all_done = (win_end >= cs->num_chunks);
            if (all_done) {
                for (size_t i = win_start; i < cs->num_chunks; i++) {
                    if (cs->chunks[i] == NULL) {
                        all_done = 0;
                        break;
                    }
                }
            }
            if (all_done && cs->num_chunks <= YTM_MAX_CACHED_CHUNKS) {
                ReleaseSRWLockExclusive(&cs->lock);
                break;
            }
            SleepConditionVariableSRW(&cs->cv, &cs->lock, 1000, 0);
            ReleaseSRWLockExclusive(&cs->lock);
            continue;
        }
        ReleaseSRWLockExclusive(&cs->lock);

        uint8_t *data = NULL;
        size_t len = 0;
        char err[256] = {0};
        int ok = fetch_chunk_with_retries(cs, next_idx, &data, &len, err, sizeof(err));

        AcquireSRWLockExclusive(&cs->lock);
        cs->in_flight[next_idx] = 0;
        if (ok) {
            if (!cs->chunks[next_idx]) {
                chunked_stream_evict_if_needed_locked(cs, next_idx);
                cs->chunks[next_idx] = data;
                cs->chunk_lens[next_idx] = len;
                cs->cached_chunks++;
                chunked_stream_update_buffered_ratio_locked(cs);
            } else {
                free(data);
            }
            WakeAllConditionVariable(&cs->cv);
            ReleaseSRWLockExclusive(&cs->lock);
        } else {
            free(data);
            if (!chunked_stream_is_cancelled(cs)) {
                cs->has_failed = 1;
                snprintf(cs->failed_err, sizeof(cs->failed_err), "%s", err);
                WakeAllConditionVariable(&cs->cv);
            }
            ReleaseSRWLockExclusive(&cs->lock);
            break;
        }
    }
    chunked_stream_release(cs);
    return 0;
}

static int local_file_read_chunk(HANDLE hFile, uint64_t start, size_t want_len, uint8_t **out_data, size_t *out_len) {
    if (!hFile || hFile == INVALID_HANDLE_VALUE || want_len == 0) return 0;
    uint8_t *buf = (uint8_t *)malloc(want_len);
    if (!buf) return 0;
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)start;
    if (!SetFilePointerEx(hFile, li, NULL, FILE_BEGIN)) {
        free(buf);
        return 0;
    }
    size_t total = 0;
    while (total < want_len) {
        DWORD to_read = (want_len - total > 0x40000000u) ? 0x40000000u : (DWORD)(want_len - total);
        DWORD got = 0;
        if (!ReadFile(hFile, buf + total, to_read, &got, NULL)) {
            free(buf);
            return 0;
        }
        if (got == 0) break;
        total += (size_t)got;
    }
    *out_data = buf;
    *out_len = total;
    return total > 0 ? 1 : 0;
}

static ChunkedStream *chunked_stream_open_local_file(
    const char *path,
    TrackCancel *cancel_ref,
    char *err_buf,
    size_t err_sz
) {
    int wlen = 0;
    wchar_t *wpath = audio_utf8_to_wide(path, &wlen);
    if (!wpath || wlen == 0) {
        free(wpath);
        snprintf(err_buf, err_sz, "Invalid local audio path");
        return NULL;
    }
    HANDLE hFile = CreateFileW(
        wpath,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        NULL
    );
    free(wpath);
    if (hFile == INVALID_HANDLE_VALUE) {
        snprintf(err_buf, err_sz, "Unable to open offline audio file (%lu)", GetLastError());
        return NULL;
    }

    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(hFile, &fsz) || fsz.QuadPart <= 0 || (uint64_t)fsz.QuadPart > YTM_MAX_STREAM_BYTES) {
        CloseHandle(hFile);
        snprintf(err_buf, err_sz, "Invalid offline audio file size");
        return NULL;
    }

    uint64_t total_len = (uint64_t)fsz.QuadPart;
    uint64_t s0 = 0, e0 = 0;
    if (!chunk_byte_range(0, total_len, &s0, &e0)) {
        CloseHandle(hFile);
        snprintf(err_buf, err_sz, "Empty offline audio file");
        return NULL;
    }

    uint8_t *first_bytes = NULL;
    size_t first_len = 0;
    if (!local_file_read_chunk(hFile, s0, (size_t)(e0 - s0 + 1ULL), &first_bytes, &first_len)) {
        CloseHandle(hFile);
        snprintf(err_buf, err_sz, "Failed reading offline audio header");
        return NULL;
    }

    size_t num_chunks = chunk_count_for_total(total_len);
    ChunkedStream *cs = (ChunkedStream *)calloc(1, sizeof(ChunkedStream));
    if (!cs) {
        free(first_bytes);
        CloseHandle(hFile);
        snprintf(err_buf, err_sz, "Out of memory");
        return NULL;
    }
    cs->ref_count = 1;
    cs->url = _strdup(path);
    cs->ua = _strdup("");
    cs->is_local_file = 1;
    cs->local_file = hFile;
    cs->total_len = total_len;
    cs->num_chunks = num_chunks;
    cs->chunks = (uint8_t **)calloc(num_chunks, sizeof(uint8_t *));
    cs->chunk_lens = (size_t *)calloc(num_chunks, sizeof(size_t));
    cs->in_flight = (uint8_t *)calloc(num_chunks, sizeof(uint8_t));
    InitializeSRWLock(&cs->lock);
    InitializeConditionVariable(&cs->cv);
    cs->cancel_ref = track_cancel_addref(cancel_ref);
    cs->local_cancel = 0;

    if (!cs->url || !cs->ua || !cs->chunks || !cs->chunk_lens || !cs->in_flight) {
        free(first_bytes);
        chunked_stream_release(cs);
        snprintf(err_buf, err_sz, "Out of memory");
        return NULL;
    }

    cs->chunks[0] = first_bytes;
    cs->chunk_lens[0] = first_len;
    cs->cached_chunks = 1;
    cs->last_read_chunk = 0;
    audio_set_buffered_ratio(1.0f);
    return cs;
}

static ChunkedStream *chunked_stream_open(
    const char *url,
    const char *ua,
    uint64_t known_len,
    TrackCancel *cancel_ref,
    char *err_buf,
    size_t err_sz
) {
    if (url && _strnicmp(url, "https://", 8) != 0 && _strnicmp(url, "http://", 7) != 0) {
        return chunked_stream_open_local_file(url, cancel_ref, err_buf, err_sz);
    }
    if (known_len > YTM_MAX_STREAM_BYTES) {
        snprintf(err_buf, err_sz, "Audio stream exceeds 512 MiB limit");
        return NULL;
    }

    uint64_t first_end = (known_len > 0 && known_len - 1 < (uint64_t)(YTM_FIRST_CHUNK_SIZE - 1))
        ? (known_len - 1)
        : (uint64_t)(YTM_FIRST_CHUNK_SIZE - 1);
    size_t first_cap = (size_t)(first_end + 1ULL);

    uint8_t *first_bytes = NULL;
    size_t first_len = 0;
    uint64_t discovered_total = known_len;

    int ok = 0;
    if (known_len > 0) {
        char *chunk0_url = append_range_query(url, 0, first_end);
        if (!chunk0_url) {
            snprintf(err_buf, err_sz, "Out of memory");
            return NULL;
        }
        for (int attempt = 0; attempt < 3; attempt++) {
            if (track_cancel_is_set(cancel_ref)) {
                snprintf(err_buf, err_sz, "Cancelled");
                break;
            }
            if (audio_http_fetch_once(chunk0_url, ua, NULL, first_cap, cancel_ref, &first_bytes, &first_len, NULL, err_buf, err_sz)) {
                ok = 1;
                break;
            }
            if (attempt < 2) Sleep((DWORD)(120 * (attempt + 1)));
        }
        free(chunk0_url);
    } else {
        char range_hdr[64];
        snprintf(range_hdr, sizeof(range_hdr), "Range: bytes=0-%llu", (unsigned long long)first_end);
        for (int attempt = 0; attempt < 3; attempt++) {
            if (track_cancel_is_set(cancel_ref)) {
                snprintf(err_buf, err_sz, "Cancelled");
                break;
            }
            if (audio_http_fetch_once(url, ua, range_hdr, first_cap, cancel_ref, &first_bytes, &first_len, &discovered_total, err_buf, err_sz)) {
                ok = 1;
                break;
            }
            if (attempt < 2) Sleep((DWORD)(120 * (attempt + 1)));
        }
        if (ok && discovered_total == 0) {
            discovered_total = first_len;
        }
    }

    if (!ok || discovered_total == 0 || discovered_total > YTM_MAX_STREAM_BYTES) {
        free(first_bytes);
        if (ok && discovered_total == 0) {
            snprintf(err_buf, err_sz, "Unknown audio stream content length");
        } else if (ok && discovered_total > YTM_MAX_STREAM_BYTES) {
            snprintf(err_buf, err_sz, "Audio stream exceeds 512 MiB limit");
        }
        return NULL;
    }

    size_t num_chunks = chunk_count_for_total(discovered_total);
    ChunkedStream *cs = (ChunkedStream *)calloc(1, sizeof(ChunkedStream));
    if (!cs) {
        free(first_bytes);
        snprintf(err_buf, err_sz, "Out of memory");
        return NULL;
    }
    cs->ref_count = 1;
    cs->url = _strdup(url);
    cs->ua = _strdup(ua ? ua : "");
    cs->total_len = discovered_total;
    cs->num_chunks = num_chunks;
    cs->chunks = (uint8_t **)calloc(num_chunks, sizeof(uint8_t *));
    cs->chunk_lens = (size_t *)calloc(num_chunks, sizeof(size_t));
    cs->in_flight = (uint8_t *)calloc(num_chunks, sizeof(uint8_t));
    InitializeSRWLock(&cs->lock);
    InitializeConditionVariable(&cs->cv);
    cs->cancel_ref = track_cancel_addref(cancel_ref);
    cs->local_cancel = 0;

    if (!cs->url || !cs->ua || !cs->chunks || !cs->chunk_lens || !cs->in_flight) {
        free(first_bytes);
        chunked_stream_release(cs);
        snprintf(err_buf, err_sz, "Out of memory");
        return NULL;
    }

    cs->chunks[0] = first_bytes;
    cs->chunk_lens[0] = first_len;
    cs->cached_chunks = 1;
    cs->last_read_chunk = 0;
    cs->local_file = INVALID_HANDLE_VALUE;
    chunked_stream_update_buffered_ratio_locked(cs);

    if (num_chunks > 1) {
        // Spawn 2 parallel HTTP/2 prefetch workers so chunk 1 + chunk 2 buffer concurrently
        int workers = (num_chunks > 2) ? 2 : 1;
        for (int w = 0; w < workers; w++) {
            chunked_stream_addref(cs);
            HANDLE th = CreateThread(NULL, 0, song_prefetch_thread, cs, 0, NULL);
            if (th) {
                CloseHandle(th);
            } else {
                chunked_stream_release(cs);
            }
        }
    }

    return cs;
}

static HRESULT chunked_stream_ensure_chunk(ChunkedStream *cs, size_t chunk_idx) {
    if (chunk_idx >= cs->num_chunks) {
        return S_OK;
    }

    AcquireSRWLockExclusive(&cs->lock);
    cs->last_read_chunk = chunk_idx;
    if (cs->is_local_file) {
        if (cs->chunks[chunk_idx] != NULL) {
            ReleaseSRWLockExclusive(&cs->lock);
            return S_OK;
        }
        uint64_t s = 0, e = 0;
        if (!chunk_byte_range(chunk_idx, cs->total_len, &s, &e)) {
            ReleaseSRWLockExclusive(&cs->lock);
            return S_OK;
        }
        uint8_t *data = NULL;
        size_t len = 0;
        int ok = local_file_read_chunk(cs->local_file, s, (size_t)(e - s + 1ULL), &data, &len);
        if (ok) {
            chunked_stream_evict_if_needed_locked(cs, chunk_idx);
            cs->chunks[chunk_idx] = data;
            cs->chunk_lens[chunk_idx] = len;
            cs->cached_chunks++;
            ReleaseSRWLockExclusive(&cs->lock);
            return S_OK;
        }
        free(data);
        cs->has_failed = 1;
        snprintf(cs->failed_err, sizeof(cs->failed_err), "Offline file read error");
        ReleaseSRWLockExclusive(&cs->lock);
        return E_FAIL;
    }
    chunked_stream_update_buffered_ratio_locked(cs);
    WakeAllConditionVariable(&cs->cv);
    for (;;) {
        if (chunked_stream_is_cancelled(cs)) {
            ReleaseSRWLockExclusive(&cs->lock);
            return E_ABORT;
        }
        if (cs->chunks[chunk_idx] != NULL) {
            ReleaseSRWLockExclusive(&cs->lock);
            return S_OK;
        }
        if (cs->has_failed) {
            ReleaseSRWLockExclusive(&cs->lock);
            return E_FAIL;
        }
        if (cs->in_flight[chunk_idx] == 0) {
            // Instant seek-ahead: fetch immediately on demand
            cs->in_flight[chunk_idx] = 1;
            ReleaseSRWLockExclusive(&cs->lock);

            uint8_t *data = NULL;
            size_t len = 0;
            char err[256] = {0};
            int ok = fetch_chunk_with_retries(cs, chunk_idx, &data, &len, err, sizeof(err));

            AcquireSRWLockExclusive(&cs->lock);
            cs->in_flight[chunk_idx] = 0;
            if (ok) {
                if (!cs->chunks[chunk_idx]) {
                    chunked_stream_evict_if_needed_locked(cs, chunk_idx);
                    cs->chunks[chunk_idx] = data;
                    cs->chunk_lens[chunk_idx] = len;
                    cs->cached_chunks++;
                    chunked_stream_update_buffered_ratio_locked(cs);
                } else {
                    free(data);
                }
                WakeAllConditionVariable(&cs->cv);
                ReleaseSRWLockExclusive(&cs->lock);
                return S_OK;
            } else {
                free(data);
                if (!chunked_stream_is_cancelled(cs)) {
                    cs->has_failed = 1;
                    snprintf(cs->failed_err, sizeof(cs->failed_err), "%s", err);
                }
                WakeAllConditionVariable(&cs->cv);
                ReleaseSRWLockExclusive(&cs->lock);
                return chunked_stream_is_cancelled(cs) ? E_ABORT : E_FAIL;
            }
        }
        SleepConditionVariableSRW(&cs->cv, &cs->lock, 25, 0);
    }
}

static HRESULT chunked_stream_read_at(
    ChunkedStream *cs,
    uint64_t offset,
    uint8_t *dst,
    size_t len,
    size_t *out_read
) {
    if (out_read) *out_read = 0;
    if (!cs || !dst || len == 0 || offset >= cs->total_len) {
        return S_OK;
    }

    size_t total_copied = 0;
    uint64_t pos = offset;

    while (total_copied < len && pos < cs->total_len) {
        if (chunked_stream_is_cancelled(cs)) {
            return E_ABORT;
        }
        size_t chunk_idx = 0;
        size_t chunk_off = 0;
        chunk_locate_offset(pos, &chunk_idx, &chunk_off);

        HRESULT hr = chunked_stream_ensure_chunk(cs, chunk_idx);
        if (FAILED(hr)) {
            if (total_copied > 0) {
                break;
            }
            return hr;
        }

        AcquireSRWLockShared(&cs->lock);
        const uint8_t *chunk = (chunk_idx < cs->num_chunks) ? cs->chunks[chunk_idx] : NULL;
        size_t clen = (chunk_idx < cs->num_chunks) ? cs->chunk_lens[chunk_idx] : 0;
        size_t to_copy = 0;
        if (chunk && chunk_off < clen) {
            size_t avail = clen - chunk_off;
            size_t remain = len - total_copied;
            to_copy = avail < remain ? avail : remain;
            memcpy(dst + total_copied, chunk + chunk_off, to_copy);
        }
        ReleaseSRWLockShared(&cs->lock);

        if (to_copy == 0) {
            break;
        }
        total_copied += to_copy;
        pos += to_copy;
    }

    if (out_read) *out_read = total_copied;
    return S_OK;
}

static int chunked_stream_read_exact(ChunkedStream *cs, uint64_t offset, uint8_t *dst, size_t len) {
    size_t got = 0;
    HRESULT hr = chunked_stream_read_at(cs, offset, dst, len, &got);
    return SUCCEEDED(hr) && got == len;
}

// ============================================================================
// Self-Contained DASH fMP4 Demuxer (moov/esds/sidx/moof/trun/mdat) + MF AAC MFT
// ============================================================================

static inline uint16_t be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline int32_t be32s(const uint8_t *p) {
    uint32_t u = be32(p);
    int32_t s = 0;
    memcpy(&s, &u, sizeof(s));
    return s;
}

static inline uint64_t be64(const uint8_t *p) {
    return ((uint64_t)be32(p) << 32) | (uint64_t)be32(p + 4);
}

static inline uint32_t fmp4_fourcc(char a, char b, char c, char d) {
    return ((uint32_t)(uint8_t)a << 24) |
           ((uint32_t)(uint8_t)b << 16) |
           ((uint32_t)(uint8_t)c << 8) |
           (uint32_t)(uint8_t)d;
}

static const uint32_t AAC_SAMPLE_RATE_TABLE[13] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350
};

typedef struct Fmp4SidxEntry {
    uint64_t offset;
    uint64_t size;
    uint64_t start_pts;
    uint64_t duration;
} Fmp4SidxEntry;

typedef struct Fmp4Sample {
    uint64_t offset;
    uint32_t size;
    uint32_t duration;
    uint64_t pts;
} Fmp4Sample;

typedef struct Fmp4Demux {
    ChunkedStream *cs;
    uint32_t track_id;
    uint32_t mdhd_timescale;
    uint64_t mdhd_duration;
    uint32_t mvhd_timescale;
    uint64_t mvhd_duration;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t avg_bitrate;
    uint8_t  asc[64];
    size_t   asc_len;
    uint32_t trex_default_dur;
    uint32_t trex_default_size;
    uint32_t stsz_sample_count;
    int      has_mvex;

    uint32_t sidx_timescale;
    Fmp4SidxEntry *sidx;
    size_t   sidx_count;

    uint64_t first_moof_off;
    uint64_t next_box_off;
    uint64_t cur_pts;

    Fmp4Sample *samples;
    size_t   sample_count;
    size_t   sample_cap;
    size_t   sample_idx;
} Fmp4Demux;

static void fmp4_close(Fmp4Demux *dm) {
    if (!dm) return;
    free(dm->sidx);
    free(dm->samples);
    memset(dm, 0, sizeof(*dm));
}

static int fmp4_read_box_hdr_stream(
    ChunkedStream *cs,
    uint64_t off,
    uint64_t limit,
    uint32_t *out_type,
    uint64_t *out_payload,
    uint64_t *out_end
) {
    if (off + 8 > limit) return 0;
    uint8_t hdr[16];
    if (!chunked_stream_read_exact(cs, off, hdr, 8)) return 0;
    uint32_t sz32 = be32(hdr);
    uint32_t type = be32(hdr + 4);
    uint64_t hdr_len = 8;
    uint64_t box_end = 0;

    if (sz32 == 1) {
        if (off + 16 > limit) return 0;
        if (!chunked_stream_read_exact(cs, off + 8, hdr + 8, 8)) return 0;
        uint64_t sz64 = be64(hdr + 8);
        if (sz64 < 16 || sz64 > limit - off) return 0;
        hdr_len = 16;
        box_end = off + sz64;
    } else if (sz32 == 0) {
        box_end = limit;
    } else {
        if (sz32 < 8 || (uint64_t)sz32 > limit - off) return 0;
        box_end = off + (uint64_t)sz32;
    }

    *out_type = type;
    *out_payload = off + hdr_len;
    *out_end = box_end;
    return 1;
}

static int fmp4_read_box_hdr_mem(
    const uint8_t *buf,
    size_t off,
    size_t limit,
    uint32_t *out_type,
    size_t *out_payload,
    size_t *out_end
) {
    if (off + 8 > limit) return 0;
    uint32_t sz32 = be32(buf + off);
    uint32_t type = be32(buf + off + 4);
    size_t hdr_len = 8;
    size_t box_end = 0;

    if (sz32 == 1) {
        if (off + 16 > limit) return 0;
        uint64_t sz64 = be64(buf + off + 8);
        if (sz64 < 16 || sz64 > (uint64_t)(limit - off)) return 0;
        hdr_len = 16;
        box_end = off + (size_t)sz64;
    } else if (sz32 == 0) {
        box_end = limit;
    } else {
        if (sz32 < 8 || (size_t)sz32 > limit - off) return 0;
        box_end = off + (size_t)sz32;
    }

    *out_type = type;
    *out_payload = off + hdr_len;
    *out_end = box_end;
    return 1;
}

static int mp4_read_descr_len(const uint8_t *buf, size_t *pos, size_t end, size_t *out_len) {
    size_t len = 0;
    for (int i = 0; i < 4; i++) {
        if (*pos >= end) return 0;
        uint8_t b = buf[(*pos)++];
        len = (len << 7) | (size_t)(b & 0x7Fu);
        if ((b & 0x80u) == 0) {
            *out_len = len;
            return 1;
        }
    }
    return 0;
}

static void fmp4_parse_esds(const uint8_t *buf, size_t len, Fmp4Demux *dm) {
    if (len < 6) return;
    size_t pos = 4; // skip FullBox version/flags

    while (pos < len) {
        uint8_t tag = buf[pos++];
        size_t dlen = 0;
        if (!mp4_read_descr_len(buf, &pos, len, &dlen)) break;
        if (dlen > len - pos) dlen = len - pos;
        size_t dend = pos + dlen;

        if (tag == 0x03) { // ES_DescrTag
            if (pos + 3 > dend) break;
            pos += 2; // ES_ID
            uint8_t flags = buf[pos++];
            if (flags & 0x80u) { if (pos + 2 > dend) break; pos += 2; }
            if (flags & 0x40u) { if (pos >= dend) break; uint8_t ulen = buf[pos++]; if (pos + ulen > dend) break; pos += ulen; }
            if (flags & 0x20u) { if (pos + 2 > dend) break; pos += 2; }
            // Continue into child descriptors inside ES_DescrTag
            continue;
        } else if (tag == 0x04) { // DecoderConfigDescrTag
            if (pos + 13 > dend) break;
            uint8_t obj_type = buf[pos];
            uint32_t avg_br = be32(buf + pos + 9);
            if (avg_br > 0 && dm->avg_bitrate == 0) {
                dm->avg_bitrate = avg_br;
            }
            pos += 13;
            (void)obj_type;
            // Continue into child DecSpecificInfoTag (0x05)
            continue;
        } else if (tag == 0x05) { // DecSpecificInfoTag -> AudioSpecificConfig
            if (dlen >= 2) {
                size_t copy_n = dlen <= sizeof(dm->asc) ? dlen : sizeof(dm->asc);
                memcpy(dm->asc, buf + pos, copy_n);
                dm->asc_len = copy_n;

                // Extract sample rate & channels from AudioSpecificConfig if needed
                uint8_t freq_idx = (uint8_t)(((dm->asc[0] & 0x07u) << 1) | ((dm->asc[1] >> 7) & 0x01u));
                uint8_t ch_cfg = (uint8_t)((dm->asc[1] >> 3) & 0x0Fu);
                if (freq_idx < 13 && dm->sample_rate == 0) {
                    dm->sample_rate = AAC_SAMPLE_RATE_TABLE[freq_idx];
                }
                if (ch_cfg >= 1 && ch_cfg <= 7 && dm->channels == 0) {
                    dm->channels = (ch_cfg == 7) ? 8 : (uint32_t)ch_cfg;
                }
            }
            return;
        } else {
            pos = dend;
        }
    }
}

static void fmp4_parse_mp4a(const uint8_t *buf, size_t len, Fmp4Demux *dm) {
    if (len < 28) return;
    uint16_t version = be16(buf + 8);
    uint16_t ch = be16(buf + 16);
    uint32_t sr = be32(buf + 24) >> 16;
    if (ch > 0) dm->channels = ch;
    if (sr > 0) dm->sample_rate = sr;

    size_t child_off = 28;
    if (version == 1) child_off = 44;
    else if (version == 2) child_off = 64;

    while (child_off + 8 <= len) {
        uint32_t ctype = 0;
        size_t cpay = 0, cend = 0;
        if (!fmp4_read_box_hdr_mem(buf, child_off, len, &ctype, &cpay, &cend)) break;
        if (ctype == fmp4_fourcc('e','s','d','s')) {
            fmp4_parse_esds(buf + cpay, cend - cpay, dm);
        } else if (ctype == fmp4_fourcc('w','a','v','e')) {
            size_t woff = cpay;
            while (woff + 8 <= cend) {
                uint32_t wtype = 0;
                size_t wpay = 0, wend = 0;
                if (!fmp4_read_box_hdr_mem(buf, woff, cend, &wtype, &wpay, &wend)) break;
                if (wtype == fmp4_fourcc('e','s','d','s')) {
                    fmp4_parse_esds(buf + wpay, wend - wpay, dm);
                }
                woff = wend;
            }
        }
        child_off = cend;
    }
}

static void fmp4_parse_stbl(const uint8_t *buf, size_t len, Fmp4Demux *dm) {
    size_t pos = 0;
    while (pos + 8 <= len) {
        uint32_t type = 0;
        size_t pay = 0, end = 0;
        if (!fmp4_read_box_hdr_mem(buf, pos, len, &type, &pay, &end)) break;
        size_t plen = end - pay;
        if (type == fmp4_fourcc('s','t','s','z') && plen >= 12) {
            dm->stsz_sample_count = be32(buf + pay + 8);
        } else if (type == fmp4_fourcc('s','t','s','d') && plen >= 8) {
            uint32_t entry_count = be32(buf + pay + 4);
            size_t epos = pay + 8;
            for (uint32_t i = 0; i < entry_count && epos + 8 <= end; i++) {
                uint32_t etype = 0;
                size_t epay = 0, eend = 0;
                if (!fmp4_read_box_hdr_mem(buf, epos, end, &etype, &epay, &eend)) break;
                if (etype == fmp4_fourcc('m','p','4','a')) {
                    fmp4_parse_mp4a(buf + epay, eend - epay, dm);
                }
                epos = eend;
            }
        }
        pos = end;
    }
}

static void fmp4_parse_trak(const uint8_t *buf, size_t len, Fmp4Demux *dm) {
    uint32_t tid = 0;
    uint32_t mdhd_ts = 0;
    uint64_t mdhd_dur = 0;
    int is_audio = 0;
    const uint8_t *stbl_ptr = NULL;
    size_t stbl_len = 0;

    size_t pos = 0;
    while (pos + 8 <= len) {
        uint32_t type = 0;
        size_t pay = 0, end = 0;
        if (!fmp4_read_box_hdr_mem(buf, pos, len, &type, &pay, &end)) break;
        size_t plen = end - pay;
        if (type == fmp4_fourcc('t','k','h','d') && plen >= 20) {
            uint8_t ver = buf[pay];
            if (ver == 0 && plen >= 16) tid = be32(buf + pay + 12);
            else if (ver == 1 && plen >= 24) tid = be32(buf + pay + 20);
        } else if (type == fmp4_fourcc('m','d','i','a')) {
            size_t mpos = pay;
            while (mpos + 8 <= end) {
                uint32_t mtype = 0;
                size_t mpay = 0, mend = 0;
                if (!fmp4_read_box_hdr_mem(buf, mpos, end, &mtype, &mpay, &mend)) break;
                size_t mplen = mend - mpay;
                if (mtype == fmp4_fourcc('m','d','h','d') && mplen >= 20) {
                    uint8_t ver = buf[mpay];
                    if (ver == 0 && mplen >= 20) {
                        mdhd_ts = be32(buf + mpay + 12);
                        mdhd_dur = be32(buf + mpay + 16);
                    } else if (ver == 1 && mplen >= 32) {
                        mdhd_ts = be32(buf + mpay + 20);
                        mdhd_dur = be64(buf + mpay + 24);
                    }
                } else if (mtype == fmp4_fourcc('h','d','l','r') && mplen >= 12) {
                    if (be32(buf + mpay + 8) == fmp4_fourcc('s','o','u','n')) {
                        is_audio = 1;
                    }
                } else if (mtype == fmp4_fourcc('m','i','n','f')) {
                    size_t ipos = mpay;
                    while (ipos + 8 <= mend) {
                        uint32_t itype = 0;
                        size_t ipay = 0, iend = 0;
                        if (!fmp4_read_box_hdr_mem(buf, ipos, mend, &itype, &ipay, &iend)) break;
                        if (itype == fmp4_fourcc('s','t','b','l')) {
                            stbl_ptr = buf + ipay;
                            stbl_len = iend - ipay;
                        }
                        ipos = iend;
                    }
                }
                mpos = mend;
            }
        }
        pos = end;
    }

    if (is_audio && stbl_ptr && stbl_len > 0 && dm->asc_len == 0) {
        dm->track_id = tid;
        dm->mdhd_timescale = mdhd_ts;
        dm->mdhd_duration = mdhd_dur;
        fmp4_parse_stbl(stbl_ptr, stbl_len, dm);
    }
}

static void fmp4_parse_moov(const uint8_t *buf, size_t len, Fmp4Demux *dm) {
    size_t pos = 0;
    while (pos + 8 <= len) {
        uint32_t type = 0;
        size_t pay = 0, end = 0;
        if (!fmp4_read_box_hdr_mem(buf, pos, len, &type, &pay, &end)) break;
        size_t plen = end - pay;
        if (type == fmp4_fourcc('m','v','h','d') && plen >= 20) {
            uint8_t ver = buf[pay];
            if (ver == 0 && plen >= 20) {
                dm->mvhd_timescale = be32(buf + pay + 12);
                dm->mvhd_duration = be32(buf + pay + 16);
            } else if (ver == 1 && plen >= 32) {
                dm->mvhd_timescale = be32(buf + pay + 20);
                dm->mvhd_duration = be64(buf + pay + 24);
            }
        } else if (type == fmp4_fourcc('t','r','a','k')) {
            fmp4_parse_trak(buf + pay, plen, dm);
        } else if (type == fmp4_fourcc('m','v','e','x')) {
            dm->has_mvex = 1;
            size_t vpos = pay;
            while (vpos + 8 <= end) {
                uint32_t vtype = 0;
                size_t vpay = 0, vend = 0;
                if (!fmp4_read_box_hdr_mem(buf, vpos, end, &vtype, &vpay, &vend)) break;
                size_t vplen = vend - vpay;
                if (vtype == fmp4_fourcc('t','r','e','x') && vplen >= 24) {
                    uint32_t trex_tid = be32(buf + vpay + 4);
                    if (dm->track_id == 0 || trex_tid == dm->track_id) {
                        dm->trex_default_dur = be32(buf + vpay + 12);
                        dm->trex_default_size = be32(buf + vpay + 16);
                    }
                }
                vpos = vend;
            }
        }
        pos = end;
    }
}

static void fmp4_parse_sidx(const uint8_t *buf, size_t len, uint64_t box_end, Fmp4Demux *dm) {
    if (len < 24 || dm->sidx != NULL) return;
    uint8_t ver = buf[0];
    uint32_t timescale = be32(buf + 8);
    if (timescale == 0) return;

    uint64_t earliest_pts = 0;
    uint64_t first_off = 0;
    size_t pos = 12;
    if (ver == 0) {
        if (len < 24) return;
        earliest_pts = be32(buf + pos);
        first_off = be32(buf + pos + 4);
        pos += 8;
    } else {
        if (len < 32) return;
        earliest_pts = be64(buf + pos);
        first_off = be64(buf + pos + 8);
        pos += 16;
    }
    pos += 2; // reserved
    uint16_t ref_count = be16(buf + pos);
    pos += 2;
    if (ref_count == 0 || ref_count > 32768) return;
    if ((size_t)ref_count * 12 > len - pos) {
        ref_count = (uint16_t)((len - pos) / 12);
    }
    if (ref_count == 0) return;

    Fmp4SidxEntry *entries = (Fmp4SidxEntry *)malloc((size_t)ref_count * sizeof(Fmp4SidxEntry));
    if (!entries) return;

    uint64_t cur_off = box_end + first_off;
    uint64_t cur_pts = earliest_pts;
    size_t count = 0;

    for (uint16_t i = 0; i < ref_count; i++) {
        uint32_t w0 = be32(buf + pos);
        uint32_t sub_dur = be32(buf + pos + 4);
        pos += 12;
        uint32_t ref_type = (w0 >> 31) & 1u;
        uint32_t ref_size = w0 & 0x7FFFFFFFu;
        if (ref_type == 0 && ref_size > 0 && cur_off < dm->cs->total_len) {
            entries[count].offset = cur_off;
            entries[count].size = ref_size;
            entries[count].start_pts = cur_pts;
            entries[count].duration = sub_dur;
            count++;
        }
        cur_off += ref_size;
        cur_pts += sub_dur;
    }

    if (count > 0) {
        dm->sidx_timescale = timescale;
        dm->sidx = entries;
        dm->sidx_count = count;
    } else {
        free(entries);
    }
}

static int fmp4_open(ChunkedStream *cs, Fmp4Demux *dm) {
    memset(dm, 0, sizeof(*dm));
    dm->cs = cs;

    uint64_t off = 0;
    int saw_moov = 0;
    int boxes_scanned = 0;

    while (off + 8 <= cs->total_len && boxes_scanned < 64 && off < 4ULL * 1024ULL * 1024ULL) {
        uint32_t type = 0;
        uint64_t pay = 0, end = 0;
        if (!fmp4_read_box_hdr_stream(cs, off, cs->total_len, &type, &pay, &end)) {
            break;
        }
        boxes_scanned++;

        if (boxes_scanned == 1 &&
            type != fmp4_fourcc('f','t','y','p') &&
            type != fmp4_fourcc('m','o','o','v') &&
            type != fmp4_fourcc('s','t','y','p')) {
            break;
        }

        uint64_t plen = end - pay;
        if (type == fmp4_fourcc('m','o','o','v')) {
            if (plen > 2ULL * 1024ULL * 1024ULL) break;
            uint8_t *mbuf = (uint8_t *)malloc((size_t)plen);
            if (!mbuf) break;
            if (chunked_stream_read_exact(cs, pay, mbuf, (size_t)plen)) {
                fmp4_parse_moov(mbuf, (size_t)plen, dm);
                saw_moov = 1;
            }
            free(mbuf);
        } else if (type == fmp4_fourcc('s','i','d','x') && saw_moov) {
            if (plen <= 1024ULL * 1024ULL) {
                uint8_t *sbuf = (uint8_t *)malloc((size_t)plen);
                if (sbuf) {
                    if (chunked_stream_read_exact(cs, pay, sbuf, (size_t)plen)) {
                        fmp4_parse_sidx(sbuf, (size_t)plen, end, dm);
                    }
                    free(sbuf);
                }
            }
        } else if (type == fmp4_fourcc('m','o','o','f')) {
            dm->first_moof_off = off;
            dm->next_box_off = off;
            break;
        }
        off = end;
    }

    if (!saw_moov || dm->asc_len < 2 || dm->sample_rate == 0 || dm->channels == 0) {
        fmp4_close(dm);
        return 0;
    }
    if (dm->first_moof_off == 0 && dm->sidx_count > 0) {
        dm->first_moof_off = dm->sidx[0].offset;
        dm->next_box_off = dm->sidx[0].offset;
    }
    // Only take the fMP4 path if this actually is a fragmented MP4 (moof/sidx or empty stsz with mvex)
    if (dm->first_moof_off == 0 && !(dm->has_mvex && dm->stsz_sample_count == 0)) {
        fmp4_close(dm);
        return 0;
    }
    if (dm->mdhd_timescale == 0) {
        dm->mdhd_timescale = dm->sample_rate;
    }
    if (dm->trex_default_dur == 0) {
        dm->trex_default_dur = 1024;
    }
    return 1;
}

static double fmp4_duration_secs(const Fmp4Demux *dm) {
    if (dm->sidx_count > 0 && dm->sidx_timescale > 0) {
        const Fmp4SidxEntry *last = &dm->sidx[dm->sidx_count - 1];
        uint64_t end_pts = last->start_pts + last->duration;
        if (end_pts > 0) {
            return (double)end_pts / (double)dm->sidx_timescale;
        }
    }
    if (dm->mdhd_duration > 0 && dm->mdhd_timescale > 0) {
        return (double)dm->mdhd_duration / (double)dm->mdhd_timescale;
    }
    if (dm->mvhd_duration > 0 && dm->mvhd_timescale > 0) {
        return (double)dm->mvhd_duration / (double)dm->mvhd_timescale;
    }
    return 0.0;
}

static int fmp4_append_sample(Fmp4Demux *dm, uint64_t offset, uint32_t size, uint32_t dur, uint64_t pts) {
    if (dm->sample_count >= dm->sample_cap) {
        size_t nc = dm->sample_cap ? dm->sample_cap * 2 : 256;
        if (nc > 65536) return 0;
        Fmp4Sample *ns = (Fmp4Sample *)realloc(dm->samples, nc * sizeof(Fmp4Sample));
        if (!ns) return 0;
        dm->samples = ns;
        dm->sample_cap = nc;
    }
    dm->samples[dm->sample_count].offset = offset;
    dm->samples[dm->sample_count].size = size;
    dm->samples[dm->sample_count].duration = dur;
    dm->samples[dm->sample_count].pts = pts;
    dm->sample_count++;
    return 1;
}

// Returns 1 if a fragment with >= 1 sample was loaded, 0 on EOF, -1 on cancel/error
static int fmp4_load_next_fragment(Fmp4Demux *dm) {
    dm->sample_count = 0;
    dm->sample_idx = 0;

    while (dm->next_box_off + 8 <= dm->cs->total_len) {
        if (chunked_stream_is_cancelled(dm->cs)) return -1;

        uint64_t box_start = dm->next_box_off;
        uint32_t type = 0;
        uint64_t pay = 0, end = 0;
        if (!fmp4_read_box_hdr_stream(dm->cs, box_start, dm->cs->total_len, &type, &pay, &end)) {
            return chunked_stream_is_cancelled(dm->cs) ? -1 : 0;
        }
        dm->next_box_off = end;

        if (type != fmp4_fourcc('m','o','o','f')) {
            continue;
        }

        uint64_t plen = end - pay;
        if (plen == 0 || plen > 2ULL * 1024ULL * 1024ULL) {
            continue;
        }

        uint8_t *mbuf = (uint8_t *)malloc((size_t)plen);
        if (!mbuf) return -1;
        if (!chunked_stream_read_exact(dm->cs, pay, mbuf, (size_t)plen)) {
            free(mbuf);
            return chunked_stream_is_cancelled(dm->cs) ? -1 : 0;
        }

        // Peek following box in case a trun omits data_offset
        uint64_t fallback_mdat_pay = 0;
        if (end + 8 <= dm->cs->total_len) {
            uint32_t ntype = 0;
            uint64_t npay = 0, nend = 0;
            if (fmp4_read_box_hdr_stream(dm->cs, end, dm->cs->total_len, &ntype, &npay, &nend) &&
                ntype == fmp4_fourcc('m','d','a','t')) {
                fallback_mdat_pay = npay;
            }
        }

        size_t pos = 0;
        while (pos + 8 <= (size_t)plen) {
            uint32_t ctype = 0;
            size_t cpay = 0, cend = 0;
            if (!fmp4_read_box_hdr_mem(mbuf, pos, (size_t)plen, &ctype, &cpay, &cend)) break;
            if (ctype == fmp4_fourcc('t','r','a','f')) {
                uint32_t traf_tid = 0;
                uint64_t base_data_off = box_start;
                uint32_t def_dur = dm->trex_default_dur;
                uint32_t def_size = dm->trex_default_size;
                int has_tfdt = 0;
                uint64_t tfdt_pts = 0;

                // Pass 1: parse tfhd & tfdt
                size_t tpos = cpay;
                while (tpos + 8 <= cend) {
                    uint32_t ttype = 0;
                    size_t tpay = 0, tend = 0;
                    if (!fmp4_read_box_hdr_mem(mbuf, tpos, cend, &ttype, &tpay, &tend)) break;
                    size_t tlen = tend - tpay;
                    if (ttype == fmp4_fourcc('t','f','h','d') && tlen >= 8) {
                        uint32_t flags = be32(mbuf + tpay) & 0x00FFFFFFu;
                        traf_tid = be32(mbuf + tpay + 4);
                        size_t p = tpay + 8;
                        if (flags & 0x000001u) { if (p + 8 <= tend) { base_data_off = be64(mbuf + p); p += 8; } }
                        if (flags & 0x000002u) { if (p + 4 <= tend) { p += 4; } }
                        if (flags & 0x000008u) { if (p + 4 <= tend) { def_dur = be32(mbuf + p); p += 4; } }
                        if (flags & 0x000010u) { if (p + 4 <= tend) { def_size = be32(mbuf + p); p += 4; } }
                        if (flags & 0x000020u) { if (p + 4 <= tend) { p += 4; } }
                    } else if (ttype == fmp4_fourcc('t','f','d','t') && tlen >= 8) {
                        uint8_t ver = mbuf[tpay];
                        if (ver == 0 && tlen >= 8) {
                            tfdt_pts = be32(mbuf + tpay + 4);
                            has_tfdt = 1;
                        } else if (ver == 1 && tlen >= 12) {
                            tfdt_pts = be64(mbuf + tpay + 4);
                            has_tfdt = 1;
                        }
                    }
                    tpos = tend;
                }

                if (dm->track_id == 0 || traf_tid == 0 || traf_tid == dm->track_id) {
                    if (has_tfdt) {
                        dm->cur_pts = tfdt_pts;
                    }
                    uint64_t running_off = fallback_mdat_pay ? fallback_mdat_pay : base_data_off;
                    int has_running_off = (fallback_mdat_pay != 0);

                    // Pass 2: parse trun boxes
                    tpos = cpay;
                    while (tpos + 8 <= cend) {
                        uint32_t ttype = 0;
                        size_t tpay = 0, tend = 0;
                        if (!fmp4_read_box_hdr_mem(mbuf, tpos, cend, &ttype, &tpay, &tend)) break;
                        size_t tlen = tend - tpay;
                        if (ttype == fmp4_fourcc('t','r','u','n') && tlen >= 8) {
                            uint32_t flags = be32(mbuf + tpay) & 0x00FFFFFFu;
                            uint32_t scount = be32(mbuf + tpay + 4);
                            if (scount > 65536) scount = 65536;
                            size_t p = tpay + 8;

                            uint64_t sample_off = has_running_off ? running_off : base_data_off;
                            if (flags & 0x000001u) {
                                if (p + 4 > tend) { tpos = tend; continue; }
                                int32_t data_off = be32s(mbuf + p);
                                p += 4;
                                if (data_off < 0) {
                                    uint64_t neg = (uint64_t)(-(int64_t)data_off);
                                    if (neg > base_data_off) { tpos = tend; continue; }
                                    sample_off = base_data_off - neg;
                                } else {
                                    sample_off = base_data_off + (uint64_t)data_off;
                                }
                            }
                            if (flags & 0x000004u) {
                                if (p + 4 > tend) { tpos = tend; continue; }
                                p += 4;
                            }

                            for (uint32_t i = 0; i < scount; i++) {
                                uint32_t sdur = def_dur;
                                uint32_t ssz = def_size;
                                if (flags & 0x000100u) { if (p + 4 > tend) break; sdur = be32(mbuf + p); p += 4; }
                                if (flags & 0x000200u) { if (p + 4 > tend) break; ssz = be32(mbuf + p); p += 4; }
                                if (flags & 0x000400u) { if (p + 4 > tend) break; p += 4; }
                                if (flags & 0x000800u) { if (p + 4 > tend) break; p += 4; }

                                if (ssz > 0 && ssz <= (1024u * 1024u) &&
                                    sample_off <= dm->cs->total_len &&
                                    (uint64_t)ssz <= dm->cs->total_len - sample_off) {
                                    if (!fmp4_append_sample(dm, sample_off, ssz, sdur, dm->cur_pts)) {
                                        break;
                                    }
                                }
                                sample_off += ssz;
                                dm->cur_pts += sdur;
                            }
                            running_off = sample_off;
                            has_running_off = 1;
                        }
                        tpos = tend;
                    }
                }
            }
            pos = cend;
        }

        free(mbuf);
        if (dm->sample_count > 0) {
            return 1;
        }
    }
    return 0;
}

static int fmp4_next_sample(Fmp4Demux *dm, Fmp4Sample *out_sample) {
    while (dm->sample_idx >= dm->sample_count) {
        int r = fmp4_load_next_fragment(dm);
        if (r <= 0) return r;
    }
    *out_sample = dm->samples[dm->sample_idx++];
    return 1;
}

static int fmp4_seek_secs(Fmp4Demux *dm, double target_secs) {
    target_secs = audio_clamp_secs(target_secs);
    uint64_t target_mdhd = (uint64_t)(target_secs * (double)dm->mdhd_timescale);

    dm->sample_count = 0;
    dm->sample_idx = 0;

    if (dm->sidx_count > 0 && dm->sidx_timescale > 0) {
        uint64_t target_sidx = (uint64_t)(target_secs * (double)dm->sidx_timescale);
        size_t best = 0;
        for (size_t i = 0; i < dm->sidx_count; i++) {
            if (dm->sidx[i].start_pts <= target_sidx) {
                best = i;
            } else {
                break;
            }
        }
        dm->next_box_off = dm->sidx[best].offset;
        dm->cur_pts = (dm->sidx[best].start_pts * dm->mdhd_timescale) / dm->sidx_timescale;

        int r = fmp4_load_next_fragment(dm);
        if (r <= 0) return 0;

        // Advance to target sample inside fragment (leaving 1 priming frame for AAC MDCT overlap)
        size_t idx = 0;
        while (idx < dm->sample_count && dm->samples[idx].pts + dm->samples[idx].duration <= target_mdhd) {
            idx++;
        }
        if (idx > 0) idx--;
        dm->sample_idx = idx;
        return 1;
    }

    // Fallback when no sidx: scan moof headers (never reads mdat payloads) from first_moof_off
    dm->next_box_off = dm->first_moof_off;
    dm->cur_pts = 0;
    for (;;) {
        int r = fmp4_load_next_fragment(dm);
        if (r <= 0) return 0;
        if (dm->sample_count > 0) {
            const Fmp4Sample *last = &dm->samples[dm->sample_count - 1];
            if (last->pts + last->duration >= target_mdhd) {
                size_t idx = 0;
                while (idx < dm->sample_count && dm->samples[idx].pts + dm->samples[idx].duration <= target_mdhd) {
                    idx++;
                }
                if (idx > 0) idx--;
                dm->sample_idx = idx;
                return 1;
            }
        }
    }
}

// ============================================================================
// Windows Media Foundation AAC Decoder MFT Wrapper
// ============================================================================

typedef struct AacMftDecoder {
    IMFTransform *mft;
    uint32_t dec_rate;
    uint32_t dec_ch;
    int output_is_float;
    int mft_provides_samples;
    DWORD out_buf_size;
} AacMftDecoder;

static void aac_mft_close(AacMftDecoder *dec) {
    if (!dec) return;
    if (dec->mft) {
        IMFTransform_Release(dec->mft);
        dec->mft = NULL;
    }
}

static HRESULT aac_mft_select_output_type(AacMftDecoder *dec) {
    IMFMediaType *best_float = NULL;
    IMFMediaType *best_pcm = NULL;

    for (DWORD i = 0; i < 64; i++) {
        IMFMediaType *pType = NULL;
        HRESULT hr = IMFTransform_GetOutputAvailableType(dec->mft, 0, i, &pType);
        if (hr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(hr) || !pType) continue;

        GUID sub = {0};
        if (SUCCEEDED(IMFMediaType_GetGUID(pType, &MF_MT_SUBTYPE, &sub))) {
            UINT32 ch = 0;
            IMFMediaType_GetUINT32(pType, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
            if (IsEqualGUID(&sub, &MFAudioFormat_Float)) {
                if (!best_float || ch == 2) {
                    if (best_float) IMFMediaType_Release(best_float);
                    best_float = pType;
                    pType = NULL;
                }
            } else if (IsEqualGUID(&sub, &MFAudioFormat_PCM)) {
                UINT32 bps = 0;
                IMFMediaType_GetUINT32(pType, &MF_MT_AUDIO_BITS_PER_SAMPLE, &bps);
                if (bps == 16 && (!best_pcm || ch == 2)) {
                    if (best_pcm) IMFMediaType_Release(best_pcm);
                    best_pcm = pType;
                    pType = NULL;
                }
            }
        }
        if (pType) IMFMediaType_Release(pType);
    }

    IMFMediaType *chosen = best_float ? best_float : best_pcm;
    if (!chosen) {
        return MF_E_TOPO_CODEC_NOT_FOUND;
    }
    dec->output_is_float = (best_float != NULL) ? 1 : 0;

    HRESULT hr = IMFTransform_SetOutputType(dec->mft, 0, chosen, 0);
    if (best_float && best_float != chosen) IMFMediaType_Release(best_float);
    if (best_pcm && best_pcm != chosen) IMFMediaType_Release(best_pcm);
    if (FAILED(hr)) {
        IMFMediaType_Release(chosen);
        return hr;
    }

    UINT32 sr = dec->dec_rate ? dec->dec_rate : 44100;
    UINT32 ch = dec->dec_ch ? dec->dec_ch : 2;
    IMFMediaType_GetUINT32(chosen, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
    IMFMediaType_GetUINT32(chosen, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
    IMFMediaType_Release(chosen);

    dec->dec_rate = sr > 0 ? sr : 44100;
    dec->dec_ch = ch > 0 ? ch : 2;

    MFT_OUTPUT_STREAM_INFO osi;
    memset(&osi, 0, sizeof(osi));
    if (SUCCEEDED(IMFTransform_GetOutputStreamInfo(dec->mft, 0, &osi))) {
        dec->mft_provides_samples =
            (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) ? 1 : 0;
        dec->out_buf_size = (osi.cbSize > 32768u) ? osi.cbSize : 32768u;
    } else {
        dec->mft_provides_samples = 0;
        dec->out_buf_size = 32768u;
    }
    return S_OK;
}

static HRESULT aac_mft_init(AacMftDecoder *dec, const Fmp4Demux *dm) {
    memset(dec, 0, sizeof(*dec));
    dec->dec_rate = dm->sample_rate;
    dec->dec_ch = dm->channels;

    HRESULT hr = CoCreateInstance(
        &YTM_CLSID_CMSAACDecMFT,
        NULL,
        CLSCTX_INPROC_SERVER,
        &YTM_IID_IMFTransform,
        (void **)&dec->mft
    );

    if (FAILED(hr) || !dec->mft) {
        // Fallback: enumerate via MFTEnumEx
        MFT_REGISTER_TYPE_INFO in_reg = { MFMediaType_Audio, MFAudioFormat_AAC };
        MFT_REGISTER_TYPE_INFO out_reg = { MFMediaType_Audio, MFAudioFormat_Float };
        IMFActivate **ppAct = NULL;
        UINT32 count = 0;
        hr = MFTEnumEx(
            MFT_CATEGORY_AUDIO_DECODER,
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            &in_reg,
            &out_reg,
            &ppAct,
            &count
        );
        if (SUCCEEDED(hr) && ppAct && count > 0) {
            hr = IMFActivate_ActivateObject(ppAct[0], &YTM_IID_IMFTransform, (void **)&dec->mft);
            for (UINT32 i = 0; i < count; i++) {
                IMFActivate_Release(ppAct[i]);
            }
            CoTaskMemFree(ppAct);
        }
    }
    if (FAILED(hr) || !dec->mft) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    IMFMediaType *pIn = NULL;
    hr = MFCreateMediaType(&pIn);
    if (FAILED(hr) || !pIn) {
        aac_mft_close(dec);
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }

    // MF_MT_USER_DATA for MFAudioFormat_AAC requires the 12-byte HEAACWAVEINFO header
    // (wPayloadType=0 raw, wAudioProfileLevelIndication=0x29, reserved=0) + AudioSpecificConfig
    uint8_t user_data[12 + 64];
    memset(user_data, 0, sizeof(user_data));
    user_data[0] = 0x00; user_data[1] = 0x00; // wPayloadType = 0 (raw AAC)
    user_data[2] = 0x29; user_data[3] = 0x00; // wAudioProfileLevelIndication = 0x29 (AAC-LC L2)
    memcpy(user_data + 12, dm->asc, dm->asc_len);

    IMFMediaType_SetGUID(pIn, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(pIn, &MF_MT_SUBTYPE, &MFAudioFormat_AAC);
    IMFMediaType_SetUINT32(pIn, &MF_MT_AAC_PAYLOAD_TYPE, 0);
    IMFMediaType_SetUINT32(pIn, &MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
    IMFMediaType_SetUINT32(pIn, &MF_MT_AUDIO_SAMPLES_PER_SECOND, dm->sample_rate);
    IMFMediaType_SetUINT32(pIn, &MF_MT_AUDIO_NUM_CHANNELS, dm->channels);
    IMFMediaType_SetUINT32(pIn, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    IMFMediaType_SetBlob(pIn, &MF_MT_USER_DATA, user_data, (UINT32)(12 + dm->asc_len));

    hr = IMFTransform_SetInputType(dec->mft, 0, pIn, 0);
    IMFMediaType_Release(pIn);
    if (FAILED(hr)) {
        aac_mft_close(dec);
        return hr;
    }

    hr = aac_mft_select_output_type(dec);
    if (FAILED(hr)) {
        aac_mft_close(dec);
        return hr;
    }

    IMFTransform_ProcessMessage(dec->mft, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    IMFTransform_ProcessMessage(dec->mft, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return S_OK;
}

static HRESULT aac_mft_process_input(
    AacMftDecoder *dec,
    const uint8_t *frame_bytes,
    uint32_t frame_size,
    LONGLONG sample_time_100ns,
    LONGLONG sample_dur_100ns
) {
    IMFSample *pSample = NULL;
    IMFMediaBuffer *pBuf = NULL;
    HRESULT hr = MFCreateSample(&pSample);
    if (FAILED(hr) || !pSample) return FAILED(hr) ? hr : E_OUTOFMEMORY;

    hr = MFCreateMemoryBuffer(frame_size, &pBuf);
    if (FAILED(hr) || !pBuf) {
        IMFSample_Release(pSample);
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }

    BYTE *pDst = NULL;
    hr = IMFMediaBuffer_Lock(pBuf, &pDst, NULL, NULL);
    if (SUCCEEDED(hr) && pDst) {
        memcpy(pDst, frame_bytes, frame_size);
        IMFMediaBuffer_Unlock(pBuf);
        IMFMediaBuffer_SetCurrentLength(pBuf, frame_size);
        IMFSample_AddBuffer(pSample, pBuf);
        IMFSample_SetSampleTime(pSample, sample_time_100ns);
        IMFSample_SetSampleDuration(pSample, sample_dur_100ns);
        hr = IMFTransform_ProcessInput(dec->mft, 0, pSample, 0);
    }

    IMFMediaBuffer_Release(pBuf);
    IMFSample_Release(pSample);
    return hr;
}

// Pulls one decoded output sample from the MFT.
// Returns S_OK with *out_sample non-NULL, MF_E_TRANSFORM_NEED_MORE_INPUT when drained, or error.
static HRESULT aac_mft_pull_output(AacMftDecoder *dec, IMFSample **out_sample) {
    *out_sample = NULL;
    for (int retry = 0; retry < 3; retry++) {
        MFT_OUTPUT_DATA_BUFFER odb;
        memset(&odb, 0, sizeof(odb));
        odb.dwStreamID = 0;

        IMFSample *alloc_sample = NULL;
        if (!dec->mft_provides_samples) {
            HRESULT hr = MFCreateSample(&alloc_sample);
            if (FAILED(hr) || !alloc_sample) return FAILED(hr) ? hr : E_OUTOFMEMORY;
            IMFMediaBuffer *pBuf = NULL;
            hr = MFCreateMemoryBuffer(dec->out_buf_size, &pBuf);
            if (FAILED(hr) || !pBuf) {
                IMFSample_Release(alloc_sample);
                return FAILED(hr) ? hr : E_OUTOFMEMORY;
            }
            IMFSample_AddBuffer(alloc_sample, pBuf);
            IMFMediaBuffer_Release(pBuf);
            odb.pSample = alloc_sample;
        }

        DWORD status = 0;
        HRESULT hr = IMFTransform_ProcessOutput(dec->mft, 0, 1, &odb, &status);
        if (odb.pEvents) {
            IMFCollection_Release(odb.pEvents);
            odb.pEvents = NULL;
        }

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (alloc_sample) IMFSample_Release(alloc_sample);
            hr = aac_mft_select_output_type(dec);
            if (FAILED(hr)) return hr;
            continue;
        }
        if (FAILED(hr)) {
            if (alloc_sample) IMFSample_Release(alloc_sample);
            return hr;
        }
        *out_sample = odb.pSample;
        return S_OK;
    }
    return MF_E_TRANSFORM_NEED_MORE_INPUT;
}

// ============================================================================
// Self-Contained EBML / WebM Demuxer + Direct CLSID_MSOpusDecoder MFT
// (Zero IMFSourceReader / mfmkvsrcsnk / RTWorkQ overhead!)
// ============================================================================

#define YTM_WEBM_MAX_CUES         65536u
#define YTM_WEBM_MAX_BLOCK_BYTES  (1024u * 1024u)
#define YTM_WEBM_MAX_LACE_FRAMES  256u
#define YTM_WEBM_RBUF_SIZE        16384u

typedef struct WebmBufReader {
    ChunkedStream *cs;
    uint64_t pos;
    uint64_t buf_off;
    size_t   buf_len;
    uint8_t  buf[YTM_WEBM_RBUF_SIZE];
} WebmBufReader;

static void webm_br_init(WebmBufReader *br, ChunkedStream *cs, uint64_t pos) {
    br->cs = cs;
    br->pos = pos;
    br->buf_off = 0;
    br->buf_len = 0;
}

static inline void webm_br_seek(WebmBufReader *br, uint64_t pos) {
    if (pos > br->cs->total_len) pos = br->cs->total_len;
    br->pos = pos;
}

static int webm_br_read(WebmBufReader *br, uint8_t *dst, size_t len) {
    if (len == 0) return 1;
    if (br->pos > br->cs->total_len || len > br->cs->total_len - br->pos) return 0;

    // Fast path: fully inside buffered window
    if (br->buf_len > 0 && br->pos >= br->buf_off &&
        (br->pos - br->buf_off) + len <= br->buf_len) {
        memcpy(dst, br->buf + (size_t)(br->pos - br->buf_off), len);
        br->pos += len;
        return 1;
    }

    // Large read: bypass small buffer directly from ChunkedStream
    if (len >= YTM_WEBM_RBUF_SIZE / 2) {
        if (!chunked_stream_read_exact(br->cs, br->pos, dst, len)) return 0;
        br->pos += len;
        return 1;
    }

    // Refill sequential buffer window at br->pos
    size_t want = YTM_WEBM_RBUF_SIZE;
    uint64_t avail_file = br->cs->total_len - br->pos;
    if (avail_file < want) want = (size_t)avail_file;
    size_t got = 0;
    if (FAILED(chunked_stream_read_at(br->cs, br->pos, br->buf, want, &got)) || got < len) {
        br->buf_len = 0;
        return 0;
    }
    br->buf_off = br->pos;
    br->buf_len = got;
    memcpy(dst, br->buf, len);
    br->pos += len;
    return 1;
}

static int ebml_read_id(WebmBufReader *br, uint64_t limit, uint32_t *out_id) {
    if (br->pos >= limit) return 0;
    uint8_t b0 = 0;
    if (!webm_br_read(br, &b0, 1)) return 0;
    if (b0 == 0) return 0;

    int len = 0;
    if (b0 & 0x80u) len = 1;
    else if (b0 & 0x40u) len = 2;
    else if (b0 & 0x20u) len = 3;
    else if (b0 & 0x10u) len = 4;
    else return 0;

    if ((uint64_t)(len - 1) > limit - br->pos) return 0;
    uint32_t id = b0;
    if (len > 1) {
        uint8_t rest[3];
        if (!webm_br_read(br, rest, (size_t)(len - 1))) return 0;
        for (int i = 0; i < len - 1; i++) {
            id = (id << 8) | rest[i];
        }
    }
    *out_id = id;
    return 1;
}

static int ebml_read_size(WebmBufReader *br, uint64_t limit, uint64_t *out_size, int *out_unknown) {
    if (br->pos >= limit) return 0;
    uint8_t b0 = 0;
    if (!webm_br_read(br, &b0, 1)) return 0;
    if (b0 == 0) return 0;

    int len = 0;
    uint8_t mask = 0x80u;
    while (len < 8 && (b0 & mask) == 0) {
        mask >>= 1;
        len++;
    }
    len++; // 1..8
    if (len > 8 || (uint64_t)(len - 1) > limit - br->pos) return 0;

    uint64_t val = (uint64_t)(b0 & (uint8_t)(mask - 1u));
    if (len > 1) {
        uint8_t rest[7];
        if (!webm_br_read(br, rest, (size_t)(len - 1))) return 0;
        for (int i = 0; i < len - 1; i++) {
            val = (val << 8) | rest[i];
        }
    }

    uint64_t all_ones = (len == 8) ? 0x00FFFFFFFFFFFFFFULL : ((1ULL << (7 * len)) - 1ULL);
    if (out_unknown) *out_unknown = (val == all_ones) ? 1 : 0;
    *out_size = val;
    return 1;
}

static int ebml_read_elem_hdr(
    WebmBufReader *br,
    uint64_t limit,
    uint32_t *out_id,
    uint64_t *out_data_off,
    uint64_t *out_end,
    int *out_unknown
) {
    uint32_t id = 0;
    uint64_t sz = 0;
    int unk = 0;
    if (!ebml_read_id(br, limit, &id)) return 0;
    if (!ebml_read_size(br, limit, &sz, &unk)) return 0;
    uint64_t data_off = br->pos;
    uint64_t end = limit;
    if (!unk) {
        if (sz > limit - data_off) {
            end = limit;
        } else {
            end = data_off + sz;
        }
    }
    *out_id = id;
    *out_data_off = data_off;
    *out_end = end;
    if (out_unknown) *out_unknown = unk;
    return 1;
}

static int ebml_read_uint_br(WebmBufReader *br, uint64_t size, uint64_t *out_val) {
    if (size > 8) return 0;
    uint64_t v = 0;
    if (size > 0) {
        uint8_t b[8];
        if (!webm_br_read(br, b, (size_t)size)) return 0;
        for (uint64_t i = 0; i < size; i++) {
            v = (v << 8) | b[i];
        }
    }
    *out_val = v;
    return 1;
}

static int ebml_read_float_br(WebmBufReader *br, uint64_t size, double *out_val) {
    if (size == 4) {
        uint8_t b[4];
        if (!webm_br_read(br, b, 4)) return 0;
        uint32_t u = be32(b);
        float f = 0.0f;
        memcpy(&f, &u, sizeof(f));
        *out_val = (double)f;
        return 1;
    } else if (size == 8) {
        uint8_t b[8];
        if (!webm_br_read(br, b, 8)) return 0;
        uint64_t u = be64(b);
        double d = 0.0;
        memcpy(&d, &u, sizeof(d));
        *out_val = d;
        return 1;
    }
    return 0;
}

static int ebml_read_vint_mem(const uint8_t *buf, size_t *pos, size_t end, uint64_t *out_val, int *out_len) {
    if (*pos >= end) return 0;
    uint8_t b0 = buf[(*pos)++];
    if (b0 == 0) return 0;

    int len = 0;
    uint8_t mask = 0x80u;
    while (len < 8 && (b0 & mask) == 0) {
        mask >>= 1;
        len++;
    }
    len++;
    if (len > 8 || (size_t)(len - 1) > end - *pos) return 0;

    uint64_t val = (uint64_t)(b0 & (uint8_t)(mask - 1u));
    for (int i = 1; i < len; i++) {
        val = (val << 8) | buf[(*pos)++];
    }
    *out_val = val;
    if (out_len) *out_len = len;
    return 1;
}

typedef struct WebmCuePoint {
    uint64_t time_ticks;
    uint64_t cluster_off;
} WebmCuePoint;

typedef struct WebmDemux {
    ChunkedStream *cs;
    WebmBufReader br;

    uint64_t segment_data_off;
    uint64_t segment_end_off;
    uint64_t first_cluster_off;
    uint64_t cues_off;
    uint64_t info_off;
    uint64_t tracks_off;

    uint64_t timecode_scale_ns;
    double   duration_ticks;
    int      has_duration;

    uint64_t audio_track_num;
    int      is_opus;
    uint32_t sample_rate;
    uint32_t channels;
    uint64_t codec_delay_ns;
    uint64_t seek_preroll_ns;
    uint8_t  opus_head[256];
    size_t   opus_head_len;

    WebmCuePoint *cues;
    size_t   cue_count;
    int      cues_loaded;
    int      cues_sorted;

    // Active Cluster & Block playback cursor
    int      in_cluster;
    uint64_t cluster_end_off;
    uint64_t cluster_timecode;

    uint8_t *block_buf;
    size_t   block_cap;
    size_t   block_len;
    uint64_t block_pts_ticks;
    uint32_t frame_offs[YTM_WEBM_MAX_LACE_FRAMES];
    uint32_t frame_lens[YTM_WEBM_MAX_LACE_FRAMES];
    uint32_t frame_count;
    uint32_t frame_idx;
} WebmDemux;

static void webm_close(WebmDemux *dm) {
    if (!dm) return;
    free(dm->cues);
    free(dm->block_buf);
    memset(dm, 0, sizeof(*dm));
}

static inline uint64_t webm_ticks_to_ms(const WebmDemux *dm, uint64_t ticks) {
    uint64_t sc = dm->timecode_scale_ns ? dm->timecode_scale_ns : 1000000ULL;
    if (sc == 1000000ULL) return ticks;
    uint64_t q = ticks / 1000000ULL;
    uint64_t r = ticks % 1000000ULL;
    return q * sc + (r * sc) / 1000000ULL;
}

static inline uint64_t webm_ticks_to_100ns(const WebmDemux *dm, uint64_t ticks) {
    uint64_t sc = dm->timecode_scale_ns ? dm->timecode_scale_ns : 1000000ULL;
    if (sc == 1000000ULL) return ticks * 10000ULL;
    uint64_t q = ticks / 100ULL;
    uint64_t r = ticks % 100ULL;
    return q * sc + (r * sc) / 100ULL;
}

static double webm_duration_secs(const WebmDemux *dm) {
    if (!dm->has_duration || !isfinite(dm->duration_ticks) || dm->duration_ticks <= 0.0) {
        return 0.0;
    }
    uint64_t sc = dm->timecode_scale_ns ? dm->timecode_scale_ns : 1000000ULL;
    return (dm->duration_ticks * (double)sc) / 1e9;
}

static void webm_parse_seekhead(WebmDemux *dm, uint64_t start, uint64_t end) {
    webm_br_seek(&dm->br, start);
    int safety = 0;
    while (dm->br.pos < end && safety++ < 256) {
        uint32_t id = 0;
        uint64_t doff = 0, eend = 0;
        if (!ebml_read_elem_hdr(&dm->br, end, &id, &doff, &eend, NULL)) break;
        if (id == 0x4DBBu) { // Seek
            uint32_t seek_id = 0;
            uint64_t seek_pos = 0;
            int has_id = 0, has_pos = 0;
            int inner = 0;
            while (dm->br.pos < eend && inner++ < 16) {
                uint32_t sid = 0;
                uint64_t sdoff = 0, seend = 0;
                if (!ebml_read_elem_hdr(&dm->br, eend, &sid, &sdoff, &seend, NULL)) break;
                uint64_t slen = seend - sdoff;
                if (sid == 0x53ABu && slen >= 1 && slen <= 4) { // SeekID
                    uint64_t raw = 0;
                    if (ebml_read_uint_br(&dm->br, slen, &raw)) {
                        seek_id = (uint32_t)raw;
                        has_id = 1;
                    }
                } else if (sid == 0x53ACu && slen <= 8) { // SeekPosition
                    if (ebml_read_uint_br(&dm->br, slen, &seek_pos)) {
                        has_pos = 1;
                    }
                }
                webm_br_seek(&dm->br, seend);
            }
            if (has_id && has_pos && seek_pos <= dm->cs->total_len - dm->segment_data_off) {
                uint64_t abs_off = dm->segment_data_off + seek_pos;
                if (seek_id == 0x1C53BB6Bu && dm->cues_off == 0) dm->cues_off = abs_off;
                else if (seek_id == 0x1549A966u && dm->info_off == 0) dm->info_off = abs_off;
                else if (seek_id == 0x1654AE6Bu && dm->tracks_off == 0) dm->tracks_off = abs_off;
            }
        }
        webm_br_seek(&dm->br, eend);
    }
}

static void webm_parse_info(WebmDemux *dm, uint64_t start, uint64_t end) {
    webm_br_seek(&dm->br, start);
    int safety = 0;
    while (dm->br.pos < end && safety++ < 256) {
        uint32_t id = 0;
        uint64_t doff = 0, eend = 0;
        if (!ebml_read_elem_hdr(&dm->br, end, &id, &doff, &eend, NULL)) break;
        uint64_t slen = eend - doff;
        if (id == 0x2AD7B1u && slen <= 8) { // TimecodeScale
            uint64_t sc = 0;
            if (ebml_read_uint_br(&dm->br, slen, &sc) && sc > 0 && sc <= 1000000000ULL) {
                dm->timecode_scale_ns = sc;
            }
        } else if (id == 0x4489u && (slen == 4 || slen == 8)) { // Duration
            double dur = 0.0;
            if (ebml_read_float_br(&dm->br, slen, &dur) && isfinite(dur) && dur > 0.0) {
                dm->duration_ticks = dur;
                dm->has_duration = 1;
            }
        }
        webm_br_seek(&dm->br, eend);
    }
}

static void webm_parse_tracks(WebmDemux *dm, uint64_t start, uint64_t end) {
    webm_br_seek(&dm->br, start);
    int safety = 0;
    while (dm->br.pos < end && safety++ < 128) {
        uint32_t id = 0;
        uint64_t doff = 0, eend = 0;
        if (!ebml_read_elem_hdr(&dm->br, end, &id, &doff, &eend, NULL)) break;
        if (id == 0xAEu) { // TrackEntry
            uint64_t tnum = 0;
            uint64_t ttype = 0;
            char codec_id[32] = {0};
            uint8_t cpriv[256];
            size_t cpriv_len = 0;
            uint64_t cdelay = 0;
            uint64_t preroll = 0;
            uint32_t sr = 48000;
            uint32_t ch = 2;

            int inner = 0;
            while (dm->br.pos < eend && inner++ < 128) {
                uint32_t tid = 0;
                uint64_t tdoff = 0, teend = 0;
                if (!ebml_read_elem_hdr(&dm->br, eend, &tid, &tdoff, &teend, NULL)) break;
                uint64_t tlen = teend - tdoff;
                if (tid == 0xD7u && tlen <= 8) {
                    ebml_read_uint_br(&dm->br, tlen, &tnum);
                } else if (tid == 0x83u && tlen <= 8) {
                    ebml_read_uint_br(&dm->br, tlen, &ttype);
                } else if (tid == 0x86u && tlen > 0 && tlen < sizeof(codec_id)) {
                    if (webm_br_read(&dm->br, (uint8_t *)codec_id, (size_t)tlen)) {
                        codec_id[tlen] = '\0';
                    }
                } else if (tid == 0x63A2u && tlen > 0 && tlen <= sizeof(cpriv)) {
                    if (webm_br_read(&dm->br, cpriv, (size_t)tlen)) {
                        cpriv_len = (size_t)tlen;
                    }
                } else if (tid == 0x56AAu && tlen <= 8) {
                    ebml_read_uint_br(&dm->br, tlen, &cdelay);
                } else if (tid == 0x56BBu && tlen <= 8) {
                    ebml_read_uint_br(&dm->br, tlen, &preroll);
                } else if (tid == 0xE1u) { // Audio
                    int ainner = 0;
                    while (dm->br.pos < teend && ainner++ < 32) {
                        uint32_t aid = 0;
                        uint64_t adoff = 0, aeend = 0;
                        if (!ebml_read_elem_hdr(&dm->br, teend, &aid, &adoff, &aeend, NULL)) break;
                        uint64_t alen = aeend - adoff;
                        if (aid == 0xB5u && (alen == 4 || alen == 8)) {
                            double freq = 0.0;
                            if (ebml_read_float_br(&dm->br, alen, &freq) && isfinite(freq) && freq >= 8000.0 && freq <= 192000.0) {
                                sr = (uint32_t)freq;
                            }
                        } else if (aid == 0x9Fu && alen <= 8) {
                            uint64_t c = 0;
                            if (ebml_read_uint_br(&dm->br, alen, &c) && c >= 1 && c <= 8) {
                                ch = (uint32_t)c;
                            }
                        }
                        webm_br_seek(&dm->br, aeend);
                    }
                }
                webm_br_seek(&dm->br, teend);
            }

            if ((ttype == 2 || ttype == 0) && strcmp(codec_id, "A_OPUS") == 0 && tnum > 0 && !dm->is_opus) {
                dm->audio_track_num = tnum;
                dm->is_opus = 1;
                dm->sample_rate = sr ? sr : 48000;
                dm->channels = ch ? ch : 2;
                dm->codec_delay_ns = cdelay;
                dm->seek_preroll_ns = preroll;
                if (cpriv_len >= 19 && memcmp(cpriv, "OpusHead", 8) == 0) {
                    memcpy(dm->opus_head, cpriv, cpriv_len);
                    dm->opus_head_len = cpriv_len;
                }
            }
        }
        webm_br_seek(&dm->br, eend);
    }
}

static void webm_parse_cues(WebmDemux *dm, uint64_t start, uint64_t end) {
    if (dm->cues_loaded) return;
    dm->cues_loaded = 1;
    if (start >= end || end > dm->cs->total_len) return;
    if (end - start > 4ULL * 1024ULL * 1024ULL) return; // Cap Cues at 4 MiB

    size_t cap = 256;
    WebmCuePoint *arr = (WebmCuePoint *)malloc(cap * sizeof(WebmCuePoint));
    if (!arr) return;
    size_t count = 0;
    int sorted = 1;

    webm_br_seek(&dm->br, start);
    while (dm->br.pos < end && count < YTM_WEBM_MAX_CUES) {
        if (chunked_stream_is_cancelled(dm->cs)) break;
        uint32_t id = 0;
        uint64_t doff = 0, eend = 0;
        if (!ebml_read_elem_hdr(&dm->br, end, &id, &doff, &eend, NULL)) break;
        if (id == 0xBBu) { // CuePoint
            uint64_t cue_time = 0;
            uint64_t cluster_pos = 0;
            int has_time = 0, has_pos = 0;
            int matched_track = 0;
            int inner = 0;
            while (dm->br.pos < eend && inner++ < 32) {
                uint32_t cid = 0;
                uint64_t cdoff = 0, ceend = 0;
                if (!ebml_read_elem_hdr(&dm->br, eend, &cid, &cdoff, &ceend, NULL)) break;
                uint64_t clen = ceend - cdoff;
                if (cid == 0xB3u && clen <= 8) { // CueTime
                    if (ebml_read_uint_br(&dm->br, clen, &cue_time)) has_time = 1;
                } else if (cid == 0xB7u) { // CueTrackPositions
                    uint64_t ctrack = 0, cpos = 0;
                    int has_cpos = 0;
                    int pinner = 0;
                    while (dm->br.pos < ceend && pinner++ < 16) {
                        uint32_t pid = 0;
                        uint64_t pdoff = 0, peend = 0;
                        if (!ebml_read_elem_hdr(&dm->br, ceend, &pid, &pdoff, &peend, NULL)) break;
                        uint64_t plen = peend - pdoff;
                        if (pid == 0xF7u && plen <= 8) {
                            ebml_read_uint_br(&dm->br, plen, &ctrack);
                        } else if (pid == 0xF1u && plen <= 8) {
                            if (ebml_read_uint_br(&dm->br, plen, &cpos)) has_cpos = 1;
                        }
                        webm_br_seek(&dm->br, peend);
                    }
                    if (has_cpos && (!matched_track || ctrack == dm->audio_track_num)) {
                        cluster_pos = cpos;
                        has_pos = 1;
                        if (ctrack == dm->audio_track_num) matched_track = 1;
                    }
                }
                webm_br_seek(&dm->br, ceend);
            }
            if (has_time && has_pos && cluster_pos < dm->cs->total_len - dm->segment_data_off) {
                if (count >= cap) {
                    size_t nc = cap * 2;
                    if (nc > YTM_WEBM_MAX_CUES) nc = YTM_WEBM_MAX_CUES;
                    WebmCuePoint *na = (WebmCuePoint *)realloc(arr, nc * sizeof(WebmCuePoint));
                    if (!na) break;
                    arr = na;
                    cap = nc;
                }
                if (count > 0 && cue_time < arr[count - 1].time_ticks) {
                    sorted = 0;
                }
                arr[count].time_ticks = cue_time;
                arr[count].cluster_off = dm->segment_data_off + cluster_pos;
                count++;
            }
        }
        webm_br_seek(&dm->br, eend);
    }

    if (count > 0) {
        dm->cues = arr;
        dm->cue_count = count;
        dm->cues_sorted = sorted;
    } else {
        free(arr);
    }
}

static void webm_ensure_cues_loaded(WebmDemux *dm) {
    if (dm->cues_loaded || dm->cues_off == 0 || dm->cues_off >= dm->segment_end_off) return;
    uint64_t saved_pos = dm->br.pos;
    webm_br_seek(&dm->br, dm->cues_off);
    uint32_t id = 0;
    uint64_t doff = 0, eend = 0;
    if (ebml_read_elem_hdr(&dm->br, dm->segment_end_off, &id, &doff, &eend, NULL) && id == 0x1C53BB6Bu) {
        webm_parse_cues(dm, doff, eend);
    } else {
        dm->cues_loaded = 1;
    }
    webm_br_seek(&dm->br, saved_pos);
}

static int webm_open(ChunkedStream *cs, WebmDemux *dm) {
    memset(dm, 0, sizeof(*dm));
    dm->cs = cs;
    dm->timecode_scale_ns = 1000000ULL;
    webm_br_init(&dm->br, cs, 0);

    // Verify EBML header magic (0x1A45DFA3)
    uint32_t top_id = 0;
    uint64_t top_doff = 0, top_end = 0;
    if (!ebml_read_elem_hdr(&dm->br, cs->total_len, &top_id, &top_doff, &top_end, NULL) ||
        top_id != 0x1A45DFA3u) {
        return 0;
    }
    webm_br_seek(&dm->br, top_end);

    // Find Segment (0x18538067)
    int seg_found = 0;
    for (int i = 0; i < 8 && dm->br.pos < cs->total_len; i++) {
        uint32_t id = 0;
        uint64_t doff = 0, eend = 0;
        if (!ebml_read_elem_hdr(&dm->br, cs->total_len, &id, &doff, &eend, NULL)) break;
        if (id == 0x18538067u) {
            dm->segment_data_off = doff;
            dm->segment_end_off = eend;
            seg_found = 1;
            break;
        }
        webm_br_seek(&dm->br, eend);
    }
    if (!seg_found) return 0;

    // Scan Segment children until the first Cluster (bounded to avoid scanning whole file)
    webm_br_seek(&dm->br, dm->segment_data_off);
    int elems_scanned = 0;
    while (dm->br.pos < dm->segment_end_off && elems_scanned++ < 64) {
        uint64_t elem_start = dm->br.pos;
        if (elem_start > dm->segment_data_off + 2ULL * 1024ULL * 1024ULL && dm->first_cluster_off == 0) {
            break;
        }
        uint32_t id = 0;
        uint64_t doff = 0, eend = 0;
        if (!ebml_read_elem_hdr(&dm->br, dm->segment_end_off, &id, &doff, &eend, NULL)) break;

        if (id == 0x114D9B74u) { // SeekHead
            webm_parse_seekhead(dm, doff, eend);
            webm_br_seek(&dm->br, eend);
        } else if (id == 0x1549A966u) { // Info
            webm_parse_info(dm, doff, eend);
            webm_br_seek(&dm->br, eend);
        } else if (id == 0x1654AE6Bu) { // Tracks
            webm_parse_tracks(dm, doff, eend);
            webm_br_seek(&dm->br, eend);
        } else if (id == 0x1C53BB6Bu) { // Cues before first Cluster (free to parse!)
            webm_parse_cues(dm, doff, eend);
            webm_br_seek(&dm->br, eend);
        } else if (id == 0x1F43B675u) { // First Cluster!
            dm->first_cluster_off = elem_start;
            break;
        } else {
            webm_br_seek(&dm->br, eend);
        }
    }

    // Follow SeekHead if Info or Tracks were placed after the first Cluster
    if (!dm->has_duration && dm->info_off > 0 && dm->info_off < dm->segment_end_off) {
        webm_br_seek(&dm->br, dm->info_off);
        uint32_t id = 0;
        uint64_t doff = 0, eend = 0;
        if (ebml_read_elem_hdr(&dm->br, dm->segment_end_off, &id, &doff, &eend, NULL) && id == 0x1549A966u) {
            webm_parse_info(dm, doff, eend);
        }
    }
    if (!dm->is_opus && dm->tracks_off > 0 && dm->tracks_off < dm->segment_end_off) {
        webm_br_seek(&dm->br, dm->tracks_off);
        uint32_t id = 0;
        uint64_t doff = 0, eend = 0;
        if (ebml_read_elem_hdr(&dm->br, dm->segment_end_off, &id, &doff, &eend, NULL) && id == 0x1654AE6Bu) {
            webm_parse_tracks(dm, doff, eend);
        }
    }

    if (!dm->is_opus || dm->audio_track_num == 0 || dm->first_cluster_off == 0) {
        webm_close(dm);
        return 0;
    }

    // Synthesize standard 19-byte OpusHead if CodecPrivate was omitted
    if (dm->opus_head_len < 19) {
        static const uint8_t DEFAULT_OPUS_HEAD[19] = {
            'O','p','u','s','H','e','a','d',
            1, 2, 0x38, 0x01, 0x80, 0xBB, 0x00, 0x00, 0x00, 0x00, 0
        };
        memcpy(dm->opus_head, DEFAULT_OPUS_HEAD, 19);
        dm->opus_head[9] = (uint8_t)(dm->channels ? dm->channels : 2);
        dm->opus_head_len = 19;
    }

    // Position reader at the first Cluster
    dm->in_cluster = 0;
    dm->frame_count = 0;
    dm->frame_idx = 0;
    webm_br_seek(&dm->br, dm->first_cluster_off);
    return 1;
}

static int webm_is_segment_child_id(uint32_t id) {
    return id == 0x1F43B675u || // Cluster
           id == 0x1C53BB6Bu || // Cues
           id == 0x1254C367u || // Tags
           id == 0x114D9B74u || // SeekHead
           id == 0x1549A966u || // Info
           id == 0x1654AE6Bu || // Tracks
           id == 0x1043A770u || // Chapters
           id == 0x1941A469u;   // Attachments
}

static int webm_parse_block_into_frames(WebmDemux *dm, size_t blen) {
    dm->frame_count = 0;
    dm->frame_idx = 0;
    if (blen < 4) return 0;

    const uint8_t *b = dm->block_buf;
    size_t pos = 0;
    uint64_t track_num = 0;
    if (!ebml_read_vint_mem(b, &pos, blen, &track_num, NULL)) return 0;
    if (track_num != dm->audio_track_num) return 0;
    if (pos + 3 > blen) return 0;

    int16_t rel_tc = (int16_t)(((uint16_t)b[pos] << 8) | (uint16_t)b[pos + 1]);
    uint8_t flags = b[pos + 2];
    pos += 3;

    int64_t abs_ticks = (int64_t)dm->cluster_timecode + (int64_t)rel_tc;
    if (abs_ticks < 0) abs_ticks = 0;
    dm->block_pts_ticks = (uint64_t)abs_ticks;

    uint8_t lacing = (uint8_t)((flags >> 1) & 0x03u);
    if (lacing == 0) {
        // No lacing: single Opus packet
        if (pos >= blen) return 0;
        dm->frame_offs[0] = (uint32_t)pos;
        dm->frame_lens[0] = (uint32_t)(blen - pos);
        dm->frame_count = 1;
        return 1;
    }

    if (pos >= blen) return 0;
    uint32_t nframes = (uint32_t)b[pos++] + 1u;
    if (nframes > YTM_WEBM_MAX_LACE_FRAMES) return 0;

    if (lacing == 1) {
        // Xiph lacing
        uint32_t lens[YTM_WEBM_MAX_LACE_FRAMES];
        uint64_t sum = 0;
        for (uint32_t i = 0; i < nframes - 1; i++) {
            uint32_t fsz = 0;
            for (;;) {
                if (pos >= blen) return 0;
                uint8_t v = b[pos++];
                fsz += v;
                if (fsz > blen) return 0;
                if (v != 255) break;
            }
            lens[i] = fsz;
            sum += fsz;
        }
        if (pos > blen || sum > (uint64_t)(blen - pos)) return 0;
        lens[nframes - 1] = (uint32_t)((blen - pos) - (size_t)sum);
        uint32_t foff = (uint32_t)pos;
        for (uint32_t i = 0; i < nframes; i++) {
            dm->frame_offs[i] = foff;
            dm->frame_lens[i] = lens[i];
            foff += lens[i];
        }
        dm->frame_count = nframes;
        return 1;
    } else if (lacing == 2) {
        // Fixed-size lacing
        size_t rem = blen - pos;
        if (rem == 0 || (rem % nframes) != 0) return 0;
        uint32_t fsz = (uint32_t)(rem / nframes);
        uint32_t foff = (uint32_t)pos;
        for (uint32_t i = 0; i < nframes; i++) {
            dm->frame_offs[i] = foff;
            dm->frame_lens[i] = fsz;
            foff += fsz;
        }
        dm->frame_count = nframes;
        return 1;
    } else {
        // EBML lacing
        uint32_t lens[YTM_WEBM_MAX_LACE_FRAMES];
        uint64_t first_sz = 0;
        if (!ebml_read_vint_mem(b, &pos, blen, &first_sz, NULL) || first_sz > blen) return 0;
        int64_t cur_sz = (int64_t)first_sz;
        lens[0] = (uint32_t)first_sz;
        uint64_t sum = first_sz;
        for (uint32_t i = 1; i < nframes - 1; i++) {
            uint64_t raw = 0;
            int vlen = 0;
            if (!ebml_read_vint_mem(b, &pos, blen, &raw, &vlen)) return 0;
            int64_t bias = (1LL << (7 * vlen - 1)) - 1LL;
            int64_t delta = (int64_t)raw - bias;
            cur_sz += delta;
            if (cur_sz < 0 || (uint64_t)cur_sz > blen) return 0;
            lens[i] = (uint32_t)cur_sz;
            sum += (uint64_t)cur_sz;
        }
        if (pos > blen || sum > (uint64_t)(blen - pos)) return 0;
        lens[nframes - 1] = (uint32_t)((blen - pos) - (size_t)sum);
        uint32_t foff = (uint32_t)pos;
        for (uint32_t i = 0; i < nframes; i++) {
            dm->frame_offs[i] = foff;
            dm->frame_lens[i] = lens[i];
            foff += lens[i];
        }
        dm->frame_count = nframes;
        return 1;
    }
}

static int webm_read_block_payload(WebmDemux *dm, uint64_t doff, uint64_t eend) {
    if (eend <= doff) return 0;
    uint64_t blen64 = eend - doff;
    if (blen64 > YTM_WEBM_MAX_BLOCK_BYTES) {
        webm_br_seek(&dm->br, eend);
        return 0;
    }
    size_t blen = (size_t)blen64;
    if (blen > dm->block_cap) {
        size_t nc = (blen < 8192u) ? 8192u : (blen + 4096u);
        if (nc > YTM_WEBM_MAX_BLOCK_BYTES) nc = YTM_WEBM_MAX_BLOCK_BYTES;
        uint8_t *nb = (uint8_t *)realloc(dm->block_buf, nc);
        if (!nb) return -1;
        dm->block_buf = nb;
        dm->block_cap = nc;
    }
    if (!webm_br_read(&dm->br, dm->block_buf, blen)) {
        return chunked_stream_is_cancelled(dm->cs) ? -1 : 0;
    }
    dm->block_len = blen;
    return webm_parse_block_into_frames(dm, blen);
}

// Returns 1 on packet, 0 on EOF, -1 on cancel/error
static int webm_next_packet(
    WebmDemux *dm,
    const uint8_t **out_data,
    uint32_t *out_len,
    uint64_t *out_pts_ms,
    uint64_t *out_pts_100ns
) {
    for (;;) {
        if (dm->frame_idx < dm->frame_count) {
            uint32_t idx = dm->frame_idx++;
            *out_data = dm->block_buf + dm->frame_offs[idx];
            *out_len = dm->frame_lens[idx];
            // Offset laced frames by 20ms each (standard WebM Opus frame step) if multiple frames in block
            uint64_t base_ms = webm_ticks_to_ms(dm, dm->block_pts_ticks);
            uint64_t base_100ns = webm_ticks_to_100ns(dm, dm->block_pts_ticks);
            *out_pts_ms = base_ms + (uint64_t)idx * 20ULL;
            *out_pts_100ns = base_100ns + (uint64_t)idx * 200000ULL;
            return 1;
        }

        if (chunked_stream_is_cancelled(dm->cs)) return -1;

        if (!dm->in_cluster) {
            if (dm->br.pos >= dm->segment_end_off) return 0;
            uint32_t id = 0;
            uint64_t doff = 0, eend = 0;
            if (!ebml_read_elem_hdr(&dm->br, dm->segment_end_off, &id, &doff, &eend, NULL)) {
                return chunked_stream_is_cancelled(dm->cs) ? -1 : 0;
            }
            if (id == 0x1F43B675u) { // Cluster
                dm->in_cluster = 1;
                dm->cluster_end_off = eend;
                dm->cluster_timecode = 0;
            } else {
                webm_br_seek(&dm->br, eend);
            }
            continue;
        }

        if (dm->br.pos >= dm->cluster_end_off) {
            dm->in_cluster = 0;
            continue;
        }

        uint64_t elem_start = dm->br.pos;
        uint32_t id = 0;
        uint64_t doff = 0, eend = 0;
        if (!ebml_read_elem_hdr(&dm->br, dm->cluster_end_off, &id, &doff, &eend, NULL)) {
            return chunked_stream_is_cancelled(dm->cs) ? -1 : 0;
        }

        if (webm_is_segment_child_id(id)) {
            // Reached next top-level Segment element (e.g. unknown-size Cluster ended)
            webm_br_seek(&dm->br, elem_start);
            dm->in_cluster = 0;
            continue;
        }

        if (id == 0xE7u) { // Cluster Timecode
            uint64_t tc = 0;
            if (ebml_read_uint_br(&dm->br, eend - doff, &tc)) {
                dm->cluster_timecode = tc;
            }
            webm_br_seek(&dm->br, eend);
        } else if (id == 0xA3u) { // SimpleBlock
            int r = webm_read_block_payload(dm, doff, eend);
            if (r < 0) return -1;
            webm_br_seek(&dm->br, eend);
        } else if (id == 0xA0u) { // BlockGroup
            int inner = 0;
            while (dm->br.pos < eend && inner++ < 16) {
                uint32_t bid = 0;
                uint64_t bdoff = 0, beend = 0;
                if (!ebml_read_elem_hdr(&dm->br, eend, &bid, &bdoff, &beend, NULL)) break;
                if (bid == 0xA1u) { // Block
                    int r = webm_read_block_payload(dm, bdoff, beend);
                    if (r < 0) return -1;
                }
                webm_br_seek(&dm->br, beend);
            }
            webm_br_seek(&dm->br, eend);
        } else {
            webm_br_seek(&dm->br, eend);
        }
    }
}

static int webm_seek_secs(WebmDemux *dm, double target_secs) {
    target_secs = audio_clamp_secs(target_secs);
    // Step back ~80ms for Opus SeekPreRoll so MDCT/SILK state converges smoothly
    double preroll_secs = (target_secs > 0.08) ? (target_secs - 0.08) : 0.0;
    uint64_t sc = dm->timecode_scale_ns ? dm->timecode_scale_ns : 1000000ULL;
    uint64_t target_ticks = (uint64_t)((preroll_secs * 1e9) / (double)sc);
    uint64_t preroll_ms = (uint64_t)(preroll_secs * 1000.0);

    dm->in_cluster = 0;
    dm->frame_count = 0;
    dm->frame_idx = 0;

    webm_ensure_cues_loaded(dm);

    uint64_t cluster_off = dm->first_cluster_off;
    if (dm->cue_count > 0) {
        size_t best = 0;
        if (dm->cues_sorted) {
            size_t lo = 0, hi = dm->cue_count;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (dm->cues[mid].time_ticks <= target_ticks) {
                    best = mid;
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
        } else {
            for (size_t i = 0; i < dm->cue_count; i++) {
                if (dm->cues[i].time_ticks <= target_ticks) {
                    best = i;
                }
            }
        }
        cluster_off = dm->cues[best].cluster_off;
    } else if (target_ticks > 0) {
        // Fallback when file has no Cues: scan Cluster headers linearly
        webm_br_seek(&dm->br, dm->first_cluster_off);
        uint64_t best_off = dm->first_cluster_off;
        int scanned = 0;
        while (dm->br.pos < dm->segment_end_off && scanned++ < 65536) {
            if (chunked_stream_is_cancelled(dm->cs)) return 0;
            uint64_t cstart = dm->br.pos;
            uint32_t id = 0;
            uint64_t doff = 0, eend = 0;
            int unk = 0;
            if (!ebml_read_elem_hdr(&dm->br, dm->segment_end_off, &id, &doff, &eend, &unk)) break;
            if (id == 0x1F43B675u) {
                uint64_t tc = 0;
                int has_tc = 0;
                int inner = 0;
                while (dm->br.pos < eend && inner++ < 8) {
                    uint32_t cid = 0;
                    uint64_t cdoff = 0, ceend = 0;
                    if (!ebml_read_elem_hdr(&dm->br, eend, &cid, &cdoff, &ceend, NULL)) break;
                    if (cid == 0xE7u) {
                        if (ebml_read_uint_br(&dm->br, ceend - cdoff, &tc)) has_tc = 1;
                        break;
                    }
                    webm_br_seek(&dm->br, ceend);
                }
                if (has_tc && tc > target_ticks) {
                    break;
                }
                best_off = cstart;
                if (unk) break;
            }
            webm_br_seek(&dm->br, eend);
        }
        cluster_off = best_off;
    }

    webm_br_seek(&dm->br, cluster_off);

    // Advance packet cursor inside the chosen cluster(s) until preroll_ms is reached
    if (preroll_ms > 0) {
        for (int guard = 0; guard < 4096; guard++) {
            const uint8_t *pkt = NULL;
            uint32_t plen = 0;
            uint64_t pts_ms = 0, pts_100ns = 0;
            int r = webm_next_packet(dm, &pkt, &plen, &pts_ms, &pts_100ns);
            if (r < 0) return 0;
            if (r == 0) return 1;
            if (pts_ms >= preroll_ms) {
                // Step back 1 frame index so this packet is the first one decoded
                if (dm->frame_idx > 0) dm->frame_idx--;
                break;
            }
        }
    }
    return 1;
}

// ============================================================================
// Direct CLSID_MSOpusDecoder MFT Wrapper (Zero Per-Packet COM/Heap Allocations!)
// ============================================================================

typedef struct OpusMftDecoder {
    IMFTransform *mft;
    uint32_t dec_rate;
    uint32_t dec_ch;
    int output_is_float;
    int mft_provides_samples;
    DWORD out_buf_size;

    // Reusable pre-allocated input & output IMFSample + IMFMediaBuffer
    IMFSample *in_sample;
    IMFMediaBuffer *in_buf;
    DWORD in_buf_cap;

    IMFSample *out_sample;
    IMFMediaBuffer *out_buf;
} OpusMftDecoder;

static void opus_mft_close(OpusMftDecoder *dec) {
    if (!dec) return;
    if (dec->in_buf) { IMFMediaBuffer_Release(dec->in_buf); dec->in_buf = NULL; }
    if (dec->in_sample) { IMFSample_Release(dec->in_sample); dec->in_sample = NULL; }
    if (dec->out_buf) { IMFMediaBuffer_Release(dec->out_buf); dec->out_buf = NULL; }
    if (dec->out_sample) { IMFSample_Release(dec->out_sample); dec->out_sample = NULL; }
    if (dec->mft) { IMFTransform_Release(dec->mft); dec->mft = NULL; }
}

static HRESULT opus_mft_select_output_type(OpusMftDecoder *dec) {
    IMFMediaType *best_float = NULL;
    IMFMediaType *best_pcm = NULL;

    for (DWORD i = 0; i < 64; i++) {
        IMFMediaType *pType = NULL;
        HRESULT hr = IMFTransform_GetOutputAvailableType(dec->mft, 0, i, &pType);
        if (hr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(hr) || !pType) continue;

        GUID sub = {0};
        if (SUCCEEDED(IMFMediaType_GetGUID(pType, &MF_MT_SUBTYPE, &sub))) {
            UINT32 ch = 0, sr = 0;
            IMFMediaType_GetUINT32(pType, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
            IMFMediaType_GetUINT32(pType, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
            if (IsEqualGUID(&sub, &MFAudioFormat_Float)) {
                if (!best_float || (ch == 2 && sr == 48000)) {
                    if (best_float) IMFMediaType_Release(best_float);
                    best_float = pType;
                    pType = NULL;
                }
            } else if (IsEqualGUID(&sub, &MFAudioFormat_PCM)) {
                UINT32 bps = 0;
                IMFMediaType_GetUINT32(pType, &MF_MT_AUDIO_BITS_PER_SAMPLE, &bps);
                if (bps == 16 && (!best_pcm || (ch == 2 && sr == 48000))) {
                    if (best_pcm) IMFMediaType_Release(best_pcm);
                    best_pcm = pType;
                    pType = NULL;
                }
            }
        }
        if (pType) IMFMediaType_Release(pType);
    }

    IMFMediaType *chosen = best_float ? best_float : best_pcm;
    if (!chosen) return MF_E_TOPO_CODEC_NOT_FOUND;
    dec->output_is_float = (best_float != NULL) ? 1 : 0;

    HRESULT hr = IMFTransform_SetOutputType(dec->mft, 0, chosen, 0);
    if (best_float && best_float != chosen) IMFMediaType_Release(best_float);
    if (best_pcm && best_pcm != chosen) IMFMediaType_Release(best_pcm);
    if (FAILED(hr)) {
        IMFMediaType_Release(chosen);
        return hr;
    }

    UINT32 sr = 48000, ch = 2;
    IMFMediaType_GetUINT32(chosen, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
    IMFMediaType_GetUINT32(chosen, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
    IMFMediaType_Release(chosen);

    dec->dec_rate = sr > 0 ? sr : 48000;
    dec->dec_ch = ch > 0 ? ch : 2;

    MFT_OUTPUT_STREAM_INFO osi;
    memset(&osi, 0, sizeof(osi));
    if (SUCCEEDED(IMFTransform_GetOutputStreamInfo(dec->mft, 0, &osi))) {
        dec->mft_provides_samples =
            (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) ? 1 : 0;
        dec->out_buf_size = (osi.cbSize > 65536u) ? osi.cbSize : 65536u;
    } else {
        dec->mft_provides_samples = 0;
        dec->out_buf_size = 65536u;
    }

    // Pre-allocate or grow reusable output IMFSample + IMFMediaBuffer
    if (!dec->mft_provides_samples) {
        if (dec->out_buf) { IMFMediaBuffer_Release(dec->out_buf); dec->out_buf = NULL; }
        if (dec->out_sample) { IMFSample_Release(dec->out_sample); dec->out_sample = NULL; }
        hr = MFCreateSample(&dec->out_sample);
        if (FAILED(hr) || !dec->out_sample) return FAILED(hr) ? hr : E_OUTOFMEMORY;
        hr = MFCreateMemoryBuffer(dec->out_buf_size, &dec->out_buf);
        if (FAILED(hr) || !dec->out_buf) return FAILED(hr) ? hr : E_OUTOFMEMORY;
        IMFSample_AddBuffer(dec->out_sample, dec->out_buf);
    }
    return S_OK;
}

static HRESULT opus_mft_init(OpusMftDecoder *dec, const WebmDemux *dm) {
    memset(dec, 0, sizeof(*dec));
    dec->dec_rate = 48000;
    dec->dec_ch = dm->channels ? dm->channels : 2;

    // Direct CoCreateInstance of Windows built-in MSOpusDecoder (NO MFStartup / RTWorkQ needed!)
    HRESULT hr = CoCreateInstance(
        &YTM_CLSID_MSOpusDecoder,
        NULL,
        CLSCTX_INPROC_SERVER,
        &YTM_IID_IMFTransform,
        (void **)&dec->mft
    );
    if (FAILED(hr) || !dec->mft) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    IMFMediaType *pIn = NULL;
    hr = MFCreateMediaType(&pIn);
    if (FAILED(hr) || !pIn) {
        opus_mft_close(dec);
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }

    IMFMediaType_SetGUID(pIn, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(pIn, &MF_MT_SUBTYPE, &YTM_MFAudioFormat_Opus);
    IMFMediaType_SetUINT32(pIn, &MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    IMFMediaType_SetUINT32(pIn, &MF_MT_AUDIO_NUM_CHANNELS, dec->dec_ch);
    if (dm->opus_head_len >= 19) {
        IMFMediaType_SetBlob(pIn, &MF_MT_USER_DATA, dm->opus_head, (UINT32)dm->opus_head_len);
    }

    hr = IMFTransform_SetInputType(dec->mft, 0, pIn, 0);
    IMFMediaType_Release(pIn);
    if (FAILED(hr)) {
        opus_mft_close(dec);
        return hr;
    }

    hr = opus_mft_select_output_type(dec);
    if (FAILED(hr)) {
        opus_mft_close(dec);
        return hr;
    }

    // Pre-allocate ONE reusable input IMFSample + IMFMediaBuffer (16 KiB)
    dec->in_buf_cap = 16384u;
    hr = MFCreateSample(&dec->in_sample);
    if (FAILED(hr) || !dec->in_sample) {
        opus_mft_close(dec);
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }
    hr = MFCreateMemoryBuffer(dec->in_buf_cap, &dec->in_buf);
    if (FAILED(hr) || !dec->in_buf) {
        opus_mft_close(dec);
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }
    IMFSample_AddBuffer(dec->in_sample, dec->in_buf);

    IMFTransform_ProcessMessage(dec->mft, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    IMFTransform_ProcessMessage(dec->mft, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return S_OK;
}

static HRESULT opus_mft_process_input(
    OpusMftDecoder *dec,
    const uint8_t *pkt,
    uint32_t pkt_len,
    LONGLONG ts_100ns,
    LONGLONG dur_100ns
) {
    if (pkt_len > dec->in_buf_cap) {
        DWORD new_cap = pkt_len + 4096u;
        IMFMediaBuffer *nb = NULL;
        HRESULT hr = MFCreateMemoryBuffer(new_cap, &nb);
        if (FAILED(hr) || !nb) return FAILED(hr) ? hr : E_OUTOFMEMORY;
        IMFSample_RemoveAllBuffers(dec->in_sample);
        if (dec->in_buf) IMFMediaBuffer_Release(dec->in_buf);
        dec->in_buf = nb;
        dec->in_buf_cap = new_cap;
        IMFSample_AddBuffer(dec->in_sample, dec->in_buf);
    }

    BYTE *pDst = NULL;
    HRESULT hr = IMFMediaBuffer_Lock(dec->in_buf, &pDst, NULL, NULL);
    if (FAILED(hr) || !pDst) return FAILED(hr) ? hr : E_FAIL;
    memcpy(pDst, pkt, pkt_len);
    IMFMediaBuffer_Unlock(dec->in_buf);
    IMFMediaBuffer_SetCurrentLength(dec->in_buf, pkt_len);
    IMFSample_SetSampleTime(dec->in_sample, ts_100ns);
    IMFSample_SetSampleDuration(dec->in_sample, dur_100ns);
    return IMFTransform_ProcessInput(dec->mft, 0, dec->in_sample, 0);
}

// Zero-alloc output pull: returns S_OK with *out_sample set and *owns_release=1 only if MFT allocated it.
static HRESULT opus_mft_pull_output(OpusMftDecoder *dec, IMFSample **out_sample, int *owns_release) {
    *out_sample = NULL;
    *owns_release = 0;
    for (int retry = 0; retry < 3; retry++) {
        MFT_OUTPUT_DATA_BUFFER odb;
        memset(&odb, 0, sizeof(odb));
        odb.dwStreamID = 0;

        if (!dec->mft_provides_samples && dec->out_sample && dec->out_buf) {
            IMFMediaBuffer_SetCurrentLength(dec->out_buf, 0);
            odb.pSample = dec->out_sample;
        }

        DWORD status = 0;
        HRESULT hr = IMFTransform_ProcessOutput(dec->mft, 0, 1, &odb, &status);
        if (odb.pEvents) {
            IMFCollection_Release(odb.pEvents);
            odb.pEvents = NULL;
        }

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            hr = opus_mft_select_output_type(dec);
            if (FAILED(hr)) return hr;
            continue;
        }
        if (FAILED(hr)) {
            return hr;
        }
        *out_sample = odb.pSample;
        *owns_release = (odb.pSample != dec->out_sample) ? 1 : 0;
        return S_OK;
    }
    return MF_E_TRANSFORM_NEED_MORE_INPUT;
}

// ============================================================================
// Custom IMFByteStream + IMFAttributes COM Object (with BeginRead / EndRead)
// ============================================================================

typedef struct YtmReadResult {
    IUnknownVtbl *lpVtbl;
    volatile LONG ref_count;
    ULONG cb_read;
    HRESULT hr;
} YtmReadResult;

static HRESULT STDMETHODCALLTYPE YtmReadResult_QI(IUnknown *This, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown)) {
        *ppv = This;
        IUnknown_AddRef(This);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE YtmReadResult_AddRef(IUnknown *This) {
    YtmReadResult *self = (YtmReadResult *)This;
    return (ULONG)InterlockedIncrement(&self->ref_count);
}

static ULONG STDMETHODCALLTYPE YtmReadResult_Release(IUnknown *This) {
    YtmReadResult *self = (YtmReadResult *)This;
    ULONG r = (ULONG)InterlockedDecrement(&self->ref_count);
    if (r == 0) {
        free(self);
    }
    return r;
}

static IUnknownVtbl g_read_result_vtbl = {
    YtmReadResult_QI,
    YtmReadResult_AddRef,
    YtmReadResult_Release
};

typedef struct YtmByteStream {
    IMFByteStreamVtbl *lpVtbl;
    IMFAttributesVtbl *lpAttrsVtbl;
    volatile LONG ref_count;
    ChunkedStream *stream;
    IMFAttributes *inner_attrs;
    SRWLOCK pos_lock;
    QWORD pos;
} YtmByteStream;

static inline YtmByteStream *bs_from_attrs(IMFAttributes *pAttrs) {
    return (YtmByteStream *)((uint8_t *)pAttrs - offsetof(YtmByteStream, lpAttrsVtbl));
}

static HRESULT STDMETHODCALLTYPE YtmBS_QueryInterface(IMFByteStream *This, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    YtmByteStream *self = (YtmByteStream *)This;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IMFByteStream)) {
        *ppv = &self->lpVtbl;
        InterlockedIncrement(&self->ref_count);
        return S_OK;
    }
    if (IsEqualIID(riid, &IID_IMFAttributes)) {
        *ppv = &self->lpAttrsVtbl;
        InterlockedIncrement(&self->ref_count);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE YtmBS_AddRef(IMFByteStream *This) {
    YtmByteStream *self = (YtmByteStream *)This;
    return (ULONG)InterlockedIncrement(&self->ref_count);
}

static ULONG STDMETHODCALLTYPE YtmBS_Release(IMFByteStream *This) {
    YtmByteStream *self = (YtmByteStream *)This;
    ULONG r = (ULONG)InterlockedDecrement(&self->ref_count);
    if (r == 0) {
        if (self->inner_attrs) {
            IMFAttributes_Release(self->inner_attrs);
        }
        chunked_stream_release(self->stream);
        free(self);
    }
    return r;
}

static HRESULT STDMETHODCALLTYPE YtmBS_GetCapabilities(IMFByteStream *This, DWORD *pdwCaps) {
    (void)This;
    if (!pdwCaps) return E_POINTER;
    *pdwCaps = MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE YtmBS_GetLength(IMFByteStream *This, QWORD *pqwLength) {
    if (!pqwLength) return E_POINTER;
    YtmByteStream *self = (YtmByteStream *)This;
    *pqwLength = self->stream->total_len;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE YtmBS_SetLength(IMFByteStream *This, QWORD qwLength) {
    (void)This;
    (void)qwLength;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE YtmBS_GetCurrentPosition(IMFByteStream *This, QWORD *pqwPosition) {
    if (!pqwPosition) return E_POINTER;
    YtmByteStream *self = (YtmByteStream *)This;
    AcquireSRWLockShared(&self->pos_lock);
    *pqwPosition = self->pos;
    ReleaseSRWLockShared(&self->pos_lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE YtmBS_SetCurrentPosition(IMFByteStream *This, QWORD qwPosition) {
    YtmByteStream *self = (YtmByteStream *)This;
    if (qwPosition > self->stream->total_len) {
        qwPosition = self->stream->total_len;
    }
    AcquireSRWLockExclusive(&self->pos_lock);
    self->pos = qwPosition;
    ReleaseSRWLockExclusive(&self->pos_lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE YtmBS_IsEndOfStream(IMFByteStream *This, BOOL *pfEndOfStream) {
    if (!pfEndOfStream) return E_POINTER;
    YtmByteStream *self = (YtmByteStream *)This;
    AcquireSRWLockShared(&self->pos_lock);
    *pfEndOfStream = (self->pos >= self->stream->total_len) ? TRUE : FALSE;
    ReleaseSRWLockShared(&self->pos_lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE YtmBS_Read(IMFByteStream *This, BYTE *pb, ULONG cb, ULONG *pcbRead) {
    if (pcbRead) *pcbRead = 0;
    if (!pb && cb > 0) return E_POINTER;
    YtmByteStream *self = (YtmByteStream *)This;

    AcquireSRWLockShared(&self->pos_lock);
    QWORD start_pos = self->pos;
    ReleaseSRWLockShared(&self->pos_lock);

    size_t got = 0;
    HRESULT hr = chunked_stream_read_at(self->stream, start_pos, pb, cb, &got);
    if (SUCCEEDED(hr)) {
        AcquireSRWLockExclusive(&self->pos_lock);
        self->pos = start_pos + got;
        ReleaseSRWLockExclusive(&self->pos_lock);
        if (pcbRead) *pcbRead = (ULONG)got;
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE YtmBS_BeginRead(
    IMFByteStream *This,
    BYTE *pb,
    ULONG cb,
    IMFAsyncCallback *pCallback,
    IUnknown *punkState
) {
    if (!pCallback) return E_POINTER;
    ULONG cb_read = 0;
    HRESULT read_hr = YtmBS_Read(This, pb, cb, &cb_read);

    YtmReadResult *rr = (YtmReadResult *)malloc(sizeof(YtmReadResult));
    if (!rr) return E_OUTOFMEMORY;
    rr->lpVtbl = &g_read_result_vtbl;
    rr->ref_count = 1;
    rr->cb_read = cb_read;
    rr->hr = read_hr;

    IMFAsyncResult *pResult = NULL;
    HRESULT hr = MFCreateAsyncResult((IUnknown *)rr, pCallback, punkState, &pResult);
    IUnknown_Release((IUnknown *)rr);
    if (FAILED(hr)) {
        return hr;
    }

    IMFAsyncResult_SetStatus(pResult, read_hr);
    hr = MFInvokeCallback(pResult);
    IMFAsyncResult_Release(pResult);
    return hr;
}

static HRESULT STDMETHODCALLTYPE YtmBS_EndRead(
    IMFByteStream *This,
    IMFAsyncResult *pResult,
    ULONG *pcbRead
) {
    (void)This;
    if (!pResult) return E_POINTER;
    if (pcbRead) *pcbRead = 0;

    HRESULT hr = IMFAsyncResult_GetStatus(pResult);
    IUnknown *punkObj = NULL;
    if (SUCCEEDED(IMFAsyncResult_GetObject(pResult, &punkObj)) && punkObj) {
        YtmReadResult *rr = (YtmReadResult *)punkObj;
        if (pcbRead) *pcbRead = rr->cb_read;
        hr = rr->hr;
        IUnknown_Release(punkObj);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE YtmBS_Write(IMFByteStream *This, const BYTE *pb, ULONG cb, ULONG *pcbWritten) {
    (void)This; (void)pb; (void)cb; (void)pcbWritten;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE YtmBS_BeginWrite(
    IMFByteStream *This, const BYTE *pb, ULONG cb, IMFAsyncCallback *pCallback, IUnknown *punkState
) {
    (void)This; (void)pb; (void)cb; (void)pCallback; (void)punkState;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE YtmBS_EndWrite(IMFByteStream *This, IMFAsyncResult *pResult, ULONG *pcbWritten) {
    (void)This; (void)pResult; (void)pcbWritten;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE YtmBS_Seek(
    IMFByteStream *This,
    MFBYTESTREAM_SEEK_ORIGIN SeekOrigin,
    LONGLONG llSeekOffset,
    DWORD dwSeekFlags,
    QWORD *pqwCurrentPosition
) {
    (void)dwSeekFlags;
    YtmByteStream *self = (YtmByteStream *)This;

    AcquireSRWLockExclusive(&self->pos_lock);
    QWORD next = 0;
    if (SeekOrigin == msoBegin) {
        if (llSeekOffset < 0) {
            ReleaseSRWLockExclusive(&self->pos_lock);
            return E_INVALIDARG;
        }
        next = (QWORD)llSeekOffset;
    } else if (SeekOrigin == msoCurrent) {
        if (llSeekOffset < 0) {
            QWORD neg = (llSeekOffset == INT64_MIN)
                ? ((QWORD)INT64_MAX + 1ULL)
                : (QWORD)(-llSeekOffset);
            if (neg > self->pos) {
                ReleaseSRWLockExclusive(&self->pos_lock);
                return E_INVALIDARG;
            }
            next = self->pos - neg;
        } else {
            QWORD add = (QWORD)llSeekOffset;
            if (add > UINT64_MAX - self->pos) {
                next = self->stream->total_len;
            } else {
                next = self->pos + add;
            }
        }
    } else {
        ReleaseSRWLockExclusive(&self->pos_lock);
        return E_INVALIDARG;
    }

    if (next > self->stream->total_len) {
        next = self->stream->total_len;
    }
    self->pos = next;
    if (pqwCurrentPosition) {
        *pqwCurrentPosition = self->pos;
    }
    ReleaseSRWLockExclusive(&self->pos_lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE YtmBS_Flush(IMFByteStream *This) {
    (void)This;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE YtmBS_Close(IMFByteStream *This) {
    YtmByteStream *self = (YtmByteStream *)This;
    __atomic_store_n(&self->stream->local_cancel, 1, __ATOMIC_SEQ_CST);
    WakeAllConditionVariable(&self->stream->cv);
    return S_OK;
}

static IMFByteStreamVtbl g_ytm_bs_vtbl = {
    YtmBS_QueryInterface,
    YtmBS_AddRef,
    YtmBS_Release,
    YtmBS_GetCapabilities,
    YtmBS_GetLength,
    YtmBS_SetLength,
    YtmBS_GetCurrentPosition,
    YtmBS_SetCurrentPosition,
    YtmBS_IsEndOfStream,
    YtmBS_Read,
    YtmBS_BeginRead,
    YtmBS_EndRead,
    YtmBS_Write,
    YtmBS_BeginWrite,
    YtmBS_EndWrite,
    YtmBS_Seek,
    YtmBS_Flush,
    YtmBS_Close
};

// ---- IMFAttributes delegation on secondary interface ----
static HRESULT STDMETHODCALLTYPE YtmAttr_QI(IMFAttributes *This, REFIID riid, void **ppv) {
    return YtmBS_QueryInterface((IMFByteStream *)bs_from_attrs(This), riid, ppv);
}
static ULONG STDMETHODCALLTYPE YtmAttr_AddRef(IMFAttributes *This) {
    return YtmBS_AddRef((IMFByteStream *)bs_from_attrs(This));
}
static ULONG STDMETHODCALLTYPE YtmAttr_Release(IMFAttributes *This) {
    return YtmBS_Release((IMFByteStream *)bs_from_attrs(This));
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetItem(IMFAttributes *This, REFGUID k, PROPVARIANT *v) {
    return IMFAttributes_GetItem(bs_from_attrs(This)->inner_attrs, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetItemType(IMFAttributes *This, REFGUID k, MF_ATTRIBUTE_TYPE *t) {
    return IMFAttributes_GetItemType(bs_from_attrs(This)->inner_attrs, k, t);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_CompareItem(IMFAttributes *This, REFGUID k, REFPROPVARIANT v, BOOL *r) {
    return IMFAttributes_CompareItem(bs_from_attrs(This)->inner_attrs, k, v, r);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_Compare(IMFAttributes *This, IMFAttributes *o, MF_ATTRIBUTES_MATCH_TYPE m, BOOL *r) {
    return IMFAttributes_Compare(bs_from_attrs(This)->inner_attrs, o, m, r);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetUINT32(IMFAttributes *This, REFGUID k, UINT32 *v) {
    return IMFAttributes_GetUINT32(bs_from_attrs(This)->inner_attrs, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetUINT64(IMFAttributes *This, REFGUID k, UINT64 *v) {
    return IMFAttributes_GetUINT64(bs_from_attrs(This)->inner_attrs, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetDouble(IMFAttributes *This, REFGUID k, double *v) {
    return IMFAttributes_GetDouble(bs_from_attrs(This)->inner_attrs, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetGUID(IMFAttributes *This, REFGUID k, GUID *v) {
    return IMFAttributes_GetGUID(bs_from_attrs(This)->inner_attrs, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetStringLength(IMFAttributes *This, REFGUID k, UINT32 *l) {
    return IMFAttributes_GetStringLength(bs_from_attrs(This)->inner_attrs, k, l);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetString(IMFAttributes *This, REFGUID k, LPWSTR s, UINT32 c, UINT32 *l) {
    return IMFAttributes_GetString(bs_from_attrs(This)->inner_attrs, k, s, c, l);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetAllocatedString(IMFAttributes *This, REFGUID k, LPWSTR *s, UINT32 *l) {
    return IMFAttributes_GetAllocatedString(bs_from_attrs(This)->inner_attrs, k, s, l);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetBlobSize(IMFAttributes *This, REFGUID k, UINT32 *l) {
    return IMFAttributes_GetBlobSize(bs_from_attrs(This)->inner_attrs, k, l);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetBlob(IMFAttributes *This, REFGUID k, UINT8 *b, UINT32 c, UINT32 *l) {
    return IMFAttributes_GetBlob(bs_from_attrs(This)->inner_attrs, k, b, c, l);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetAllocatedBlob(IMFAttributes *This, REFGUID k, UINT8 **b, UINT32 *l) {
    return IMFAttributes_GetAllocatedBlob(bs_from_attrs(This)->inner_attrs, k, b, l);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetUnknown(IMFAttributes *This, REFGUID k, REFIID riid, LPVOID *ppv) {
    return IMFAttributes_GetUnknown(bs_from_attrs(This)->inner_attrs, k, riid, ppv);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_SetItem(IMFAttributes *This, REFGUID k, REFPROPVARIANT v) {
    return IMFAttributes_SetItem(bs_from_attrs(This)->inner_attrs, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_DeleteItem(IMFAttributes *This, REFGUID k) {
    return IMFAttributes_DeleteItem(bs_from_attrs(This)->inner_attrs, k);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_DeleteAllItems(IMFAttributes *This) {
    return IMFAttributes_DeleteAllItems(bs_from_attrs(This)->inner_attrs);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_SetUINT32(IMFAttributes *This, REFGUID k, UINT32 v) {
    return IMFAttributes_SetUINT32(bs_from_attrs(This)->inner_attrs, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_SetUINT64(IMFAttributes *This, REFGUID k, UINT64 v) {
    return IMFAttributes_SetUINT64(bs_from_attrs(This)->inner_attrs, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_SetDouble(IMFAttributes *This, REFGUID k, double v) {
    return IMFAttributes_SetDouble(bs_from_attrs(This)->inner_attrs, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_SetGUID(IMFAttributes *This, REFGUID k, REFGUID v) {
    return IMFAttributes_SetGUID(bs_from_attrs(This)->inner_attrs, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_SetString(IMFAttributes *This, REFGUID k, LPCWSTR v) {
    return IMFAttributes_SetString(bs_from_attrs(This)->inner_attrs, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_SetBlob(IMFAttributes *This, REFGUID k, const UINT8 *b, UINT32 c) {
    return IMFAttributes_SetBlob(bs_from_attrs(This)->inner_attrs, k, b, c);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_SetUnknown(IMFAttributes *This, REFGUID k, IUnknown *u) {
    return IMFAttributes_SetUnknown(bs_from_attrs(This)->inner_attrs, k, u);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_LockStore(IMFAttributes *This) {
    return IMFAttributes_LockStore(bs_from_attrs(This)->inner_attrs);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_UnlockStore(IMFAttributes *This) {
    return IMFAttributes_UnlockStore(bs_from_attrs(This)->inner_attrs);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetCount(IMFAttributes *This, UINT32 *c) {
    return IMFAttributes_GetCount(bs_from_attrs(This)->inner_attrs, c);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_GetItemByIndex(IMFAttributes *This, UINT32 i, GUID *k, PROPVARIANT *v) {
    return IMFAttributes_GetItemByIndex(bs_from_attrs(This)->inner_attrs, i, k, v);
}
static HRESULT STDMETHODCALLTYPE YtmAttr_CopyAllItems(IMFAttributes *This, IMFAttributes *dest) {
    return IMFAttributes_CopyAllItems(bs_from_attrs(This)->inner_attrs, dest);
}

static IMFAttributesVtbl g_ytm_attr_vtbl = {
    YtmAttr_QI,
    YtmAttr_AddRef,
    YtmAttr_Release,
    YtmAttr_GetItem,
    YtmAttr_GetItemType,
    YtmAttr_CompareItem,
    YtmAttr_Compare,
    YtmAttr_GetUINT32,
    YtmAttr_GetUINT64,
    YtmAttr_GetDouble,
    YtmAttr_GetGUID,
    YtmAttr_GetStringLength,
    YtmAttr_GetString,
    YtmAttr_GetAllocatedString,
    YtmAttr_GetBlobSize,
    YtmAttr_GetBlob,
    YtmAttr_GetAllocatedBlob,
    YtmAttr_GetUnknown,
    YtmAttr_SetItem,
    YtmAttr_DeleteItem,
    YtmAttr_DeleteAllItems,
    YtmAttr_SetUINT32,
    YtmAttr_SetUINT64,
    YtmAttr_SetDouble,
    YtmAttr_SetGUID,
    YtmAttr_SetString,
    YtmAttr_SetBlob,
    YtmAttr_SetUnknown,
    YtmAttr_LockStore,
    YtmAttr_UnlockStore,
    YtmAttr_GetCount,
    YtmAttr_GetItemByIndex,
    YtmAttr_CopyAllItems
};

static IMFByteStream *ytm_byte_stream_create(ChunkedStream *cs, const char *codec_hint) {
    IMFAttributes *attrs = NULL;
    if (FAILED(MFCreateAttributes(&attrs, 4))) {
        return NULL;
    }

    int is_webm = (codec_hint && (_stricmp(codec_hint, "webm") == 0 || _stricmp(codec_hint, "opus") == 0));
    IMFAttributes_SetString(attrs, &MF_BYTESTREAM_CONTENT_TYPE, is_webm ? L"audio/webm" : L"audio/mp4");
    IMFAttributes_SetString(attrs, &MF_BYTESTREAM_ORIGIN_NAME, is_webm ? L"stream.webm" : L"stream.m4a");

    YtmByteStream *bs = (YtmByteStream *)calloc(1, sizeof(YtmByteStream));
    if (!bs) {
        IMFAttributes_Release(attrs);
        return NULL;
    }
    bs->lpVtbl = &g_ytm_bs_vtbl;
    bs->lpAttrsVtbl = &g_ytm_attr_vtbl;
    bs->ref_count = 1;
    bs->stream = chunked_stream_addref(cs);
    bs->inner_attrs = attrs;
    InitializeSRWLock(&bs->pos_lock);
    bs->pos = 0;

    return (IMFByteStream *)bs;
}

// ============================================================================
// Lock-Free SPSC Stereo f32 Ring Buffer
// ============================================================================

typedef struct SpscRing {
    float *data;
    uint64_t write_pos;
    uint64_t read_pos;
} SpscRing;

static inline size_t ring_occupied(const SpscRing *rb) {
    uint64_t w = __atomic_load_n(&rb->write_pos, __ATOMIC_ACQUIRE);
    uint64_t r = __atomic_load_n(&rb->read_pos, __ATOMIC_ACQUIRE);
    return (size_t)(w - r);
}

static inline size_t ring_push(SpscRing *rb, const float *src, size_t count) {
    uint64_t w = __atomic_load_n(&rb->write_pos, __ATOMIC_RELAXED);
    uint64_t r = __atomic_load_n(&rb->read_pos, __ATOMIC_ACQUIRE);
    size_t avail = YTM_RING_CAP - (size_t)(w - r);
    size_t to_write = count < avail ? count : avail;
    if (to_write == 0) return 0;

    size_t idx = (size_t)(w & YTM_RING_MASK);
    size_t first = YTM_RING_CAP - idx;
    if (first > to_write) first = to_write;
    memcpy(rb->data + idx, src, first * sizeof(float));
    if (to_write > first) {
        memcpy(rb->data, src + first, (to_write - first) * sizeof(float));
    }
    __atomic_store_n(&rb->write_pos, w + to_write, __ATOMIC_RELEASE);
    return to_write;
}

static inline void ring_clear_consumer(SpscRing *rb) {
    uint64_t w = __atomic_load_n(&rb->write_pos, __ATOMIC_ACQUIRE);
    __atomic_store_n(&rb->read_pos, w, __ATOMIC_RELEASE);
}

// ============================================================================
// Engine State & Command Queue
// ============================================================================

typedef enum AudioCmdKind {
    AUDIO_CMD_LOAD = 1,
    AUDIO_CMD_SEEK = 2,
    AUDIO_CMD_STOP = 3,
    AUDIO_CMD_SHUTDOWN = 4
} AudioCmdKind;

typedef struct AudioCmd {
    AudioCmdKind kind;
    char *url;
    char *ua;
    char *codec_hint;
    uint64_t content_length;
    uint32_t bitrate;
    double duration_secs;
    uint64_t generation;
    double seek_secs;
    struct AudioCmd *next;
} AudioCmd;

static void audio_cmd_free(AudioCmd *cmd) {
    if (!cmd) return;
    free(cmd->url);
    free(cmd->ua);
    free(cmd->codec_hint);
    free(cmd);
}

typedef struct AudioEngineState {
    SRWLOCK init_lock;
    int32_t initialized; // atomic

    // Lock-free atomics
    int32_t playing;
    int32_t buffering;
    int32_t flush_ring;
    int32_t fade_enabled;
    int32_t track_eof_reached;
    uint32_t volume_bits;
    int32_t muted;
    uint32_t peak_bits;
    uint32_t buffered_ratio_bits;
    uint64_t position_ms;
    uint64_t duration_ms;
    uint64_t track_generation;
    uint64_t finished_generation;
    uint64_t meta_gen;
    uint64_t played_frames_at_output;
    uint32_t output_sample_rate;
    int32_t shutdown_flag;
    int32_t render_paused;
    int32_t decoder_waiting_ring;

    SRWLOCK str_lock;
    char last_error[512];
    char codec_label[128];

    SRWLOCK cancel_lock;
    TrackCancel *current_cancel;

    SRWLOCK ring_reset_lock;
    SpscRing ring;

    CRITICAL_SECTION cmd_cs;
    CONDITION_VARIABLE cmd_cv;
    AudioCmd *cmd_head;
    AudioCmd *cmd_tail;

    HANDLE render_thread;
    HANDLE render_ready_event;
    HANDLE render_wake_ev;
    HANDLE shutdown_ev;
    HANDLE ring_space_ev;
    HANDLE decoder_thread;
} AudioEngineState;

static AudioEngineState g_audio = {
    .init_lock = SRWLOCK_INIT,
    .str_lock = SRWLOCK_INIT,
    .cancel_lock = SRWLOCK_INIT,
    .ring_reset_lock = SRWLOCK_INIT,
    .output_sample_rate = 48000
};

static inline int audio_is_initialized(void) {
    return __atomic_load_n(&g_audio.initialized, __ATOMIC_ACQUIRE) != 0;
}

static void audio_set_error(const char *msg) {
    const char *src = msg ? msg : "";
    int changed = 0;
    AcquireSRWLockExclusive(&g_audio.str_lock);
    if (strcmp(g_audio.last_error, src) != 0) {
        snprintf(g_audio.last_error, sizeof(g_audio.last_error), "%s", src);
        __atomic_add_fetch(&g_audio.meta_gen, 1, __ATOMIC_SEQ_CST);
        changed = 1;
    }
    ReleaseSRWLockExclusive(&g_audio.str_lock);
    if (changed) {
        ytm_os_wake_ui();
    }
}

static void audio_set_codec_label(const char *label) {
    const char *src = label ? label : "";
    int changed = 0;
    AcquireSRWLockExclusive(&g_audio.str_lock);
    if (strcmp(g_audio.codec_label, src) != 0) {
        snprintf(g_audio.codec_label, sizeof(g_audio.codec_label), "%s", src);
        __atomic_add_fetch(&g_audio.meta_gen, 1, __ATOMIC_SEQ_CST);
        changed = 1;
    }
    ReleaseSRWLockExclusive(&g_audio.str_lock);
    if (changed) {
        ytm_os_wake_ui();
    }
}

static inline void audio_set_buffering(int32_t val) {
    int32_t v = val ? 1 : 0;
    int32_t prev = __atomic_exchange_n(&g_audio.buffering, v, __ATOMIC_SEQ_CST);
    if (prev != v) {
        ytm_os_wake_ui();
    }
}

static void audio_set_buffered_ratio(float ratio) {
    __atomic_store_n(&g_audio.buffered_ratio_bits, f32_to_bits(clamp_f32(ratio, 0.0f, 1.0f)), __ATOMIC_RELAXED);
}

static inline void audio_signal_render_wake(void) {
    if (g_audio.render_wake_ev) {
        SetEvent(g_audio.render_wake_ev);
    }
}

static inline float audio_effective_gain(void) {
    if (__atomic_load_n(&g_audio.muted, __ATOMIC_RELAXED) != 0) {
        return 0.0f;
    }
    float v = clamp_f32(bits_to_f32(__atomic_load_n(&g_audio.volume_bits, __ATOMIC_RELAXED)), 0.0f, 1.0f);
    // Smooth quadratic perceptual taper
    return v * v;
}

static void cmd_queue_push(AudioCmd *cmd) {
    EnterCriticalSection(&g_audio.cmd_cs);
    cmd->next = NULL;
    if (g_audio.cmd_tail) {
        g_audio.cmd_tail->next = cmd;
        g_audio.cmd_tail = cmd;
    } else {
        g_audio.cmd_head = cmd;
        g_audio.cmd_tail = cmd;
    }
    WakeConditionVariable(&g_audio.cmd_cv);
    LeaveCriticalSection(&g_audio.cmd_cs);
    if (g_audio.ring_space_ev) {
        SetEvent(g_audio.ring_space_ev);
    }
}

static int cmd_queue_has_pending(void) {
    EnterCriticalSection(&g_audio.cmd_cs);
    int has = (g_audio.cmd_head != NULL) ? 1 : 0;
    LeaveCriticalSection(&g_audio.cmd_cs);
    return has;
}

static void audio_wait_ring_space(const TrackCancel *cancel_ref, DWORD timeout_ms) {
    __atomic_store_n(&g_audio.decoder_waiting_ring, 1, __ATOMIC_SEQ_CST);
    if (ring_occupied(&g_audio.ring) >= (YTM_RING_CAP / 2) &&
        !cmd_queue_has_pending() &&
        !track_cancel_is_set(cancel_ref) &&
        __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) == 0) {
        if (g_audio.ring_space_ev && g_audio.shutdown_ev) {
            DWORD wait_ms = (__atomic_load_n(&g_audio.playing, __ATOMIC_RELAXED) == 0) ? INFINITE : timeout_ms;
            HANDLE w[2] = { g_audio.ring_space_ev, g_audio.shutdown_ev };
            WaitForMultipleObjects(2, w, FALSE, wait_ms);
        } else {
            Sleep(15);
        }
    }
    __atomic_store_n(&g_audio.decoder_waiting_ring, 0, __ATOMIC_RELEASE);
}

static inline void audio_maybe_wake_decoder_ring(void) {
    if (__atomic_load_n(&g_audio.decoder_waiting_ring, __ATOMIC_ACQUIRE) != 0 &&
        ring_occupied(&g_audio.ring) < (YTM_RING_CAP / 2) &&
        g_audio.ring_space_ev) {
        SetEvent(g_audio.ring_space_ev);
    }
}

static void cmd_queue_push_front(AudioCmd *cmd) {
    EnterCriticalSection(&g_audio.cmd_cs);
    cmd->next = g_audio.cmd_head;
    g_audio.cmd_head = cmd;
    if (!g_audio.cmd_tail) {
        g_audio.cmd_tail = cmd;
    }
    WakeConditionVariable(&g_audio.cmd_cv);
    LeaveCriticalSection(&g_audio.cmd_cs);
}

static AudioCmd *cmd_queue_try_pop(void) {
    EnterCriticalSection(&g_audio.cmd_cs);
    AudioCmd *cmd = g_audio.cmd_head;
    if (cmd) {
        g_audio.cmd_head = cmd->next;
        if (!g_audio.cmd_head) {
            g_audio.cmd_tail = NULL;
        }
        cmd->next = NULL;
    }
    LeaveCriticalSection(&g_audio.cmd_cs);
    return cmd;
}

static AudioCmd *cmd_queue_pop_blocking(void) {
    EnterCriticalSection(&g_audio.cmd_cs);
    while (!g_audio.cmd_head && __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) == 0) {
        SleepConditionVariableCS(&g_audio.cmd_cv, &g_audio.cmd_cs, INFINITE);
    }
    if (__atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) != 0 && !g_audio.cmd_head) {
        LeaveCriticalSection(&g_audio.cmd_cs);
        return NULL;
    }
    AudioCmd *cmd = g_audio.cmd_head;
    g_audio.cmd_head = cmd->next;
    if (!g_audio.cmd_head) {
        g_audio.cmd_tail = NULL;
    }
    cmd->next = NULL;
    LeaveCriticalSection(&g_audio.cmd_cs);
    return cmd;
}

// ============================================================================
// Zero-Allocation Real-Time Render Callback (shared by WASAPI & waveOut)
// ============================================================================

static void render_frames_f32(
    float *out,
    size_t frames,
    uint32_t out_channels,
    float *current_gain,
    float *env_peak
) {
    if (__atomic_exchange_n(&g_audio.flush_ring, 0, __ATOMIC_ACQ_REL) != 0) {
        ring_clear_consumer(&g_audio.ring);
    }

    int buffering = __atomic_load_n(&g_audio.buffering, __ATOMIC_ACQUIRE) != 0;
    int playing = (__atomic_load_n(&g_audio.playing, __ATOMIC_RELAXED) != 0) && !buffering;
    float target_gain = playing ? audio_effective_gain() : 0.0f;

    uint32_t ch = out_channels > 0 ? out_channels : 1;
    // NO audible fade-in/out by default (0.25f = sub-ms crisp snap); optional ~200ms fade if user enables it
    int fade_on = __atomic_load_n(&g_audio.fade_enabled, __ATOMIC_RELAXED) != 0;
    const float slew = fade_on ? 0.00022f : 0.25f;

    if (!playing && *current_gain < 0.0002f) {
        if (out && frames > 0) {
            memset(out, 0, frames * ch * sizeof(float));
        }
        *env_peak *= 0.85f;
        __atomic_store_n(&g_audio.peak_bits, f32_to_bits(*env_peak), __ATOMIC_RELAXED);
        return;
    }

    uint64_t w = __atomic_load_n(&g_audio.ring.write_pos, __ATOMIC_ACQUIRE);
    uint64_t r = __atomic_load_n(&g_audio.ring.read_pos, __ATOMIC_RELAXED);
    float local_peak = 0.0f;
    uint64_t consumed_frames = 0;
    int triggered_underrun = 0;

    for (size_t f = 0; f < frames; f++) {
        *current_gain += (target_gain - *current_gain) * slew;
        float l = 0.0f;
        float r_s = 0.0f;

        if (playing || *current_gain > 0.0005f) {
            if ((w - r) >= 2) {
                float sl = g_audio.ring.data[r & YTM_RING_MASK];
                float sr = g_audio.ring.data[(r + 1) & YTM_RING_MASK];
                r += 2;
                consumed_frames += 1;
                l = sl * (*current_gain);
                r_s = sr * (*current_gain);
            } else if (playing && !triggered_underrun &&
                       __atomic_load_n(&g_audio.track_eof_reached, __ATOMIC_ACQUIRE) == 0) {
                // Mid-track underrun: enter clean rebuffer hysteresis instead of choppy 20ms stuttering!
                triggered_underrun = 1;
                playing = 0;
                target_gain = 0.0f;
                audio_set_buffering(1);
                if (g_audio.ring_space_ev) {
                    SetEvent(g_audio.ring_space_ev);
                }
            }
        }

        float al = fabsf(l);
        float ar = fabsf(r_s);
        float amax = al > ar ? al : ar;
        if (amax > local_peak) {
            local_peak = amax;
        }

        if (out) {
            size_t base = f * ch;
            if (ch == 1) {
                out[base] = (l + r_s) * 0.5f;
            } else {
                out[base] = l;
                out[base + 1] = r_s;
                for (uint32_t extra = 2; extra < ch; extra++) {
                    out[base + extra] = 0.0f;
                }
            }
        }
    }

    if (consumed_frames > 0) {
        __atomic_store_n(&g_audio.ring.read_pos, r, __ATOMIC_RELEASE);
        uint64_t sr = __atomic_load_n(&g_audio.output_sample_rate, __ATOMIC_RELAXED);
        if (sr == 0) sr = 48000;
        uint64_t total_played = __atomic_add_fetch(&g_audio.played_frames_at_output, consumed_frames, __ATOMIC_RELAXED);
        uint64_t ms = (total_played * 1000ULL) / sr;
        uint64_t dur_ms = __atomic_load_n(&g_audio.duration_ms, __ATOMIC_RELAXED);
        if (dur_ms > 0 && ms > dur_ms) {
            ms = dur_ms;
        }
        __atomic_store_n(&g_audio.position_ms, ms, __ATOMIC_RELAXED);
    }

    if (local_peak > *env_peak) {
        *env_peak = local_peak;
    } else {
        *env_peak = (*env_peak) * 0.88f + local_peak * 0.12f;
    }
    __atomic_store_n(&g_audio.peak_bits, f32_to_bits(clamp_f32(*env_peak, 0.0f, 1.0f)), __ATOMIC_RELAXED);
}

static void render_frames_i16(
    int16_t *out,
    size_t frames,
    uint32_t out_channels,
    float *current_gain,
    float *env_peak
) {
    float tmp[2048];
    uint32_t ch = out_channels > 0 ? out_channels : 1;
    if (ch > 32) return;
    size_t max_chunk_frames = (sizeof(tmp) / sizeof(tmp[0])) / ch;
    if (max_chunk_frames == 0) return;

    size_t done = 0;
    while (done < frames) {
        size_t n = frames - done;
        if (n > max_chunk_frames) n = max_chunk_frames;
        render_frames_f32(tmp, n, ch, current_gain, env_peak);
        size_t samples = n * ch;
        int16_t *dst = out + done * ch;
        for (size_t i = 0; i < samples; i++) {
            float clamped = clamp_f32(tmp[i], -1.0f, 1.0f);
            dst[i] = (int16_t)(clamped * 32767.0f);
        }
        done += n;
    }
}

// ============================================================================
// WASAPI Shared-Mode Event-Driven Output + waveOut Automatic Fallback
// ============================================================================

static int is_wfx_ieee_float(const WAVEFORMATEX *wfx) {
    if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wfx->wBitsPerSample == 32) {
        return 1;
    }
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)wfx;
        if (IsEqualGUID(&ext->SubFormat, &YTM_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && wfx->wBitsPerSample == 32) {
            return 1;
        }
    }
    return 0;
}

static int is_wfx_pcm16(const WAVEFORMATEX *wfx) {
    if (wfx->wFormatTag == WAVE_FORMAT_PCM && wfx->wBitsPerSample == 16) {
        return 1;
    }
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)wfx;
        if (IsEqualGUID(&ext->SubFormat, &YTM_KSDATAFORMAT_SUBTYPE_PCM) && wfx->wBitsPerSample == 16) {
            return 1;
        }
    }
    return 0;
}

static int run_wasapi_render_loop(float *current_gain, float *env_peak, int *signaled_ready) {
    IMMDeviceEnumerator *pEnum = NULL;
    IMMDevice *pDevice = NULL;
    IAudioClient *pClient = NULL;
    IAudioRenderClient *pRender = NULL;
    WAVEFORMATEX *pwfx = NULL;
    HANDLE hEvent = NULL;
    int result = 0;

    HRESULT hr = CoCreateInstance(
        &YTM_CLSID_MMDeviceEnumerator,
        NULL,
        CLSCTX_ALL,
        &YTM_IID_IMMDeviceEnumerator,
        (void **)&pEnum
    );
    if (FAILED(hr) || !pEnum) goto cleanup;

    hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(pEnum, eRender, eConsole, &pDevice);
    if (FAILED(hr) || !pDevice) goto cleanup;

    hr = IMMDevice_Activate(pDevice, &YTM_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&pClient);
    if (FAILED(hr) || !pClient) goto cleanup;

    hr = IAudioClient_GetMixFormat(pClient, &pwfx);
    if (FAILED(hr) || !pwfx) goto cleanup;

    int is_float = is_wfx_ieee_float(pwfx);
    int is_i16 = is_wfx_pcm16(pwfx);
    if (!is_float && !is_i16) goto cleanup;

    uint32_t sr = pwfx->nSamplesPerSec > 0 ? pwfx->nSamplesPerSec : 48000;
    uint32_t ch = pwfx->nChannels > 0 ? pwfx->nChannels : 2;
    if (ch > 32) goto cleanup; // LOW 3: guard against pathological device channel counts
    __atomic_store_n(&g_audio.output_sample_rate, sr, __ATOMIC_RELEASE);

    hEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    int use_event = 1;
    REFERENCE_TIME dur = 1000000; // 100ms shared-mode WASAPI buffer (immune to GPU/scheduler jitter)
    hr = IAudioClient_Initialize(
        pClient,
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        dur,
        0,
        pwfx,
        NULL
    );
    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        UINT32 aligned_frames = 0;
        if (SUCCEEDED(IAudioClient_GetBufferSize(pClient, &aligned_frames)) && aligned_frames > 0) {
            dur = (REFERENCE_TIME)((10000000.0 * aligned_frames / sr) + 0.5);
            IAudioClient_Release(pClient);
            pClient = NULL;
            if (SUCCEEDED(IMMDevice_Activate(pDevice, &YTM_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&pClient))) {
                hr = IAudioClient_Initialize(
                    pClient, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, dur, 0, pwfx, NULL
                );
            }
        }
    }
    if (FAILED(hr)) {
        // Fallback to timer-driven WASAPI shared mode
        use_event = 0;
        if (pClient) {
            IAudioClient_Release(pClient);
            pClient = NULL;
        }
        hr = IMMDevice_Activate(pDevice, &YTM_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&pClient);
        if (SUCCEEDED(hr) && pClient) {
            hr = IAudioClient_Initialize(pClient, AUDCLNT_SHAREMODE_SHARED, 0, dur, 0, pwfx, NULL);
        }
    }
    if (FAILED(hr) || !pClient) goto cleanup;

    if (use_event && hEvent) {
        hr = IAudioClient_SetEventHandle(pClient, hEvent);
        if (FAILED(hr)) {
            use_event = 0;
        }
    }

    UINT32 buffer_frames = 0;
    hr = IAudioClient_GetBufferSize(pClient, &buffer_frames);
    if (FAILED(hr) || buffer_frames == 0) goto cleanup;

    hr = IAudioClient_GetService(pClient, &YTM_IID_IAudioRenderClient, (void **)&pRender);
    if (FAILED(hr) || !pRender) goto cleanup;

    // Prime initial buffer with silence
    BYTE *pInitBuf = NULL;
    if (SUCCEEDED(IAudioRenderClient_GetBuffer(pRender, buffer_frames, &pInitBuf)) && pInitBuf) {
        memset(pInitBuf, 0, (size_t)buffer_frames * pwfx->nBlockAlign);
        IAudioRenderClient_ReleaseBuffer(pRender, buffer_frames, AUDCLNT_BUFFERFLAGS_SILENT);
    }

    if (!*signaled_ready) {
        *signaled_ready = 1;
        SetEvent(g_audio.render_ready_event);
    }

    result = 1;
    int client_running = 0;
    uint32_t silent_frames = 0;
    const uint32_t silence_stop_frames = (sr * 150u) / 1000u;

    while (__atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) == 0) {
        // Auto-pause WASAPI when silent/paused -> 0.0 Mcyc/s idle CPU & <1ms shutdown!
        if (!client_running) {
            AcquireSRWLockExclusive(&g_audio.ring_reset_lock);
            __atomic_store_n(&g_audio.render_paused, 1, __ATOMIC_RELEASE);
            ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);

            while (__atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) == 0) {
                if (__atomic_exchange_n(&g_audio.flush_ring, 0, __ATOMIC_ACQ_REL) != 0) {
                    AcquireSRWLockExclusive(&g_audio.ring_reset_lock);
                    ring_clear_consumer(&g_audio.ring);
                    ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);
                    audio_maybe_wake_decoder_ring();
                }
                if (__atomic_load_n(&g_audio.playing, __ATOMIC_ACQUIRE) != 0) {
                    break;
                }
                HANDLE waits[2] = { g_audio.render_wake_ev, g_audio.shutdown_ev };
                WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            }
            if (__atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) != 0) {
                break;
            }

            AcquireSRWLockExclusive(&g_audio.ring_reset_lock);
            __atomic_store_n(&g_audio.render_paused, 0, __ATOMIC_RELEASE);
            ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);

            IAudioClient_Reset(pClient);
            BYTE *pPrime = NULL;
            if (SUCCEEDED(IAudioRenderClient_GetBuffer(pRender, buffer_frames, &pPrime)) && pPrime) {
                if (is_float) {
                    render_frames_f32((float *)pPrime, buffer_frames, ch, current_gain, env_peak);
                } else {
                    render_frames_i16((int16_t *)pPrime, buffer_frames, ch, current_gain, env_peak);
                }
                IAudioRenderClient_ReleaseBuffer(pRender, buffer_frames, 0);
                audio_maybe_wake_decoder_ring();
            }

            hr = IAudioClient_Start(pClient);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(hr)) {
                result = 2;
                break;
            }
            client_running = 1;
            silent_frames = 0;
        }

        if (use_event && hEvent) {
            HANDLE waits[2] = { hEvent, g_audio.shutdown_ev };
            WaitForMultipleObjects(2, waits, FALSE, 100);
        } else {
            WaitForSingleObject(g_audio.shutdown_ev, 10);
        }
        if (__atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) != 0) {
            break;
        }

        UINT32 padding = 0;
        hr = IAudioClient_GetCurrentPadding(pClient, &padding);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            result = 2; // signal device reopen
            break;
        }
        if (FAILED(hr)) {
            continue;
        }
        UINT32 avail = (buffer_frames > padding) ? (buffer_frames - padding) : 0;
        if (avail == 0) {
            continue;
        }

        BYTE *pData = NULL;
        hr = IAudioRenderClient_GetBuffer(pRender, avail, &pData);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            result = 2;
            break;
        }
        if (FAILED(hr) || !pData) {
            continue;
        }

        if (is_float) {
            render_frames_f32((float *)pData, avail, ch, current_gain, env_peak);
        } else {
            render_frames_i16((int16_t *)pData, avail, ch, current_gain, env_peak);
        }
        IAudioRenderClient_ReleaseBuffer(pRender, avail, 0);
        audio_maybe_wake_decoder_ring();

        int playing_now = __atomic_load_n(&g_audio.playing, __ATOMIC_RELAXED) != 0;
        int buffering_now = __atomic_load_n(&g_audio.buffering, __ATOMIC_RELAXED) != 0;
        if (!playing_now && !buffering_now && *current_gain < 0.0002f) {
            silent_frames += avail;
            if (silent_frames >= silence_stop_frames) {
                *env_peak = 0.0f;
                __atomic_store_n(&g_audio.peak_bits, 0, __ATOMIC_RELAXED);
                IAudioClient_Stop(pClient);
                client_running = 0;
                silent_frames = 0;
            }
        } else {
            silent_frames = 0;
        }
    }

    if (client_running) {
        IAudioClient_Stop(pClient);
    }
    AcquireSRWLockExclusive(&g_audio.ring_reset_lock);
    __atomic_store_n(&g_audio.render_paused, 1, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);

cleanup:
    if (hEvent) CloseHandle(hEvent);
    if (pwfx) CoTaskMemFree(pwfx);
    if (pRender) IAudioRenderClient_Release(pRender);
    if (pClient) IAudioClient_Release(pClient);
    if (pDevice) IMMDevice_Release(pDevice);
    if (pEnum) IMMDeviceEnumerator_Release(pEnum);
    return result;
}

static int run_waveout_render_loop(float *current_gain, float *env_peak, int *signaled_ready) {
    WAVEFORMATEX wfx;
    memset(&wfx, 0, sizeof(wfx));
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = 48000;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = (WORD)(wfx.nChannels * (wfx.wBitsPerSample / 8));
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

    HANDLE hEvt = CreateEventW(NULL, FALSE, FALSE, NULL);
    HWAVEOUT hWave = NULL;
    MMRESULT mm = waveOutOpen(&hWave, WAVE_MAPPER, &wfx, (DWORD_PTR)hEvt, 0, CALLBACK_EVENT);
    if (mm != MMSYSERR_NOERROR || !hWave) {
        if (hEvt) CloseHandle(hEvt);
        return 0;
    }

    __atomic_store_n(&g_audio.output_sample_rate, 48000, __ATOMIC_RELEASE);
    if (!*signaled_ready) {
        *signaled_ready = 1;
        SetEvent(g_audio.render_ready_event);
    }

    enum { NUM_BUFS = 4, BUF_FRAMES = 960 }; // 20ms @ 48kHz
    int16_t pcm_bufs[NUM_BUFS][BUF_FRAMES * 2];
    WAVEHDR hdrs[NUM_BUFS];
    memset(pcm_bufs, 0, sizeof(pcm_bufs));
    memset(hdrs, 0, sizeof(hdrs));

    for (int i = 0; i < NUM_BUFS; i++) {
        hdrs[i].lpData = (LPSTR)pcm_bufs[i];
        hdrs[i].dwBufferLength = BUF_FRAMES * 2 * sizeof(int16_t);
        waveOutPrepareHeader(hWave, &hdrs[i], sizeof(WAVEHDR));
    }

    int wave_running = 0;
    uint32_t silent_frames = 0;
    const uint32_t silence_stop_frames = (48000u * 150u) / 1000u;

    while (__atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) == 0) {
        if (!wave_running) {
            AcquireSRWLockExclusive(&g_audio.ring_reset_lock);
            __atomic_store_n(&g_audio.render_paused, 1, __ATOMIC_RELEASE);
            ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);

            while (__atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) == 0) {
                if (__atomic_exchange_n(&g_audio.flush_ring, 0, __ATOMIC_ACQ_REL) != 0) {
                    AcquireSRWLockExclusive(&g_audio.ring_reset_lock);
                    ring_clear_consumer(&g_audio.ring);
                    ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);
                    audio_maybe_wake_decoder_ring();
                }
                if (__atomic_load_n(&g_audio.playing, __ATOMIC_ACQUIRE) != 0) {
                    break;
                }
                HANDLE waits[2] = { g_audio.render_wake_ev, g_audio.shutdown_ev };
                WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            }
            if (__atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) != 0) break;

            AcquireSRWLockExclusive(&g_audio.ring_reset_lock);
            __atomic_store_n(&g_audio.render_paused, 0, __ATOMIC_RELEASE);
            ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);

            for (int i = 0; i < NUM_BUFS; i++) {
                render_frames_i16(pcm_bufs[i], BUF_FRAMES, 2, current_gain, env_peak);
                waveOutWrite(hWave, &hdrs[i], sizeof(WAVEHDR));
            }
            audio_maybe_wake_decoder_ring();
            wave_running = 1;
            silent_frames = 0;
        }

        HANDLE waits[2] = { hEvt, g_audio.shutdown_ev };
        WaitForMultipleObjects(2, waits, FALSE, 40);
        if (__atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) != 0) break;

        uint32_t wrote_frames = 0;
        for (int i = 0; i < NUM_BUFS; i++) {
            if (hdrs[i].dwFlags & WHDR_DONE) {
                render_frames_i16(pcm_bufs[i], BUF_FRAMES, 2, current_gain, env_peak);
                waveOutWrite(hWave, &hdrs[i], sizeof(WAVEHDR));
                wrote_frames += BUF_FRAMES;
            }
        }
        if (wrote_frames > 0) {
            audio_maybe_wake_decoder_ring();
            int playing_now = __atomic_load_n(&g_audio.playing, __ATOMIC_RELAXED) != 0;
            int buffering_now = __atomic_load_n(&g_audio.buffering, __ATOMIC_RELAXED) != 0;
            if (!playing_now && !buffering_now && *current_gain < 0.0002f) {
                silent_frames += wrote_frames;
                if (silent_frames >= silence_stop_frames) {
                    *env_peak = 0.0f;
                    __atomic_store_n(&g_audio.peak_bits, 0, __ATOMIC_RELAXED);
                    waveOutReset(hWave);
                    wave_running = 0;
                    silent_frames = 0;
                }
            } else {
                silent_frames = 0;
            }
        }
    }

    waveOutReset(hWave);
    for (int i = 0; i < NUM_BUFS; i++) {
        waveOutUnprepareHeader(hWave, &hdrs[i], sizeof(WAVEHDR));
    }
    waveOutClose(hWave);
    if (hEvt) CloseHandle(hEvt);
    return 1;
}

static DWORD WINAPI audio_render_thread_proc(LPVOID param) {
    (void)param;
    HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);

    DWORD avrt_idx = 0;
    HANDLE hAvrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &avrt_idx);
    if (!hAvrt) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }

    float current_gain = 0.0f;
    float env_peak = 0.0f;
    int signaled_ready = 0;

    while (__atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) == 0) {
        int wr = run_wasapi_render_loop(&current_gain, &env_peak, &signaled_ready);
        if (wr == 2) {
            Sleep(150);
            continue;
        }
        if (wr == 1) {
            break;
        }

        if (run_waveout_render_loop(&current_gain, &env_peak, &signaled_ready)) {
            break;
        }

        // Headless fallback (no audio device on host): virtual 48kHz pacing with idle auto-pause
        __atomic_store_n(&g_audio.output_sample_rate, 48000, __ATOMIC_RELEASE);
        if (!signaled_ready) {
            signaled_ready = 1;
            SetEvent(g_audio.render_ready_event);
        }
        while (__atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) == 0) {
            if (__atomic_load_n(&g_audio.playing, __ATOMIC_RELAXED) == 0 && current_gain < 0.0002f) {
                AcquireSRWLockExclusive(&g_audio.ring_reset_lock);
                __atomic_store_n(&g_audio.render_paused, 1, __ATOMIC_RELEASE);
                ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);
                HANDLE waits[2] = { g_audio.render_wake_ev, g_audio.shutdown_ev };
                WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                AcquireSRWLockExclusive(&g_audio.ring_reset_lock);
                __atomic_store_n(&g_audio.render_paused, 0, __ATOMIC_RELEASE);
                ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);
                continue;
            }
            render_frames_f32(NULL, 480, 2, &current_gain, &env_peak);
            audio_maybe_wake_decoder_ring();
            WaitForSingleObject(g_audio.shutdown_ev, 10);
        }
        break;
    }

    if (hAvrt) AvRevertMmThreadCharacteristics(hAvrt);
    if (SUCCEEDED(co_hr)) CoUninitialize();
    return 0;
}

// ============================================================================
// Shared PCM Conversion, Linear Resampler (H1 & M6 Safe) & Ring Pacing
// ============================================================================

typedef struct ResamplerState {
    float *stereo_buf;
    size_t stereo_cap;
    float *resampled_buf;
    size_t resampled_cap;
    double phase;
    float  prev_l;
    float  prev_r;
} ResamplerState;

static void resampler_reset(ResamplerState *rs) {
    rs->phase = 0.0;
    rs->prev_l = 0.0f;
    rs->prev_r = 0.0f;
}

static void resampler_free(ResamplerState *rs) {
    free(rs->stereo_buf);
    free(rs->resampled_buf);
    memset(rs, 0, sizeof(*rs));
}

// Converts raw float32 or int16 multi-channel PCM into stereo f32 and optionally resamples to out_sr.
// Returns 1 on success with *out_ptr / *out_len set; returns 0 on allocation failure / empty input.
static int resampler_process_pcm(
    ResamplerState *rs,
    const uint8_t *raw_bytes,
    size_t raw_len,
    int is_float,
    uint32_t dec_ch,
    uint32_t dec_rate,
    uint32_t out_sr,
    const float **out_ptr,
    size_t *out_len
) {
    *out_ptr = NULL;
    *out_len = 0;

    uint32_t ch = dec_ch > 0 ? dec_ch : 2;
    size_t sample_sz = is_float ? sizeof(float) : sizeof(int16_t);
    size_t total_samples = raw_len / sample_sz;
    size_t in_frames = total_samples / ch;
    if (in_frames == 0) return 0;

    // Fast zero-copy input path when already aligned stereo f32 and resampling is active
    // (avoids redundant memcpy into rs->stereo_buf on the hot 48kHz -> 44.1kHz Opus path!)
    const float *in_stereo = NULL;
    if (is_float && ch == 2 && dec_rate != out_sr && dec_rate > 0 && out_sr > 0 &&
        (((uintptr_t)raw_bytes & 3u) == 0)) {
        in_stereo = (const float *)raw_bytes;
    } else {
        // H1: overflow-checked allocation & verify stereo_cap >= in_frames * 2 before writing
        if (in_frames > (SIZE_MAX / 2 - 1024) / sizeof(float)) return 0;
        size_t req_stereo = in_frames * 2;
        if (req_stereo > rs->stereo_cap) {
            size_t nc = req_stereo + 1024;
            float *nb = (float *)realloc(rs->stereo_buf, nc * sizeof(float));
            if (!nb) return 0;
            rs->stereo_buf = nb;
            rs->stereo_cap = nc;
        }
        if (!rs->stereo_buf || rs->stereo_cap < req_stereo) return 0;

        if (is_float) {
            const float *fraw = (const float *)raw_bytes;
            if (ch == 2) {
                memcpy(rs->stereo_buf, fraw, req_stereo * sizeof(float));
            } else if (ch == 1) {
                for (size_t f = 0; f < in_frames; f++) {
                    rs->stereo_buf[f * 2] = fraw[f];
                    rs->stereo_buf[f * 2 + 1] = fraw[f];
                }
            } else {
                for (size_t f = 0; f < in_frames; f++) {
                    rs->stereo_buf[f * 2] = fraw[f * ch];
                    rs->stereo_buf[f * 2 + 1] = fraw[f * ch + 1];
                }
            }
        } else {
            const int16_t *sraw = (const int16_t *)raw_bytes;
            const float scale = 1.0f / 32768.0f;
            if (ch == 2) {
                for (size_t i = 0; i < req_stereo; i++) {
                    rs->stereo_buf[i] = (float)sraw[i] * scale;
                }
            } else if (ch == 1) {
                for (size_t f = 0; f < in_frames; f++) {
                    float v = (float)sraw[f] * scale;
                    rs->stereo_buf[f * 2] = v;
                    rs->stereo_buf[f * 2 + 1] = v;
                }
            } else {
                for (size_t f = 0; f < in_frames; f++) {
                    rs->stereo_buf[f * 2] = (float)sraw[f * ch] * scale;
                    rs->stereo_buf[f * 2 + 1] = (float)sraw[f * ch + 1] * scale;
                }
            }
        }

        if (dec_rate == out_sr || dec_rate == 0 || out_sr == 0) {
            *out_ptr = rs->stereo_buf;
            *out_len = req_stereo;
            return 1;
        }
        in_stereo = rs->stereo_buf;
    }

    // M6: safe linear resampling with realloc failure guard & non-negative phase clamp
    double ratio = (double)dec_rate / (double)out_sr;
    if (!isfinite(ratio) || ratio <= 0.0) {
        *out_ptr = in_stereo;
        *out_len = in_frames * 2;
        return 1;
    }
    double est_d = ((double)in_frames / ratio) + 16.0;
    if (!isfinite(est_d) || est_d > (double)((SIZE_MAX / 2 - 1024) / sizeof(float))) {
        return 0;
    }
    size_t est_out_frames = (size_t)est_d;
    size_t req_resamp = est_out_frames * 2;
    if (req_resamp > rs->resampled_cap) {
        size_t nc = req_resamp + 1024;
        float *nb = (float *)realloc(rs->resampled_buf, nc * sizeof(float));
        if (!nb) {
            // Abort frame cleanly without corrupting resample_phase
            return 0;
        }
        rs->resampled_buf = nb;
        rs->resampled_cap = nc;
    }
    if (!rs->resampled_buf || rs->resampled_cap < req_resamp) {
        return 0;
    }

    double phase = rs->phase;
    if (!isfinite(phase) || phase < 0.0) {
        phase = 0.0;
    }
    float * __restrict dst = rs->resampled_buf;
    const float * __restrict src = in_stereo;
    const size_t max_out = rs->resampled_cap;
    const double d_frames = (double)in_frames;
    const float prev_l = rs->prev_l;
    const float prev_r = rs->prev_r;
    size_t out_n = 0;

    // Handle boundary sample (idx == 0) once outside the hot inner loop
    while (phase < 1.0 && phase < d_frames && (out_n + 2) <= max_out) {
        float frac = (float)phase;
        dst[out_n]     = prev_l + (src[0] - prev_l) * frac;
        dst[out_n + 1] = prev_r + (src[1] - prev_r) * frac;
        out_n += 2;
        phase += ratio;
    }
    // Hot branch-free, alias-free inner resampling loop
    while (phase < d_frames && (out_n + 2) <= max_out) {
        size_t idx = (size_t)phase;
        float frac = (float)(phase - (double)idx);
        const size_t i0 = (idx - 1u) * 2u;
        const size_t i1 = idx * 2u;
        float l0 = src[i0];
        float r0 = src[i0 + 1u];
        dst[out_n]     = l0 + (src[i1] - l0) * frac;
        dst[out_n + 1] = r0 + (src[i1 + 1u] - r0) * frac;
        out_n += 2;
        phase += ratio;
    }
    rs->prev_l = src[(in_frames - 1) * 2];
    rs->prev_r = src[(in_frames - 1) * 2 + 1];
    phase -= d_frames;
    rs->phase = (phase < 0.0) ? 0.0 : phase;

    *out_ptr = rs->resampled_buf;
    *out_len = out_n;
    return 1;
}

static void flush_ring_and_wait(const TrackCancel *cancel_ref) {
    __atomic_store_n(&g_audio.track_eof_reached, 0, __ATOMIC_SEQ_CST);
    // Fast 0ms clear when render thread is already paused/stopped!
    AcquireSRWLockExclusive(&g_audio.ring_reset_lock);
    if (__atomic_load_n(&g_audio.render_paused, __ATOMIC_ACQUIRE) != 0) {
        ring_clear_consumer(&g_audio.ring);
        __atomic_store_n(&g_audio.flush_ring, 0, __ATOMIC_SEQ_CST);
        ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);
        return;
    }
    ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);

    __atomic_store_n(&g_audio.flush_ring, 1, __ATOMIC_SEQ_CST);
    ULONGLONG deadline = GetTickCount64() + 60;
    while (__atomic_load_n(&g_audio.flush_ring, __ATOMIC_ACQUIRE) != 0) {
        if (__atomic_load_n(&g_audio.render_paused, __ATOMIC_ACQUIRE) != 0) {
            AcquireSRWLockExclusive(&g_audio.ring_reset_lock);
            if (__atomic_load_n(&g_audio.render_paused, __ATOMIC_ACQUIRE) != 0) {
                ring_clear_consumer(&g_audio.ring);
                __atomic_store_n(&g_audio.flush_ring, 0, __ATOMIC_SEQ_CST);
                ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);
                return;
            }
            ReleaseSRWLockExclusive(&g_audio.ring_reset_lock);
        }
        if (track_cancel_is_set(cancel_ref) ||
            __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_RELAXED) != 0 ||
            GetTickCount64() >= deadline) {
            __atomic_store_n(&g_audio.flush_ring, 0, __ATOMIC_SEQ_CST);
            break;
        }
        Sleep(1);
    }
}

// ============================================================================
// Direct WebM/EBML + MSOpusDecoder MFT Track Decoder Loop (6-8x Faster!)
// ============================================================================

static int webm_apply_seek(
    WebmDemux *dm,
    OpusMftDecoder *dec,
    ResamplerState *rs,
    const TrackCancel *cancel_ref,
    uint32_t out_sr,
    double seek_secs,
    int *started_output,
    int *need_anchor_ts,
    uint64_t *discard_until_ms,
    int *preroll_budget,
    int after_eos
) {
    double target = audio_clamp_secs(seek_secs);
    if (!webm_seek_secs(dm, target)) {
        return 0;
    }
    IMFTransform_ProcessMessage(dec->mft, MFT_MESSAGE_COMMAND_FLUSH, 0);
    if (after_eos) {
        IMFTransform_ProcessMessage(dec->mft, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    }
    resampler_reset(rs);
    audio_set_buffering(1);
    flush_ring_and_wait(cancel_ref);
    *started_output = 0;
    *need_anchor_ts = 1;
    uint64_t target_ms = (uint64_t)(target * 1000.0);
    uint64_t dur_ms = __atomic_load_n(&g_audio.duration_ms, __ATOMIC_RELAXED);
    if (dur_ms > 0 && target_ms > dur_ms) {
        target_ms = dur_ms;
    }
    *discard_until_ms = target_ms;
    *preroll_budget = 6;
    uint64_t target_frames = (uint64_t)(target * (double)out_sr);
    __atomic_store_n(&g_audio.played_frames_at_output, target_frames, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.position_ms, target_ms, __ATOMIC_SEQ_CST);
    audio_signal_render_wake();
    return 1;
}

static AudioCmd *decode_track_webm_opus(
    AudioCmd *load_cmd,
    ChunkedStream *cs,
    WebmDemux *dm,
    OpusMftDecoder *dec,
    TrackCancel *cancel_ref
) {
    uint64_t generation = load_cmd->generation;
    uint32_t out_sr = __atomic_load_n(&g_audio.output_sample_rate, __ATOMIC_ACQUIRE);
    if (out_sr == 0) out_sr = 48000;

    double dur_s = audio_clamp_secs(webm_duration_secs(dm));
    if (load_cmd->duration_secs <= 0.0 && dur_s > 0.0) {
        __atomic_store_n(&g_audio.duration_ms, (uint64_t)(dur_s * 1000.0), __ATOMIC_SEQ_CST);
    }

    {
        uint32_t bitrate = load_cmd->bitrate;
        if (bitrate == 0) {
            double d = load_cmd->duration_secs > 0.0 ? load_cmd->duration_secs : dur_s;
            if (d > 0.5 && cs->total_len > 0) {
                bitrate = (uint32_t)(((double)cs->total_len * 8.0) / d);
            }
        }
        uint32_t kbps = bitrate / 1000u;
        uint32_t rate = dec->dec_rate ? dec->dec_rate : (dm->sample_rate ? dm->sample_rate : 48000u);
        char label[128];
        if (cs->is_local_file) {
            snprintf(label, sizeof(label), "OFFLINE \xE2\x80\xA2 OPUS \xE2\x80\xA2 %u kbps \xE2\x80\xA2 %ukHz", kbps, rate / 1000u);
        } else {
            snprintf(label, sizeof(label), "OPUS \xE2\x80\xA2 %u kbps \xE2\x80\xA2 %ukHz", kbps, rate / 1000u);
        }
        audio_set_codec_label(label);
    }

    flush_ring_and_wait(cancel_ref);
    __atomic_store_n(&g_audio.played_frames_at_output, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.position_ms, 0, __ATOMIC_SEQ_CST);

    size_t prebuffer_samples = cs->is_local_file
        ? (((size_t)out_sr * 2u) / 5u)          // 200ms local prebuffer (> 100ms WASAPI buffer)
        : (((size_t)out_sr * 2u * 3u) / 10u);   // 300ms network prebuffer
    size_t rebuffer_samples = ((size_t)out_sr * 2u * 5u) / 4u; // 1.25s mid-track rebuffer hysteresis
    int started_output = 0;
    int need_anchor_ts = 0;
    uint64_t discard_until_ms = 0;
    int preroll_budget = 0;

    ResamplerState rs;
    memset(&rs, 0, sizeof(rs));

    AudioCmd *next_cmd = NULL;

    for (;;) {
        AudioCmd *cmd = cmd_queue_try_pop();
        if (cmd) {
            if (cmd->kind == AUDIO_CMD_SEEK) {
                double target = cmd->seek_secs;
                audio_cmd_free(cmd);
                webm_apply_seek(dm, dec, &rs, cancel_ref, out_sr, target, &started_output, &need_anchor_ts, &discard_until_ms, &preroll_budget, 0);
                continue;
            } else {
                next_cmd = cmd;
                break;
            }
        }

        if (track_cancel_is_set(cancel_ref) ||
            __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_RELAXED) != 0 ||
            generation != __atomic_load_n(&g_audio.track_generation, __ATOMIC_RELAXED)) {
            break;
        }

        const uint8_t *pkt = NULL;
        uint32_t pkt_len = 0;
        uint64_t pts_ms = 0;
        uint64_t pts_100ns = 0;
        int pr = webm_next_packet(dm, &pkt, &pkt_len, &pts_ms, &pts_100ns);
        int is_eof = (pr == 0);
        if (pr < 0) {
            if (!track_cancel_is_set(cancel_ref)) {
                audio_set_error(cs->has_failed && cs->failed_err[0] ? cs->failed_err : "WebM stream read error");
                audio_set_buffering(0);
                __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
            }
            break;
        }

        if (is_eof) {
            IMFTransform_ProcessMessage(dec->mft, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            IMFTransform_ProcessMessage(dec->mft, MFT_MESSAGE_COMMAND_DRAIN, 0);
        } else if (pkt && pkt_len > 0) {
            HRESULT hr = opus_mft_process_input(dec, pkt, pkt_len, (LONGLONG)pts_100ns, 200000LL);
            if (FAILED(hr) && hr != MF_E_NOTACCEPTING) {
                continue;
            }
        } else {
            continue;
        }

        int sought_during_drain = 0;
        for (;;) {
            IMFSample *pOut = NULL;
            int owns_release = 0;
            HRESULT hr = opus_mft_pull_output(dec, &pOut, &owns_release);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr) || !pOut) {
                break;
            }

            // Fast zero-alloc lock directly on reusable dec->out_buf when MFT uses our buffer
            IMFMediaBuffer *pBuf = NULL;
            int release_buf = 0;
            if (!owns_release && dec->out_buf) {
                pBuf = dec->out_buf;
            } else if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(pOut, &pBuf)) && pBuf) {
                release_buf = 1;
            }

            if (pBuf) {
                BYTE *pRaw = NULL;
                DWORD cbCur = 0;
                if (SUCCEEDED(IMFMediaBuffer_Lock(pBuf, &pRaw, NULL, &cbCur))) {
                    // Skip SeekPreRoll warm-up frames before target timestamp
                    if (!is_eof && preroll_budget > 0 && pts_ms + 10ULL < discard_until_ms) {
                        preroll_budget--;
                        IMFMediaBuffer_Unlock(pBuf);
                        if (release_buf) IMFMediaBuffer_Release(pBuf);
                        if (owns_release) IMFSample_Release(pOut);
                        continue;
                    }
                    preroll_budget = 0;

                    const float *to_push = NULL;
                    size_t to_push_len = 0;
                    int ok_pcm = resampler_process_pcm(
                        &rs,
                        pRaw,
                        cbCur,
                        dec->output_is_float,
                        dec->dec_ch,
                        dec->dec_rate,
                        out_sr,
                        &to_push,
                        &to_push_len
                    );
                    IMFMediaBuffer_Unlock(pBuf);
                    if (release_buf) IMFMediaBuffer_Release(pBuf);
                    if (owns_release) IMFSample_Release(pOut);

                    if (!ok_pcm || !to_push || to_push_len == 0) {
                        continue;
                    }

                    if (need_anchor_ts && !is_eof) {
                        uint64_t dur_ms = __atomic_load_n(&g_audio.duration_ms, __ATOMIC_RELAXED);
                        uint64_t anchor_ms = (dur_ms > 0 && pts_ms > dur_ms) ? dur_ms : pts_ms;
                        uint64_t anchor_frames = (anchor_ms / 1000ULL) * (uint64_t)out_sr
                            + ((anchor_ms % 1000ULL) * (uint64_t)out_sr) / 1000ULL;
                        __atomic_store_n(&g_audio.played_frames_at_output, anchor_frames, __ATOMIC_SEQ_CST);
                        __atomic_store_n(&g_audio.position_ms, anchor_ms, __ATOMIC_SEQ_CST);
                        need_anchor_ts = 0;
                    }

                    int did_seek = 0;
                    size_t written = 0;
                    while (written < to_push_len) {
                        AudioCmd *c2 = cmd_queue_try_pop();
                        if (c2) {
                            if (c2->kind == AUDIO_CMD_SEEK) {
                                double target = c2->seek_secs;
                                audio_cmd_free(c2);
                                if (webm_apply_seek(dm, dec, &rs, cancel_ref, out_sr, target, &started_output, &need_anchor_ts, &discard_until_ms, &preroll_budget, is_eof)) {
                                    did_seek = 1;
                                }
                                break;
                            } else {
                                next_cmd = c2;
                                goto done_webm;
                            }
                        }

                        if (track_cancel_is_set(cancel_ref) ||
                            __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_RELAXED) != 0 ||
                            generation != __atomic_load_n(&g_audio.track_generation, __ATOMIC_RELAXED)) {
                            goto done_webm;
                        }

                        size_t pushed = ring_push(&g_audio.ring, to_push + written, to_push_len - written);
                        written += pushed;
                        size_t occ = ring_occupied(&g_audio.ring);
                        if (!started_output && occ >= prebuffer_samples) {
                            started_output = 1;
                            audio_set_buffering(0);
                            audio_signal_render_wake();
                        } else if (started_output &&
                                   __atomic_load_n(&g_audio.buffering, __ATOMIC_ACQUIRE) != 0 &&
                                   occ >= rebuffer_samples) {
                            audio_set_buffering(0);
                            audio_signal_render_wake();
                        }
                        if (written < to_push_len) {
                            audio_wait_ring_space(cancel_ref, 500);
                        }
                    }
                    if (did_seek) {
                        sought_during_drain = 1;
                        break;
                    }
                } else {
                    if (release_buf) IMFMediaBuffer_Release(pBuf);
                    if (owns_release) IMFSample_Release(pOut);
                }
            } else if (owns_release) {
                IMFSample_Release(pOut);
            }
        }

        if (sought_during_drain) {
            continue;
        }

        if (is_eof) {
            __atomic_store_n(&g_audio.track_eof_reached, 1, __ATOMIC_SEQ_CST);
            audio_set_buffering(0);
            audio_signal_render_wake();
            int did_seek = 0;
            while (ring_occupied(&g_audio.ring) > 256) {
                AudioCmd *c2 = cmd_queue_try_pop();
                if (c2) {
                    if (c2->kind == AUDIO_CMD_SEEK) {
                        double target = c2->seek_secs;
                        audio_cmd_free(c2);
                        if (webm_apply_seek(dm, dec, &rs, cancel_ref, out_sr, target, &started_output, &need_anchor_ts, &discard_until_ms, &preroll_budget, 1)) {
                            did_seek = 1;
                            break;
                        }
                        continue;
                    } else {
                        next_cmd = c2;
                        goto done_webm;
                    }
                }
                if (track_cancel_is_set(cancel_ref) ||
                    __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_RELAXED) != 0 ||
                    generation != __atomic_load_n(&g_audio.track_generation, __ATOMIC_RELAXED)) {
                    goto done_webm;
                }
                HANDLE w[2] = { g_audio.ring_space_ev, g_audio.shutdown_ev };
                if (g_audio.ring_space_ev && g_audio.shutdown_ev) {
                    WaitForMultipleObjects(2, w, FALSE, 25);
                } else {
                    Sleep(15);
                }
            }
            if (did_seek) {
                continue;
            }
            AcquireSRWLockShared(&g_audio.cancel_lock);
            if (!track_cancel_is_set(cancel_ref) &&
                generation == __atomic_load_n(&g_audio.track_generation, __ATOMIC_SEQ_CST)) {
                __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
                __atomic_store_n(&g_audio.finished_generation, generation, __ATOMIC_SEQ_CST);
                ytm_os_wake_ui();
            }
            ReleaseSRWLockShared(&g_audio.cancel_lock);
            break;
        }
    }

done_webm:
    resampler_free(&rs);
    return next_cmd;
}

// ============================================================================
// DASH fMP4 AAC Track Decoder Loop (BUG 3)
// ============================================================================

static int fmp4_apply_seek(
    Fmp4Demux *dm,
    AacMftDecoder *dec,
    ResamplerState *rs,
    const TrackCancel *cancel_ref,
    uint32_t out_sr,
    double seek_secs,
    int *started_output,
    int after_eos
) {
    double target = audio_clamp_secs(seek_secs);
    if (!fmp4_seek_secs(dm, target)) {
        return 0;
    }
    IMFTransform_ProcessMessage(dec->mft, MFT_MESSAGE_COMMAND_FLUSH, 0);
    if (after_eos) {
        IMFTransform_ProcessMessage(dec->mft, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    }
    resampler_reset(rs);
    audio_set_buffering(1);
    flush_ring_and_wait(cancel_ref);
    *started_output = 0;
    uint64_t target_frames = (uint64_t)(target * (double)out_sr);
    uint64_t target_ms = (uint64_t)(target * 1000.0);
    uint64_t dur_ms = __atomic_load_n(&g_audio.duration_ms, __ATOMIC_RELAXED);
    if (dur_ms > 0 && target_ms > dur_ms) {
        target_ms = dur_ms;
    }
    __atomic_store_n(&g_audio.played_frames_at_output, target_frames, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.position_ms, target_ms, __ATOMIC_SEQ_CST);
    audio_signal_render_wake();
    return 1;
}

static AudioCmd *decode_track_fmp4_aac(
    AudioCmd *load_cmd,
    ChunkedStream *cs,
    Fmp4Demux *dm,
    TrackCancel *cancel_ref
) {
    uint64_t generation = load_cmd->generation;
    uint32_t out_sr = __atomic_load_n(&g_audio.output_sample_rate, __ATOMIC_ACQUIRE);
    if (out_sr == 0) out_sr = 48000;

    if (FAILED(ensure_mf_started())) {
        if (!track_cancel_is_set(cancel_ref)) {
            audio_set_error("Media Foundation MFStartup failed");
            audio_set_buffering(0);
            __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
        }
        return NULL;
    }

    AacMftDecoder dec;
    HRESULT hr = aac_mft_init(&dec, dm);
    if (FAILED(hr)) {
        if (!track_cancel_is_set(cancel_ref)) {
            char msg[160];
            snprintf(msg, sizeof(msg), "AAC MFT decoder init failed (0x%08lX)", (unsigned long)hr);
            audio_set_error(msg);
            audio_set_buffering(0);
            __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
        }
        return NULL;
    }

    if (load_cmd->duration_secs <= 0.0) {
        double dur_s = audio_clamp_secs(fmp4_duration_secs(dm));
        if (dur_s > 0.0) {
            __atomic_store_n(&g_audio.duration_ms, (uint64_t)(dur_s * 1000.0), __ATOMIC_SEQ_CST);
        }
    }

    {
        uint32_t bitrate = load_cmd->bitrate ? load_cmd->bitrate : dm->avg_bitrate;
        uint32_t kbps = bitrate / 1000u;
        uint32_t rate = dec.dec_rate ? dec.dec_rate : dm->sample_rate;
        char label[128];
        if (cs->is_local_file) {
            snprintf(label, sizeof(label), "OFFLINE \xE2\x80\xA2 AAC \xE2\x80\xA2 %u kbps \xE2\x80\xA2 %.1fkHz", kbps, (double)rate / 1000.0);
        } else {
            snprintf(label, sizeof(label), "AAC \xE2\x80\xA2 %u kbps \xE2\x80\xA2 %.1fkHz", kbps, (double)rate / 1000.0);
        }
        audio_set_codec_label(label);
    }

    flush_ring_and_wait(cancel_ref);
    __atomic_store_n(&g_audio.played_frames_at_output, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.position_ms, 0, __ATOMIC_SEQ_CST);

    size_t prebuffer_samples = cs->is_local_file
        ? (((size_t)out_sr * 2u) / 5u)
        : (((size_t)out_sr * 2u * 3u) / 10u);
    size_t rebuffer_samples = ((size_t)out_sr * 2u * 5u) / 4u;
    int started_output = 0;

    ResamplerState rs;
    memset(&rs, 0, sizeof(rs));

    uint8_t *frame_buf = NULL;
    size_t frame_cap = 0;
    AudioCmd *next_cmd = NULL;

    for (;;) {
        AudioCmd *cmd = cmd_queue_try_pop();
        if (cmd) {
            if (cmd->kind == AUDIO_CMD_SEEK) {
                double target = cmd->seek_secs;
                audio_cmd_free(cmd);
                fmp4_apply_seek(dm, &dec, &rs, cancel_ref, out_sr, target, &started_output, 0);
                continue;
            } else {
                next_cmd = cmd;
                break;
            }
        }

        if (track_cancel_is_set(cancel_ref) ||
            __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_RELAXED) != 0 ||
            generation != __atomic_load_n(&g_audio.track_generation, __ATOMIC_RELAXED)) {
            break;
        }

        Fmp4Sample smp;
        int sr_res = fmp4_next_sample(dm, &smp);
        int is_eof = (sr_res == 0);
        if (sr_res < 0) {
            if (!track_cancel_is_set(cancel_ref)) {
                audio_set_error(cs->has_failed && cs->failed_err[0] ? cs->failed_err : "fMP4 stream read error");
                audio_set_buffering(0);
                __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
            }
            break;
        }

        if (is_eof) {
            IMFTransform_ProcessMessage(dec.mft, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            IMFTransform_ProcessMessage(dec.mft, MFT_MESSAGE_COMMAND_DRAIN, 0);
        } else {
            if (smp.size > frame_cap) {
                size_t nc = (size_t)smp.size + 1024;
                uint8_t *nb = (uint8_t *)realloc(frame_buf, nc);
                if (!nb) break;
                frame_buf = nb;
                frame_cap = nc;
            }
            if (!chunked_stream_read_exact(cs, smp.offset, frame_buf, smp.size)) {
                if (!track_cancel_is_set(cancel_ref)) {
                    audio_set_error(cs->has_failed && cs->failed_err[0] ? cs->failed_err : "AAC audio chunk read error");
                    audio_set_buffering(0);
                    __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
                }
                break;
            }
            LONGLONG ts_100ns = (LONGLONG)((smp.pts * 10000000ULL) / (dm->mdhd_timescale ? dm->mdhd_timescale : 44100ULL));
            LONGLONG dur_100ns = (LONGLONG)(((uint64_t)smp.duration * 10000000ULL) / (dm->mdhd_timescale ? dm->mdhd_timescale : 44100ULL));
            hr = aac_mft_process_input(&dec, frame_buf, smp.size, ts_100ns, dur_100ns);
            if (FAILED(hr) && hr != MF_E_NOTACCEPTING) {
                // Skip corrupted frame and continue
                continue;
            }
        }

        // Drain all available decoded PCM output samples from the MFT
        int sought_during_drain = 0;
        for (;;) {
            IMFSample *pOut = NULL;
            hr = aac_mft_pull_output(&dec, &pOut);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                break;
            }
            if (FAILED(hr) || !pOut) {
                break;
            }

            IMFMediaBuffer *pBuf = NULL;
            if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(pOut, &pBuf)) && pBuf) {
                BYTE *pRaw = NULL;
                DWORD cbCur = 0;
                if (SUCCEEDED(IMFMediaBuffer_Lock(pBuf, &pRaw, NULL, &cbCur))) {
                    const float *to_push = NULL;
                    size_t to_push_len = 0;
                    int ok_pcm = resampler_process_pcm(
                        &rs,
                        pRaw,
                        cbCur,
                        dec.output_is_float,
                        dec.dec_ch,
                        dec.dec_rate,
                        out_sr,
                        &to_push,
                        &to_push_len
                    );
                    IMFMediaBuffer_Unlock(pBuf);
                    IMFMediaBuffer_Release(pBuf);
                    IMFSample_Release(pOut);

                    if (!ok_pcm || !to_push || to_push_len == 0) {
                        continue;
                    }

                    int did_seek = 0;
                    size_t written = 0;
                    while (written < to_push_len) {
                        AudioCmd *c2 = cmd_queue_try_pop();
                        if (c2) {
                            if (c2->kind == AUDIO_CMD_SEEK) {
                                double target = c2->seek_secs;
                                audio_cmd_free(c2);
                                if (fmp4_apply_seek(dm, &dec, &rs, cancel_ref, out_sr, target, &started_output, is_eof)) {
                                    did_seek = 1;
                                }
                                break;
                            } else {
                                next_cmd = c2;
                                goto done_fmp4;
                            }
                        }

                        if (track_cancel_is_set(cancel_ref) ||
                            __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_RELAXED) != 0 ||
                            generation != __atomic_load_n(&g_audio.track_generation, __ATOMIC_RELAXED)) {
                            goto done_fmp4;
                        }

                        size_t pushed = ring_push(&g_audio.ring, to_push + written, to_push_len - written);
                        written += pushed;
                        size_t occ = ring_occupied(&g_audio.ring);
                        if (!started_output && occ >= prebuffer_samples) {
                            started_output = 1;
                            audio_set_buffering(0);
                            audio_signal_render_wake();
                        } else if (started_output &&
                                   __atomic_load_n(&g_audio.buffering, __ATOMIC_ACQUIRE) != 0 &&
                                   occ >= rebuffer_samples) {
                            audio_set_buffering(0);
                            audio_signal_render_wake();
                        }
                        if (written < to_push_len) {
                            audio_wait_ring_space(cancel_ref, 500);
                        }
                    }
                    if (did_seek) {
                        sought_during_drain = 1;
                        break;
                    }
                } else {
                    IMFMediaBuffer_Release(pBuf);
                    IMFSample_Release(pOut);
                }
            } else {
                IMFSample_Release(pOut);
            }
        }

        if (sought_during_drain) {
            continue;
        }

        if (is_eof) {
            __atomic_store_n(&g_audio.track_eof_reached, 1, __ATOMIC_SEQ_CST);
            audio_set_buffering(0);
            audio_signal_render_wake();
            int did_seek = 0;
            while (ring_occupied(&g_audio.ring) > 256) {
                AudioCmd *c2 = cmd_queue_try_pop();
                if (c2) {
                    if (c2->kind == AUDIO_CMD_SEEK) {
                        double target = c2->seek_secs;
                        audio_cmd_free(c2);
                        if (fmp4_apply_seek(dm, &dec, &rs, cancel_ref, out_sr, target, &started_output, 1)) {
                            did_seek = 1;
                            break;
                        }
                        continue;
                    } else {
                        next_cmd = c2;
                        goto done_fmp4;
                    }
                }
                if (track_cancel_is_set(cancel_ref) ||
                    __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_RELAXED) != 0 ||
                    generation != __atomic_load_n(&g_audio.track_generation, __ATOMIC_RELAXED)) {
                    goto done_fmp4;
                }
                if (g_audio.ring_space_ev && g_audio.shutdown_ev) {
                    HANDLE w[2] = { g_audio.ring_space_ev, g_audio.shutdown_ev };
                    WaitForMultipleObjects(2, w, FALSE, 25);
                } else {
                    Sleep(15);
                }
            }
            if (did_seek) {
                continue;
            }
            AcquireSRWLockShared(&g_audio.cancel_lock);
            if (!track_cancel_is_set(cancel_ref) &&
                generation == __atomic_load_n(&g_audio.track_generation, __ATOMIC_SEQ_CST)) {
                __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
                __atomic_store_n(&g_audio.finished_generation, generation, __ATOMIC_SEQ_CST);
                ytm_os_wake_ui();
            }
            ReleaseSRWLockShared(&g_audio.cancel_lock);
            break;
        }
    }

done_fmp4:
    free(frame_buf);
    resampler_free(&rs);
    aac_mft_close(&dec);
    return next_cmd;
}

// ============================================================================
// Media Foundation SourceReader Decoder Loop (WebM/Opus & Non-Fragmented MP4)
// ============================================================================

static HRESULT configure_reader_float_output(
    IMFSourceReader *pReader,
    uint32_t preferred_sr,
    uint32_t *out_dec_sr,
    uint32_t *out_dec_ch
) {
    IMFMediaType *pOut = NULL;
    HRESULT hr = MFCreateMediaType(&pOut);
    if (FAILED(hr)) return hr;

    IMFMediaType_SetGUID(pOut, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(pOut, &MF_MT_SUBTYPE, &MFAudioFormat_Float);
    IMFMediaType_SetUINT32(pOut, &MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
    IMFMediaType_SetUINT32(pOut, &MF_MT_AUDIO_NUM_CHANNELS, 2);
    IMFMediaType_SetUINT32(pOut, &MF_MT_AUDIO_SAMPLES_PER_SECOND, preferred_sr);

    hr = IMFSourceReader_SetCurrentMediaType(pReader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, pOut);
    IMFMediaType_Release(pOut);

    if (FAILED(hr)) {
        pOut = NULL;
        hr = MFCreateMediaType(&pOut);
        if (FAILED(hr)) return hr;
        IMFMediaType_SetGUID(pOut, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
        IMFMediaType_SetGUID(pOut, &MF_MT_SUBTYPE, &MFAudioFormat_Float);
        hr = IMFSourceReader_SetCurrentMediaType(pReader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, pOut);
        IMFMediaType_Release(pOut);
        if (FAILED(hr)) return hr;
    }

    IMFMediaType *pCur = NULL;
    hr = IMFSourceReader_GetCurrentMediaType(pReader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &pCur);
    if (SUCCEEDED(hr) && pCur) {
        UINT32 sr = preferred_sr;
        UINT32 ch = 2;
        IMFMediaType_GetUINT32(pCur, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
        IMFMediaType_GetUINT32(pCur, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
        if (out_dec_sr) *out_dec_sr = sr > 0 ? sr : preferred_sr;
        if (out_dec_ch) *out_dec_ch = ch > 0 ? ch : 2;
        IMFMediaType_Release(pCur);
    }
    return S_OK;
}

static int hint_is_m4a(const char *hint) {
    if (!hint) return 0;
    return _stricmp(hint, "m4a") == 0 || _stricmp(hint, "mp4") == 0 || _stricmp(hint, "aac") == 0;
}

static int hint_is_webm(const char *hint) {
    if (!hint) return 0;
    return _stricmp(hint, "webm") == 0 || _stricmp(hint, "opus") == 0 || _stricmp(hint, "mkv") == 0;
}

static int mf_reader_apply_seek(
    IMFSourceReader *pReader,
    ResamplerState *rs,
    const TrackCancel *cancel_ref,
    uint32_t out_sr,
    double seek_secs,
    int *started_output,
    int *need_anchor_ts
) {
    double target = audio_clamp_secs(seek_secs);
    PROPVARIANT var_pos;
    PropVariantInit(&var_pos);
    var_pos.vt = VT_I8;
    var_pos.hVal.QuadPart = (LONGLONG)(target * 10000000.0);
    HRESULT hr = IMFSourceReader_SetCurrentPosition(pReader, &GUID_NULL, &var_pos);
    PropVariantClear(&var_pos);
    if (FAILED(hr)) {
        return 0;
    }
    resampler_reset(rs);
    audio_set_buffering(1);
    flush_ring_and_wait(cancel_ref);
    *started_output = 0;
    *need_anchor_ts = 1;
    uint64_t target_frames = (uint64_t)(target * (double)out_sr);
    uint64_t target_ms = (uint64_t)(target * 1000.0);
    uint64_t dur_ms = __atomic_load_n(&g_audio.duration_ms, __ATOMIC_RELAXED);
    if (dur_ms > 0 && target_ms > dur_ms) {
        target_ms = dur_ms;
    }
    __atomic_store_n(&g_audio.played_frames_at_output, target_frames, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.position_ms, target_ms, __ATOMIC_SEQ_CST);
    audio_signal_render_wake();
    return 1;
}

static AudioCmd *decode_track(AudioCmd *load_cmd, TrackCancel *cancel_ref) {
    uint64_t generation = load_cmd->generation;

    // Ensure render thread finished discovering the WASAPI mix sample rate (0ms once initialized)
    if (g_audio.render_ready_event) {
        HANDLE w[2] = { g_audio.render_ready_event, g_audio.shutdown_ev };
        if (g_audio.shutdown_ev) {
            WaitForMultipleObjects(2, w, FALSE, 2000);
        } else {
            WaitForSingleObject(g_audio.render_ready_event, 2000);
        }
    }
    if (track_cancel_is_set(cancel_ref) ||
        __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_ACQUIRE) != 0) {
        return NULL;
    }

    uint32_t out_sr = __atomic_load_n(&g_audio.output_sample_rate, __ATOMIC_ACQUIRE);
    if (out_sr == 0) out_sr = 48000;

    char err_buf[256] = {0};
    ChunkedStream *cs = chunked_stream_open(
        load_cmd->url,
        load_cmd->ua,
        load_cmd->content_length,
        cancel_ref,
        err_buf,
        sizeof(err_buf)
    );
    if (!cs) {
        if (!track_cancel_is_set(cancel_ref)) {
            char msg[320];
            snprintf(msg, sizeof(msg), "Stream open error: %s", err_buf);
            audio_set_error(msg);
            audio_set_buffering(0);
            __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
        }
        return NULL;
    }

    // P0 #1: Direct EBML/WebM demuxer + Direct CLSID_MSOpusDecoder MFT (zero IMFSourceReader / RTWorkQ!)
    {
        int try_webm = hint_is_webm(load_cmd->codec_hint);
        if (!try_webm && cs->chunks && cs->chunks[0] && cs->chunk_lens[0] >= 4) {
            if (cs->chunks[0][0] == 0x1Au && cs->chunks[0][1] == 0x45u &&
                cs->chunks[0][2] == 0xDFu && cs->chunks[0][3] == 0xA3u) {
                try_webm = 1;
            }
        }
        if (try_webm) {
            WebmDemux wdm;
            if (webm_open(cs, &wdm)) {
                OpusMftDecoder odec;
                if (SUCCEEDED(opus_mft_init(&odec, &wdm))) {
                    AudioCmd *next_cmd = decode_track_webm_opus(load_cmd, cs, &wdm, &odec, cancel_ref);
                    opus_mft_close(&odec);
                    webm_close(&wdm);
                    chunked_stream_release(cs);
                    return next_cmd;
                }
                webm_close(&wdm);
            }
        }
    }

    // BUG 3: Prefer self-contained DASH fMP4 demuxer + MF AAC MFT for fragmented MP4/AAC streams
    if (hint_is_m4a(load_cmd->codec_hint)) {
        Fmp4Demux dm;
        if (fmp4_open(cs, &dm)) {
            AudioCmd *next_cmd = decode_track_fmp4_aac(load_cmd, cs, &dm, cancel_ref);
            fmp4_close(&dm);
            chunked_stream_release(cs);
            return next_cmd;
        }
    }

    // Lazy MFStartup ONLY for non-Opus / non-fMP4 IMFSourceReader fallback
    if (FAILED(ensure_mf_started())) {
        chunked_stream_release(cs);
        if (!track_cancel_is_set(cancel_ref)) {
            audio_set_error("Media Foundation MFStartup failed");
            audio_set_buffering(0);
            __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
        }
        return NULL;
    }

    IMFByteStream *pByteStream = ytm_byte_stream_create(cs, load_cmd->codec_hint);
    if (!pByteStream) {
        chunked_stream_release(cs);
        if (!track_cancel_is_set(cancel_ref)) {
            audio_set_error("Failed to create IMFByteStream");
            audio_set_buffering(0);
            __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
        }
        return NULL;
    }

    IMFAttributes *pReaderAttrs = NULL;
    MFCreateAttributes(&pReaderAttrs, 1);
    if (pReaderAttrs) {
        IMFAttributes_SetUINT32(pReaderAttrs, &MF_READWRITE_DISABLE_CONVERTERS, FALSE);
    }

    IMFSourceReader *pReader = NULL;
    HRESULT hr = MFCreateSourceReaderFromByteStream(pByteStream, pReaderAttrs, &pReader);
    if (pReaderAttrs) IMFAttributes_Release(pReaderAttrs);
    if (FAILED(hr) || !pReader) {
        IMFByteStream_Close(pByteStream);
        IMFByteStream_Release(pByteStream);
        chunked_stream_release(cs);
        if (!track_cancel_is_set(cancel_ref)) {
            char msg[160];
            snprintf(msg, sizeof(msg), "Media Foundation container probe failed (0x%08lX)", (unsigned long)hr);
            audio_set_error(msg);
            __atomic_store_n(&g_audio.buffering, 0, __ATOMIC_SEQ_CST);
            __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
        }
        return NULL;
    }

    IMFSourceReader_SetStreamSelection(pReader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    IMFSourceReader_SetStreamSelection(pReader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);

    uint32_t src_rate = (load_cmd->codec_hint && _stricmp(load_cmd->codec_hint, "webm") == 0) ? 48000 : 44100;
    uint32_t bitrate = load_cmd->bitrate;
    {
        IMFMediaType *pNative = NULL;
        if (SUCCEEDED(IMFSourceReader_GetNativeMediaType(pReader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &pNative)) && pNative) {
            UINT32 nsr = 0;
            if (SUCCEEDED(IMFMediaType_GetUINT32(pNative, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &nsr)) && nsr > 0) {
                src_rate = nsr;
            }
            if (bitrate == 0) {
                UINT32 avg_bps = 0;
                if (SUCCEEDED(IMFMediaType_GetUINT32(pNative, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &avg_bps)) && avg_bps > 0) {
                    bitrate = avg_bps * 8;
                }
            }
            IMFMediaType_Release(pNative);
        }

        if (load_cmd->duration_secs <= 0.0) {
            PROPVARIANT var_dur;
            PropVariantInit(&var_dur);
            if (SUCCEEDED(IMFSourceReader_GetPresentationAttribute(
                    pReader, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &var_dur
                ))) {
                if (var_dur.vt == VT_UI8 && var_dur.uhVal.QuadPart > 0) {
                    uint64_t ms = var_dur.uhVal.QuadPart / 10000ULL;
                    __atomic_store_n(&g_audio.duration_ms, ms, __ATOMIC_SEQ_CST);
                } else if (var_dur.vt == VT_I8 && var_dur.hVal.QuadPart > 0) {
                    uint64_t ms = (uint64_t)var_dur.hVal.QuadPart / 10000ULL;
                    __atomic_store_n(&g_audio.duration_ms, ms, __ATOMIC_SEQ_CST);
                }
                PropVariantClear(&var_dur);
            }
        }
    }

    uint32_t dec_rate = out_sr;
    uint32_t dec_ch = 2;
    hr = configure_reader_float_output(pReader, out_sr, &dec_rate, &dec_ch);
    if (FAILED(hr)) {
        IMFSourceReader_Release(pReader);
        IMFByteStream_Close(pByteStream);
        IMFByteStream_Release(pByteStream);
        chunked_stream_release(cs);
        if (!track_cancel_is_set(cancel_ref)) {
            char msg[160];
            snprintf(msg, sizeof(msg), "Media Foundation decoder init failed (0x%08lX)", (unsigned long)hr);
            audio_set_error(msg);
            __atomic_store_n(&g_audio.buffering, 0, __ATOMIC_SEQ_CST);
            __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
        }
        return NULL;
    }

    {
        uint32_t kbps = bitrate / 1000u;
        char label[128];
        int is_webm = (load_cmd->codec_hint && _stricmp(load_cmd->codec_hint, "webm") == 0);
        if (is_webm) {
            snprintf(label, sizeof(label), "%sOPUS \xE2\x80\xA2 %u kbps \xE2\x80\xA2 %ukHz", cs->is_local_file ? "OFFLINE \xE2\x80\xA2 " : "", kbps, src_rate / 1000u);
        } else {
            snprintf(label, sizeof(label), "%sAAC \xE2\x80\xA2 %u kbps \xE2\x80\xA2 %.1fkHz", cs->is_local_file ? "OFFLINE \xE2\x80\xA2 " : "", kbps, (double)src_rate / 1000.0);
        }
        audio_set_codec_label(label);
    }

    flush_ring_and_wait(cancel_ref);
    __atomic_store_n(&g_audio.played_frames_at_output, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.position_ms, 0, __ATOMIC_SEQ_CST);

    size_t prebuffer_samples = cs->is_local_file
        ? (((size_t)out_sr * 2u) / 5u)
        : (((size_t)out_sr * 2u * 3u) / 10u);
    size_t rebuffer_samples = ((size_t)out_sr * 2u * 5u) / 4u;
    int started_output = 0;
    int need_anchor_ts = 0;

    ResamplerState rs;
    memset(&rs, 0, sizeof(rs));

    AudioCmd *next_cmd = NULL;

    for (;;) {
        AudioCmd *cmd = cmd_queue_try_pop();
        if (cmd) {
            if (cmd->kind == AUDIO_CMD_SEEK) {
                double target = cmd->seek_secs;
                audio_cmd_free(cmd);
                mf_reader_apply_seek(pReader, &rs, cancel_ref, out_sr, target, &started_output, &need_anchor_ts);
                continue;
            } else {
                next_cmd = cmd;
                break;
            }
        }

        if (track_cancel_is_set(cancel_ref) ||
            __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_RELAXED) != 0 ||
            generation != __atomic_load_n(&g_audio.track_generation, __ATOMIC_RELAXED)) {
            break;
        }

        DWORD stream_idx = 0;
        DWORD flags = 0;
        LONGLONG timestamp = 0;
        IMFSample *pSample = NULL;
        hr = IMFSourceReader_ReadSample(
            pReader,
            (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM,
            0,
            &stream_idx,
            &flags,
            &timestamp,
            &pSample
        );

        if (FAILED(hr)) {
            if (pSample) IMFSample_Release(pSample);
            if (!track_cancel_is_set(cancel_ref)) {
                char msg[160];
                snprintf(msg, sizeof(msg), "Stream decode error (0x%08lX)", (unsigned long)hr);
                audio_set_error(msg);
            }
            break;
        }

        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            IMFMediaType *pCur = NULL;
            if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(pReader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &pCur)) && pCur) {
                UINT32 sr = dec_rate, ch = dec_ch;
                IMFMediaType_GetUINT32(pCur, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
                IMFMediaType_GetUINT32(pCur, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
                if (sr > 0) dec_rate = sr;
                if (ch > 0) dec_ch = ch;
                IMFMediaType_Release(pCur);
            }
        }

        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (pSample) IMFSample_Release(pSample);
            __atomic_store_n(&g_audio.track_eof_reached, 1, __ATOMIC_SEQ_CST);
            audio_set_buffering(0);
            audio_signal_render_wake();
            int did_seek = 0;
            while (ring_occupied(&g_audio.ring) > 256) {
                AudioCmd *c2 = cmd_queue_try_pop();
                if (c2) {
                    if (c2->kind == AUDIO_CMD_SEEK) {
                        double target = c2->seek_secs;
                        audio_cmd_free(c2);
                        if (mf_reader_apply_seek(pReader, &rs, cancel_ref, out_sr, target, &started_output, &need_anchor_ts)) {
                            did_seek = 1;
                            break;
                        }
                        continue;
                    } else {
                        next_cmd = c2;
                        goto done_track;
                    }
                }
                if (track_cancel_is_set(cancel_ref) ||
                    __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_RELAXED) != 0 ||
                    generation != __atomic_load_n(&g_audio.track_generation, __ATOMIC_RELAXED)) {
                    goto done_track;
                }
                if (g_audio.ring_space_ev && g_audio.shutdown_ev) {
                    HANDLE w[2] = { g_audio.ring_space_ev, g_audio.shutdown_ev };
                    WaitForMultipleObjects(2, w, FALSE, 25);
                } else {
                    Sleep(15);
                }
            }
            if (did_seek) {
                continue;
            }
            AcquireSRWLockShared(&g_audio.cancel_lock);
            if (!track_cancel_is_set(cancel_ref) &&
                generation == __atomic_load_n(&g_audio.track_generation, __ATOMIC_SEQ_CST)) {
                __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
                __atomic_store_n(&g_audio.finished_generation, generation, __ATOMIC_SEQ_CST);
                ytm_os_wake_ui();
            }
            ReleaseSRWLockShared(&g_audio.cancel_lock);
            break;
        }

        if (!pSample) {
            continue;
        }

        IMFMediaBuffer *pBuf = NULL;
        hr = IMFSample_ConvertToContiguousBuffer(pSample, &pBuf);
        IMFSample_Release(pSample);
        if (FAILED(hr) || !pBuf) {
            continue;
        }

        BYTE *pRaw = NULL;
        DWORD cbCur = 0;
        hr = IMFMediaBuffer_Lock(pBuf, &pRaw, NULL, &cbCur);
        if (FAILED(hr) || !pRaw || cbCur < sizeof(float)) {
            if (SUCCEEDED(hr)) IMFMediaBuffer_Unlock(pBuf);
            IMFMediaBuffer_Release(pBuf);
            continue;
        }

        const float *to_push = NULL;
        size_t to_push_len = 0;
        int ok_pcm = resampler_process_pcm(
            &rs, pRaw, cbCur, 1, dec_ch, dec_rate, out_sr, &to_push, &to_push_len
        );
        IMFMediaBuffer_Unlock(pBuf);
        IMFMediaBuffer_Release(pBuf);

        if (!ok_pcm || !to_push || to_push_len == 0) {
            continue;
        }

        if (need_anchor_ts && timestamp >= 0) {
            uint64_t ts_u = (uint64_t)timestamp;
            uint64_t anchor_frames = (ts_u / 10000000ULL) * (uint64_t)out_sr
                + ((ts_u % 10000000ULL) * (uint64_t)out_sr) / 10000000ULL;
            uint64_t anchor_ms = ts_u / 10000ULL;
            uint64_t dur_ms = __atomic_load_n(&g_audio.duration_ms, __ATOMIC_RELAXED);
            if (dur_ms > 0 && anchor_ms > dur_ms) {
                anchor_ms = dur_ms;
            }
            __atomic_store_n(&g_audio.played_frames_at_output, anchor_frames, __ATOMIC_SEQ_CST);
            __atomic_store_n(&g_audio.position_ms, anchor_ms, __ATOMIC_SEQ_CST);
            need_anchor_ts = 0;
        }

        size_t written = 0;
        while (written < to_push_len) {
            AudioCmd *c2 = cmd_queue_try_pop();
            if (c2) {
                if (c2->kind == AUDIO_CMD_SEEK) {
                    double target = c2->seek_secs;
                    audio_cmd_free(c2);
                    mf_reader_apply_seek(pReader, &rs, cancel_ref, out_sr, target, &started_output, &need_anchor_ts);
                    break;
                } else {
                    next_cmd = c2;
                    goto done_track;
                }
            }

            if (track_cancel_is_set(cancel_ref) ||
                __atomic_load_n(&g_audio.shutdown_flag, __ATOMIC_RELAXED) != 0 ||
                generation != __atomic_load_n(&g_audio.track_generation, __ATOMIC_RELAXED)) {
                goto done_track;
            }

            size_t pushed = ring_push(&g_audio.ring, to_push + written, to_push_len - written);
            written += pushed;
            size_t occ = ring_occupied(&g_audio.ring);
            if (!started_output && occ >= prebuffer_samples) {
                started_output = 1;
                audio_set_buffering(0);
                audio_signal_render_wake();
            } else if (started_output &&
                       __atomic_load_n(&g_audio.buffering, __ATOMIC_ACQUIRE) != 0 &&
                       occ >= rebuffer_samples) {
                audio_set_buffering(0);
                audio_signal_render_wake();
            }
            if (written < to_push_len) {
                audio_wait_ring_space(cancel_ref, 500);
            }
        }
    }

done_track:
    resampler_free(&rs);
    IMFSourceReader_Release(pReader);
    IMFByteStream_Close(pByteStream);
    IMFByteStream_Release(pByteStream);
    chunked_stream_release(cs);
    return next_cmd;
}

static DWORD WINAPI audio_decoder_thread_proc(LPVOID param) {
    (void)param;
    HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);

    for (;;) {
        AudioCmd *pending = cmd_queue_pop_blocking();
        if (!pending) {
            goto exit_thread;
        }
        while (pending) {
            AudioCmd *cmd = pending;
            pending = NULL;

            if (cmd->kind == AUDIO_CMD_SHUTDOWN) {
                audio_cmd_free(cmd);
                goto exit_thread;
            }
            if (cmd->kind == AUDIO_CMD_STOP) {
                __atomic_store_n(&g_audio.buffering, 0, __ATOMIC_SEQ_CST);
                audio_cmd_free(cmd);
                continue;
            }
            if (cmd->kind == AUDIO_CMD_SEEK) {
                audio_cmd_free(cmd);
                continue;
            }
            if (cmd->kind == AUDIO_CMD_LOAD) {
                AudioCmd *active = cmd;
                AudioCmd *pending_seek = NULL;
                int cancelled = 0;
                for (;;) {
                    AudioCmd *newer = cmd_queue_try_pop();
                    if (!newer) break;
                    if (newer->kind == AUDIO_CMD_SHUTDOWN) {
                        audio_cmd_free(active);
                        audio_cmd_free(pending_seek);
                        audio_cmd_free(newer);
                        goto exit_thread;
                    } else if (newer->kind == AUDIO_CMD_LOAD) {
                        audio_cmd_free(active);
                        audio_cmd_free(pending_seek);
                        pending_seek = NULL;
                        active = newer;
                        cancelled = 0;
                    } else if (newer->kind == AUDIO_CMD_STOP) {
                        audio_cmd_free(pending_seek);
                        pending_seek = NULL;
                        audio_cmd_free(newer);
                        cancelled = 1;
                    } else if (newer->kind == AUDIO_CMD_SEEK) {
                        if (!cancelled) {
                            audio_cmd_free(pending_seek);
                            pending_seek = newer;
                        } else {
                            audio_cmd_free(newer);
                        }
                    } else {
                        audio_cmd_free(newer);
                    }
                }

                if (cancelled || active->generation != __atomic_load_n(&g_audio.track_generation, __ATOMIC_SEQ_CST)) {
                    audio_cmd_free(pending_seek);
                    audio_cmd_free(active);
                    continue;
                }

                if (pending_seek) {
                    cmd_queue_push_front(pending_seek);
                    pending_seek = NULL;
                }

                AcquireSRWLockShared(&g_audio.cancel_lock);
                TrackCancel *cancel_ref = track_cancel_addref(g_audio.current_cancel);
                ReleaseSRWLockShared(&g_audio.cancel_lock);

                pending = decode_track(active, cancel_ref);

                track_cancel_release(cancel_ref);
                audio_cmd_free(active);
            }
        }
    }

exit_thread:
    if (SUCCEEDED(co_hr)) CoUninitialize();
    return 0;
}

// ============================================================================
// Exported FFI API
// ============================================================================

int32_t ytm_audio_init(void) {
    AcquireSRWLockExclusive(&g_audio.init_lock);
    if (audio_is_initialized()) {
        ReleaseSRWLockExclusive(&g_audio.init_lock);
        return 0;
    }

    // Do NOT call MFStartup eagerly here: direct WebM+Opus playback uses CLSID_MSOpusDecoder
    // without MFStartup/RTWorkQ, and AAC/fallback paths start MF lazily on demand!
    g_audio.ring.data = (float *)calloc(YTM_RING_CAP, sizeof(float));
    if (!g_audio.ring.data) {
        audio_set_error("Out of memory allocating audio ring buffer");
        ReleaseSRWLockExclusive(&g_audio.init_lock);
        return -2;
    }
    g_audio.ring.write_pos = 0;
    g_audio.ring.read_pos = 0;

    __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.buffering, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.flush_ring, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.fade_enabled, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.track_eof_reached, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.volume_bits, f32_to_bits(0.85f), __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.muted, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.peak_bits, f32_to_bits(0.0f), __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.buffered_ratio_bits, f32_to_bits(0.0f), __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.position_ms, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.duration_ms, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.track_generation, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.finished_generation, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.meta_gen, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.played_frames_at_output, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.output_sample_rate, 48000, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.shutdown_flag, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.render_paused, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.decoder_waiting_ring, 0, __ATOMIC_SEQ_CST);

    InitializeCriticalSection(&g_audio.cmd_cs);
    InitializeConditionVariable(&g_audio.cmd_cv);
    g_audio.cmd_head = NULL;
    g_audio.cmd_tail = NULL;
    g_audio.current_cancel = track_cancel_new();

    g_audio.render_ready_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_audio.render_wake_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_audio.shutdown_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_audio.ring_space_ev = CreateEventW(NULL, FALSE, FALSE, NULL);

    g_audio.render_thread = CreateThread(NULL, 0, audio_render_thread_proc, NULL, 0, NULL);
    if (!g_audio.render_thread) {
        if (g_audio.render_ready_event) { CloseHandle(g_audio.render_ready_event); g_audio.render_ready_event = NULL; }
        if (g_audio.render_wake_ev) { CloseHandle(g_audio.render_wake_ev); g_audio.render_wake_ev = NULL; }
        if (g_audio.shutdown_ev) { CloseHandle(g_audio.shutdown_ev); g_audio.shutdown_ev = NULL; }
        if (g_audio.ring_space_ev) { CloseHandle(g_audio.ring_space_ev); g_audio.ring_space_ev = NULL; }
        free(g_audio.ring.data);
        g_audio.ring.data = NULL;
        DeleteCriticalSection(&g_audio.cmd_cs);
        track_cancel_release(g_audio.current_cancel);
        g_audio.current_cancel = NULL;
        audio_set_error("Failed to spawn audio render thread");
        ReleaseSRWLockExclusive(&g_audio.init_lock);
        return -3;
    }

    // Async startup: do NOT block the main UI thread waiting 55ms for WASAPI open/init!
    // decode_track awaits render_ready_event right before decoding (0ms once WASAPI is ready).
    g_audio.decoder_thread = CreateThread(NULL, 0, audio_decoder_thread_proc, NULL, 0, NULL);
    if (!g_audio.decoder_thread) {
        __atomic_store_n(&g_audio.shutdown_flag, 1, __ATOMIC_SEQ_CST);
        if (g_audio.shutdown_ev) SetEvent(g_audio.shutdown_ev);
        if (g_audio.render_wake_ev) SetEvent(g_audio.render_wake_ev);
        DWORD ren_wait = WaitForSingleObject(g_audio.render_thread, 3000);
        CloseHandle(g_audio.render_thread);
        g_audio.render_thread = NULL;
        if (g_audio.render_ready_event) { CloseHandle(g_audio.render_ready_event); g_audio.render_ready_event = NULL; }
        if (g_audio.render_wake_ev) { CloseHandle(g_audio.render_wake_ev); g_audio.render_wake_ev = NULL; }
        if (g_audio.shutdown_ev) { CloseHandle(g_audio.shutdown_ev); g_audio.shutdown_ev = NULL; }
        if (g_audio.ring_space_ev) { CloseHandle(g_audio.ring_space_ev); g_audio.ring_space_ev = NULL; }
        if (ren_wait == WAIT_OBJECT_0) {
            free(g_audio.ring.data);
            g_audio.ring.data = NULL;
        }
        DeleteCriticalSection(&g_audio.cmd_cs);
        track_cancel_release(g_audio.current_cancel);
        g_audio.current_cancel = NULL;
        audio_set_error("Failed to spawn audio decoder thread");
        ReleaseSRWLockExclusive(&g_audio.init_lock);
        return -4;
    }

    __atomic_store_n(&g_audio.initialized, 1, __ATOMIC_RELEASE);
    audio_set_error(NULL);
    ReleaseSRWLockExclusive(&g_audio.init_lock);
    return 0;
}

void ytm_audio_shutdown(void) {
    AcquireSRWLockExclusive(&g_audio.init_lock);
    if (!audio_is_initialized()) {
        ReleaseSRWLockExclusive(&g_audio.init_lock);
        return;
    }

    __atomic_store_n(&g_audio.initialized, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.shutdown_flag, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.buffering, 0, __ATOMIC_SEQ_CST);

    // Signal shutdown & wake events IMMEDIATELY so both threads exit in <1ms!
    if (g_audio.shutdown_ev) SetEvent(g_audio.shutdown_ev);
    if (g_audio.render_wake_ev) SetEvent(g_audio.render_wake_ev);
    if (g_audio.ring_space_ev) SetEvent(g_audio.ring_space_ev);

    // Abort all in-flight WinHTTP requests immediately so decoder_thread unblocks right away
    AcquireSRWLockExclusive(&g_audio.cancel_lock);
    track_cancel_set(g_audio.current_cancel);
    ReleaseSRWLockExclusive(&g_audio.cancel_lock);

    AudioCmd *shut = (AudioCmd *)calloc(1, sizeof(AudioCmd));
    if (shut) {
        shut->kind = AUDIO_CMD_SHUTDOWN;
        cmd_queue_push(shut);
    }
    // Always wake cmd_cv unconditionally even if calloc failed (H2)
    EnterCriticalSection(&g_audio.cmd_cs);
    WakeAllConditionVariable(&g_audio.cmd_cv);
    LeaveCriticalSection(&g_audio.cmd_cs);

    DWORD dec_wait = WAIT_OBJECT_0;
    DWORD ren_wait = WAIT_OBJECT_0;

    if (g_audio.decoder_thread) {
        dec_wait = WaitForSingleObject(g_audio.decoder_thread, 5000);
        CloseHandle(g_audio.decoder_thread);
        g_audio.decoder_thread = NULL;
    }
    if (g_audio.render_thread) {
        ren_wait = WaitForSingleObject(g_audio.render_thread, 5000);
        CloseHandle(g_audio.render_thread);
        g_audio.render_thread = NULL;
    }
    if (dec_wait == WAIT_OBJECT_0 && ren_wait == WAIT_OBJECT_0) {
        if (g_audio.render_ready_event) { CloseHandle(g_audio.render_ready_event); g_audio.render_ready_event = NULL; }
        if (g_audio.render_wake_ev) { CloseHandle(g_audio.render_wake_ev); g_audio.render_wake_ev = NULL; }
        if (g_audio.shutdown_ev) { CloseHandle(g_audio.shutdown_ev); g_audio.shutdown_ev = NULL; }
        if (g_audio.ring_space_ev) { CloseHandle(g_audio.ring_space_ev); g_audio.ring_space_ev = NULL; }
    }

    // H2: Only destroy cmd_cs & free ring buffer if both worker threads cleanly exited
    if (dec_wait == WAIT_OBJECT_0) {
        AudioCmd *c;
        while ((c = cmd_queue_try_pop()) != NULL) {
            audio_cmd_free(c);
        }
        DeleteCriticalSection(&g_audio.cmd_cs);
    }

    AcquireSRWLockExclusive(&g_audio.cancel_lock);
    track_cancel_release(g_audio.current_cancel);
    g_audio.current_cancel = NULL;
    ReleaseSRWLockExclusive(&g_audio.cancel_lock);

    if (dec_wait == WAIT_OBJECT_0 && ren_wait == WAIT_OBJECT_0) {
        free(g_audio.ring.data);
        g_audio.ring.data = NULL;
    }

    ReleaseSRWLockExclusive(&g_audio.init_lock);
}

uint64_t ytm_audio_load(
    const uint8_t *url, size_t url_len,
    const uint8_t *ua, size_t ua_len,
    const uint8_t *codec_hint, size_t hint_len,
    uint64_t content_length,
    uint32_t bitrate,
    double duration_secs
) {
    if (!url || url_len == 0) {
        return 0;
    }
    // M1: Reject CR/LF/NUL in URL or User-Agent
    if (slice_has_crlf_or_nul(url, url_len) || slice_has_crlf_or_nul(ua, ua_len)) {
        audio_set_error("Rejected invalid characters in audio URL or User-Agent");
        return 0;
    }
    if (!audio_is_initialized()) {
        if (ytm_audio_init() != 0) {
            return 0;
        }
    }

    duration_secs = audio_clamp_secs(duration_secs);

    AudioCmd *cmd = (AudioCmd *)calloc(1, sizeof(AudioCmd));
    if (!cmd) return 0;

    cmd->kind = AUDIO_CMD_LOAD;
    cmd->url = dup_slice_cstr(url, url_len);
    cmd->ua = dup_slice_cstr(ua, ua_len);
    cmd->codec_hint = dup_slice_cstr(codec_hint, hint_len);
    cmd->content_length = content_length;
    cmd->bitrate = bitrate;
    cmd->duration_secs = duration_secs;

    if (!cmd->url || !cmd->ua || !cmd->codec_hint) {
        audio_cmd_free(cmd);
        return 0;
    }

    uint64_t gen = __atomic_add_fetch(&g_audio.track_generation, 1, __ATOMIC_SEQ_CST);
    cmd->generation = gen;

    AcquireSRWLockExclusive(&g_audio.cancel_lock);
    track_cancel_set(g_audio.current_cancel);
    track_cancel_release(g_audio.current_cancel);
    g_audio.current_cancel = track_cancel_new();
    __atomic_store_n(&g_audio.buffering, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.playing, 1, __ATOMIC_SEQ_CST);
    ReleaseSRWLockExclusive(&g_audio.cancel_lock);

    audio_set_error(NULL);
    audio_set_buffered_ratio(0.0f);
    __atomic_store_n(&g_audio.track_eof_reached, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.position_ms, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.played_frames_at_output, 0, __ATOMIC_SEQ_CST);
    uint64_t dur_ms = (duration_secs > 0.0) ? (uint64_t)(duration_secs * 1000.0) : 0;
    __atomic_store_n(&g_audio.duration_ms, dur_ms, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_audio.flush_ring, 1, __ATOMIC_SEQ_CST);

    cmd_queue_push(cmd);
    audio_signal_render_wake();
    ytm_os_wake_ui();
    return gen;
}

void ytm_audio_play(void) {
    __atomic_store_n(&g_audio.playing, 1, __ATOMIC_SEQ_CST);
    audio_signal_render_wake();
    if (g_audio.ring_space_ev) SetEvent(g_audio.ring_space_ev);
}

void ytm_audio_pause(void) {
    __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
}

void ytm_audio_stop(void) {
    AcquireSRWLockShared(&g_audio.cancel_lock);
    track_cancel_set(g_audio.current_cancel);
    ReleaseSRWLockShared(&g_audio.cancel_lock);

    __atomic_store_n(&g_audio.playing, 0, __ATOMIC_SEQ_CST);
    audio_set_buffering(0);
    __atomic_store_n(&g_audio.flush_ring, 1, __ATOMIC_SEQ_CST);

    if (audio_is_initialized()) {
        AudioCmd *cmd = (AudioCmd *)calloc(1, sizeof(AudioCmd));
        if (cmd) {
            cmd->kind = AUDIO_CMD_STOP;
            cmd_queue_push(cmd);
        }
    }
}

void ytm_audio_seek(double secs) {
    secs = audio_clamp_secs(secs);
    uint64_t pos_ms = (uint64_t)(secs * 1000.0);
    uint64_t dur_ms = __atomic_load_n(&g_audio.duration_ms, __ATOMIC_RELAXED);
    if (dur_ms > 0 && pos_ms > dur_ms) {
        pos_ms = dur_ms;
    }
    __atomic_store_n(&g_audio.position_ms, pos_ms, __ATOMIC_SEQ_CST);
    if (audio_is_initialized()) {
        AudioCmd *cmd = (AudioCmd *)calloc(1, sizeof(AudioCmd));
        if (cmd) {
            cmd->kind = AUDIO_CMD_SEEK;
            cmd->seek_secs = secs;
            cmd_queue_push(cmd);
        }
        audio_signal_render_wake();
    }
}

void ytm_audio_set_volume(float vol) {
    __atomic_store_n(&g_audio.volume_bits, f32_to_bits(clamp_f32(vol, 0.0f, 1.0f)), __ATOMIC_RELAXED);
}

void ytm_audio_set_muted(int32_t muted) {
    __atomic_store_n(&g_audio.muted, muted ? 1 : 0, __ATOMIC_RELAXED);
}

void ytm_audio_set_fade(int32_t enabled) {
    __atomic_store_n(&g_audio.fade_enabled, enabled ? 1 : 0, __ATOMIC_RELAXED);
}

int32_t ytm_audio_download_file(
    const uint8_t *url, size_t url_len,
    const uint8_t *ua, size_t ua_len,
    const uint8_t *dest_path, size_t dest_len,
    uint64_t expected_len
) {
    if (!url || url_len == 0 || !dest_path || dest_len == 0) return 0;
    if (slice_has_crlf_or_nul(url, url_len) ||
        slice_has_crlf_or_nul(ua, ua_len) ||
        slice_has_crlf_or_nul(dest_path, dest_len)) {
        return 0;
    }
    const uint64_t MAX_DL_BYTES = 256ULL * 1024ULL * 1024ULL;
    if (expected_len > MAX_DL_BYTES) return 0;

    char *url_c = dup_slice_cstr(url, url_len);
    char *ua_c = dup_slice_cstr(ua, ua_len);
    char *dest_c = dup_slice_cstr(dest_path, dest_len);
    if (!url_c || !ua_c || !dest_c) {
        free(url_c);
        free(ua_c);
        free(dest_c);
        return 0;
    }

    int dw_len = 0;
    wchar_t *wdest = audio_utf8_to_wide(dest_c, &dw_len);
    if (!wdest || dw_len == 0) {
        free(wdest);
        free(url_c);
        free(ua_c);
        free(dest_c);
        return 0;
    }
    wchar_t *wpart = (wchar_t *)malloc(((size_t)dw_len + 6) * sizeof(wchar_t));
    if (!wpart) {
        free(wdest);
        free(url_c);
        free(ua_c);
        free(dest_c);
        return 0;
    }
    memcpy(wpart, wdest, (size_t)dw_len * sizeof(wchar_t));
    wcscpy(wpart + dw_len, L".part");

    HANDLE hOut = CreateFileW(
        wpart,
        GENERIC_WRITE,
        0,
        NULL,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    if (hOut == INVALID_HANDLE_VALUE) {
        free(wpart);
        free(wdest);
        free(url_c);
        free(ua_c);
        free(dest_c);
        return 0;
    }

    int ok_all = 1;
    uint64_t total_len = expected_len;
    uint64_t offset = 0;
    char err_buf[256] = {0};

    // If expected_len is unknown, probe chunk 0 with HTTP Range header to discover total length
    if (total_len == 0) {
        uint8_t *data = NULL;
        size_t got = 0;
        uint64_t discovered = 0;
        char range_hdr[64];
        snprintf(range_hdr, sizeof(range_hdr), "Range: bytes=0-%u", (unsigned)(YTM_CHUNK_SIZE - 1u));
        int fetched = 0;
        for (int attempt = 0; attempt < 3; attempt++) {
            if (audio_http_fetch_once(url_c, ua_c, range_hdr, YTM_CHUNK_SIZE, NULL, &data, &got, &discovered, err_buf, sizeof(err_buf))) {
                fetched = 1;
                break;
            }
            if (attempt < 2) Sleep((DWORD)(150 * (attempt + 1)));
        }
        if (!fetched || got == 0) {
            free(data);
            ok_all = 0;
        } else {
            DWORD written = 0;
            if (!WriteFile(hOut, data, (DWORD)got, &written, NULL) || written != (DWORD)got) {
                ok_all = 0;
            }
            free(data);
            offset = (uint64_t)got;
            total_len = (discovered > 0) ? discovered : offset;
            if (total_len > MAX_DL_BYTES) ok_all = 0;
        }
    }

    while (ok_all && offset < total_len) {
        uint64_t end = offset + (uint64_t)YTM_CHUNK_SIZE - 1ULL;
        if (end >= total_len) end = total_len - 1ULL;
        size_t want = (size_t)(end - offset + 1ULL);

        char *ranged = append_range_query(url_c, offset, end);
        if (!ranged) {
            ok_all = 0;
            break;
        }

        uint8_t *data = NULL;
        size_t got = 0;
        int fetched = 0;
        for (int attempt = 0; attempt < 3; attempt++) {
            if (audio_http_fetch_once(ranged, ua_c, NULL, want, NULL, &data, &got, NULL, err_buf, sizeof(err_buf))) {
                fetched = 1;
                break;
            }
            if (attempt < 2) Sleep((DWORD)(150 * (attempt + 1)));
        }
        free(ranged);

        if (!fetched || got == 0) {
            free(data);
            ok_all = 0;
            break;
        }

        DWORD written = 0;
        if (!WriteFile(hOut, data, (DWORD)got, &written, NULL) || written != (DWORD)got) {
            free(data);
            ok_all = 0;
            break;
        }
        free(data);
        offset += (uint64_t)got;
    }

    CloseHandle(hOut);
    if (ok_all && offset > 0) {
        if (!MoveFileExW(wpart, wdest, MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(wpart);
            ok_all = 0;
        }
    } else {
        DeleteFileW(wpart);
        ok_all = 0;
    }

    free(wpart);
    free(wdest);
    free(url_c);
    free(ua_c);
    free(dest_c);
    return ok_all ? 1 : 0;
}

int32_t ytm_audio_is_playing(void) {
    return __atomic_load_n(&g_audio.playing, __ATOMIC_RELAXED) != 0 ? 1 : 0;
}

int32_t ytm_audio_is_buffering(void) {
    return __atomic_load_n(&g_audio.buffering, __ATOMIC_RELAXED) != 0 ? 1 : 0;
}

uint64_t ytm_audio_position_ms(void) {
    uint64_t pos = __atomic_load_n(&g_audio.position_ms, __ATOMIC_RELAXED);
    uint64_t dur = __atomic_load_n(&g_audio.duration_ms, __ATOMIC_RELAXED);
    if (dur > 0 && pos > dur) {
        pos = dur;
    }
    return pos;
}

uint64_t ytm_audio_duration_ms(void) {
    return __atomic_load_n(&g_audio.duration_ms, __ATOMIC_RELAXED);
}

float ytm_audio_peak(void) {
    return bits_to_f32(__atomic_load_n(&g_audio.peak_bits, __ATOMIC_RELAXED));
}

uint64_t ytm_audio_generation(void) {
    return __atomic_load_n(&g_audio.track_generation, __ATOMIC_RELAXED);
}

uint64_t ytm_audio_finished_generation(void) {
    return __atomic_load_n(&g_audio.finished_generation, __ATOMIC_RELAXED);
}

int32_t ytm_audio_codec_label(uint8_t *out, size_t out_len) {
    if (!out || out_len == 0) return 0;
    AcquireSRWLockShared(&g_audio.str_lock);
    size_t len = strlen(g_audio.codec_label);
    size_t n = len < out_len ? len : out_len;
    if (n > 0) memcpy(out, g_audio.codec_label, n);
    ReleaseSRWLockShared(&g_audio.str_lock);
    return (int32_t)n;
}

int32_t ytm_audio_last_error(uint8_t *out, size_t out_len) {
    if (!out || out_len == 0) return 0;
    AcquireSRWLockShared(&g_audio.str_lock);
    size_t len = strlen(g_audio.last_error);
    size_t n = len < out_len ? len : out_len;
    if (n > 0) memcpy(out, g_audio.last_error, n);
    ReleaseSRWLockShared(&g_audio.str_lock);
    return (int32_t)n;
}

void ytm_audio_get_fast_state(uint64_t *out_u64, size_t u64_len, float *out_f32, size_t f32_len) {
    if (out_u64 && u64_len >= 6) {
        uint64_t playing = (__atomic_load_n(&g_audio.playing, __ATOMIC_RELAXED) != 0) ? 1ULL : 0ULL;
        uint64_t buffering = (__atomic_load_n(&g_audio.buffering, __ATOMIC_RELAXED) != 0) ? 2ULL : 0ULL;
        uint64_t pos = __atomic_load_n(&g_audio.position_ms, __ATOMIC_RELAXED);
        uint64_t dur = __atomic_load_n(&g_audio.duration_ms, __ATOMIC_RELAXED);
        if (dur > 0 && pos > dur) {
            pos = dur;
        }
        out_u64[0] = playing | buffering;
        out_u64[1] = pos;
        out_u64[2] = dur;
        out_u64[3] = __atomic_load_n(&g_audio.track_generation, __ATOMIC_RELAXED);
        out_u64[4] = __atomic_load_n(&g_audio.finished_generation, __ATOMIC_RELAXED);
        out_u64[5] = __atomic_load_n(&g_audio.meta_gen, __ATOMIC_ACQUIRE);
    }
    if (out_f32 && f32_len >= 1) {
        out_f32[0] = bits_to_f32(__atomic_load_n(&g_audio.peak_bits, __ATOMIC_RELAXED));
    }
    if (out_f32 && f32_len >= 2) {
        out_f32[1] = bits_to_f32(__atomic_load_n(&g_audio.buffered_ratio_bits, __ATOMIC_RELAXED));
    }
}

// ============================================================================
// Live Integration Probe: ChunkedStream + Seek Read + WebM Opus / fMP4 AAC / MF
// ============================================================================

static int32_t probe_decode_webm_opus(WebmDemux *dm, OpusMftDecoder *dec) {
    int64_t total_samples = 0;
    int got_outputs = 0;

    for (int iter = 0; iter < 32 && got_outputs < 10; iter++) {
        const uint8_t *pkt = NULL;
        uint32_t pkt_len = 0;
        uint64_t pts_ms = 0, pts_100ns = 0;
        int r = webm_next_packet(dm, &pkt, &pkt_len, &pts_ms, &pts_100ns);
        if (r <= 0) break;
        if (!pkt || pkt_len == 0) continue;

        HRESULT hr = opus_mft_process_input(dec, pkt, pkt_len, (LONGLONG)pts_100ns, 200000LL);
        if (FAILED(hr) && hr != MF_E_NOTACCEPTING) continue;

        for (;;) {
            IMFSample *pOut = NULL;
            int owns_release = 0;
            hr = opus_mft_pull_output(dec, &pOut, &owns_release);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr) || !pOut) break;
            IMFMediaBuffer *pBuf = NULL;
            int release_buf = 0;
            if (!owns_release && dec->out_buf) {
                pBuf = dec->out_buf;
            } else if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(pOut, &pBuf)) && pBuf) {
                release_buf = 1;
            }
            if (pBuf) {
                BYTE *pRaw = NULL;
                DWORD cbCur = 0;
                if (SUCCEEDED(IMFMediaBuffer_Lock(pBuf, &pRaw, NULL, &cbCur))) {
                    size_t sample_sz = dec->output_is_float ? sizeof(float) : sizeof(int16_t);
                    total_samples += (int64_t)(cbCur / sample_sz);
                    got_outputs++;
                    IMFMediaBuffer_Unlock(pBuf);
                }
                if (release_buf) IMFMediaBuffer_Release(pBuf);
            }
            if (owns_release) IMFSample_Release(pOut);
        }
    }

    if (total_samples > 0) {
        return (total_samples > INT32_MAX) ? INT32_MAX : (int32_t)total_samples;
    }
    audio_set_error("probe_decode: WebM Opus decoded 0 samples");
    return -30;
}

static int32_t probe_decode_fmp4_aac(ChunkedStream *cs, Fmp4Demux *dm) {
    if (FAILED(ensure_mf_started())) {
        audio_set_error("probe_decode: MFStartup failed");
        return -2;
    }
    AacMftDecoder dec;
    HRESULT hr = aac_mft_init(&dec, dm);
    if (FAILED(hr)) {
        char msg[160];
        snprintf(msg, sizeof(msg), "probe_decode: AAC MFT init failed (0x%08lX)", (unsigned long)hr);
        audio_set_error(msg);
        return -25;
    }

    int64_t total_samples = 0;
    int got_outputs = 0;
    uint8_t *frame_buf = NULL;
    size_t frame_cap = 0;

    for (int iter = 0; iter < 32 && got_outputs < 10; iter++) {
        Fmp4Sample smp;
        int r = fmp4_next_sample(dm, &smp);
        if (r <= 0) break;

        if (smp.size > frame_cap) {
            size_t nc = (size_t)smp.size + 1024;
            uint8_t *nb = (uint8_t *)realloc(frame_buf, nc);
            if (!nb) break;
            frame_buf = nb;
            frame_cap = nc;
        }
        if (!chunked_stream_read_exact(cs, smp.offset, frame_buf, smp.size)) {
            break;
        }

        LONGLONG ts = (LONGLONG)((smp.pts * 10000000ULL) / (dm->mdhd_timescale ? dm->mdhd_timescale : 44100ULL));
        LONGLONG dur = (LONGLONG)(((uint64_t)smp.duration * 10000000ULL) / (dm->mdhd_timescale ? dm->mdhd_timescale : 44100ULL));
        hr = aac_mft_process_input(&dec, frame_buf, smp.size, ts, dur);
        if (FAILED(hr) && hr != MF_E_NOTACCEPTING) continue;

        for (;;) {
            IMFSample *pOut = NULL;
            hr = aac_mft_pull_output(&dec, &pOut);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr) || !pOut) break;
            IMFMediaBuffer *pBuf = NULL;
            if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(pOut, &pBuf)) && pBuf) {
                BYTE *pRaw = NULL;
                DWORD cbCur = 0;
                if (SUCCEEDED(IMFMediaBuffer_Lock(pBuf, &pRaw, NULL, &cbCur))) {
                    size_t sample_sz = dec.output_is_float ? sizeof(float) : sizeof(int16_t);
                    total_samples += (int64_t)(cbCur / sample_sz);
                    got_outputs++;
                    IMFMediaBuffer_Unlock(pBuf);
                }
                IMFMediaBuffer_Release(pBuf);
            }
            IMFSample_Release(pOut);
        }
    }

    free(frame_buf);
    aac_mft_close(&dec);

    if (total_samples > 0) {
        return (total_samples > INT32_MAX) ? INT32_MAX : (int32_t)total_samples;
    }
    audio_set_error("probe_decode: fMP4 AAC decoded 0 samples");
    return -30;
}

int32_t ytm_audio_probe_decode(
    const uint8_t *url, size_t url_len,
    const uint8_t *ua, size_t ua_len,
    const uint8_t *codec_hint, size_t hint_len,
    uint64_t content_length,
    uint64_t seek_byte_offset
) {
    if (!url || url_len == 0) {
        audio_set_error("probe_decode: empty URL");
        return -1;
    }
    if (slice_has_crlf_or_nul(url, url_len) || slice_has_crlf_or_nul(ua, ua_len)) {
        audio_set_error("probe_decode: invalid characters in URL or User-Agent");
        return -1;
    }

    HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int did_co_init = SUCCEEDED(co_hr);

    char *c_url = dup_slice_cstr(url, url_len);
    char *c_ua = dup_slice_cstr(ua, ua_len);
    char *c_hint = dup_slice_cstr(codec_hint, hint_len);
    TrackCancel *cancel = track_cancel_new();
    if (!c_url || !c_ua || !c_hint || !cancel) {
        free(c_url);
        free(c_ua);
        free(c_hint);
        track_cancel_release(cancel);
        if (did_co_init) CoUninitialize();
        return -3;
    }

    char err_buf[256] = {0};
    ChunkedStream *cs = chunked_stream_open(c_url, c_ua, content_length, cancel, err_buf, sizeof(err_buf));
    if (!cs) {
        char msg[320];
        snprintf(msg, sizeof(msg), "probe_decode: open failed: %s", err_buf);
        audio_set_error(msg);
        free(c_url);
        free(c_ua);
        free(c_hint);
        track_cancel_release(cancel);
        if (did_co_init) CoUninitialize();
        return -10;
    }

    if (seek_byte_offset > 0) {
        uint8_t probe_buf[4096];
        size_t got = 0;
        HRESULT rhr = chunked_stream_read_at(cs, seek_byte_offset, probe_buf, sizeof(probe_buf), &got);
        if (FAILED(rhr)) {
            audio_set_error("probe_decode: seek read failed");
            track_cancel_set(cancel);
            chunked_stream_release(cs);
            free(c_url);
            free(c_ua);
            free(c_hint);
            track_cancel_release(cancel);
            if (did_co_init) CoUninitialize();
            return -11;
        }
        if (got < sizeof(probe_buf)) {
            char msg[128];
            snprintf(msg, sizeof(msg), "probe_decode: short seek read (%zu < 4096)", got);
            audio_set_error(msg);
            track_cancel_set(cancel);
            chunked_stream_release(cs);
            free(c_url);
            free(c_ua);
            free(c_hint);
            track_cancel_release(cancel);
            if (did_co_init) CoUninitialize();
            return -12;
        }
    }

    // P0 #1: Direct EBML/WebM + MSOpusDecoder MFT probe (no MFStartup / IMFSourceReader!)
    {
        int try_webm = hint_is_webm(c_hint);
        if (!try_webm && cs->chunks && cs->chunks[0] && cs->chunk_lens[0] >= 4) {
            if (cs->chunks[0][0] == 0x1Au && cs->chunks[0][1] == 0x45u &&
                cs->chunks[0][2] == 0xDFu && cs->chunks[0][3] == 0xA3u) {
                try_webm = 1;
            }
        }
        if (try_webm) {
            WebmDemux wdm;
            if (webm_open(cs, &wdm)) {
                OpusMftDecoder odec;
                if (SUCCEEDED(opus_mft_init(&odec, &wdm))) {
                    int32_t ret = probe_decode_webm_opus(&wdm, &odec);
                    opus_mft_close(&odec);
                    webm_close(&wdm);
                    track_cancel_set(cancel);
                    chunked_stream_release(cs);
                    free(c_url);
                    free(c_ua);
                    free(c_hint);
                    track_cancel_release(cancel);
                    if (did_co_init) CoUninitialize();
                    return ret;
                }
                webm_close(&wdm);
            }
        }
    }

    // BUG 3: Use fMP4 AAC demuxer + MF AAC MFT when probing fragmented DASH MP4
    if (hint_is_m4a(c_hint)) {
        Fmp4Demux dm;
        if (fmp4_open(cs, &dm)) {
            int32_t ret = probe_decode_fmp4_aac(cs, &dm);
            fmp4_close(&dm);
            track_cancel_set(cancel);
            chunked_stream_release(cs);
            free(c_url);
            free(c_ua);
            free(c_hint);
            track_cancel_release(cancel);
            if (did_co_init) CoUninitialize();
            return ret;
        }
    }

    if (FAILED(ensure_mf_started())) {
        audio_set_error("probe_decode: MFStartup failed");
        track_cancel_set(cancel);
        chunked_stream_release(cs);
        free(c_url);
        free(c_ua);
        free(c_hint);
        track_cancel_release(cancel);
        if (did_co_init) CoUninitialize();
        return -2;
    }

    IMFByteStream *pByteStream = ytm_byte_stream_create(cs, c_hint);
    if (!pByteStream) {
        audio_set_error("probe_decode: IMFByteStream creation failed");
        track_cancel_set(cancel);
        chunked_stream_release(cs);
        free(c_url);
        free(c_ua);
        free(c_hint);
        track_cancel_release(cancel);
        if (did_co_init) CoUninitialize();
        return -20;
    }

    IMFAttributes *pAttrs = NULL;
    MFCreateAttributes(&pAttrs, 1);
    if (pAttrs) {
        IMFAttributes_SetUINT32(pAttrs, &MF_READWRITE_DISABLE_CONVERTERS, FALSE);
    }

    IMFSourceReader *pReader = NULL;
    HRESULT hr = MFCreateSourceReaderFromByteStream(pByteStream, pAttrs, &pReader);
    if (pAttrs) IMFAttributes_Release(pAttrs);

    int32_t ret = -21;
    if (FAILED(hr) || !pReader) {
        char msg[160];
        snprintf(msg, sizeof(msg), "probe_decode: MFCreateSourceReaderFromByteStream failed (0x%08lX)", (unsigned long)hr);
        audio_set_error(msg);
        ret = -21;
    } else {
        IMFSourceReader_SetStreamSelection(pReader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        IMFSourceReader_SetStreamSelection(pReader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);

        uint32_t dec_sr = 48000, dec_ch = 2;
        hr = configure_reader_float_output(pReader, 48000, &dec_sr, &dec_ch);
        if (FAILED(hr)) {
            char msg[160];
            snprintf(msg, sizeof(msg), "probe_decode: float output config failed (0x%08lX)", (unsigned long)hr);
            audio_set_error(msg);
            ret = -22;
        } else {
            int64_t total_samples = 0;
            int got_samples = 0;
            for (int iter = 0; iter < 32 && got_samples < 10; iter++) {
                DWORD stream_idx = 0;
                DWORD flags = 0;
                LONGLONG ts = 0;
                IMFSample *pSample = NULL;
                hr = IMFSourceReader_ReadSample(
                    pReader,
                    (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM,
                    0,
                    &stream_idx,
                    &flags,
                    &ts,
                    &pSample
                );
                if (FAILED(hr)) {
                    if (pSample) IMFSample_Release(pSample);
                    break;
                }
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                    if (pSample) IMFSample_Release(pSample);
                    break;
                }
                if (pSample) {
                    IMFMediaBuffer *pBuf = NULL;
                    if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(pSample, &pBuf)) && pBuf) {
                        BYTE *pRaw = NULL;
                        DWORD cbCur = 0;
                        if (SUCCEEDED(IMFMediaBuffer_Lock(pBuf, &pRaw, NULL, &cbCur))) {
                            total_samples += (int64_t)(cbCur / sizeof(float));
                            got_samples++;
                            IMFMediaBuffer_Unlock(pBuf);
                        }
                        IMFMediaBuffer_Release(pBuf);
                    }
                    IMFSample_Release(pSample);
                }
            }
            if (total_samples > 0) {
                ret = (total_samples > INT32_MAX) ? INT32_MAX : (int32_t)total_samples;
            } else {
                audio_set_error("probe_decode: decoded 0 float samples");
                ret = -30;
            }
        }
        IMFSourceReader_Release(pReader);
    }

    track_cancel_set(cancel);
    IMFByteStream_Close(pByteStream);
    IMFByteStream_Release(pByteStream);
    chunked_stream_release(cs);
    free(c_url);
    free(c_ua);
    free(c_hint);
    track_cancel_release(cancel);
    if (did_co_init) CoUninitialize();
    return ret;
}
