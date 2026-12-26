#include "ytm_native.h"
#include "quickjs.h"

#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <limits.h>

// Exact browser environment stub matching ytm-rs/src/ytm/cipher.rs
static const char BROWSER_STUB_JS[] =
    "\n"
    "globalThis.self = globalThis;\n"
    "globalThis.window = globalThis;\n"
    "globalThis.navigator = {\n"
    "    userAgent: \"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/134.0.0.0 Safari/537.36\",\n"
    "    languages: [\"en-US\", \"en\"],\n"
    "    language: \"en-US\",\n"
    "    platform: \"Win32\",\n"
    "    vendor: \"Google Inc.\"\n"
    "};\n"
    "globalThis.location = {\n"
    "    href: \"https://music.youtube.com/\",\n"
    "    hostname: \"music.youtube.com\",\n"
    "    host: \"music.youtube.com\",\n"
    "    protocol: \"https:\",\n"
    "    origin: \"https://music.youtube.com\",\n"
    "    search: \"\",\n"
    "    pathname: \"/\",\n"
    "    hash: \"\"\n"
    "};\n"
    "globalThis.document = {\n"
    "    createElement: function() {\n"
    "        return { style: {}, setAttribute: function(){}, appendChild: function(){}, getElementsByTagName: function(){ return []; } };\n"
    "    },\n"
    "    getElementsByTagName: function() { return []; },\n"
    "    getElementById: function() { return null; },\n"
    "    querySelector: function() { return null; },\n"
    "    querySelectorAll: function() { return []; },\n"
    "    addEventListener: function() {},\n"
    "    removeEventListener: function() {},\n"
    "    documentElement: { style: {} },\n"
    "    body: { appendChild: function(){}, style: {} },\n"
    "    cookie: \"\",\n"
    "    referrer: \"https://music.youtube.com/\"\n"
    "};\n"
    "globalThis.setTimeout = function() { return 0; };\n"
    "globalThis.clearTimeout = function() {};\n"
    "globalThis.setInterval = function() { return 0; };\n"
    "globalThis.clearInterval = function() {};\n"
    "globalThis.addEventListener = function() {};\n"
    "globalThis.removeEventListener = function() {};\n"
    "globalThis.matchMedia = function() { return { matches: false, addListener: function(){}, addEventListener: function(){} }; };\n"
    "globalThis.performance = { now: function() { return Date.now(); } };\n"
    "globalThis.XMLHttpRequest = function() {};\n"
    "globalThis.localStorage = { getItem: function(){ return null; }, setItem: function(){}, removeItem: function(){} };\n"
    "globalThis.sessionStorage = { getItem: function(){ return null; }, setItem: function(){}, removeItem: function(){} };\n"
    "globalThis.console = { log: function(){}, warn: function(){}, error: function(){}, debug: function(){}, info: function(){} };\n";

// ============================================================================
// Dedicated QuickJS Worker Thread (100% single-thread JSRuntime ownership)
// ============================================================================

typedef enum CipherReqKind {
    CIPHER_REQ_NONE = 0,
    CIPHER_REQ_INIT = 1,
    CIPHER_REQ_RESOLVE = 2
} CipherReqKind;

typedef struct CipherJob {
    CipherReqKind kind;
    // Init inputs
    const uint8_t *patched_js;
    size_t js_len;
    // Resolve inputs
    const uint8_t *raw_url;
    size_t raw_url_len;
    const uint8_t *sp;
    size_t sp_len;
    const uint8_t *s;
    size_t s_len;
    // Outputs
    uint8_t *out_url;
    size_t out_len;
    int32_t result;
    int done;
} CipherJob;

static INIT_ONCE g_cipher_once = INIT_ONCE_STATIC_INIT;
static SRWLOCK g_api_lock = SRWLOCK_INIT;
static SRWLOCK g_err_lock = SRWLOCK_INIT;
static CRITICAL_SECTION g_worker_cs;
static CONDITION_VARIABLE g_req_cv;
static CONDITION_VARIABLE g_resp_cv;
static CipherJob *g_pending_job = NULL;
static HANDLE g_worker_thread = NULL;
static volatile LONG g_cipher_ready = 0;
static char g_last_error[1024] = {0};

