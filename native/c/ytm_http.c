#include "ytm_native.h"

#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <shlobj.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <limits.h>
#include <ctype.h>

#define YTM_HTTP_MAX_BODY_BYTES (32u * 1024u * 1024u)
#define YTM_AUTH_MAX_PIPE_BYTES (512u * 1024u)

// Local GUID for FOLDERID_LocalAppData (avoids linker export discrepancies)
static const GUID YTM_FOLDERID_LocalAppData =
    { 0xF1B32785, 0x6FBA, 0x4FCF, { 0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91 } };

// ============================================================================
// Persistent WinHTTP Session (lazy thread-safe init via InitOnceExecuteOnce)
// ============================================================================

static INIT_ONCE g_http_init_once = INIT_ONCE_STATIC_INIT;
static HINTERNET g_http_session = NULL;

static BOOL CALLBACK ytm_http_init_session_cb(PINIT_ONCE init_once, PVOID param, PVOID *ctx) {
    (void)init_once;
    (void)param;
    (void)ctx;

    HINTERNET sess = WinHttpOpen(
        L"Heartbeat/0.1",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );
    if (!sess) {
        sess = WinHttpOpen(
            L"Heartbeat/0.1",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0
        );
    }
    if (!sess) {
        return FALSE;
    }

#ifdef WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL
    {
        DWORD proto = WINHTTP_PROTOCOL_FLAG_HTTP2;
        WinHttpSetOption(sess, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &proto, sizeof(proto));
    }
#endif

#ifdef WINHTTP_OPTION_DECOMPRESSION
    {
        DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(sess, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
    }
#endif

    // Resolve: 10s, Connect: 10s, Send: 20s, Receive: 20s
    WinHttpSetTimeouts(sess, 10000, 10000, 20000, 20000);

    g_http_session = sess;
    return TRUE;
}

static HINTERNET ytm_http_get_session(void) {
    if (!InitOnceExecuteOnce(&g_http_init_once, ytm_http_init_session_cb, NULL, NULL)) {
        return NULL;
    }
    return g_http_session;
}

// ============================================================================
// Thread-Safe Ref-Counted WinHTTP hConnect LRU Pool (HTTP/2 Connection Reuse)
// ============================================================================

#define YTM_HTTP_CONN_POOL_SIZE 8

typedef struct YtmHttpConnEntry {
    wchar_t host[260];
    INTERNET_PORT port;
    HINTERNET hConnect;
    volatile LONG ref_count;
    uint64_t last_used;
} YtmHttpConnEntry;

static SRWLOCK g_http_conn_lock = SRWLOCK_INIT;
static YtmHttpConnEntry *g_http_conn_pool[YTM_HTTP_CONN_POOL_SIZE] = {0};
static uint64_t g_http_conn_tick = 0;

static void ytm_http_conn_release(YtmHttpConnEntry *e) {
    if (!e) return;
    if (InterlockedDecrement(&e->ref_count) == 0) {
        if (e->hConnect) {
            WinHttpCloseHandle(e->hConnect);
        }
        free(e);
    }
}

static YtmHttpConnEntry *ytm_http_conn_acquire(HINTERNET sess, const wchar_t *whost, INTERNET_PORT port) {
    if (!sess || !whost) return NULL;
    size_t hlen = wcslen(whost);
    if (hlen == 0 || hlen >= 260) {
        // Fallback: uncached single-use entry
        HINTERNET hConn = WinHttpConnect(sess, whost, port, 0);
        if (!hConn) return NULL;
        YtmHttpConnEntry *e = (YtmHttpConnEntry *)calloc(1, sizeof(YtmHttpConnEntry));
        if (!e) {
            WinHttpCloseHandle(hConn);
            return NULL;
        }
        e->port = port;
        e->hConnect = hConn;
        e->ref_count = 1;
        return e;
    }

    AcquireSRWLockExclusive(&g_http_conn_lock);
    for (int i = 0; i < YTM_HTTP_CONN_POOL_SIZE; i++) {
        YtmHttpConnEntry *e = g_http_conn_pool[i];
        if (e && e->port == port && _wcsicmp(e->host, whost) == 0) {
            e->last_used = ++g_http_conn_tick;
            InterlockedIncrement(&e->ref_count);
            ReleaseSRWLockExclusive(&g_http_conn_lock);
            return e;
        }
    }
    ReleaseSRWLockExclusive(&g_http_conn_lock);

    HINTERNET hConn = WinHttpConnect(sess, whost, port, 0);
    if (!hConn) return NULL;

    YtmHttpConnEntry *fresh = (YtmHttpConnEntry *)calloc(1, sizeof(YtmHttpConnEntry));
    if (!fresh) {
        WinHttpCloseHandle(hConn);
        return NULL;
    }
    memcpy(fresh->host, whost, (hlen + 1) * sizeof(wchar_t));
    fresh->port = port;
    fresh->hConnect = hConn;
    fresh->ref_count = 2; // 1 for pool + 1 for caller

    YtmHttpConnEntry *evicted = NULL;
    AcquireSRWLockExclusive(&g_http_conn_lock);
    // Check if another thread inserted the same host:port concurrently
    for (int i = 0; i < YTM_HTTP_CONN_POOL_SIZE; i++) {
        YtmHttpConnEntry *e = g_http_conn_pool[i];
        if (e && e->port == port && _wcsicmp(e->host, whost) == 0) {
            e->last_used = ++g_http_conn_tick;
            InterlockedIncrement(&e->ref_count);
            ReleaseSRWLockExclusive(&g_http_conn_lock);
            // Discard duplicate fresh handle
            WinHttpCloseHandle(fresh->hConnect);
            free(fresh);
            return e;
        }
    }

    int slot = -1;
    uint64_t oldest_tick = UINT64_MAX;
    for (int i = 0; i < YTM_HTTP_CONN_POOL_SIZE; i++) {
        if (!g_http_conn_pool[i]) {
            slot = i;
            break;
        }
        if (g_http_conn_pool[i]->last_used < oldest_tick) {
            oldest_tick = g_http_conn_pool[i]->last_used;
            slot = i;
        }
    }
    fresh->last_used = ++g_http_conn_tick;
    evicted = g_http_conn_pool[slot];
    g_http_conn_pool[slot] = fresh;
    ReleaseSRWLockExclusive(&g_http_conn_lock);

    if (evicted) {
        ytm_http_conn_release(evicted);
    }
    return fresh;
}

// ============================================================================
// UTF-8 <-> UTF-16 & Local AppData Helpers
// ============================================================================

static int bytes_contain_nul(const uint8_t *src, size_t len) {
    return (src != NULL && len > 0 && memchr(src, '\0', len) != NULL);
}

static int bytes_contain_crlf_or_nul(const uint8_t *src, size_t len) {
    if (!src || len == 0) return 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = src[i];
        if (c == '\0' || c == '\r' || c == '\n') {
            return 1;
        }
    }
    return 0;
}

