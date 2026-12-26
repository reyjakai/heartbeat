// ytm_auth_webview.c — Ephemeral WebView2 Google Sign-In window for Heartbeat.
// Opens a 520x720 dark-titlebar Win32 window hosting Edge WebView2 in pure C (-DCOBJMACROS),
// navigates to Google Sign-In -> YouTube Music, polls every 450ms for SAPISID cookies on
// https://music.youtube.com, emits `HEARTBEAT_AUTH_<nonce>:<json>\n` (or fallback
// `YTM_BLOOD_AUTH_JSON:<json>\n`) to the dedicated inherited pipe (or stdout), and exits cleanly.

#include "ytm_native.h"

#include <windows.h>
#include <objbase.h>
#include <dwmapi.h>
#include <WebView2.h>

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

#define AUTH_POLL_TIMER_ID 1001

static const wchar_t *AUTH_LOGIN_URL =
    L"https://accounts.google.com/ServiceLogin?ltmpl=music&service=youtube&uilel=3&passive=true"
    L"&continue=https%3A%2F%2Fwww.youtube.com%2Fsignin%3Faction_handle_signin%3Dtrue%26app%3Ddesktop"
    L"%26hl%3Den%26next%3Dhttps%253A%252F%252Fmusic.youtube.com%252F&hl=en";

static const wchar_t *AUTH_YTM_ORIGIN = L"https://music.youtube.com";

static const IID AUTH_IID_IUnknown =
    {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

// ============================================================================
// Growable UTF-8 JSON Buffer (with secure zeroing on grow/free)
// ============================================================================
typedef struct {
    char  *data;
    size_t len;
    size_t cap;
    int    oom;
} JsonBuf;

static void jbuf_reserve(JsonBuf *b, size_t extra) {
    if (b->oom) return;
    if (extra > SIZE_MAX - b->len - 1) {
        b->oom = 1;
        return;
    }
    size_t needed = b->len + extra + 1;
    if (needed <= b->cap) return;
    size_t new_cap = b->cap ? b->cap : 1024;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }
    char *p = (char *)malloc(new_cap);
    if (p == NULL) {
        b->oom = 1;
        return;
    }
    if (b->data != NULL) {
        if (b->len > 0) {
            memcpy(p, b->data, b->len);
        }
        SecureZeroMemory(b->data, b->cap);
        free(b->data);
    }
    p[b->len] = '\0';
    b->data = p;
    b->cap = new_cap;
}

static void jbuf_free(JsonBuf *b) {
    if (b->data != NULL) {
        SecureZeroMemory(b->data, b->cap);
        free(b->data);
        b->data = NULL;
    }
    b->len = 0;
    b->cap = 0;
}

static void jbuf_push_char(JsonBuf *b, char c) {
    jbuf_reserve(b, 1);
    if (b->oom) return;
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

static void jbuf_push_str(JsonBuf *b, const char *s, size_t n) {
    jbuf_reserve(b, n);
    if (b->oom) return;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void jbuf_push_json_string_wide(JsonBuf *b, const wchar_t *wstr) {
    jbuf_push_char(b, '"');
    if (wstr != NULL && wstr[0] != L'\0') {
        int u8_len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, NULL, 0, NULL, NULL);
        if (u8_len <= 0) {
            b->oom = 1;
        } else if (u8_len > 1) {
            char *u8 = (char *)malloc((size_t)u8_len);
            if (u8 == NULL) {
                b->oom = 1;
            } else {
                int written = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, u8, u8_len, NULL, NULL);
                if (written <= 0) {
                    b->oom = 1;
                } else {
                    for (int i = 0; i < written - 1; i++) {
                        unsigned char c = (unsigned char)u8[i];
                        switch (c) {
                            case '"':  jbuf_push_str(b, "\\\"", 2); break;
                            case '\\': jbuf_push_str(b, "\\\\", 2); break;
                            case '\b': jbuf_push_str(b, "\\b", 2);  break;
                            case '\f': jbuf_push_str(b, "\\f", 2);  break;
                            case '\n': jbuf_push_str(b, "\\n", 2);  break;
                            case '\r': jbuf_push_str(b, "\\r", 2);  break;
                            case '\t': jbuf_push_str(b, "\\t", 2);  break;
                            default:
                                if (c < 0x20) {
                                    char esc[7];
                                    snprintf(esc, sizeof(esc), "\\u%04x", (unsigned int)c);
                                    jbuf_push_str(b, esc, 6);
                                } else {
                                    jbuf_push_char(b, (char)c);
                                }
                                break;
                        }
                    }
                }
                SecureZeroMemory(u8, (size_t)u8_len);
                free(u8);
            }
        }
    }
    jbuf_push_char(b, '"');
}