static void cipher_set_error(const char *msg) {
    AcquireSRWLockExclusive(&g_err_lock);
    if (!msg) {
        g_last_error[0] = '\0';
    } else {
        size_t n = strlen(msg);
        if (n >= sizeof(g_last_error)) {
            n = sizeof(g_last_error) - 1;
        }
        memcpy(g_last_error, msg, n);
        g_last_error[n] = '\0';
    }
    ReleaseSRWLockExclusive(&g_err_lock);
}

static void cipher_set_js_exception(JSContext *ctx, const char *prefix) {
    JSValue exc = JS_GetException(ctx);
    const char *msg = JS_ToCString(ctx, exc);
    const char *stack_str = NULL;
    JSValue stack_val = JS_UNDEFINED;
    if (JS_IsObject(exc)) {
        stack_val = JS_GetPropertyStr(ctx, exc, "stack");
        if (!JS_IsUndefined(stack_val) && !JS_IsNull(stack_val)) {
            stack_str = JS_ToCString(ctx, stack_val);
        }
    }

    char buf[1024];
    if (stack_str && stack_str[0] != '\0') {
        snprintf(buf, sizeof(buf), "%s: %s (%s)", prefix, msg ? msg : "<unknown>", stack_str);
    } else {
        snprintf(buf, sizeof(buf), "%s: %s", prefix, msg ? msg : "<unknown>");
    }
    cipher_set_error(buf);

    if (stack_str) JS_FreeCString(ctx, stack_str);
    JS_FreeValue(ctx, stack_val);
    if (msg) JS_FreeCString(ctx, msg);
    JS_FreeValue(ctx, exc);
}

static int cipher_interrupt_cb(JSContext *ctx, void *opaque) {
    (void)ctx;
    const ULONGLONG *deadline = (const ULONGLONG *)opaque;
    if (!deadline || *deadline == 0) {
        return 0;
    }
    return GetTickCount64() >= *deadline ? 1 : 0;
}