static wchar_t *utf8_to_wide_alloc(const uint8_t *src, size_t len, int *out_wlen) {
    if (len == 0) {
        wchar_t *w = (wchar_t *)calloc(1, sizeof(wchar_t));
        if (out_wlen) *out_wlen = 0;
        return w;
    }
    if (!src || len > (size_t)INT_MAX) {
        return NULL;
    }
    int needed = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, NULL, 0);
    if (needed <= 0) {
        return NULL;
    }
    wchar_t *buf = (wchar_t *)malloc(((size_t)needed + 1) * sizeof(wchar_t));
    if (!buf) {
        return NULL;
    }
    int written = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, buf, needed);
    if (written <= 0) {
        free(buf);
        return NULL;
    }
    buf[written] = L'\0';
    if (out_wlen) *out_wlen = written;
    return buf;
}

static size_t get_local_appdata_wide(wchar_t *out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    out[0] = L'\0';

    PWSTR kf_path = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&YTM_FOLDERID_LocalAppData, 0, NULL, &kf_path)) && kf_path != NULL) {
        size_t len = wcslen(kf_path);
        if (len > 0 && len < out_cap) {
            memcpy(out, kf_path, (len + 1) * sizeof(wchar_t));
            CoTaskMemFree(kf_path);
            return len;
        }
        CoTaskMemFree(kf_path);
    }

    if (out_cap >= MAX_PATH) {
        if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, SHGFP_TYPE_CURRENT, out))) {
            size_t len = wcslen(out);
            if (len > 0 && len < out_cap) {
                return len;
            }
        }
    }

    DWORD wlen = GetEnvironmentVariableW(L"LOCALAPPDATA", out, (DWORD)(out_cap > (size_t)MAXDWORD ? (size_t)MAXDWORD : out_cap));
    if (wlen > 0 && (size_t)wlen < out_cap) {
        return (size_t)wlen;
    }
    out[0] = L'\0';
    return 0;
}

// ============================================================================
// HTTP Response Handle
// ============================================================================

typedef struct YtmHttpResponse {
    int32_t status;
    uint8_t *body;
    size_t body_len;
} YtmHttpResponse;

static int ascii_starts_with_ci(const uint8_t *buf, size_t len, const char *prefix) {
    size_t plen = strlen(prefix);
    if (len < plen) return 0;
    for (size_t i = 0; i < plen; i++) {
        if (tolower((unsigned char)buf[i]) != tolower((unsigned char)prefix[i])) {
            return 0;
        }
    }
    return 1;
}

static int headers_have_credentials(const uint8_t *headers_crlf, size_t headers_len) {
    if (!headers_crlf || headers_len == 0) return 0;
    size_t pos = 0;
    while (pos < headers_len) {
        size_t line_start = pos;
        while (pos < headers_len && headers_crlf[pos] != '\n' && headers_crlf[pos] != '\r') {
            pos++;
        }
        size_t line_end = pos;
        while (pos < headers_len && (headers_crlf[pos] == '\r' || headers_crlf[pos] == '\n')) {
            pos++;
        }
        while (line_start < line_end && (headers_crlf[line_start] == ' ' || headers_crlf[line_start] == '\t')) {
            line_start++;
        }
        size_t line_len = line_end - line_start;
        if (ascii_starts_with_ci(headers_crlf + line_start, line_len, "cookie:") ||
            ascii_starts_with_ci(headers_crlf + line_start, line_len, "authorization:")) {
            return 1;
        }
    }
    return 0;
}

static void add_headers_crlf(HINTERNET hRequest, const uint8_t *headers_crlf, size_t headers_len) {
    if (!headers_crlf || headers_len == 0) {
        return;
    }
    size_t pos = 0;
    while (pos < headers_len) {
        size_t line_start = pos;
        while (pos < headers_len && headers_crlf[pos] != '\n' && headers_crlf[pos] != '\r') {
            pos++;
        }
        size_t line_len = pos - line_start;
        while (pos < headers_len && (headers_crlf[pos] == '\r' || headers_crlf[pos] == '\n')) {
            pos++;
        }
        if (line_len == 0) {
            continue;
        }
        int wlen = 0;
        wchar_t *wline = utf8_to_wide_alloc(headers_crlf + line_start, line_len, &wlen);
        if (wline && wlen > 0) {
            WinHttpAddRequestHeaders(
                hRequest,
                wline,
                (DWORD)wlen,
                WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE
            );
            SecureZeroMemory(wline, ((size_t)wlen + 1) * sizeof(wchar_t));
        }
        free(wline);
    }
}