// ============================================================================
// Refcounted Auth Context (shared safely with async WebView2 COM handlers)
// ============================================================================
typedef struct AuthCtx AuthCtx;

struct AuthCtx {
    volatile LONG             ref_count;
    HWND                      hwnd;
    ICoreWebView2Controller  *controller;
    ICoreWebView2            *webview;
    HANDLE                    pipe_handle;
    char                      nonce[65];
    int                       cookie_in_flight;
    int                       finished;
    int                       closed;
    int32_t                   exit_code;
};

static AuthCtx *auth_ctx_addref(AuthCtx *ctx) {
    if (ctx != NULL) InterlockedIncrement(&ctx->ref_count);
    return ctx;
}

static void auth_ctx_release(AuthCtx *ctx) {
    if (ctx == NULL) return;
    if (InterlockedDecrement(&ctx->ref_count) == 0) {
        if (ctx->webview != NULL) {
            ICoreWebView2_Release(ctx->webview);
            ctx->webview = NULL;
        }
        if (ctx->controller != NULL) {
            ICoreWebView2Controller_Close(ctx->controller);
            ICoreWebView2Controller_Release(ctx->controller);
            ctx->controller = NULL;
        }
        if (ctx->pipe_handle != NULL && ctx->pipe_handle != INVALID_HANDLE_VALUE) {
            CloseHandle(ctx->pipe_handle);
            ctx->pipe_handle = NULL;
        }
        SecureZeroMemory(ctx->nonce, sizeof(ctx->nonce));
        free(ctx);
    }
}

static void auth_emit_payload(AuthCtx *ctx, const char *json_data, size_t json_len) {
    char prefix[96];
    int plen = 0;
    if (ctx->nonce[0] != '\0') {
        plen = snprintf(prefix, sizeof(prefix), "HEARTBEAT_AUTH_%s:", ctx->nonce);
    } else {
        plen = snprintf(prefix, sizeof(prefix), "YTM_BLOOD_AUTH_JSON:");
    }
    if (plen <= 0) return;

    if (ctx->pipe_handle != NULL && ctx->pipe_handle != INVALID_HANDLE_VALUE) {
        size_t line_len = (size_t)plen + json_len + 1;
        char *line = (char *)malloc(line_len);
        if (line != NULL) {
            memcpy(line, prefix, (size_t)plen);
            memcpy(line + plen, json_data, json_len);
            line[(size_t)plen + json_len] = '\n';

            size_t sent = 0;
            while (sent < line_len) {
                DWORD chunk = (line_len - sent > 65536u) ? 65536u : (DWORD)(line_len - sent);
                DWORD written = 0;
                if (!WriteFile(ctx->pipe_handle, line + sent, chunk, &written, NULL) || written == 0) {
                    break;
                }
                sent += (size_t)written;
            }
            SecureZeroMemory(line, line_len);
            free(line);
        }
        CloseHandle(ctx->pipe_handle);
        ctx->pipe_handle = NULL;
    } else {
        fwrite(prefix, 1, (size_t)plen, stdout);
        fwrite(json_data, 1, json_len, stdout);
        fputc('\n', stdout);
        fflush(stdout);
    }
    SecureZeroMemory(prefix, sizeof(prefix));
}

// ============================================================================
// Handler 3: ICoreWebView2GetCookiesCompletedHandler
// ============================================================================
typedef struct {
    ICoreWebView2GetCookiesCompletedHandler iface;
    volatile LONG                           ref_count;
    AuthCtx                                *ctx;
} CookieHandler;