static DWORD WINAPI cipher_worker_proc(LPVOID param) {
    (void)param;

    JSRuntime *rt = JS_NewRuntime();
    if (!rt) {
        cipher_set_error("QuickJS runtime init failed");
        EnterCriticalSection(&g_worker_cs);
        for (;;) {
            while (!g_pending_job) {
                SleepConditionVariableCS(&g_req_cv, &g_worker_cs, INFINITE);
            }
            CipherJob *job = g_pending_job;
            g_pending_job = NULL;
            job->result = -1;
            job->done = 1;
            WakeConditionVariable(&g_resp_cv);
        }
    }

    ULONGLONG deadline_ms = 0;
    JS_SetMemoryLimit(rt, 96 * 1024 * 1024);
    JS_SetMaxStackSize(rt, 2 * 1024 * 1024);
    JS_SetInterruptHandler(rt, cipher_interrupt_cb, &deadline_ms);

    JSContext *ctx = NULL;

    for (;;) {
        EnterCriticalSection(&g_worker_cs);
        while (!g_pending_job) {
            SleepConditionVariableCS(&g_req_cv, &g_worker_cs, INFINITE);
        }
        CipherJob *job = g_pending_job;
        g_pending_job = NULL;
        LeaveCriticalSection(&g_worker_cs);

        int32_t res = -1;

        if (job->kind == CIPHER_REQ_INIT) {
            InterlockedExchange(&g_cipher_ready, 0);
            if (ctx) {
                JS_FreeContext(ctx);
                ctx = NULL;
                JS_RunGC(rt);
            }

            if (!job->patched_js || job->js_len == 0) {
                cipher_set_error("patched_js is empty");
                res = -1;
            } else {
                JSContext *new_ctx = JS_NewContext(rt);
                if (!new_ctx) {
                    cipher_set_error("QuickJS context creation failed");
                    res = -1;
                } else {
                    deadline_ms = GetTickCount64() + 5000ULL;
                    // 1. Evaluate exact BROWSER_STUB_JS in global non-strict mode
                    JSValue v_stub = JS_Eval(
                        new_ctx,
                        BROWSER_STUB_JS,
                        sizeof(BROWSER_STUB_JS) - 1,
                        "<browser_stub>",
                        JS_EVAL_TYPE_GLOBAL
                    );
                    deadline_ms = 0;
                    if (JS_IsException(v_stub)) {
                        cipher_set_js_exception(new_ctx, "QuickJS browser stub error");
                        JS_FreeValue(new_ctx, v_stub);
                        JS_FreeContext(new_ctx);
                        res = -1;
                    } else {
                        JS_FreeValue(new_ctx, v_stub);

                        // 2. NUL-terminate patched_js (required by JS_Eval)
                        char *js_buf = (char *)malloc(job->js_len + 1);
                        if (!js_buf) {
                            cipher_set_error("Out of memory copying patched base.js");
                            JS_FreeContext(new_ctx);
                            res = -1;
                        } else {
                            memcpy(js_buf, job->patched_js, job->js_len);
                            js_buf[job->js_len] = '\0';

                            deadline_ms = GetTickCount64() + 5000ULL;
                            JSValue v_base = JS_Eval(
                                new_ctx,
                                js_buf,
                                job->js_len,
                                "base.js",
                                JS_EVAL_TYPE_GLOBAL
                            );
                            deadline_ms = 0;
                            free(js_buf);

                            if (JS_IsException(v_base)) {
                                cipher_set_js_exception(new_ctx, "QuickJS base.js eval error");
                                JS_FreeValue(new_ctx, v_base);
                                JS_FreeContext(new_ctx);
                                JS_RunGC(rt);
                                res = -1;
                            } else {
                                JS_FreeValue(new_ctx, v_base);

                                // 3. Verify _yt_player.__ytm_resolve is a function
                                JSValue global = JS_GetGlobalObject(new_ctx);
                                JSValue yt_player = JS_GetPropertyStr(new_ctx, global, "_yt_player");
                                JSValue resolve_fn = JS_UNDEFINED;
                                if (JS_IsObject(yt_player)) {
                                    resolve_fn = JS_GetPropertyStr(new_ctx, yt_player, "__ytm_resolve");
                                }

                                bool is_fn = JS_IsFunction(new_ctx, resolve_fn);
                                JS_FreeValue(new_ctx, resolve_fn);
                                JS_FreeValue(new_ctx, yt_player);
                                JS_FreeValue(new_ctx, global);

                                if (!is_fn) {
                                    cipher_set_error("_yt_player.__ytm_resolve hook not registered");
                                    JS_FreeContext(new_ctx);
                                    JS_RunGC(rt);
                                    res = -1;
                                } else {
                                    ctx = new_ctx;
                                    // Immediately reclaim parse/AST temporaries from 3.2 MB base.js
                                    JS_RunGC(rt);
                                    JS_SetGCThreshold(rt, 256 * 1024);
                                    cipher_set_error(NULL);
                                    InterlockedExchange(&g_cipher_ready, 1);
                                    res = 0;
                                }
                            }
                        }
                    }
                }
            }
        } else if (job->kind == CIPHER_REQ_RESOLVE) {
            if (!ctx) {
                cipher_set_error("QuickJS cipher engine not initialized");
                res = -1;
            } else {
                JSValue global = JS_GetGlobalObject(ctx);
                JSValue yt_player = JS_GetPropertyStr(ctx, global, "_yt_player");
                JSValue resolve_fn = JS_IsObject(yt_player)
                    ? JS_GetPropertyStr(ctx, yt_player, "__ytm_resolve")
                    : JS_UNDEFINED;

                if (!JS_IsFunction(ctx, resolve_fn)) {
                    cipher_set_error("Fetching _yt_player.__ytm_resolve failed");
                    res = -1;
                } else {
                    JSValue args[3];
                    args[0] = JS_NewStringLen(
                        ctx,
                        job->raw_url ? (const char *)job->raw_url : "",
                        job->raw_url ? job->raw_url_len : 0
                    );
                    args[1] = JS_NewStringLen(
                        ctx,
                        job->sp ? (const char *)job->sp : "",
                        job->sp ? job->sp_len : 0
                    );
                    args[2] = JS_NewStringLen(
                        ctx,
                        job->s ? (const char *)job->s : "",
                        job->s ? job->s_len : 0
                    );

                    deadline_ms = GetTickCount64() + 1000ULL;
                    JSValue ret = JS_Call(ctx, resolve_fn, yt_player, 3, args);
                    deadline_ms = 0;
                    JS_FreeValue(ctx, args[0]);
                    JS_FreeValue(ctx, args[1]);
                    JS_FreeValue(ctx, args[2]);

                    if (JS_IsException(ret)) {
                        cipher_set_js_exception(ctx, "Calling __ytm_resolve failed");
                        res = -1;
                    } else {
                        size_t resolved_len = 0;
                        const char *resolved = JS_ToCStringLen(ctx, &resolved_len, ret);
                        if (!resolved) {
                            cipher_set_js_exception(ctx, "Converting __ytm_resolve result to string failed");
                            res = -1;
                        } else if (resolved_len > (size_t)INT32_MAX) {
                            cipher_set_error("Resolved URL exceeds int32 length");
                            res = -1;
                        } else if (!job->out_url || job->out_len < resolved_len) {
                            res = -(int32_t)resolved_len;
                        } else {
                            if (resolved_len > 0) {
                                memcpy(job->out_url, resolved, resolved_len);
                            }
                            cipher_set_error(NULL);
                            res = (int32_t)resolved_len;
                        }
                        if (resolved) {
                            JS_FreeCString(ctx, resolved);
                        }
                    }
                    JS_FreeValue(ctx, ret);
                }

                JS_FreeValue(ctx, resolve_fn);
                JS_FreeValue(ctx, yt_player);
                JS_FreeValue(ctx, global);
            }
        }

        EnterCriticalSection(&g_worker_cs);
        job->result = res;
        job->done = 1;
        WakeConditionVariable(&g_resp_cv);
        LeaveCriticalSection(&g_worker_cs);
    }

    return 0;
}