uint64_t ytm_http_send(
    const uint8_t *method, size_t method_len,
    const uint8_t *url, size_t url_len,
    const uint8_t *headers_crlf, size_t headers_len,
    const uint8_t *body, size_t body_len
) {
    if (!method || method_len == 0 || !url || url_len == 0) {
        return 0;
    }
    if (body_len > (size_t)MAXDWORD) {
        return 0;
    }
    // Reject embedded NUL bytes (and CR/LF in method/url)
    if (bytes_contain_crlf_or_nul(method, method_len) ||
        bytes_contain_crlf_or_nul(url, url_len) ||
        bytes_contain_nul(headers_crlf, headers_len)) {
        return 0;
    }

    HINTERNET sess = ytm_http_get_session();
    if (!sess) {
        return 0;
    }

    int wmethod_len = 0;
    wchar_t *wmethod = utf8_to_wide_alloc(method, method_len, &wmethod_len);
    int wurl_len = 0;
    wchar_t *wurl = utf8_to_wide_alloc(url, url_len, &wurl_len);
    if (!wmethod || !wurl) {
        free(wmethod);
        free(wurl);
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
        uc.dwPasswordLength > 0) {
        free(wmethod);
        free(wurl);
        return 0;
    }

    wchar_t *whost = (wchar_t *)malloc(((size_t)uc.dwHostNameLength + 1) * sizeof(wchar_t));
    size_t path_len = uc.dwUrlPathLength;
    size_t extra_len = uc.dwExtraInfoLength;
    size_t full_path_len = (path_len > 0 ? path_len : 1) + extra_len;
    wchar_t *wpath = (wchar_t *)malloc((full_path_len + 1) * sizeof(wchar_t));
    if (!whost || !wpath) {
        free(whost);
        free(wpath);
        free(wmethod);
        free(wurl);
        return 0;
    }

    memcpy(whost, uc.lpszHostName, uc.dwHostNameLength * sizeof(wchar_t));
    whost[uc.dwHostNameLength] = L'\0';

    size_t wp = 0;
    if (path_len > 0) {
        memcpy(wpath, uc.lpszUrlPath, path_len * sizeof(wchar_t));
        wp = path_len;
    } else {
        wpath[0] = L'/';
        wp = 1;
    }
    if (extra_len > 0 && uc.lpszExtraInfo) {
        memcpy(wpath + wp, uc.lpszExtraInfo, extra_len * sizeof(wchar_t));
        wp += extra_len;
    }
    wpath[wp] = L'\0';

    YtmHttpConnEntry *conn = ytm_http_conn_acquire(sess, whost, uc.nPort);
    free(whost);
    if (!conn) {
        free(wpath);
        free(wmethod);
        free(wurl);
        return 0;
    }

    HINTERNET hRequest = WinHttpOpenRequest(
        conn->hConnect,
        wmethod,
        wpath,
        NULL,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE
    );
    free(wpath);
    free(wmethod);
    free(wurl);

    if (!hRequest) {
        ytm_http_conn_release(conn);
        return 0;
    }

    // Disable automatic WinHTTP cookie jar so Blood's explicit Cookie header is never altered
    {
        DWORD disable_flags = WINHTTP_DISABLE_COOKIES;
        WinHttpSetOption(hRequest, WINHTTP_OPTION_DISABLE_FEATURE, &disable_flags, sizeof(disable_flags));
    }

    // Prevent credential forwarding on redirects; never allow HTTPS -> HTTP downgrade
    {
        DWORD redir_policy = headers_have_credentials(headers_crlf, headers_len)
            ? WINHTTP_OPTION_REDIRECT_POLICY_NEVER
            : WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redir_policy, sizeof(redir_policy));
    }

    add_headers_crlf(hRequest, headers_crlf, headers_len);

    LPVOID send_ptr = (body && body_len > 0) ? (LPVOID)body : WINHTTP_NO_REQUEST_DATA;
    DWORD send_len = (body && body_len > 0) ? (DWORD)body_len : 0;

    BOOL ok = WinHttpSendRequest(
        hRequest,
        WINHTTP_NO_ADDITIONAL_HEADERS,
        0,
        send_ptr,
        send_len,
        send_len,
        0
    );
    if (ok) {
        ok = WinHttpReceiveResponse(hRequest, NULL);
    }

    if (!ok) {
        WinHttpCloseHandle(hRequest);
        ytm_http_conn_release(conn);
        return 0;
    }

    DWORD status_code = 0;
    DWORD status_size = sizeof(status_code);
    if (!WinHttpQueryHeaders(
            hRequest,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status_code,
            &status_size,
            WINHTTP_NO_HEADER_INDEX
        )) {
        WinHttpCloseHandle(hRequest);
        ytm_http_conn_release(conn);
        return 0;
    }

    size_t cap = 4096;
    size_t total = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) {
        WinHttpCloseHandle(hRequest);
        ytm_http_conn_release(conn);
        return 0;
    }

    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &avail)) {
            ok = FALSE;
            break;
        }
        if (avail == 0) {
            break;
        }
        // Hard 32 MiB cap (also protects against gzip/deflate decompression bombs)
        if ((size_t)avail > YTM_HTTP_MAX_BODY_BYTES - total) {
            ok = FALSE;
            break;
        }
        size_t needed_total = total + (size_t)avail;
        if (needed_total > cap) {
            size_t new_cap = cap;
            while (new_cap < needed_total) {
                if (new_cap >= YTM_HTTP_MAX_BODY_BYTES / 2) {
                    new_cap = YTM_HTTP_MAX_BODY_BYTES;
                    break;
                }
                new_cap *= 2;
            }
            if (new_cap > YTM_HTTP_MAX_BODY_BYTES) {
                new_cap = YTM_HTTP_MAX_BODY_BYTES;
            }
            uint8_t *nb = (uint8_t *)realloc(buf, new_cap);
            if (!nb) {
                ok = FALSE;
                break;
            }
            buf = nb;
            cap = new_cap;
        }
        DWORD read_now = 0;
        if (!WinHttpReadData(hRequest, buf + total, avail, &read_now)) {
            ok = FALSE;
            break;
        }
        if (read_now == 0) {
            break;
        }
        if ((size_t)read_now > YTM_HTTP_MAX_BODY_BYTES - total) {
            ok = FALSE;
            break;
        }
        total += (size_t)read_now;
    }

    WinHttpCloseHandle(hRequest);
    ytm_http_conn_release(conn);

    if (!ok) {
        free(buf);
        return 0;
    }

    YtmHttpResponse *resp = (YtmHttpResponse *)malloc(sizeof(YtmHttpResponse));
    if (!resp) {
        free(buf);
        return 0;
    }
    resp->status = (int32_t)status_code;
    resp->body = buf;
    resp->body_len = total;
    return (uint64_t)(uintptr_t)resp;
}

int32_t ytm_http_status(uint64_t handle) {
    if (handle == 0) {
        return -1;
    }
    const YtmHttpResponse *resp = (const YtmHttpResponse *)(uintptr_t)handle;
    return resp->status;
}

uint64_t ytm_http_body_len(uint64_t handle) {
    if (handle == 0) {
        return 0;
    }
    const YtmHttpResponse *resp = (const YtmHttpResponse *)(uintptr_t)handle;
    return (uint64_t)resp->body_len;
}

uint64_t ytm_http_body_copy(uint64_t handle, uint8_t *out, size_t out_len) {
    if (handle == 0 || !out || out_len == 0) {
        return 0;
    }
    const YtmHttpResponse *resp = (const YtmHttpResponse *)(uintptr_t)handle;
    size_t n = resp->body_len < out_len ? resp->body_len : out_len;
    if (n > 0 && resp->body) {
        memcpy(out, resp->body, n);
    }
    return (uint64_t)n;
}