static HRESULT STDMETHODCALLTYPE cookie_qi(
    ICoreWebView2GetCookiesCompletedHandler *This, REFIID riid, void **ppv
) {
    if (ppv == NULL) return E_POINTER;
    if (IsEqualIID(riid, &AUTH_IID_IUnknown) ||
        IsEqualIID(riid, &IID_ICoreWebView2GetCookiesCompletedHandler)) {
        *ppv = This;
        This->lpVtbl->AddRef(This);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE cookie_addref(ICoreWebView2GetCookiesCompletedHandler *This) {
    CookieHandler *self = (CookieHandler *)This;
    return (ULONG)InterlockedIncrement(&self->ref_count);
}

static ULONG STDMETHODCALLTYPE cookie_release(ICoreWebView2GetCookiesCompletedHandler *This) {
    CookieHandler *self = (CookieHandler *)This;
    LONG r = InterlockedDecrement(&self->ref_count);
    if (r == 0) {
        auth_ctx_release(self->ctx);
        free(self);
    }
    return (ULONG)r;
}

static HRESULT STDMETHODCALLTYPE cookie_invoke(
    ICoreWebView2GetCookiesCompletedHandler *This,
    HRESULT result,
    ICoreWebView2CookieList *cookieList
) {
    CookieHandler *self = (CookieHandler *)This;
    AuthCtx *ctx = self->ctx;
    ctx->cookie_in_flight = 0;

    if (ctx->finished || ctx->closed || FAILED(result) || cookieList == NULL) {
        return S_OK;
    }

    UINT count = 0;
    if (FAILED(ICoreWebView2CookieList_get_Count(cookieList, &count)) || count == 0) {
        return S_OK;
    }

    JsonBuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_push_char(&jb, '[');

    int has_sapisid = 0;
    int emitted = 0;

    for (UINT i = 0; i < count; i++) {
        ICoreWebView2Cookie *cookie = NULL;
        if (FAILED(ICoreWebView2CookieList_GetValueAtIndex(cookieList, i, &cookie)) || cookie == NULL) {
            continue;
        }

        LPWSTR wname = NULL;
        LPWSTR wval = NULL;
        ICoreWebView2Cookie_get_Name(cookie, &wname);
        ICoreWebView2Cookie_get_Value(cookie, &wval);

        if (wname != NULL) {
            if (wcscmp(wname, L"SAPISID") == 0 ||
                wcscmp(wname, L"__Secure-3PAPISID") == 0 ||
                wcscmp(wname, L"__Secure-1PAPISID") == 0) {
                has_sapisid = 1;
            }
            if (emitted > 0) jbuf_push_char(&jb, ',');
            jbuf_push_char(&jb, '[');
            jbuf_push_json_string_wide(&jb, wname);
            jbuf_push_char(&jb, ',');
            jbuf_push_json_string_wide(&jb, wval);
            jbuf_push_char(&jb, ']');
            emitted++;
        }

        if (wname != NULL) {
            SecureZeroMemory(wname, wcslen(wname) * sizeof(wchar_t));
            CoTaskMemFree(wname);
        }
        if (wval != NULL) {
            SecureZeroMemory(wval, wcslen(wval) * sizeof(wchar_t));
            CoTaskMemFree(wval);
        }
        ICoreWebView2Cookie_Release(cookie);
    }

    jbuf_push_char(&jb, ']');

    if (has_sapisid && !jb.oom && jb.data != NULL) {
        ctx->finished = 1;
        ctx->exit_code = 0;
        if (ctx->hwnd != NULL && IsWindow(ctx->hwnd)) {
            KillTimer(ctx->hwnd, AUTH_POLL_TIMER_ID);
        }
        auth_emit_payload(ctx, jb.data, jb.len);
        if (ctx->hwnd != NULL && IsWindow(ctx->hwnd)) {
            DestroyWindow(ctx->hwnd);
        }
    }

    jbuf_free(&jb);
    return S_OK;
}

static ICoreWebView2GetCookiesCompletedHandlerVtbl g_cookie_vtbl = {
    cookie_qi,
    cookie_addref,
    cookie_release,
    cookie_invoke
};

static ICoreWebView2GetCookiesCompletedHandler *cookie_handler_new(AuthCtx *ctx) {
    CookieHandler *h = (CookieHandler *)calloc(1, sizeof(CookieHandler));
    if (h == NULL) return NULL;
    h->iface.lpVtbl = &g_cookie_vtbl;
    h->ref_count = 1;
    h->ctx = auth_ctx_addref(ctx);
    return &h->iface;
}

// ============================================================================
// Handler 2: ICoreWebView2CreateCoreWebView2ControllerCompletedHandler
// ============================================================================
typedef struct {
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler iface;
    volatile LONG                                             ref_count;
    AuthCtx                                                  *ctx;
} ControllerHandler;

static HRESULT STDMETHODCALLTYPE ctrl_qi(
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This, REFIID riid, void **ppv
) {
    if (ppv == NULL) return E_POINTER;
    if (IsEqualIID(riid, &AUTH_IID_IUnknown) ||
        IsEqualIID(riid, &IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)) {
        *ppv = This;
        This->lpVtbl->AddRef(This);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE ctrl_addref(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This) {
    ControllerHandler *self = (ControllerHandler *)This;
    return (ULONG)InterlockedIncrement(&self->ref_count);
}

static ULONG STDMETHODCALLTYPE ctrl_release(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This) {
    ControllerHandler *self = (ControllerHandler *)This;
    LONG r = InterlockedDecrement(&self->ref_count);
    if (r == 0) {
        auth_ctx_release(self->ctx);
        free(self);
    }
    return (ULONG)r;
}

static HRESULT STDMETHODCALLTYPE ctrl_invoke(
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This,
    HRESULT result,
    ICoreWebView2Controller *controller
) {
    ControllerHandler *self = (ControllerHandler *)This;
    AuthCtx *ctx = self->ctx;

    if (ctx->closed) {
        if (controller != NULL) ICoreWebView2Controller_Close(controller);
        return S_OK;
    }

    if (FAILED(result) || controller == NULL) {
        fprintf(stderr, "WebView2 controller creation failed (hr=0x%08lx)\n", (unsigned long)result);
        fflush(stderr);
        if (ctx->hwnd != NULL && IsWindow(ctx->hwnd)) {
            DestroyWindow(ctx->hwnd);
        }
        return S_OK;
    }

    ICoreWebView2Controller_AddRef(controller);
    ctx->controller = controller;

    if (FAILED(ICoreWebView2Controller_get_CoreWebView2(controller, &ctx->webview)) || ctx->webview == NULL) {
        fprintf(stderr, "WebView2 get_CoreWebView2 failed\n");
        fflush(stderr);
        if (ctx->hwnd != NULL && IsWindow(ctx->hwnd)) {
            DestroyWindow(ctx->hwnd);
        }
        return S_OK;
    }

    RECT rc;
    GetClientRect(ctx->hwnd, &rc);
    ICoreWebView2Controller_put_Bounds(controller, rc);
    ICoreWebView2Controller_put_IsVisible(controller, TRUE);

    ICoreWebView2_Navigate(ctx->webview, AUTH_LOGIN_URL);
    SetTimer(ctx->hwnd, AUTH_POLL_TIMER_ID, 450, NULL);
    return S_OK;
}

static ICoreWebView2CreateCoreWebView2ControllerCompletedHandlerVtbl g_ctrl_vtbl = {
    ctrl_qi,
    ctrl_addref,
    ctrl_release,
    ctrl_invoke
};

static ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *ctrl_handler_new(AuthCtx *ctx) {
    ControllerHandler *h = (ControllerHandler *)calloc(1, sizeof(ControllerHandler));
    if (h == NULL) return NULL;
    h->iface.lpVtbl = &g_ctrl_vtbl;
    h->ref_count = 1;
    h->ctx = auth_ctx_addref(ctx);
    return &h->iface;
}

// ============================================================================
// Handler 1: ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler
// ============================================================================
typedef struct {
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler iface;
    volatile LONG                                              ref_count;
    AuthCtx                                                   *ctx;
} EnvHandler;

static HRESULT STDMETHODCALLTYPE env_qi(
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This, REFIID riid, void **ppv
) {
    if (ppv == NULL) return E_POINTER;
    if (IsEqualIID(riid, &AUTH_IID_IUnknown) ||
        IsEqualIID(riid, &IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)) {
        *ppv = This;
        This->lpVtbl->AddRef(This);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE env_addref(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This) {
    EnvHandler *self = (EnvHandler *)This;
    return (ULONG)InterlockedIncrement(&self->ref_count);
}

static ULONG STDMETHODCALLTYPE env_release(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This) {
    EnvHandler *self = (EnvHandler *)This;
    LONG r = InterlockedDecrement(&self->ref_count);
    if (r == 0) {
        auth_ctx_release(self->ctx);
        free(self);
    }
    return (ULONG)r;
}

static HRESULT STDMETHODCALLTYPE env_invoke(
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This,
    HRESULT result,
    ICoreWebView2Environment *env
) {
    EnvHandler *self = (EnvHandler *)This;
    AuthCtx *ctx = self->ctx;

    if (ctx->closed) return S_OK;

    if (FAILED(result) || env == NULL) {
        fprintf(stderr, "WebView2 environment creation failed (hr=0x%08lx). Is Microsoft Edge WebView2 Runtime installed?\n",
                (unsigned long)result);
        fflush(stderr);
        if (ctx->hwnd != NULL && IsWindow(ctx->hwnd)) {
            DestroyWindow(ctx->hwnd);
        }
        return S_OK;
    }

    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *ch = ctrl_handler_new(ctx);
    if (ch == NULL) {
        if (ctx->hwnd != NULL && IsWindow(ctx->hwnd)) DestroyWindow(ctx->hwnd);
        return S_OK;
    }
    HRESULT hr = ICoreWebView2Environment_CreateCoreWebView2Controller(env, ctx->hwnd, ch);
    ch->lpVtbl->Release(ch);
    if (FAILED(hr)) {
        fprintf(stderr, "CreateCoreWebView2Controller call failed (hr=0x%08lx)\n", (unsigned long)hr);
        fflush(stderr);
        if (ctx->hwnd != NULL && IsWindow(ctx->hwnd)) DestroyWindow(ctx->hwnd);
    }
    return S_OK;
}

static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandlerVtbl g_env_vtbl = {
    env_qi,
    env_addref,
    env_release,
    env_invoke
};

static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *env_handler_new(AuthCtx *ctx) {
    EnvHandler *h = (EnvHandler *)calloc(1, sizeof(EnvHandler));
    if (h == NULL) return NULL;
    h->iface.lpVtbl = &g_env_vtbl;
    h->ref_count = 1;
    h->ctx = auth_ctx_addref(ctx);
    return &h->iface;
}

// ============================================================================
// Auth Window Proc
// ============================================================================
static void poll_ytm_cookies(AuthCtx *ctx) {
    if (ctx == NULL || ctx->finished || ctx->closed || ctx->cookie_in_flight || ctx->webview == NULL) {
        return;
    }

    LPWSTR source = NULL;
    if (FAILED(ICoreWebView2_get_Source(ctx->webview, &source)) || source == NULL) {
        return;
    }

    // Strict origin boundary check: prevents matching https://music.youtube.com.evil.com/
    int on_ytm = (wcsncmp(source, AUTH_YTM_ORIGIN, 25) == 0 &&
                  (source[25] == L'\0' || source[25] == L'/' || source[25] == L'?' || source[25] == L'#'));
    CoTaskMemFree(source);
    if (!on_ytm) return;

    ICoreWebView2_2 *wv2 = NULL;
    if (FAILED(ICoreWebView2_QueryInterface(ctx->webview, &IID_ICoreWebView2_2, (void **)&wv2)) || wv2 == NULL) {
        return;
    }

    ICoreWebView2CookieManager *mgr = NULL;
    if (SUCCEEDED(ICoreWebView2_2_get_CookieManager(wv2, &mgr)) && mgr != NULL) {
        ICoreWebView2GetCookiesCompletedHandler *ch = cookie_handler_new(ctx);
        if (ch != NULL) {
            ctx->cookie_in_flight = 1;
            HRESULT hr = ICoreWebView2CookieManager_GetCookies(mgr, AUTH_YTM_ORIGIN, ch);
            ch->lpVtbl->Release(ch);
            if (FAILED(hr)) {
                ctx->cookie_in_flight = 0;
            }
        }
        ICoreWebView2CookieManager_Release(mgr);
    }

    ICoreWebView2_2_Release(wv2);
}

static LRESULT CALLBACK auth_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    AuthCtx *ctx = (AuthCtx *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (msg) {
        case WM_NCCREATE: {
            CREATESTRUCTW *cs = (CREATESTRUCTW *)lParam;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        case WM_SIZE:
            if (ctx != NULL && ctx->controller != NULL) {
                RECT rc;
                GetClientRect(hwnd, &rc);
                ICoreWebView2Controller_put_Bounds(ctx->controller, rc);
            }
            return 0;

        case WM_TIMER:
            if (wParam == AUTH_POLL_TIMER_ID && ctx != NULL) {
                poll_ytm_cookies(ctx);
            }
            return 0;

        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, AUTH_POLL_TIMER_ID);
            if (ctx != NULL) {
                ctx->closed = 1;
                if (ctx->webview != NULL) {
                    ICoreWebView2_Release(ctx->webview);
                    ctx->webview = NULL;
                }
                if (ctx->controller != NULL) {
                    ICoreWebView2Controller_Close(ctx->controller);
                    ICoreWebView2Controller_Release(ctx->controller);
                    ctx->controller = NULL;
                }
                ctx->hwnd = NULL;
                PostQuitMessage((int)ctx->exit_code);
            } else {
                PostQuitMessage(1);
            }
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

static void create_dir_recursive_w(const wchar_t *path) {
    if (!path || path[0] == L'\0') return;
    size_t len = wcslen(path);
    wchar_t *tmp = (wchar_t *)malloc((len + 1) * sizeof(wchar_t));
    if (!tmp) return;
    memcpy(tmp, path, (len + 1) * sizeof(wchar_t));
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == L'\\' || tmp[i] == L'/') {
            if (i == 2 && tmp[1] == L':') continue;
            wchar_t saved = tmp[i];
            tmp[i] = L'\0';
            CreateDirectoryW(tmp, NULL);
            tmp[i] = saved;
        }
    }
    CreateDirectoryW(tmp, NULL);
    free(tmp);
}

// ============================================================================
// Public Entrypoint
// ============================================================================
int32_t ytm_auth_webview_run(const uint8_t *profile_dir, size_t profile_len) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    HRESULT hr_co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    // Prefer per-launch HEARTBEAT_AUTH_PROFILE env var over fallback profile_dir argument
    wchar_t *profile_w = NULL;
    {
        wchar_t env_prof[32768];
        DWORD elen = GetEnvironmentVariableW(L"HEARTBEAT_AUTH_PROFILE", env_prof, 32768);
        if (elen > 0 && elen < 32768) {
            profile_w = _wcsdup(env_prof);
            if (profile_w != NULL) {
                create_dir_recursive_w(profile_w);
            }
        }
    }
    if (profile_w == NULL && profile_dir != NULL && profile_len > 0 && profile_len <= (size_t)INT_MAX) {
        int needed = MultiByteToWideChar(CP_UTF8, 0, (const char *)profile_dir, (int)profile_len, NULL, 0);
        if (needed > 0) {
            profile_w = (wchar_t *)calloc((size_t)needed + 1, sizeof(wchar_t));
            if (profile_w != NULL) {
                MultiByteToWideChar(CP_UTF8, 0, (const char *)profile_dir, (int)profile_len, profile_w, needed);
                profile_w[needed] = L'\0';
                create_dir_recursive_w(profile_w);
            }
        }
    }

    AuthCtx *ctx = (AuthCtx *)calloc(1, sizeof(AuthCtx));
    if (ctx == NULL) {
        free(profile_w);
        if (SUCCEEDED(hr_co)) CoUninitialize();
        return 1;
    }
    ctx->ref_count = 1;
    ctx->exit_code = 1;
    ctx->pipe_handle = NULL;

    // Read per-launch nonce & dedicated write-pipe handle from environment
    {
        wchar_t wnonce[128];
        DWORD nlen = GetEnvironmentVariableW(L"HEARTBEAT_AUTH_NONCE", wnonce, 128);
        if (nlen > 0 && nlen <= 64) {
            int valid = 1;
            for (DWORD i = 0; i < nlen; i++) {
                wchar_t c = wnonce[i];
                if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F'))) {
                    valid = 0;
                    break;
                }
            }
            if (valid) {
                for (DWORD i = 0; i < nlen; i++) {
                    ctx->nonce[i] = (char)wnonce[i];
                }
                ctx->nonce[nlen] = '\0';
            }
        }
        SecureZeroMemory(wnonce, sizeof(wnonce));

        wchar_t wpipe[64];
        DWORD plen = GetEnvironmentVariableW(L"HEARTBEAT_AUTH_PIPE", wpipe, 64);
        if (plen > 0 && plen < 64) {
            wchar_t *endp = NULL;
            unsigned long long raw_h = wcstoull(wpipe, &endp, 10);
            if (endp != wpipe && *endp == L'\0' && raw_h != 0) {
                HANDLE h = (HANDLE)(uintptr_t)raw_h;
                if (h != INVALID_HANDLE_VALUE) {
                    SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
                    ctx->pipe_handle = h;
                }
            }
        }
    }

    HINSTANCE hinst = GetModuleHandleW(NULL);
    const wchar_t *cls_name = L"HeartbeatAuthWebViewClass";

    HBRUSH bg_brush = CreateSolidBrush(RGB(14, 14, 18));

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = auth_wndproc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = bg_brush;
    wc.lpszClassName = cls_name;
    RegisterClassExW(&wc);

    // DPI-scaled 520x720 logical client area, centered on primary monitor work area
    UINT dpi = GetDpiForSystem();
    if (dpi == 0) dpi = 96;
    RECT rc = { 0, 0, MulDiv(520, (int)dpi, 96), MulDiv(720, (int)dpi, 96) };
    DWORD style = WS_OVERLAPPEDWINDOW;
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, dpi);
    int win_w = rc.right - rc.left;
    int win_h = rc.bottom - rc.top;

    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int win_x = work.left + ((work.right - work.left) - win_w) / 2;
    int win_y = work.top + ((work.bottom - work.top) - win_h) / 2;

    HWND hwnd = CreateWindowExW(
        0,
        cls_name,
        L"Sign in to YouTube Music \u2014 Heartbeat",
        style,
        win_x, win_y, win_w, win_h,
        NULL, NULL, hinst, ctx
    );

    if (hwnd == NULL) {
        fprintf(stderr, "Failed to create Google sign-in window\n");
        fflush(stderr);
        DeleteObject(bg_brush);
        UnregisterClassW(cls_name, hinst);
        free(profile_w);
        auth_ctx_release(ctx);
        if (SUCCEEDED(hr_co)) CoUninitialize();
        return 1;
    }

    ctx->hwnd = hwnd;

    // Immersive dark titlebar
    DWORD dark = 1u;
    if (FAILED(DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *eh = env_handler_new(ctx);
    if (eh == NULL) {
        DestroyWindow(hwnd);
    } else {
        HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(NULL, profile_w, NULL, eh);
        eh->lpVtbl->Release(eh);
        if (FAILED(hr)) {
            fprintf(stderr, "CreateCoreWebView2EnvironmentWithOptions failed (hr=0x%08lx)\n", (unsigned long)hr);
            fflush(stderr);
            DestroyWindow(hwnd);
        }
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    int32_t exit_code = ctx->exit_code;

    UnregisterClassW(cls_name, hinst);
    DeleteObject(bg_brush);
    free(profile_w);
    auth_ctx_release(ctx);

    if (SUCCEEDED(hr_co)) CoUninitialize();
    return exit_code;
}