static BOOL CALLBACK cipher_start_worker_cb(PINIT_ONCE init_once, PVOID param, PVOID *ctx) {
    (void)init_once;
    (void)param;
    (void)ctx;

    InitializeCriticalSection(&g_worker_cs);
    InitializeConditionVariable(&g_req_cv);
    InitializeConditionVariable(&g_resp_cv);

    // 4 MiB stack reservation to safely accommodate JS_SetMaxStackSize(2 MiB)
    g_worker_thread = CreateThread(
        NULL,
        4 * 1024 * 1024,
        cipher_worker_proc,
        NULL,
        STACK_SIZE_PARAM_IS_A_RESERVATION,
        NULL
    );
    return g_worker_thread != NULL;
}

static int32_t cipher_submit_job(CipherJob *job) {
    if (!InitOnceExecuteOnce(&g_cipher_once, cipher_start_worker_cb, NULL, NULL)) {
        cipher_set_error("Failed to spawn QuickJS cipher worker thread");
        return -1;
    }

    AcquireSRWLockExclusive(&g_api_lock);

    EnterCriticalSection(&g_worker_cs);
    job->done = 0;
    job->result = -1;
    g_pending_job = job;
    WakeConditionVariable(&g_req_cv);
    while (!job->done) {
        SleepConditionVariableCS(&g_resp_cv, &g_worker_cs, INFINITE);
    }
    int32_t res = job->result;
    LeaveCriticalSection(&g_worker_cs);

    ReleaseSRWLockExclusive(&g_api_lock);
    return res;
}

// ============================================================================
// Exported FFI API
// ============================================================================

int32_t ytm_cipher_init(const uint8_t *patched_js, size_t js_len) {
    CipherJob job;
    memset(&job, 0, sizeof(job));
    job.kind = CIPHER_REQ_INIT;
    job.patched_js = patched_js;
    job.js_len = js_len;
    return cipher_submit_job(&job);
}

int32_t ytm_cipher_is_ready(void) {
    return InterlockedCompareExchange(&g_cipher_ready, 0, 0) != 0 ? 1 : 0;
}

int32_t ytm_cipher_resolve(
    const uint8_t *raw_url, size_t raw_url_len,
    const uint8_t *sp, size_t sp_len,
    const uint8_t *s, size_t s_len,
    uint8_t *out_url, size_t out_len
) {
    if (!raw_url || raw_url_len == 0) {
        cipher_set_error("raw_url is empty");
        return -1;
    }
    CipherJob job;
    memset(&job, 0, sizeof(job));
    job.kind = CIPHER_REQ_RESOLVE;
    job.raw_url = raw_url;
    job.raw_url_len = raw_url_len;
    job.sp = sp;
    job.sp_len = sp_len;
    job.s = s;
    job.s_len = s_len;
    job.out_url = out_url;
    job.out_len = out_len;
    return cipher_submit_job(&job);
}

int32_t ytm_cipher_last_error(uint8_t *out, size_t out_len) {
    if (!out || out_len == 0) {
        return 0;
    }
    AcquireSRWLockShared(&g_err_lock);
    size_t len = strlen(g_last_error);
    size_t n = len < out_len ? len : out_len;
    if (n > 0) {
        memcpy(out, g_last_error, n);
    }
    ReleaseSRWLockShared(&g_err_lock);
    return (int32_t)n;
}