void ytm_http_free(uint64_t handle) {
    if (handle == 0) {
        return;
    }
    YtmHttpResponse *resp = (YtmHttpResponse *)(uintptr_t)handle;
    free(resp->body);
    free(resp);
}

// ============================================================================
// Local AppData Path
// ============================================================================

int32_t ytm_local_appdata(uint8_t *out, size_t out_len) {
    wchar_t wpath[32768];
    size_t wlen = get_local_appdata_wide(wpath, 32768);
    if (wlen == 0 || wlen > (size_t)INT_MAX) {
        return -1;
    }

    int needed = WideCharToMultiByte(CP_UTF8, 0, wpath, (int)wlen, NULL, 0, NULL, NULL);
    if (needed <= 0) {
        return -1;
    }
    if (!out || out_len < (size_t)needed) {
        return -(int32_t)needed;
    }
    int written = WideCharToMultiByte(CP_UTF8, 0, wpath, (int)wlen, (char *)out, (int)out_len, NULL, NULL);
    if (written <= 0) {
        return -1;
    }
    return (int32_t)written;
}

// Windows DPAPI (CryptProtectData / CryptUnprotectData)
// ============================================================================

int32_t ytm_dpapi_protect(const uint8_t *in_ptr, size_t in_len, uint8_t *out_ptr, size_t out_len) {
    if ((in_len > 0 && !in_ptr) || in_len > (size_t)MAXDWORD) {
        return -1;
    }

    DATA_BLOB in_blob;
    in_blob.cbData = (DWORD)in_len;
    in_blob.pbData = (BYTE *)(in_len > 0 ? in_ptr : (const uint8_t *)"");

    DATA_BLOB out_blob;
    memset(&out_blob, 0, sizeof(out_blob));

    if (!CryptProtectData(&in_blob, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
        return -1;
    }

    if (out_blob.cbData > (DWORD)INT32_MAX) {
        if (out_blob.pbData && out_blob.cbData > 0) SecureZeroMemory(out_blob.pbData, out_blob.cbData);
        LocalFree(out_blob.pbData);
        return -1;
    }

    int32_t needed = (int32_t)out_blob.cbData;
    if (!out_ptr || out_len < (size_t)needed) {
        if (out_blob.pbData && out_blob.cbData > 0) SecureZeroMemory(out_blob.pbData, out_blob.cbData);
        LocalFree(out_blob.pbData);
        return -needed;
    }

    if (needed > 0) {
        memcpy(out_ptr, out_blob.pbData, (size_t)needed);
    }
    if (out_blob.pbData && out_blob.cbData > 0) SecureZeroMemory(out_blob.pbData, out_blob.cbData);
    LocalFree(out_blob.pbData);
    return needed;
}

int32_t ytm_dpapi_unprotect(const uint8_t *in_ptr, size_t in_len, uint8_t *out_ptr, size_t out_len) {
    if (!in_ptr || in_len == 0 || in_len > (size_t)MAXDWORD) {
        return -1;
    }

    DATA_BLOB in_blob;
    in_blob.cbData = (DWORD)in_len;
    in_blob.pbData = (BYTE *)in_ptr;

    DATA_BLOB out_blob;
    memset(&out_blob, 0, sizeof(out_blob));

    if (!CryptUnprotectData(&in_blob, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
        return -1;
    }

    if (out_blob.cbData > (DWORD)INT32_MAX) {
        if (out_blob.pbData && out_blob.cbData > 0) SecureZeroMemory(out_blob.pbData, out_blob.cbData);
        LocalFree(out_blob.pbData);
        return -1;
    }

    int32_t needed = (int32_t)out_blob.cbData;
    if (needed == 0) {
        if (out_blob.pbData) LocalFree(out_blob.pbData);
        return 0;
    }
    if (!out_ptr || out_len < (size_t)needed) {
        if (out_blob.pbData && out_blob.cbData > 0) SecureZeroMemory(out_blob.pbData, out_blob.cbData);
        LocalFree(out_blob.pbData);
        return -needed;
    }

    memcpy(out_ptr, out_blob.pbData, (size_t)needed);
    if (out_blob.pbData && out_blob.cbData > 0) SecureZeroMemory(out_blob.pbData, out_blob.cbData);
    LocalFree(out_blob.pbData);
    return needed;
}

// ============================================================================
// Unix Epoch Seconds
// ============================================================================

uint64_t ytm_unix_secs(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli;
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;

    const uint64_t WINDOWS_TO_UNIX_EPOCH_100NS = 116444736000000000ULL;
    if (uli.QuadPart < WINDOWS_TO_UNIX_EPOCH_100NS) {
        return 0;
    }
    return (uli.QuadPart - WINDOWS_TO_UNIX_EPOCH_100NS) / 10000000ULL;
}

// ============================================================================
// Ephemeral Auth Subprocess Helpers (CSPRNG, Env Block, Recursive Dir Delete)
// ============================================================================

static int generate_random_hex(char out_hex[33]) {
    uint8_t rnd[16];
    HCRYPTPROV hProv = 0;
    BOOL ok = CryptAcquireContextW(&hProv, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT | CRYPT_SILENT);
    if (!ok) {
        ok = CryptAcquireContextW(&hProv, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT | CRYPT_SILENT);
    }
    if (!ok) {
        return 0;
    }
    BOOL gen = CryptGenRandom(hProv, (DWORD)sizeof(rnd), rnd);
    CryptReleaseContext(hProv, 0);
    if (!gen) {
        SecureZeroMemory(rnd, sizeof(rnd));
        return 0;
    }
    static const char HEX[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(rnd); i++) {
        out_hex[i * 2] = HEX[(rnd[i] >> 4) & 0xF];
        out_hex[i * 2 + 1] = HEX[rnd[i] & 0xF];
    }
    out_hex[32] = '\0';
    SecureZeroMemory(rnd, sizeof(rnd));
    return 1;
}

static int env_entry_matches_key(const wchar_t *entry, const wchar_t *key_eq) {
    size_t klen = wcslen(key_eq);
    return _wcsnicmp(entry, key_eq, klen) == 0;
}

static wchar_t *build_auth_env_block(
    const wchar_t *nonce_w,
    const wchar_t *profile_w,
    const wchar_t *pipe_w,
    size_t *out_wchars
) {
    if (out_wchars) *out_wchars = 0;
    LPWCH cur_env = GetEnvironmentStringsW();
    if (!cur_env) return NULL;

    size_t total = 1; // final NUL terminator
    for (const wchar_t *p = cur_env; *p != L'\0'; p += wcslen(p) + 1) {
        if (env_entry_matches_key(p, L"HEARTBEAT_AUTH_NONCE=") ||
            env_entry_matches_key(p, L"HEARTBEAT_AUTH_PROFILE=") ||
            env_entry_matches_key(p, L"HEARTBEAT_AUTH_PIPE=")) {
            continue;
        }
        total += wcslen(p) + 1;
    }

    size_t e1_len = wcslen(L"HEARTBEAT_AUTH_NONCE=") + wcslen(nonce_w) + 1;
    size_t e2_len = wcslen(L"HEARTBEAT_AUTH_PROFILE=") + wcslen(profile_w) + 1;
    size_t e3_len = wcslen(L"HEARTBEAT_AUTH_PIPE=") + wcslen(pipe_w) + 1;
    total += e1_len + e2_len + e3_len;

    wchar_t *block = (wchar_t *)malloc(total * sizeof(wchar_t));
    if (!block) {
        FreeEnvironmentStringsW(cur_env);
        return NULL;
    }

    size_t pos = 0;
    for (const wchar_t *p = cur_env; *p != L'\0'; ) {
        size_t len = wcslen(p);
        if (!env_entry_matches_key(p, L"HEARTBEAT_AUTH_NONCE=") &&
            !env_entry_matches_key(p, L"HEARTBEAT_AUTH_PROFILE=") &&
            !env_entry_matches_key(p, L"HEARTBEAT_AUTH_PIPE=")) {
            memcpy(block + pos, p, (len + 1) * sizeof(wchar_t));
            pos += len + 1;
        }
        p += len + 1;
    }
    FreeEnvironmentStringsW(cur_env);

    pos += (size_t)swprintf(block + pos, total - pos, L"HEARTBEAT_AUTH_NONCE=%ls", nonce_w) + 1;
    pos += (size_t)swprintf(block + pos, total - pos, L"HEARTBEAT_AUTH_PROFILE=%ls", profile_w) + 1;
    pos += (size_t)swprintf(block + pos, total - pos, L"HEARTBEAT_AUTH_PIPE=%ls", pipe_w) + 1;
    block[pos++] = L'\0';

    if (out_wchars) *out_wchars = total;
    return block;
}

static BOOL delete_dir_recursive_once_w(const wchar_t *dir_path) {
    if (!dir_path || dir_path[0] == L'\0') return TRUE;

    DWORD attrs = GetFileAttributesW(dir_path);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return TRUE;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        SetFileAttributesW(dir_path, FILE_ATTRIBUTE_NORMAL);
        return DeleteFileW(dir_path);
    }
    // Never recurse into symlinks / junctions
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        return RemoveDirectoryW(dir_path);
    }

    size_t dlen = wcslen(dir_path);
    wchar_t *pattern = (wchar_t *)malloc((dlen + 3) * sizeof(wchar_t));
    if (!pattern) return FALSE;
    memcpy(pattern, dir_path, dlen * sizeof(wchar_t));
    pattern[dlen] = L'\\';
    pattern[dlen + 1] = L'*';
    pattern[dlen + 2] = L'\0';

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(pattern, &fd);
    free(pattern);

    BOOL all_ok = TRUE;
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
                continue;
            }
            size_t nlen = wcslen(fd.cFileName);
            wchar_t *child = (wchar_t *)malloc((dlen + 1 + nlen + 1) * sizeof(wchar_t));
            if (!child) {
                all_ok = FALSE;
                continue;
            }
            memcpy(child, dir_path, dlen * sizeof(wchar_t));
            child[dlen] = L'\\';
            memcpy(child + dlen + 1, fd.cFileName, (nlen + 1) * sizeof(wchar_t));

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                    if (!RemoveDirectoryW(child)) all_ok = FALSE;
                } else {
                    if (!delete_dir_recursive_once_w(child)) all_ok = FALSE;
                }
            } else {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) {
                    SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL);
                }
                if (!DeleteFileW(child)) all_ok = FALSE;
            }
            free(child);
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    if (attrs & FILE_ATTRIBUTE_READONLY) {
        SetFileAttributesW(dir_path, FILE_ATTRIBUTE_NORMAL);
    }
    if (!RemoveDirectoryW(dir_path)) {
        all_ok = FALSE;
    }
    return all_ok;
}

static void delete_dir_recursive_with_retry_w(const wchar_t *dir_path) {
    if (!dir_path || dir_path[0] == L'\0') return;
    for (int attempt = 0; attempt < 10; attempt++) {
        if (delete_dir_recursive_once_w(dir_path)) {
            return;
        }
        DWORD attrs = GetFileAttributesW(dir_path);
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            return;
        }
        Sleep(150);
    }
}

// ============================================================================
// Subprocess Auth Window (--auth-window -> dedicated pipe + per-launch nonce)
// ============================================================================

int32_t ytm_spawn_auth_window(uint8_t *out_json, size_t out_len) {
    wchar_t exe_path[32768];
    DWORD exe_len = GetModuleFileNameW(NULL, exe_path, 32768);
    if (exe_len == 0 || exe_len >= 32768) {
        return -1;
    }

    char nonce_hex[33];
    if (!generate_random_hex(nonce_hex)) {
        return -1;
    }
    wchar_t nonce_w[33];
    for (size_t i = 0; i < 33; i++) {
        nonce_w[i] = (wchar_t)(unsigned char)nonce_hex[i];
    }

    wchar_t local_app[32768];
    size_t la_len = get_local_appdata_wide(local_app, 32768);
    if (la_len == 0 || la_len > 32000) {
        SecureZeroMemory(nonce_hex, sizeof(nonce_hex));
        SecureZeroMemory(nonce_w, sizeof(nonce_w));
        return -1;
    }

    wchar_t hb_root[32768];
    swprintf(hb_root, 32768, L"%ls\\heartbeat", local_app);
    CreateDirectoryW(hb_root, NULL);

    wchar_t profile_dir[32768];
    swprintf(
        profile_dir,
        32768,
        L"%ls\\auth_webview_%lu_%ls",
        hb_root,
        (unsigned long)GetCurrentProcessId(),
        nonce_w
    );

    const wchar_t *arg_suffix = L"\" --auth-window";
    size_t cmd_cap = (size_t)exe_len + wcslen(arg_suffix) + 4;
    wchar_t *cmdline = (wchar_t *)malloc(cmd_cap * sizeof(wchar_t));
    if (!cmdline) {
        SecureZeroMemory(nonce_hex, sizeof(nonce_hex));
        SecureZeroMemory(nonce_w, sizeof(nonce_w));
        return -1;
    }
    cmdline[0] = L'"';
    memcpy(cmdline + 1, exe_path, exe_len * sizeof(wchar_t));
    wcscpy(cmdline + 1 + exe_len, arg_suffix);

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hReadPipe = NULL;
    HANDLE hWritePipe = NULL;
    if (!CreatePipe(&hReadPipe, &hWritePipe, &sa, 0)) {
        free(cmdline);
        SecureZeroMemory(nonce_hex, sizeof(nonce_hex));
        SecureZeroMemory(nonce_w, sizeof(nonce_w));
        return -1;
    }
    // Parent's read end must not be inherited by child
    SetHandleInformation(hReadPipe, HANDLE_FLAG_INHERIT, 0);

    wchar_t pipe_w[32];
    swprintf(pipe_w, 32, L"%llu", (unsigned long long)(uintptr_t)hWritePipe);

    size_t env_wchars = 0;
    wchar_t *env_block = build_auth_env_block(nonce_w, profile_dir, pipe_w, &env_wchars);
    if (!env_block) {
        CloseHandle(hReadPipe);
        CloseHandle(hWritePipe);
        free(cmdline);
        SecureZeroMemory(nonce_hex, sizeof(nonce_hex));
        SecureZeroMemory(nonce_w, sizeof(nonce_w));
        return -1;
    }

    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attr_list = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attr_size);
    if (!attr_list || !InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
        free(attr_list);
        SecureZeroMemory(env_block, env_wchars * sizeof(wchar_t));
        free(env_block);
        CloseHandle(hReadPipe);
        CloseHandle(hWritePipe);
        free(cmdline);
        SecureZeroMemory(nonce_hex, sizeof(nonce_hex));
        SecureZeroMemory(nonce_w, sizeof(nonce_w));
        return -1;
    }

    HANDLE inherit_list[1] = { hWritePipe };
    if (!UpdateProcThreadAttribute(
            attr_list,
            0,
            PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            inherit_list,
            sizeof(inherit_list),
            NULL,
            NULL
        )) {
        DeleteProcThreadAttributeList(attr_list);
        free(attr_list);
        SecureZeroMemory(env_block, env_wchars * sizeof(wchar_t));
        free(env_block);
        CloseHandle(hReadPipe);
        CloseHandle(hWritePipe);
        free(cmdline);
        SecureZeroMemory(nonce_hex, sizeof(nonce_hex));
        SecureZeroMemory(nonce_w, sizeof(nonce_w));
        return -1;
    }

    STARTUPINFOEXW siex;
    memset(&siex, 0, sizeof(siex));
    siex.StartupInfo.cb = sizeof(siex);
    siex.lpAttributeList = attr_list;

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    BOOL created = CreateProcessW(
        exe_path,
        cmdline,
        NULL,
        NULL,
        TRUE,
        CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
        env_block,
        NULL,
        &siex.StartupInfo,
        &pi
    );

    DeleteProcThreadAttributeList(attr_list);
    free(attr_list);
    SecureZeroMemory(env_block, env_wchars * sizeof(wchar_t));
    free(env_block);
    free(cmdline);
    // Close write end in parent immediately so ReadFile observes EOF when child exits
    CloseHandle(hWritePipe);

    if (!created) {
        CloseHandle(hReadPipe);
        delete_dir_recursive_with_retry_w(profile_dir);
        SecureZeroMemory(nonce_hex, sizeof(nonce_hex));
        SecureZeroMemory(nonce_w, sizeof(nonce_w));
        return -1;
    }

    size_t cap = 8192;
    size_t total = 0;
    int overflowed = 0;
    uint8_t *pipe_buf = (uint8_t *)malloc(cap);
    if (!pipe_buf) {
        CloseHandle(hReadPipe);
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 3000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        delete_dir_recursive_with_retry_w(profile_dir);
        SecureZeroMemory(nonce_hex, sizeof(nonce_hex));
        SecureZeroMemory(nonce_w, sizeof(nonce_w));
        return -1;
    }

    for (;;) {
        if (total >= YTM_AUTH_MAX_PIPE_BYTES) {
            overflowed = 1;
            break;
        }
        if (total + 4096 > cap && cap < YTM_AUTH_MAX_PIPE_BYTES) {
            size_t new_cap = (cap <= YTM_AUTH_MAX_PIPE_BYTES / 2) ? (cap * 2) : YTM_AUTH_MAX_PIPE_BYTES;
            uint8_t *nb = (uint8_t *)malloc(new_cap);
            if (!nb) {
                overflowed = 1;
                break;
            }
            if (total > 0) {
                memcpy(nb, pipe_buf, total);
            }
            SecureZeroMemory(pipe_buf, cap);
            free(pipe_buf);
            pipe_buf = nb;
            cap = new_cap;
        }
        size_t space = cap - total;
        if (space > YTM_AUTH_MAX_PIPE_BYTES - total) {
            space = YTM_AUTH_MAX_PIPE_BYTES - total;
        }
        if (space == 0) {
            overflowed = 1;
            break;
        }
        DWORD read_now = 0;
        if (!ReadFile(hReadPipe, pipe_buf + total, (DWORD)space, &read_now, NULL) || read_now == 0) {
            break;
        }
        total += (size_t)read_now;
    }

    CloseHandle(hReadPipe);
    if (overflowed) {
        TerminateProcess(pi.hProcess, 1);
    }
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    // Always delete the per-launch WebView2 profile directory immediately after child exits
    delete_dir_recursive_with_retry_w(profile_dir);

    char expected_prefix[64];
    int plen = snprintf(expected_prefix, sizeof(expected_prefix), "HEARTBEAT_AUTH_%s:", nonce_hex);
    const size_t prefix_len = (plen > 0) ? (size_t)plen : 0;

    int32_t result = -1;
    if (!overflowed && prefix_len > 0) {
        size_t pos = 0;
        while (pos < total) {
            size_t line_start = pos;
            while (pos < total && pipe_buf[pos] != '\n') {
                pos++;
            }
            size_t line_end = pos;
            if (pos < total && pipe_buf[pos] == '\n') {
                pos++;
            }
            while (line_end > line_start && pipe_buf[line_end - 1] == '\r') {
                line_end--;
            }
            size_t line_len = line_end - line_start;
            if (line_len >= prefix_len && memcmp(pipe_buf + line_start, expected_prefix, prefix_len) == 0) {
                const uint8_t *json_ptr = pipe_buf + line_start + prefix_len;
                size_t json_len = line_len - prefix_len;
                if (json_len > (size_t)INT32_MAX) {
                    result = -1;
                } else if (!out_json || out_len < json_len) {
                    result = -(int32_t)json_len;
                } else {
                    if (json_len > 0) {
                        memcpy(out_json, json_ptr, json_len);
                    }
                    result = (int32_t)json_len;
                }
                break;
            }
        }
    }

    SecureZeroMemory(expected_prefix, sizeof(expected_prefix));
    SecureZeroMemory(nonce_hex, sizeof(nonce_hex));
    SecureZeroMemory(nonce_w, sizeof(nonce_w));
    SecureZeroMemory(pipe_buf, cap);
    free(pipe_buf);
    return result;
}

// ============================================================================
// Clipboard Text (CF_UNICODETEXT -> UTF-8)
// ============================================================================

int32_t ytm_get_clipboard_text(uint8_t *out, size_t out_len) {
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        return 0;
    }
    if (!OpenClipboard(NULL)) {
        return -1;
    }

    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (!hData) {
        CloseClipboard();
        return 0;
    }

    const wchar_t *wstr = (const wchar_t *)GlobalLock(hData);
    if (!wstr) {
        CloseClipboard();
        return -1;
    }

    size_t wlen = wcslen(wstr);
    if (wlen == 0) {
        GlobalUnlock(hData);
        CloseClipboard();
        return 0;
    }
    if (wlen > (size_t)INT_MAX) {
        GlobalUnlock(hData);
        CloseClipboard();
        return -1;
    }

    int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, (int)wlen, NULL, 0, NULL, NULL);
    if (needed <= 0) {
        GlobalUnlock(hData);
        CloseClipboard();
        return -1;
    }

    if (!out || out_len < (size_t)needed) {
        GlobalUnlock(hData);
        CloseClipboard();
        return -(int32_t)needed;
    }

    int written = WideCharToMultiByte(CP_UTF8, 0, wstr, (int)wlen, (char *)out, (int)out_len, NULL, NULL);
    GlobalUnlock(hData);
    CloseClipboard();

    if (written <= 0) {
        return -1;
    }
    return (int32_t)written;
}

// ============================================================================
// Verified Auto-Update Binary Download (Strict GitHub Allowlist + SHA-256)
// ============================================================================

static int update_url_is_allowed_w(const wchar_t *whost, const wchar_t *wpath) {
    if (!whost || !wpath) return 0;
    if (_wcsicmp(whost, L"github.com") == 0) {
        return _wcsnicmp(wpath, L"/reyjakai/heartbeat/releases/", 29) == 0;
    }
    if (_wcsicmp(whost, L"objects.githubusercontent.com") == 0 ||
        _wcsicmp(whost, L"release-assets.githubusercontent.com") == 0) {
        return 1;
    }
    return 0;
}

int32_t ytm_http_download_update(
    const uint8_t *url, size_t url_len,
    const uint8_t *dest_path, size_t dest_len,
    const uint8_t *expected_sha256, size_t sha_len
) {
    if (!url || url_len == 0 || !dest_path || dest_len == 0) return 0;
    if (bytes_contain_crlf_or_nul(url, url_len) ||
        bytes_contain_crlf_or_nul(dest_path, dest_len) ||
        bytes_contain_crlf_or_nul(expected_sha256, sha_len)) {
        return 0;
    }

    int wurl_len = 0;
    wchar_t *cur_url = utf8_to_wide_alloc(url, url_len, &wurl_len);
    int wdest_len = 0;
    wchar_t *wdest = utf8_to_wide_alloc(dest_path, dest_len, &wdest_len);
    if (!cur_url || wurl_len == 0 || !wdest || wdest_len == 0) {
        free(cur_url);
        free(wdest);
        return 0;
    }

    // Use a dedicated session WITHOUT auto-decompression so binary bytes & SHA-256 stay exact
    HINTERNET hSess = WinHttpOpen(
        L"Heartbeat-Updater/0.3",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );
    if (!hSess) {
        free(cur_url);
        free(wdest);
        return 0;
    }
    WinHttpSetTimeouts(hSess, 10000, 10000, 30000, 30000);

    HINTERNET hConn = NULL;
    HINTERNET hReq = NULL;
    int got_200 = 0;

    // Manually follow up to 5 HTTPS redirects, enforcing strict GitHub host allowlist on EVERY hop
    for (int hop = 0; hop < 6; hop++) {
        URL_COMPONENTSW uc;
        memset(&uc, 0, sizeof(uc));
        uc.dwStructSize = sizeof(uc);
        uc.dwHostNameLength = (DWORD)-1;
        uc.dwUrlPathLength = (DWORD)-1;
        uc.dwExtraInfoLength = (DWORD)-1;
        uc.dwUserNameLength = (DWORD)-1;
        uc.dwPasswordLength = (DWORD)-1;

        if (!WinHttpCrackUrl(cur_url, (DWORD)wcslen(cur_url), 0, &uc) ||
            uc.dwHostNameLength == 0 ||
            uc.nScheme != INTERNET_SCHEME_HTTPS ||
            uc.dwUserNameLength > 0 ||
            uc.dwPasswordLength > 0) {
            break;
        }

        wchar_t *whost = (wchar_t *)malloc(((size_t)uc.dwHostNameLength + 1) * sizeof(wchar_t));
        size_t plen = uc.dwUrlPathLength;
        size_t elen = uc.dwExtraInfoLength;
        wchar_t *wpath = (wchar_t *)malloc(((plen > 0 ? plen : 1) + elen + 1) * sizeof(wchar_t));
        if (!whost || !wpath) {
            free(whost);
            free(wpath);
            break;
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

        if (!update_url_is_allowed_w(whost, wpath)) {
            free(whost);
            free(wpath);
            break;
        }

        hConn = WinHttpConnect(hSess, whost, uc.nPort, 0);
        free(whost);
        if (!hConn) {
            free(wpath);
            break;
        }

        hReq = WinHttpOpenRequest(
            hConn, L"GET", wpath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE
        );
        free(wpath);
        if (!hReq) {
            WinHttpCloseHandle(hConn);
            hConn = NULL;
            break;
        }

        DWORD no_cookies = WINHTTP_DISABLE_COOKIES;
        WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &no_cookies, sizeof(no_cookies));
        DWORD no_redir = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &no_redir, sizeof(no_redir));

        BOOL ok = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
        if (ok) ok = WinHttpReceiveResponse(hReq, NULL);
        if (!ok) {
            WinHttpCloseHandle(hReq);
            WinHttpCloseHandle(hConn);
            hReq = NULL;
            hConn = NULL;
            break;
        }

        DWORD status = 0;
        DWORD status_sz = sizeof(status);
        if (!WinHttpQueryHeaders(
                hReq,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX,
                &status,
                &status_sz,
                WINHTTP_NO_HEADER_INDEX)) {
            WinHttpCloseHandle(hReq);
            WinHttpCloseHandle(hConn);
            hReq = NULL;
            hConn = NULL;
            break;
        }

        if (status == 200) {
            got_200 = 1;
            break;
        }

        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            DWORD loc_sz = 0;
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, NULL, &loc_sz, WINHTTP_NO_HEADER_INDEX);
            if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && loc_sz > 0 && loc_sz < 16384) {
                wchar_t *next_url = (wchar_t *)malloc(loc_sz + sizeof(wchar_t));
                if (next_url && WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, next_url, &loc_sz, WINHTTP_NO_HEADER_INDEX)) {
                    next_url[loc_sz / sizeof(wchar_t)] = L'\0';
                    free(cur_url);
                    cur_url = next_url;
                    WinHttpCloseHandle(hReq);
                    WinHttpCloseHandle(hConn);
                    hReq = NULL;
                    hConn = NULL;
                    continue;
                }
                free(next_url);
            }
        }

        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        hReq = NULL;
        hConn = NULL;
        break;
    }

    if (!got_200 || !hReq) {
        if (hReq) WinHttpCloseHandle(hReq);
        if (hConn) WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSess);
        free(cur_url);
        free(wdest);
        return 0;
    }

    wchar_t *wpart = (wchar_t *)malloc(((size_t)wdest_len + 6) * sizeof(wchar_t));
    if (!wpart) {
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSess);
        free(cur_url);
        free(wdest);
        return 0;
    }
    memcpy(wpart, wdest, (size_t)wdest_len * sizeof(wchar_t));
    wcscpy(wpart + wdest_len, L".part");

    HANDLE hOut = CreateFileW(wpart, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hOut == INVALID_HANDLE_VALUE) {
        free(wpart);
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSess);
        free(cur_url);
        free(wdest);
        return 0;
    }

    HCRYPTPROV hProv = 0;
    HCRYPTHASH hHash = 0;
    int hash_active = 0;
    if (expected_sha256 && sha_len == 64) {
        if (CryptAcquireContextW(&hProv, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT | CRYPT_SILENT)) {
            if (CryptCreateHash(hProv, CALG_SHA_256, 0, 0, &hHash)) {
                hash_active = 1;
            }
        }
    }

    const uint64_t MAX_UPDATE_BYTES = 64ULL * 1024ULL * 1024ULL;
    uint8_t *io_buf = (uint8_t *)malloc(65536);
    uint64_t total_written = 0;
    uint8_t magic[2] = {0, 0};
    int dl_ok = (io_buf != NULL && (!(expected_sha256 && sha_len == 64) || hash_active));

    while (dl_ok) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hReq, &avail)) {
            dl_ok = 0;
            break;
        }
        if (avail == 0) break;
        while (avail > 0) {
            DWORD chunk = avail > 65536u ? 65536u : avail;
            DWORD got = 0;
            if (!WinHttpReadData(hReq, io_buf, chunk, &got)) {
                dl_ok = 0;
                break;
            }
            if (got == 0) {
                avail = 0;
                break;
            }
            if (total_written + (uint64_t)got > MAX_UPDATE_BYTES) {
                dl_ok = 0;
                break;
            }
            if (total_written == 0 && got >= 2) {
                magic[0] = io_buf[0];
                magic[1] = io_buf[1];
            } else if (total_written == 0 && got == 1) {
                magic[0] = io_buf[0];
            } else if (total_written == 1 && got >= 1) {
                magic[1] = io_buf[0];
            }
            if (hash_active && !CryptHashData(hHash, io_buf, got, 0)) {
                dl_ok = 0;
                break;
            }
            DWORD wr = 0;
            if (!WriteFile(hOut, io_buf, got, &wr, NULL) || wr != got) {
                dl_ok = 0;
                break;
            }
            total_written += (uint64_t)got;
            avail -= got;
        }
    }

    free(io_buf);
    CloseHandle(hOut);
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);

    // Require valid Windows PE header ('MZ') and plausible executable size (>= 256 KiB)
    if (dl_ok && (total_written < 262144ULL || magic[0] != 'M' || magic[1] != 'Z')) {
        dl_ok = 0;
    }

    // Verify exact SHA-256 digest against GitHub Releases metadata when provided
    if (dl_ok && expected_sha256 && sha_len == 64) {
        BYTE digest[32];
        DWORD dlen = sizeof(digest);
        if (!hash_active || !CryptGetHashParam(hHash, HP_HASHVAL, digest, &dlen, 0) || dlen != 32) {
            dl_ok = 0;
        } else {
            static const char HEX[] = "0123456789abcdef";
            char actual[65];
            for (int i = 0; i < 32; i++) {
                actual[i * 2] = HEX[(digest[i] >> 4) & 0xF];
                actual[i * 2 + 1] = HEX[digest[i] & 0xF];
            }
            actual[64] = '\0';
            for (int i = 0; i < 64; i++) {
                if (tolower((unsigned char)actual[i]) != tolower((unsigned char)expected_sha256[i])) {
                    dl_ok = 0;
                    break;
                }
            }
        }
    }

    if (hHash) CryptDestroyHash(hHash);
    if (hProv) CryptReleaseContext(hProv, 0);

    if (dl_ok) {
        if (!MoveFileExW(wpart, wdest, MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(wpart);
            dl_ok = 0;
        }
    } else {
        DeleteFileW(wpart);
    }

    free(wpart);
    free(cur_url);
    free(wdest);
    return dl_ok ? 1 : 0;
}
