// ytm_os.c — Windows OS integrations for YTM Native (Blood):
//   - Single-instance mutex + focus-existing-window
//   - Main window attachment: DWM immersive dark mode, procedural 32x32 crimson YTM icon,
//     WM_CLOSE intercept (minimize-to-tray / clean quit), WM_MOUSEWHEEL DIP capture
//   - Dedicated STA helper thread ("ytm-os-pump") hosting:
//     - System tray icon + right-click context menu (Shell_NotifyIconW)
//     - Global hotkeys (Ctrl+Alt+Space/Right/Left/Up/Down/M)
//     - Windows SMTC (ISystemMediaTransportControls) metadata, thumbnail, timeline & button events

#include "ytm_native.h"

#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.foundation.h>
#include <windows.storage.streams.h>
#include <windows.media.h>
#include <systemmediatransportcontrolsinterop.h>

#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Constants & Window Messages
// ============================================================================
#define YTM_CMD_RING_CAP        64
#define YTM_TRAY_ICON_ID        1

#define WM_YTM_UI_WAKE          (WM_APP + 1)
#define WM_YTM_TRAY             (WM_APP + 101)
#define WM_YTM_UPDATE_TOOLTIP   (WM_APP + 102)
#define WM_YTM_SMTC_METADATA    (WM_APP + 103)
#define WM_YTM_SMTC_PLAYBACK    (WM_APP + 104)
#define WM_YTM_SHUTDOWN         (WM_APP + 105)

#define IDM_TOGGLE_VISIBLE      2001
#define IDM_TOGGLE_PLAY         2002
#define IDM_NEXT                2003
#define IDM_PREVIOUS            2004
#define IDM_QUIT                2005

#define HK_TOGGLE_PLAY          3001
#define HK_NEXT                 3002
#define HK_PREVIOUS             3003
#define HK_VOL_UP               3004
#define HK_VOL_DOWN             3005
#define HK_TOGGLE_MUTE          3006

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

#ifndef MOD_NOREPEAT
#define MOD_NOREPEAT 0x4000
#endif

// ============================================================================
// Local IID Definitions (avoids missing WinRT GUID exports in uuid.lib)
// ============================================================================
static const IID YTM_IID_IUnknown =
    {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const IID YTM_IID_IAgileObject =
    {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};
static const IID YTM_IID_ISystemMediaTransportControlsInterop =
    {0xddb0472d, 0xc911, 0x4a1f, {0x86, 0xd9, 0xdc, 0x3d, 0x71, 0xa9, 0x5f, 0x5a}};
static const IID YTM_IID_ISystemMediaTransportControls =
    {0x99fa3ff4, 0x1742, 0x42a6, {0x90, 0x2e, 0x08, 0x7d, 0x41, 0xf9, 0x65, 0xec}};
static const IID YTM_IID_ISystemMediaTransportControls2 =
    {0xea98d2f6, 0x7f3c, 0x4af2, {0xa5, 0x86, 0x72, 0x88, 0x98, 0x08, 0xef, 0xb1}};
static const IID YTM_IID_ISystemMediaTransportControlsTimelineProperties =
    {0x5125316a, 0xc3a2, 0x475b, {0x85, 0x07, 0x93, 0x53, 0x4d, 0xc8, 0x8f, 0x15}};
static const IID YTM_IID_IMusicDisplayProperties2 =
    {0x00368462, 0x97d3, 0x44b9, {0xb0, 0x0f, 0x00, 0x8a, 0xfc, 0xef, 0xaf, 0x18}};
static const IID YTM_IID_IUriRuntimeClassFactory =
    {0x44a9796f, 0x723e, 0x4fdf, {0xa2, 0x18, 0x03, 0x3e, 0x75, 0xb0, 0xc0, 0x84}};
static const IID YTM_IID_IRandomAccessStreamReferenceStatics =
    {0x857309dc, 0x3fbf, 0x4e7d, {0x98, 0x6f, 0xef, 0x3b, 0x1a, 0x07, 0xa9, 0x64}};
static const IID YTM_IID_SmtcButtonPressedHandler =
    {0x0557e996, 0x7b23, 0x5bae, {0xaa, 0x81, 0xea, 0x0d, 0x67, 0x11, 0x43, 0xa4}};
static const IID YTM_IID_SmtcPosChangeHandler =
    {0x44e34f15, 0xbdc0, 0x50a7, {0xac, 0xe4, 0x39, 0xe9, 0x1f, 0xb7, 0x53, 0xf1}};

// ============================================================================
// Command Ring Queue (capacity 64)
// ============================================================================
typedef struct {
    int32_t cmd_id;
    double  arg;
} YtmOsCmdItem;

static SRWLOCK      g_cmd_lock = SRWLOCK_INIT;
static YtmOsCmdItem g_cmd_ring[YTM_CMD_RING_CAP];
static uint32_t     g_cmd_head = 0;
static uint32_t     g_cmd_tail = 0;
static uint32_t     g_cmd_count = 0;

static volatile LONG g_ui_wake_pending = 0;
static volatile LONG g_ui_wake_tick = 0;

static void push_os_command(int32_t cmd_id, double arg) {
    AcquireSRWLockExclusive(&g_cmd_lock);
    if (g_cmd_count == YTM_CMD_RING_CAP) {
        g_cmd_head = (g_cmd_head + 1u) % YTM_CMD_RING_CAP;
        g_cmd_count--;
    }
    g_cmd_ring[g_cmd_tail].cmd_id = cmd_id;
    g_cmd_ring[g_cmd_tail].arg = arg;
    g_cmd_tail = (g_cmd_tail + 1u) % YTM_CMD_RING_CAP;
    g_cmd_count++;
    ReleaseSRWLockExclusive(&g_cmd_lock);
    ytm_os_wake_ui();
}

int32_t ytm_os_poll_command(double *out_arg, size_t out_arg_len) {
    InterlockedExchange(&g_ui_wake_pending, 0);
    int32_t cmd_id = YTM_OS_CMD_NONE;
    double arg = 0.0;

    AcquireSRWLockExclusive(&g_cmd_lock);
    if (g_cmd_count > 0) {
        cmd_id = g_cmd_ring[g_cmd_head].cmd_id;
        arg = g_cmd_ring[g_cmd_head].arg;
        g_cmd_head = (g_cmd_head + 1u) % YTM_CMD_RING_CAP;
        g_cmd_count--;
    }
    ReleaseSRWLockExclusive(&g_cmd_lock);

    if (out_arg != NULL && out_arg_len >= 1) {
        out_arg[0] = arg;
    }
    return cmd_id;
}

// ============================================================================
// Mouse Wheel Accumulator
// ============================================================================
static SRWLOCK g_wheel_lock = SRWLOCK_INIT;
static int32_t g_wheel_pending = 0;
static int32_t g_wheel_x_dip = 0;
static int32_t g_wheel_y_dip = 0;
static int32_t g_wheel_delta = 0;

int32_t ytm_os_poll_wheel(int32_t *out_xy_delta, size_t len) {
    InterlockedExchange(&g_ui_wake_pending, 0);
    int32_t hit = 0;
    int32_t x = 0, y = 0, d = 0;

    AcquireSRWLockExclusive(&g_wheel_lock);
    if (g_wheel_pending) {
        hit = 1;
        x = g_wheel_x_dip;
        y = g_wheel_y_dip;
        d = g_wheel_delta;
        g_wheel_pending = 0;
        g_wheel_delta = 0;
    }
    ReleaseSRWLockExclusive(&g_wheel_lock);

    if (hit && out_xy_delta != NULL && len >= 3) {
        out_xy_delta[0] = x;
        out_xy_delta[1] = y;
        out_xy_delta[2] = d;
    }
    return hit;
}

// ============================================================================
// UTF-8 -> UTF-16 & Numeric Clamping Helpers
// ============================================================================
static double clamp_secs(double x) {
    if (!isfinite(x) || x < 0.0) return 0.0;
    if (x > 31536000.0) return 31536000.0;
    return x;
}

static wchar_t *utf8_to_wide_alloc(const uint8_t *src, size_t len) {
    if (src == NULL || len == 0 || len > (size_t)INT_MAX) {
        wchar_t *empty = (wchar_t *)calloc(1, sizeof(wchar_t));
        return empty;
    }
    int needed = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, NULL, 0);
    if (needed <= 0) {
        wchar_t *empty = (wchar_t *)calloc(1, sizeof(wchar_t));
        return empty;
    }
    wchar_t *buf = (wchar_t *)calloc((size_t)needed + 1, sizeof(wchar_t));
    if (buf == NULL) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, buf, needed);
    buf[needed] = L'\0';
    return buf;
}

static void utf8_to_wide_fixed(const uint8_t *src, size_t len, wchar_t *dst, size_t dst_cap) {
    if (dst == NULL || dst_cap == 0) return;
    dst[0] = L'\0';
    if (src == NULL || len == 0 || dst_cap == 1) return;
    if (len > (size_t)INT_MAX) {
        len = (size_t)INT_MAX;
    }
    int cap_i = (dst_cap - 1 > (size_t)INT_MAX) ? INT_MAX : (int)(dst_cap - 1);
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, dst, cap_i);
    if (n > 0) {
        if ((size_t)n >= dst_cap) n = (int)(dst_cap - 1);
        dst[n] = L'\0';
        return;
    }
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        wchar_t *full = utf8_to_wide_alloc(src, len);
        if (full != NULL) {
            size_t flen = wcslen(full);
            size_t copy_n = (flen < dst_cap - 1) ? flen : (dst_cap - 1);
            // Avoid splitting a UTF-16 surrogate pair at the truncation boundary
            if (copy_n > 0 && full[copy_n - 1] >= 0xD800 && full[copy_n - 1] <= 0xDBFF) {
                copy_n--;
            }
            if (copy_n > 0) {
                memcpy(dst, full, copy_n * sizeof(wchar_t));
            }
            dst[copy_n] = L'\0';
            free(full);
        }
    }
}

static HSTRING make_hstring_from_wide(const wchar_t *wstr) {
    HSTRING hs = NULL;
    if (wstr == NULL) wstr = L"";
    UINT32 len = (UINT32)wcslen(wstr);
    WindowsCreateString(wstr, len, &hs);
    return hs;
}

// ============================================================================
// Procedural 32x32 Crimson YTM Icon (matches ytm-rs exactly)
// ============================================================================
static int point_in_play_triangle(float px, float py) {
    const float ax = 12.5f, ay = 10.2f;
    const float bx = 12.5f, by = 20.8f;
    const float cx = 21.6f, cy = 15.5f;

    float d1 = (px - bx) * (ay - by) - (ax - bx) * (py - by);
    float d2 = (px - cx) * (by - cy) - (bx - cx) * (py - cy);
    float d3 = (px - ax) * (cy - ay) - (cx - ax) * (py - ay);

    int has_neg = (d1 < 0.0f) || (d2 < 0.0f) || (d3 < 0.0f);
    int has_pos = (d1 > 0.0f) || (d2 > 0.0f) || (d3 > 0.0f);
    return !(has_neg && has_pos);
}

static HICON create_ytm_hicon(void) {
    const int size = 32;
    const float cx = 15.5f;
    const float cy = 15.5f;
    const float outer_r = 14.5f;
    const float ring_r_outer = 10.6f;
    const float ring_r_inner = 9.2f;

    BITMAPV5HEADER bi;
    memset(&bi, 0, sizeof(bi));
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = size;
    bi.bV5Height = -size; // top-down DIB
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000u;
    bi.bV5GreenMask = 0x0000FF00u;
    bi.bV5BlueMask  = 0x000000FFu;
    bi.bV5AlphaMask = 0xFF000000u;

    void *bits_ptr = NULL;
    HDC hdc = GetDC(NULL);
    HBITMAP hbm_color = CreateDIBSection(hdc, (const BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits_ptr, NULL, 0);
    ReleaseDC(NULL, hdc);
    if (hbm_color == NULL || bits_ptr == NULL) {
        if (hbm_color != NULL) DeleteObject(hbm_color);
        return NULL;
    }

    uint8_t *bgra = (uint8_t *)bits_ptr;
    memset(bgra, 0, (size_t)(size * size * 4));

    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            float px = (float)x;
            float py = (float)y;
            float dx = px - cx;
            float dy = py - cy;
            float dist = sqrtf(dx * dx + dy * dy);
            size_t idx = (size_t)((y * size + x) * 4);

            if (dist <= outer_r + 0.75f) {
                float t = outer_r + 0.5f - dist;
                if (t < 0.0f) t = 0.0f;
                if (t > 1.0f) t = 1.0f;
                uint8_t edge_alpha = (uint8_t)(t * 255.0f);

                int in_ring = (dist >= ring_r_inner && dist <= ring_r_outer);
                int in_tri = point_in_play_triangle(px, py);

                if (in_tri || in_ring) {
                    bgra[idx + 0] = 255; // B
                    bgra[idx + 1] = 255; // G
                    bgra[idx + 2] = 255; // R
                    bgra[idx + 3] = edge_alpha;
                } else {
                    // Rich YouTube Music crimson (#FF0033 -> R=255, G=0, B=51)
                    bgra[idx + 0] = 51;  // B
                    bgra[idx + 1] = 0;   // G
                    bgra[idx + 2] = 255; // R
                    bgra[idx + 3] = edge_alpha;
                }
            }
        }
    }

    HBITMAP hbm_mask = CreateBitmap(size, size, 1, 1, NULL);
    ICONINFO ii;
    memset(&ii, 0, sizeof(ii));
    ii.fIcon = TRUE;
    ii.hbmMask = hbm_mask;
    ii.hbmColor = hbm_color;

    HICON hicon = CreateIconIndirect(&ii);
    DeleteObject(hbm_color);
    if (hbm_mask != NULL) DeleteObject(hbm_mask);
    return hicon;
}

// ============================================================================
// Global State
// ============================================================================
static HANDLE   g_instance_mutex = NULL;
static void * volatile g_main_hwnd = NULL;
static WNDPROC  g_orig_wndproc = NULL;
static HICON    g_app_icon = NULL;
static volatile LONG g_minimize_to_tray = 1;
static volatile LONG g_allow_quit = 0;

static HANDLE   g_helper_thread = NULL;
static void * volatile g_helper_hwnd = NULL;
static HICON    g_tray_icon = NULL;
static int      g_tray_icon_owned = 0;
static UINT     g_msg_taskbar_created = 0;
static int      g_tray_added = 0;
static volatile LONG g_os_shutting_down = 0;

static inline HWND load_main_hwnd(void) {
    return (HWND)InterlockedCompareExchangePointer(&g_main_hwnd, NULL, NULL);
}

static inline void store_main_hwnd(HWND h) {
    InterlockedExchangePointer(&g_main_hwnd, (PVOID)h);
}

static inline HWND load_helper_hwnd(void) {
    return (HWND)InterlockedCompareExchangePointer(&g_helper_hwnd, NULL, NULL);
}

static inline void store_helper_hwnd(HWND h) {
    InterlockedExchangePointer(&g_helper_hwnd, (PVOID)h);
}

void ytm_os_wake_ui(void) {
    HWND hwnd = load_main_hwnd();
    if (hwnd == NULL || !IsWindow(hwnd)) return;

    DWORD now = GetTickCount();
    int should_post = 0;
    if (InterlockedCompareExchange(&g_ui_wake_pending, 1, 0) == 0) {
        should_post = 1;
    } else {
        DWORD prev = (DWORD)InterlockedCompareExchange(&g_ui_wake_tick, 0, 0);
        if ((DWORD)(now - prev) >= 8u) {
            should_post = 1;
        }
    }

    if (should_post) {
        InterlockedExchange(&g_ui_wake_tick, (LONG)now);
        if (!PostMessageW(hwnd, WM_YTM_UI_WAKE, 0, 0)) {
            InterlockedExchange(&g_ui_wake_pending, 0);
        }
    }
}

typedef struct {
    wchar_t tooltip[128];
    wchar_t title[256];
    wchar_t artist[256];
    wchar_t album[256];
    wchar_t cover_url[1024];
    double  meta_duration_secs;
    int32_t playing;
    double  position_secs;
    double  playback_duration_secs;
    int     has_pending_meta;
    int     has_pending_playback;
} YtmPendingOsState;

static SRWLOCK           g_state_lock = SRWLOCK_INIT;
static YtmPendingOsState g_pending;

// ============================================================================
// Single-Instance Guard & Window Restore Helper
// ============================================================================
static void show_and_focus_window(HWND hwnd) {
    if (hwnd == NULL || !IsWindow(hwnd)) return;
    if (IsIconic(hwnd)) {
        ShowWindow(hwnd, SW_RESTORE);
    } else {
        ShowWindow(hwnd, SW_SHOW);
    }
    SetForegroundWindow(hwnd);
}

int32_t ytm_os_single_instance_acquire(
    const uint8_t *mutex_name, size_t mutex_len,
    const uint8_t *win_title, size_t title_len
) {
    if (g_instance_mutex != NULL) return 1;

    wchar_t *wmutex = NULL;
    if (mutex_name != NULL && mutex_len > 0) {
        wmutex = utf8_to_wide_alloc(mutex_name, mutex_len);
    } else {
        wmutex = _wcsdup(L"Local\\HeartbeatSingleInstanceMutex");
    }
    if (wmutex == NULL) return 1;

    HANDLE h = CreateMutexW(NULL, FALSE, wmutex);
    DWORD err = GetLastError();
    free(wmutex);

    if (h == NULL) {
        return 1;
    }

    if (err == ERROR_ALREADY_EXISTS) {
        if (win_title != NULL && title_len > 0) {
            wchar_t *wtitle = utf8_to_wide_alloc(win_title, title_len);
            if (wtitle != NULL) {
                HWND existing = FindWindowW(NULL, wtitle);
                if (existing != NULL) {
                    show_and_focus_window(existing);
                }
                free(wtitle);
            }
        }
        CloseHandle(h);
        return 0;
    }

    g_instance_mutex = h;
    return 1;
}

void ytm_os_single_instance_release(void) {
    if (g_instance_mutex != NULL) {
        CloseHandle(g_instance_mutex);
        g_instance_mutex = NULL;
    }
}

// ============================================================================
// Windows SMTC (WinRT C COM Implementation on Helper STA Thread)
// ============================================================================
typedef struct {
    __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CSystemMediaTransportControlsButtonPressedEventArgs iface;
    volatile LONG ref_count;
} YtmSmtcButtonHandler;

static HRESULT STDMETHODCALLTYPE smtc_btn_qi(
    __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CSystemMediaTransportControlsButtonPressedEventArgs *This,
    REFIID riid,
    void **ppv
) {
    if (ppv == NULL) return E_POINTER;
    if (IsEqualIID(riid, &YTM_IID_IUnknown) ||
        IsEqualIID(riid, &YTM_IID_IAgileObject) ||
        IsEqualIID(riid, &YTM_IID_SmtcButtonPressedHandler)) {
        *ppv = This;
        This->lpVtbl->AddRef(This);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE smtc_btn_addref(
    __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CSystemMediaTransportControlsButtonPressedEventArgs *This
) {
    YtmSmtcButtonHandler *self = (YtmSmtcButtonHandler *)This;
    return (ULONG)InterlockedIncrement(&self->ref_count);
}

static ULONG STDMETHODCALLTYPE smtc_btn_release(
    __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CSystemMediaTransportControlsButtonPressedEventArgs *This
) {
    YtmSmtcButtonHandler *self = (YtmSmtcButtonHandler *)This;
    LONG r = InterlockedDecrement(&self->ref_count);
    if (r == 0) free(self);
    return (ULONG)r;
}

static HRESULT STDMETHODCALLTYPE smtc_btn_invoke(
    __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CSystemMediaTransportControlsButtonPressedEventArgs *This,
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControls *sender,
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsButtonPressedEventArgs *args
) {
    (void)This;
    (void)sender;
    if (args == NULL) return S_OK;
    enum __x_ABI_CWindows_CMedia_CSystemMediaTransportControlsButton btn;
    if (SUCCEEDED(__x_ABI_CWindows_CMedia_CISystemMediaTransportControlsButtonPressedEventArgs_get_Button(args, &btn))) {
        switch (btn) {
            case SystemMediaTransportControlsButton_Play:
                push_os_command(YTM_OS_CMD_PLAY, 0.0);
                break;
            case SystemMediaTransportControlsButton_Pause:
                push_os_command(YTM_OS_CMD_PAUSE, 0.0);
                break;
            case SystemMediaTransportControlsButton_Next:
                push_os_command(YTM_OS_CMD_NEXT, 0.0);
                break;
            case SystemMediaTransportControlsButton_Previous:
                push_os_command(YTM_OS_CMD_PREVIOUS, 0.0);
                break;
            case SystemMediaTransportControlsButton_Stop:
                push_os_command(YTM_OS_CMD_STOP, 0.0);
                break;
            default:
                break;
        }
    }
    return S_OK;
}

static __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CSystemMediaTransportControlsButtonPressedEventArgsVtbl g_smtc_btn_vtbl = {
    smtc_btn_qi,
    smtc_btn_addref,
    smtc_btn_release,
    smtc_btn_invoke
};

// PlaybackPositionChangeRequested handler (for taskbar timeline scrubbing)
typedef struct {
    __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CPlaybackPositionChangeRequestedEventArgs iface;
    volatile LONG ref_count;
} YtmSmtcPosHandler;

static HRESULT STDMETHODCALLTYPE smtc_pos_qi(
    __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CPlaybackPositionChangeRequestedEventArgs *This,
    REFIID riid,
    void **ppv
) {
    if (ppv == NULL) return E_POINTER;
    if (IsEqualIID(riid, &YTM_IID_IUnknown) ||
        IsEqualIID(riid, &YTM_IID_IAgileObject) ||
        IsEqualIID(riid, &YTM_IID_SmtcPosChangeHandler)) {
        *ppv = This;
        This->lpVtbl->AddRef(This);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE smtc_pos_addref(
    __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CPlaybackPositionChangeRequestedEventArgs *This
) {
    YtmSmtcPosHandler *self = (YtmSmtcPosHandler *)This;
    return (ULONG)InterlockedIncrement(&self->ref_count);
}

static ULONG STDMETHODCALLTYPE smtc_pos_release(
    __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CPlaybackPositionChangeRequestedEventArgs *This
) {
    YtmSmtcPosHandler *self = (YtmSmtcPosHandler *)This;
    LONG r = InterlockedDecrement(&self->ref_count);
    if (r == 0) free(self);
    return (ULONG)r;
}

static HRESULT STDMETHODCALLTYPE smtc_pos_invoke(
    __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CPlaybackPositionChangeRequestedEventArgs *This,
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControls *sender,
    __x_ABI_CWindows_CMedia_CIPlaybackPositionChangeRequestedEventArgs *args
) {
    (void)This;
    (void)sender;
    if (args == NULL) return S_OK;
    struct __x_ABI_CWindows_CFoundation_CTimeSpan ts;
    if (SUCCEEDED(__x_ABI_CWindows_CMedia_CIPlaybackPositionChangeRequestedEventArgs_get_RequestedPlaybackPosition(args, &ts))) {
        double secs = clamp_secs((double)ts.Duration / 10000000.0);
        push_os_command(YTM_OS_CMD_SEEK_SECS, secs);
    }
    return S_OK;
}

static __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CPlaybackPositionChangeRequestedEventArgsVtbl g_smtc_pos_vtbl = {
    smtc_pos_qi,
    smtc_pos_addref,
    smtc_pos_release,
    smtc_pos_invoke
};

// Helper-thread-owned SMTC state
static __x_ABI_CWindows_CMedia_CISystemMediaTransportControls  *g_smtc = NULL;
static __x_ABI_CWindows_CMedia_CISystemMediaTransportControls2 *g_smtc2 = NULL;
static EventRegistrationToken g_smtc_btn_token = {0};
static int                    g_smtc_btn_registered = 0;
static EventRegistrationToken g_smtc_pos_token = {0};
static int                    g_smtc_pos_registered = 0;

static void smtc_init_on_helper(HWND target_hwnd, HWND fallback_hwnd) {
    HSTRING class_name = make_hstring_from_wide(L"Windows.Media.SystemMediaTransportControls");
    if (class_name == NULL) return;

    ISystemMediaTransportControlsInterop *interop = NULL;
    HRESULT hr = RoGetActivationFactory(class_name, &YTM_IID_ISystemMediaTransportControlsInterop, (void **)&interop);
    WindowsDeleteString(class_name);
    if (FAILED(hr) || interop == NULL) return;

    hr = E_FAIL;
    if (target_hwnd != NULL && IsWindow(target_hwnd)) {
        hr = ISystemMediaTransportControlsInterop_GetForWindow(
            interop, target_hwnd, &YTM_IID_ISystemMediaTransportControls, (void **)&g_smtc
        );
    }
    if ((FAILED(hr) || g_smtc == NULL) && fallback_hwnd != NULL && IsWindow(fallback_hwnd)) {
        hr = ISystemMediaTransportControlsInterop_GetForWindow(
            interop, fallback_hwnd, &YTM_IID_ISystemMediaTransportControls, (void **)&g_smtc
        );
    }
    ISystemMediaTransportControlsInterop_Release(interop);

    if (FAILED(hr) || g_smtc == NULL) {
        g_smtc = NULL;
        return;
    }

    __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_put_IsEnabled(g_smtc, TRUE);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_put_IsPlayEnabled(g_smtc, TRUE);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_put_IsPauseEnabled(g_smtc, TRUE);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_put_IsNextEnabled(g_smtc, TRUE);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_put_IsPreviousEnabled(g_smtc, TRUE);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_put_IsStopEnabled(g_smtc, TRUE);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_put_PlaybackStatus(g_smtc, MediaPlaybackStatus_Stopped);

    YtmSmtcButtonHandler *btn_handler = (YtmSmtcButtonHandler *)calloc(1, sizeof(YtmSmtcButtonHandler));
    if (btn_handler != NULL) {
        btn_handler->iface.lpVtbl = &g_smtc_btn_vtbl;
        btn_handler->ref_count = 1;
        if (SUCCEEDED(__x_ABI_CWindows_CMedia_CISystemMediaTransportControls_add_ButtonPressed(
                g_smtc, &btn_handler->iface, &g_smtc_btn_token))) {
            g_smtc_btn_registered = 1;
        }
        btn_handler->iface.lpVtbl->Release(&btn_handler->iface);
    }

    if (SUCCEEDED(__x_ABI_CWindows_CMedia_CISystemMediaTransportControls_QueryInterface(
            g_smtc, &YTM_IID_ISystemMediaTransportControls2, (void **)&g_smtc2)) && g_smtc2 != NULL) {
        YtmSmtcPosHandler *pos_handler = (YtmSmtcPosHandler *)calloc(1, sizeof(YtmSmtcPosHandler));
        if (pos_handler != NULL) {
            pos_handler->iface.lpVtbl = &g_smtc_pos_vtbl;
            pos_handler->ref_count = 1;
            if (SUCCEEDED(__x_ABI_CWindows_CMedia_CISystemMediaTransportControls2_add_PlaybackPositionChangeRequested(
                    g_smtc2, &pos_handler->iface, &g_smtc_pos_token))) {
                g_smtc_pos_registered = 1;
            }
            pos_handler->iface.lpVtbl->Release(&pos_handler->iface);
        }
    }
}

static void smtc_update_timeline_on_helper(double position_secs, double duration_secs) {
    if (g_smtc2 == NULL) return;
    duration_secs = clamp_secs(duration_secs);
    if (duration_secs <= 0.0) return;

    position_secs = clamp_secs(position_secs);
    if (position_secs > duration_secs) position_secs = duration_secs;

    HSTRING cls = make_hstring_from_wide(L"Windows.Media.SystemMediaTransportControlsTimelineProperties");
    if (cls == NULL) return;

    IInspectable *insp = NULL;
    HRESULT hr = RoActivateInstance(cls, &insp);
    WindowsDeleteString(cls);
    if (FAILED(hr) || insp == NULL) return;

    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsTimelineProperties *tl = NULL;
    hr = insp->lpVtbl->QueryInterface(insp, &YTM_IID_ISystemMediaTransportControlsTimelineProperties, (void **)&tl);
    insp->lpVtbl->Release(insp);
    if (FAILED(hr) || tl == NULL) return;

    struct __x_ABI_CWindows_CFoundation_CTimeSpan zero_ts = { 0 };
    struct __x_ABI_CWindows_CFoundation_CTimeSpan end_ts  = { (INT64)(duration_secs * 10000000.0) };
    struct __x_ABI_CWindows_CFoundation_CTimeSpan pos_ts  = { (INT64)(position_secs * 10000000.0) };

    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsTimelineProperties_put_StartTime(tl, zero_ts);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsTimelineProperties_put_MinSeekTime(tl, zero_ts);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsTimelineProperties_put_EndTime(tl, end_ts);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsTimelineProperties_put_MaxSeekTime(tl, end_ts);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsTimelineProperties_put_Position(tl, pos_ts);

    __x_ABI_CWindows_CMedia_CISystemMediaTransportControls2_UpdateTimelineProperties(g_smtc2, tl);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsTimelineProperties_Release(tl);
}

static int smtc_host_matches_suffix_w(const wchar_t *host, size_t host_len, const wchar_t *suffix) {
    size_t slen = wcslen(suffix);
    if (host_len == slen) {
        return _wcsnicmp(host, suffix, slen) == 0;
    }
    if (host_len > slen && host[host_len - slen - 1] == L'.') {
        return _wcsnicmp(host + host_len - slen, suffix, slen) == 0;
    }
    return 0;
}

static int smtc_uri_is_allowed_w(const wchar_t *url) {
    if (url == NULL) return 0;
    // Strictly require https:// scheme (blocks file://, UNC, http://, etc.)
    if (_wcsnicmp(url, L"https://", 8) != 0) return 0;

    const wchar_t *auth = url + 8;
    const wchar_t *p = auth;
    while (*p != L'\0' && *p != L'/' && *p != L'?' && *p != L'#') {
        wchar_t c = *p;
        if (c == L'@' || c == L'\\' || c <= L' ' || c == L'[' || c == L']') {
            return 0;
        }
        p++;
    }
    size_t auth_len = (size_t)(p - auth);
    if (auth_len == 0 || auth_len > 255) return 0;

    // Strip optional :port and validate digits
    size_t host_len = auth_len;
    for (size_t i = 0; i < auth_len; i++) {
        if (auth[i] == L':') {
            size_t port_len = auth_len - i - 1;
            if (port_len == 0 || port_len > 5) return 0;
            for (size_t j = i + 1; j < auth_len; j++) {
                if (auth[j] < L'0' || auth[j] > L'9') return 0;
            }
            host_len = i;
            break;
        }
    }
    if (host_len == 0 || auth[0] == L'.' || auth[host_len - 1] == L'.') return 0;
    for (size_t i = 0; i + 1 < host_len; i++) {
        if (auth[i] == L'.' && auth[i + 1] == L'.') return 0;
    }

    return smtc_host_matches_suffix_w(auth, host_len, L"googleusercontent.com") ||
           smtc_host_matches_suffix_w(auth, host_len, L"ggpht.com") ||
           smtc_host_matches_suffix_w(auth, host_len, L"ytimg.com") ||
           smtc_host_matches_suffix_w(auth, host_len, L"youtube.com") ||
           smtc_host_matches_suffix_w(auth, host_len, L"gstatic.com");
}

static __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStreamReference *smtc_make_thumb_from_uri(const wchar_t *url) {
    if (!smtc_uri_is_allowed_w(url)) return NULL;

    HSTRING uri_cls = make_hstring_from_wide(L"Windows.Foundation.Uri");
    HSTRING uri_str = make_hstring_from_wide(url);
    if (uri_cls == NULL || uri_str == NULL) {
        if (uri_cls) WindowsDeleteString(uri_cls);
        if (uri_str) WindowsDeleteString(uri_str);
        return NULL;
    }

    __x_ABI_CWindows_CFoundation_CIUriRuntimeClassFactory *uri_factory = NULL;
    HRESULT hr = RoGetActivationFactory(uri_cls, &YTM_IID_IUriRuntimeClassFactory, (void **)&uri_factory);
    WindowsDeleteString(uri_cls);
    if (FAILED(hr) || uri_factory == NULL) {
        WindowsDeleteString(uri_str);
        return NULL;
    }

    __x_ABI_CWindows_CFoundation_CIUriRuntimeClass *uri_obj = NULL;
    hr = __x_ABI_CWindows_CFoundation_CIUriRuntimeClassFactory_CreateUri(uri_factory, uri_str, &uri_obj);
    WindowsDeleteString(uri_str);
    __x_ABI_CWindows_CFoundation_CIUriRuntimeClassFactory_Release(uri_factory);
    if (FAILED(hr) || uri_obj == NULL) return NULL;

    HSTRING ras_cls = make_hstring_from_wide(L"Windows.Storage.Streams.RandomAccessStreamReference");
    if (ras_cls == NULL) {
        __x_ABI_CWindows_CFoundation_CIUriRuntimeClass_Release(uri_obj);
        return NULL;
    }

    __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStreamReferenceStatics *ras_statics = NULL;
    hr = RoGetActivationFactory(ras_cls, &YTM_IID_IRandomAccessStreamReferenceStatics, (void **)&ras_statics);
    WindowsDeleteString(ras_cls);
    if (FAILED(hr) || ras_statics == NULL) {
        __x_ABI_CWindows_CFoundation_CIUriRuntimeClass_Release(uri_obj);
        return NULL;
    }

    __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStreamReference *ref = NULL;
    __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStreamReferenceStatics_CreateFromUri(ras_statics, uri_obj, &ref);

    __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStreamReferenceStatics_Release(ras_statics);
    __x_ABI_CWindows_CFoundation_CIUriRuntimeClass_Release(uri_obj);
    return ref;
}

static void smtc_apply_metadata_on_helper(void) {
    if (g_smtc == NULL) return;

    wchar_t title[256], artist[256], album[256], cover_url[1024];
    double duration_secs = 0.0;

    AcquireSRWLockShared(&g_state_lock);
    wcsncpy(title, g_pending.title, 255); title[255] = L'\0';
    wcsncpy(artist, g_pending.artist, 255); artist[255] = L'\0';
    wcsncpy(album, g_pending.album, 255); album[255] = L'\0';
    wcsncpy(cover_url, g_pending.cover_url, 1023); cover_url[1023] = L'\0';
    duration_secs = g_pending.meta_duration_secs;
    ReleaseSRWLockShared(&g_state_lock);

    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsDisplayUpdater *updater = NULL;
    if (FAILED(__x_ABI_CWindows_CMedia_CISystemMediaTransportControls_get_DisplayUpdater(g_smtc, &updater)) || updater == NULL) {
        return;
    }

    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsDisplayUpdater_put_Type(updater, MediaPlaybackType_Music);

    __x_ABI_CWindows_CMedia_CIMusicDisplayProperties *music = NULL;
    if (SUCCEEDED(__x_ABI_CWindows_CMedia_CISystemMediaTransportControlsDisplayUpdater_get_MusicProperties(updater, &music)) && music != NULL) {
        HSTRING hs_title = make_hstring_from_wide(title);
        HSTRING hs_artist = make_hstring_from_wide(artist);
        if (hs_title) {
            __x_ABI_CWindows_CMedia_CIMusicDisplayProperties_put_Title(music, hs_title);
            WindowsDeleteString(hs_title);
        }
        if (hs_artist) {
            __x_ABI_CWindows_CMedia_CIMusicDisplayProperties_put_Artist(music, hs_artist);
            WindowsDeleteString(hs_artist);
        }

        __x_ABI_CWindows_CMedia_CIMusicDisplayProperties2 *music2 = NULL;
        if (SUCCEEDED(__x_ABI_CWindows_CMedia_CIMusicDisplayProperties_QueryInterface(
                music, &YTM_IID_IMusicDisplayProperties2, (void **)&music2)) && music2 != NULL) {
            HSTRING hs_album = make_hstring_from_wide(album);
            if (hs_album) {
                __x_ABI_CWindows_CMedia_CIMusicDisplayProperties2_put_AlbumTitle(music2, hs_album);
                WindowsDeleteString(hs_album);
            }
            __x_ABI_CWindows_CMedia_CIMusicDisplayProperties2_Release(music2);
        }
        __x_ABI_CWindows_CMedia_CIMusicDisplayProperties_Release(music);
    }

    __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStreamReference *thumb = smtc_make_thumb_from_uri(cover_url);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsDisplayUpdater_put_Thumbnail(updater, thumb);
    if (thumb != NULL) {
        __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStreamReference_Release(thumb);
    }

    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsDisplayUpdater_Update(updater);
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsDisplayUpdater_Release(updater);

    if (duration_secs > 0.0) {
        smtc_update_timeline_on_helper(0.0, duration_secs);
    }
}

static void smtc_apply_playback_on_helper(void) {
    if (g_smtc == NULL) return;

    int32_t playing = 0;
    double pos = 0.0;
    double dur = 0.0;

    AcquireSRWLockShared(&g_state_lock);
    playing = g_pending.playing;
    pos = g_pending.position_secs;
    dur = g_pending.playback_duration_secs;
    ReleaseSRWLockShared(&g_state_lock);

    enum __x_ABI_CWindows_CMedia_CMediaPlaybackStatus status = MediaPlaybackStatus_Paused;
    if (playing == 1) {
        status = MediaPlaybackStatus_Playing;
    } else if (playing == 2) {
        status = MediaPlaybackStatus_Stopped;
    }
    __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_put_PlaybackStatus(g_smtc, status);

    if (dur > 0.0) {
        smtc_update_timeline_on_helper(pos, dur);
    }
}

static void smtc_shutdown_on_helper(void) {
    if (g_smtc2 != NULL) {
        if (g_smtc_pos_registered) {
            __x_ABI_CWindows_CMedia_CISystemMediaTransportControls2_remove_PlaybackPositionChangeRequested(g_smtc2, g_smtc_pos_token);
            g_smtc_pos_registered = 0;
        }
        __x_ABI_CWindows_CMedia_CISystemMediaTransportControls2_Release(g_smtc2);
        g_smtc2 = NULL;
    }
    if (g_smtc != NULL) {
        if (g_smtc_btn_registered) {
            __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_remove_ButtonPressed(g_smtc, g_smtc_btn_token);
            g_smtc_btn_registered = 0;
        }
        __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_put_PlaybackStatus(g_smtc, MediaPlaybackStatus_Closed);
        __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_put_IsEnabled(g_smtc, FALSE);
        __x_ABI_CWindows_CMedia_CISystemMediaTransportControls_Release(g_smtc);
        g_smtc = NULL;
    }
}

// ============================================================================
// Tray Icon & Hotkeys on Helper STA Thread
// ============================================================================
static void tray_add_or_update(HWND hwnd, DWORD msg) {
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = YTM_TRAY_ICON_ID;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_YTM_TRAY;
    nid.hIcon = g_tray_icon;

    AcquireSRWLockShared(&g_state_lock);
    wcsncpy(nid.szTip, g_pending.tooltip, 127);
    nid.szTip[127] = L'\0';
    ReleaseSRWLockShared(&g_state_lock);

    if (Shell_NotifyIconW(msg, &nid)) {
        if (msg == NIM_ADD) g_tray_added = 1;
    }
}

static void tray_remove(HWND hwnd) {
    if (!g_tray_added) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = YTM_TRAY_ICON_ID;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_tray_added = 0;
}

static void tray_show_context_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (menu == NULL) return;

    AppendMenuW(menu, MF_STRING, IDM_TOGGLE_VISIBLE, L"Show / Hide Heartbeat");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_TOGGLE_PLAY, L"Play / Pause");
    AppendMenuW(menu, MF_STRING, IDM_NEXT, L"Next Track");
    AppendMenuW(menu, MF_STRING, IDM_PREVIOUS, L"Previous Track");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_QUIT, L"Quit Heartbeat");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    UINT selected = (UINT)TrackPopupMenu(
        menu,
        TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
        pt.x, pt.y, 0, hwnd, NULL
    );
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (selected) {
        case IDM_TOGGLE_VISIBLE:
            push_os_command(YTM_OS_CMD_TOGGLE_VISIBLE, 0.0);
            break;
        case IDM_TOGGLE_PLAY:
            push_os_command(YTM_OS_CMD_TOGGLE_PLAY, 0.0);
            break;
        case IDM_NEXT:
            push_os_command(YTM_OS_CMD_NEXT, 0.0);
            break;
        case IDM_PREVIOUS:
            push_os_command(YTM_OS_CMD_PREVIOUS, 0.0);
            break;
        case IDM_QUIT:
            push_os_command(YTM_OS_CMD_QUIT, 0.0);
            break;
        default:
            break;
    }
}

static void hotkeys_register_all(HWND hwnd) {
    UINT mods = MOD_CONTROL | MOD_ALT | MOD_NOREPEAT;
    RegisterHotKey(hwnd, HK_TOGGLE_PLAY, mods, VK_SPACE);
    RegisterHotKey(hwnd, HK_NEXT,        mods, VK_RIGHT);
    RegisterHotKey(hwnd, HK_PREVIOUS,    mods, VK_LEFT);
    RegisterHotKey(hwnd, HK_VOL_UP,      mods, VK_UP);
    RegisterHotKey(hwnd, HK_VOL_DOWN,    mods, VK_DOWN);
    RegisterHotKey(hwnd, HK_TOGGLE_MUTE, mods, 'M');
}

static void hotkeys_unregister_all(HWND hwnd) {
    UnregisterHotKey(hwnd, HK_TOGGLE_PLAY);
    UnregisterHotKey(hwnd, HK_NEXT);
    UnregisterHotKey(hwnd, HK_PREVIOUS);
    UnregisterHotKey(hwnd, HK_VOL_UP);
    UnregisterHotKey(hwnd, HK_VOL_DOWN);
    UnregisterHotKey(hwnd, HK_TOGGLE_MUTE);
}

static LRESULT CALLBACK os_helper_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_msg_taskbar_created != 0 && msg == g_msg_taskbar_created) {
        tray_add_or_update(hwnd, NIM_ADD);
        return 0;
    }

    switch (msg) {
        case WM_YTM_TRAY: {
            UINT ev = LOWORD(lParam);
            if (ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK) {
                push_os_command(YTM_OS_CMD_SHOW_WINDOW, 0.0);
            } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
                tray_show_context_menu(hwnd);
            }
            return 0;
        }

        case WM_HOTKEY: {
            switch ((int)wParam) {
                case HK_TOGGLE_PLAY:
                    push_os_command(YTM_OS_CMD_TOGGLE_PLAY, 0.0);
                    break;
                case HK_NEXT:
                    push_os_command(YTM_OS_CMD_NEXT, 0.0);
                    break;
                case HK_PREVIOUS:
                    push_os_command(YTM_OS_CMD_PREVIOUS, 0.0);
                    break;
                case HK_VOL_UP:
                    push_os_command(YTM_OS_CMD_VOLUME_DELTA, 0.05);
                    break;
                case HK_VOL_DOWN:
                    push_os_command(YTM_OS_CMD_VOLUME_DELTA, -0.05);
                    break;
                case HK_TOGGLE_MUTE:
                    push_os_command(YTM_OS_CMD_TOGGLE_MUTE, 0.0);
                    break;
                default:
                    break;
            }
            return 0;
        }

        case WM_YTM_UPDATE_TOOLTIP:
            if (g_tray_added) {
                tray_add_or_update(hwnd, NIM_MODIFY);
            }
            return 0;

        case WM_YTM_SMTC_METADATA:
            smtc_apply_metadata_on_helper();
            return 0;

        case WM_YTM_SMTC_PLAYBACK:
            smtc_apply_playback_on_helper();
            return 0;

        case WM_YTM_SHUTDOWN:
            EndMenu();
            tray_remove(hwnd);
            hotkeys_unregister_all(hwnd);
            smtc_shutdown_on_helper();
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

static DWORD WINAPI os_helper_thread_proc(LPVOID param) {
    (void)param;

    if (InterlockedCompareExchange(&g_os_shutting_down, 0, 0) != 0) {
        return 0;
    }

    HINSTANCE hinst = GetModuleHandleW(NULL);
    const wchar_t *cls_name = L"YtmBloodOsHelperWndClass";

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = os_helper_wndproc;
    wc.hInstance = hinst;
    wc.lpszClassName = cls_name;
    RegisterClassExW(&wc);

    g_msg_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");

    // Must be an invisible top-level WS_OVERLAPPED window (NOT HWND_MESSAGE)
    // so Shell_NotifyIconW and TrackPopupMenu work reliably.
    HWND hwnd = CreateWindowExW(
        0, cls_name, L"Heartbeat OS Helper",
        WS_OVERLAPPED,
        0, 0, 0, 0,
        NULL, NULL, hinst, NULL
    );

    store_helper_hwnd(hwnd);

    if (hwnd == NULL || InterlockedCompareExchange(&g_os_shutting_down, 0, 0) != 0) {
        if (hwnd != NULL) DestroyWindow(hwnd);
        store_helper_hwnd(NULL);
        UnregisterClassW(cls_name, hinst);
        return 0;
    }

    HRESULT hr_co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    HRESULT hr_ro = RoInitialize(RO_INIT_SINGLETHREADED);

    // Share the single procedural crimson YTM HICON created in ytm_os_attach_window
    if (g_app_icon != NULL) {
        g_tray_icon = g_app_icon;
        g_tray_icon_owned = 0;
    } else {
        g_tray_icon = create_ytm_hicon();
        g_tray_icon_owned = 1;
    }

    AcquireSRWLockExclusive(&g_state_lock);
    if (g_pending.tooltip[0] == L'\0') {
        wcsncpy(g_pending.tooltip, L"Heartbeat \u2014 YouTube Music", 127);
        g_pending.tooltip[127] = L'\0';
    }
    ReleaseSRWLockExclusive(&g_state_lock);

    tray_add_or_update(hwnd, NIM_ADD);
    hotkeys_register_all(hwnd);
    smtc_init_on_helper(load_main_hwnd(), hwnd);

    if (InterlockedCompareExchange(&g_os_shutting_down, 0, 0) != 0) {
        tray_remove(hwnd);
        hotkeys_unregister_all(hwnd);
        smtc_shutdown_on_helper();
        DestroyWindow(hwnd);
    } else {
        // Apply any SMTC updates queued before async init finished
        int apply_meta = 0, apply_pb = 0;
        AcquireSRWLockExclusive(&g_state_lock);
        apply_meta = g_pending.has_pending_meta;
        apply_pb = g_pending.has_pending_playback;
        g_pending.has_pending_meta = 0;
        g_pending.has_pending_playback = 0;
        ReleaseSRWLockExclusive(&g_state_lock);
        if (apply_meta) smtc_apply_metadata_on_helper();
        if (apply_pb) smtc_apply_playback_on_helper();

        MSG msg;
        while (GetMessageW(&msg, NULL, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (g_tray_icon != NULL && g_tray_icon_owned) {
        DestroyIcon(g_tray_icon);
    }
    g_tray_icon = NULL;
    g_tray_icon_owned = 0;
    store_helper_hwnd(NULL);
    UnregisterClassW(cls_name, hinst);

    if (SUCCEEDED(hr_ro)) RoUninitialize();
    if (SUCCEEDED(hr_co)) CoUninitialize();
    return 0;
}

// ============================================================================
// Main Window Discovery & Subclassing
// ============================================================================
typedef struct {
    DWORD pid;
    HWND  found;
} YtmFindWndCtx;

static BOOL CALLBACK enum_process_window_proc(HWND hwnd, LPARAM lParam) {
    YtmFindWndCtx *ctx = (YtmFindWndCtx *)lParam;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (hwnd == load_helper_hwnd()) return TRUE;
    if (GetWindow(hwnd, GW_OWNER) != NULL) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;

    wchar_t cls[64];
    cls[0] = L'\0';
    GetClassNameW(hwnd, cls, 64);
    if (wcscmp(cls, L"YtmBloodOsHelperWndClass") == 0) return TRUE;

    RECT rc;
    if (GetWindowRect(hwnd, &rc)) {
        if ((rc.right - rc.left) >= 100 && (rc.bottom - rc.top) >= 100) {
            ctx->found = hwnd;
            return FALSE;
        }
    }
    return TRUE;
}

static HWND find_main_app_window(const wchar_t *wtitle) {
    DWORD my_pid = GetCurrentProcessId();

    if (wtitle != NULL && wtitle[0] != L'\0') {
        HWND exact = FindWindowW(NULL, wtitle);
        if (exact != NULL) {
            DWORD pid = 0;
            GetWindowThreadProcessId(exact, &pid);
            if (pid == my_pid) return exact;
        }
    }

    YtmFindWndCtx ctx;
    ctx.pid = my_pid;
    ctx.found = NULL;
    EnumWindows(enum_process_window_proc, (LPARAM)&ctx);
    return ctx.found;
}

typedef struct {
    int     valid;
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
    int32_t maximized;
    int32_t fullscreen;
} YtmWindowPlacement;

static SRWLOCK            g_placement_lock = SRWLOCK_INIT;
static YtmWindowPlacement g_win_placement = {0};
static int                g_has_norm_rect = 0;
static RECT               g_norm_rect = {0};
static volatile LONG      g_restoring_placement = 0;

static void compute_fallback_norm_rect_on_monitor(HMONITOR mon, int32_t pref_w, int32_t pref_h, RECT *out_rc) {
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        out_rc->left = 100;
        out_rc->top = 100;
        out_rc->right = 100 + (pref_w >= 640 ? pref_w : 1280);
        out_rc->bottom = 100 + (pref_h >= 480 ? pref_h : 820);
        return;
    }

    int32_t work_w = (int32_t)(mi.rcWork.right - mi.rcWork.left);
    int32_t work_h = (int32_t)(mi.rcWork.bottom - mi.rcWork.top);
    int32_t w = (pref_w >= 640) ? pref_w : 1280;
    int32_t h = (pref_h >= 480) ? pref_h : 820;
    if (work_w > 0 && w > work_w) w = work_w;
    if (work_h > 0 && h > work_h) h = work_h;

    int32_t x = (int32_t)mi.rcWork.left + ((work_w - w) / 2);
    int32_t y = (int32_t)mi.rcWork.top + ((work_h - h) / 2);
    out_rc->left = x;
    out_rc->top = y;
    out_rc->right = x + w;
    out_rc->bottom = y + h;
}

static void capture_window_placement(HWND hwnd) {
    if (hwnd == NULL || !IsWindow(hwnd)) return;
    if (InterlockedCompareExchange(&g_restoring_placement, 0, 0) != 0) return;
    if (!IsWindowVisible(hwnd)) return;

    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    int is_fs = ((style & (LONG_PTR)WS_OVERLAPPEDWINDOW) == 0) ? 1 : 0;
    int is_min = IsIconic(hwnd) ? 1 : 0;
    int is_max = (!is_fs && !is_min && IsZoomed(hwnd)) ? 1 : 0;

    if (is_min) {
        // Never overwrite valid placement with minimized (-32000, -32000) coordinates.
        AcquireSRWLockExclusive(&g_placement_lock);
        if (g_win_placement.valid && !g_win_placement.fullscreen) {
            WINDOWPLACEMENT wp;
            memset(&wp, 0, sizeof(wp));
            wp.length = sizeof(wp);
            if (GetWindowPlacement(hwnd, &wp)) {
                g_win_placement.maximized = ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0u) ? 1 : 0;
            }
        }
        ReleaseSRWLockExclusive(&g_placement_lock);
        return;
    }

    if (!is_fs && !is_max) {
        RECT rc;
        if (!GetWindowRect(hwnd, &rc)) return;
        int32_t w = (int32_t)(rc.right - rc.left);
        int32_t h = (int32_t)(rc.bottom - rc.top);
        if (w < 200 || h < 150) return;

        AcquireSRWLockExclusive(&g_placement_lock);
        g_norm_rect = rc;
        g_has_norm_rect = 1;
        g_win_placement.valid = 1;
        g_win_placement.x = (int32_t)rc.left;
        g_win_placement.y = (int32_t)rc.top;
        g_win_placement.w = w;
        g_win_placement.h = h;
        g_win_placement.maximized = 0;
        g_win_placement.fullscreen = 0;
        ReleaseSRWLockExclusive(&g_placement_lock);
        return;
    }

    HMONITOR cur_mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);

    AcquireSRWLockExclusive(&g_placement_lock);
    RECT base_rc;
    if (g_has_norm_rect && MonitorFromRect(&g_norm_rect, MONITOR_DEFAULTTONEAREST) == cur_mon) {
        base_rc = g_norm_rect;
    } else {
        int32_t pref_w = g_has_norm_rect ? (int32_t)(g_norm_rect.right - g_norm_rect.left) : 1280;
        int32_t pref_h = g_has_norm_rect ? (int32_t)(g_norm_rect.bottom - g_norm_rect.top) : 820;
        compute_fallback_norm_rect_on_monitor(cur_mon, pref_w, pref_h, &base_rc);
        g_norm_rect = base_rc;
        g_has_norm_rect = 1;
    }

    g_win_placement.valid = 1;
    g_win_placement.x = (int32_t)base_rc.left;
    g_win_placement.y = (int32_t)base_rc.top;
    g_win_placement.w = (int32_t)(base_rc.right - base_rc.left);
    g_win_placement.h = (int32_t)(base_rc.bottom - base_rc.top);
    if (is_fs) {
        // Keep prior maximized state so exiting F11 after restart returns to the same mode.
        g_win_placement.fullscreen = 1;
    } else {
        g_win_placement.maximized = 1;
        g_win_placement.fullscreen = 0;
    }
    ReleaseSRWLockExclusive(&g_placement_lock);
}

static LRESULT CALLBACK main_wnd_subclass_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WNDPROC orig = g_orig_wndproc;

    switch (msg) {
        case WM_CLOSE: {
            capture_window_placement(hwnd);
            LONG allow_quit = InterlockedCompareExchange(&g_allow_quit, 0, 0);
            if (!allow_quit) {
                LONG min_to_tray = InterlockedCompareExchange(&g_minimize_to_tray, 0, 0);
                if (min_to_tray) {
                    ShowWindow(hwnd, SW_HIDE);
                    return 0;
                }
                push_os_command(YTM_OS_CMD_QUIT, 0.0);
                return 0;
            }
            break;
        }

        case WM_MOVE:
        case WM_SIZE:
        case WM_EXITSIZEMOVE:
        case WM_STYLECHANGED: {
            LRESULT res = (orig != NULL)
                ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                : DefWindowProcW(hwnd, msg, wParam, lParam);
            capture_window_placement(hwnd);
            return res;
        }

        case WM_YTM_UI_WAKE:
            InterlockedExchange(&g_ui_wake_pending, 0);
            break;

        case WM_MOUSEWHEEL: {
            int32_t delta = (int32_t)GET_WHEEL_DELTA_WPARAM(wParam);
            POINT pt;
            pt.x = GET_X_LPARAM(lParam);
            pt.y = GET_Y_LPARAM(lParam);
            ScreenToClient(hwnd, &pt);

            UINT dpi = GetDpiForWindow(hwnd);
            if (dpi == 0) dpi = 96;
            float scale = 96.0f / (float)dpi;
            int32_t x_dip = (int32_t)((float)pt.x * scale);
            int32_t y_dip = (int32_t)((float)pt.y * scale);

            AcquireSRWLockExclusive(&g_wheel_lock);
            g_wheel_x_dip = x_dip;
            g_wheel_y_dip = y_dip;
            g_wheel_delta += delta;
            g_wheel_pending = 1;
            ReleaseSRWLockExclusive(&g_wheel_lock);
            ytm_os_wake_ui();
            break;
        }

        case WM_NCDESTROY: {
            if (orig != NULL) {
                SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)orig);
                g_orig_wndproc = NULL;
            }
            store_main_hwnd(NULL);
            if (orig != NULL) {
                return CallWindowProcW(orig, hwnd, msg, wParam, lParam);
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        default:
            break;
    }

    if (orig != NULL) {
        return CallWindowProcW(orig, hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int32_t ytm_os_attach_window(const uint8_t *win_title, size_t title_len) {
    HWND cur_main = load_main_hwnd();
    if (cur_main != NULL && IsWindow(cur_main)) {
        return 1;
    }

    wchar_t *wtitle = utf8_to_wide_alloc(win_title, title_len);
    HWND hwnd = find_main_app_window(wtitle);
    free(wtitle);

    if (hwnd == NULL) {
        return 0;
    }

    store_main_hwnd(hwnd);

    // Immersive dark mode titlebar (Win10 2004+ attr 20, fallback 19)
    DWORD dark = 1u;
    if (FAILED(DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    }

    // Prefer embedded multi-resolution EXE icon (resource #1); fall back to procedural HICON
    if (g_app_icon == NULL) {
        g_app_icon = (HICON)LoadImageW(
            GetModuleHandleW(NULL),
            MAKEINTRESOURCEW(1),
            IMAGE_ICON,
            32,
            32,
            LR_DEFAULTCOLOR
        );
        if (g_app_icon == NULL) {
            g_app_icon = create_ytm_hicon();
        }
    }
    if (g_app_icon != NULL) {
        HICON hbig = (HICON)LoadImageW(
            GetModuleHandleW(NULL),
            MAKEINTRESOURCEW(1),
            IMAGE_ICON,
            0,
            0,
            LR_DEFAULTSIZE | LR_SHARED
        );
        HICON hsmall = (HICON)LoadImageW(
            GetModuleHandleW(NULL),
            MAKEINTRESOURCEW(1),
            IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON),
            GetSystemMetrics(SM_CYSMICON),
            LR_SHARED
        );
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)(hbig != NULL ? hbig : g_app_icon));
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)(hsmall != NULL ? hsmall : g_app_icon));
    }

    // Subclass main window proc for WM_CLOSE and WM_MOUSEWHEEL
    if (g_orig_wndproc == NULL) {
        g_orig_wndproc = (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)main_wnd_subclass_proc);
    }

    // Start dedicated STA helper thread asynchronously (non-blocking: returns immediately
    // without stalling UI first-paint on RoInitialize / SMTC / Shell_NotifyIconW!)
    if (g_helper_thread == NULL) {
        InterlockedExchange(&g_os_shutting_down, 0);
        g_helper_thread = CreateThread(NULL, 0, os_helper_thread_proc, NULL, 0, NULL);
    }

    return 1;
}

void ytm_os_shutdown(void) {
    InterlockedExchange(&g_os_shutting_down, 1);
    InterlockedExchange(&g_allow_quit, 1);

    HWND main_h = load_main_hwnd();
    if (main_h != NULL && IsWindow(main_h) && g_orig_wndproc != NULL) {
        SetWindowLongPtrW(main_h, GWLP_WNDPROC, (LONG_PTR)g_orig_wndproc);
        g_orig_wndproc = NULL;
    }

    HWND helper_h = load_helper_hwnd();
    if (helper_h != NULL && IsWindow(helper_h)) {
        PostMessageW(helper_h, WM_CANCELMODE, 0, 0);
        PostMessageW(helper_h, WM_YTM_SHUTDOWN, 0, 0);
    }

    if (g_helper_thread != NULL) {
        WaitForSingleObject(g_helper_thread, 2000);
        CloseHandle(g_helper_thread);
        g_helper_thread = NULL;
    }

    if (g_app_icon != NULL) {
        DestroyIcon(g_app_icon);
        g_app_icon = NULL;
    }

    store_main_hwnd(NULL);
}

// ============================================================================
// Window Visibility & Behavior Controls
// ============================================================================
void ytm_os_set_minimize_to_tray(int32_t enabled) {
    InterlockedExchange(&g_minimize_to_tray, enabled ? 1 : 0);
}

void ytm_os_allow_quit(int32_t allow) {
    InterlockedExchange(&g_allow_quit, allow ? 1 : 0);
}

void ytm_os_show_window(void) {
    show_and_focus_window(load_main_hwnd());
}

void ytm_os_hide_window(void) {
    HWND hwnd = load_main_hwnd();
    if (hwnd != NULL && IsWindow(hwnd)) {
        capture_window_placement(hwnd);
        ShowWindow(hwnd, SW_HIDE);
    }
}

int32_t ytm_os_is_window_visible(void) {
    HWND hwnd = load_main_hwnd();
    if (hwnd == NULL || !IsWindow(hwnd)) return 0;
    return (IsWindowVisible(hwnd) && !IsIconic(hwnd)) ? 1 : 0;
}

int32_t ytm_os_get_window_placement(int32_t *out_vals, size_t len) {
    if (out_vals == NULL || len < 6) return 0;

    HWND hwnd = load_main_hwnd();
    if (hwnd != NULL && IsWindow(hwnd)) {
        capture_window_placement(hwnd);
    }

    int valid = 0;
    AcquireSRWLockShared(&g_placement_lock);
    if (g_win_placement.valid) {
        valid = 1;
        out_vals[0] = g_win_placement.x;
        out_vals[1] = g_win_placement.y;
        out_vals[2] = g_win_placement.w;
        out_vals[3] = g_win_placement.h;
        out_vals[4] = g_win_placement.maximized;
        out_vals[5] = g_win_placement.fullscreen;
    }
    ReleaseSRWLockShared(&g_placement_lock);
    return valid;
}

void ytm_os_restore_window_placement(int32_t x, int32_t y, int32_t w, int32_t h) {
    HWND hwnd = load_main_hwnd();
    if (hwnd == NULL || !IsWindow(hwnd)) return;

    if (w < 640) w = 1280;
    if (h < 480) h = 820;

    RECT target;
    target.left = x;
    target.top = y;
    target.right = x + w;
    target.bottom = y + h;

    HMONITOR mon = MonitorFromRect(&target, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        const int32_t frame_margin = 16;
        int32_t work_l = (int32_t)mi.rcWork.left;
        int32_t work_t = (int32_t)mi.rcWork.top;
        int32_t work_r = (int32_t)mi.rcWork.right;
        int32_t work_b = (int32_t)mi.rcWork.bottom;
        int32_t work_w = work_r - work_l;
        int32_t work_h = work_b - work_t;

        if (work_w > 0 && w > work_w + frame_margin * 2) w = work_w;
        if (work_h > 0 && h > work_h + frame_margin * 2) h = work_h;

        if (x + w > work_r + frame_margin) x = work_r - w;
        if (x < work_l - frame_margin) x = work_l;
        if (y + h > work_b + frame_margin) y = work_b - h;
        if (y < work_t - frame_margin) y = work_t;
        if (y > work_b - 80) y = work_t;
    }

    RECT clamped;
    clamped.left = x;
    clamped.top = y;
    clamped.right = x + w;
    clamped.bottom = y + h;

    AcquireSRWLockExclusive(&g_placement_lock);
    g_norm_rect = clamped;
    g_has_norm_rect = 1;
    g_win_placement.valid = 1;
    g_win_placement.x = x;
    g_win_placement.y = y;
    g_win_placement.w = w;
    g_win_placement.h = h;
    ReleaseSRWLockExclusive(&g_placement_lock);

    InterlockedExchange(&g_restoring_placement, 1);
    // First move switches to target monitor (triggering WM_DPICHANGED if DPI differs);
    // second SetWindowPos locks in the exact physical coordinates at that monitor's DPI.
    SetWindowPos(hwnd, NULL, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(hwnd, NULL, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    InterlockedExchange(&g_restoring_placement, 0);
}

void ytm_os_maximize_window(void) {
    HWND hwnd = load_main_hwnd();
    if (hwnd == NULL || !IsWindow(hwnd)) return;
    ShowWindow(hwnd, SW_MAXIMIZE);
    capture_window_placement(hwnd);
}

// ============================================================================
// Atomic Self-Update Swap & Relaunch
// ============================================================================

void ytm_os_cleanup_old_update(void) {
    wchar_t cur_exe[32768];
    DWORD len = GetModuleFileNameW(NULL, cur_exe, 32760);
    if (len == 0 || len >= 32750) return;

    wchar_t *bak_exe = (wchar_t *)malloc(((size_t)len + 6) * sizeof(wchar_t));
    if (!bak_exe) return;
    memcpy(bak_exe, cur_exe, (size_t)len * sizeof(wchar_t));
    wcscpy(bak_exe + len, L".old");

    DWORD attrs = GetFileAttributesW(bak_exe);
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        SetFileAttributesW(bak_exe, FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(bak_exe);
    }
    free(bak_exe);
}

int32_t ytm_os_apply_update_and_relaunch(const uint8_t *staged_exe_path, size_t path_len) {
    if (!staged_exe_path || path_len == 0) return 0;

    wchar_t *staged_w = utf8_to_wide_alloc(staged_exe_path, path_len);
    if (!staged_w || staged_w[0] == L'\0') {
        free(staged_w);
        return 0;
    }

    // Verify staged executable exists and starts with 'MZ'
    HANDLE hCheck = CreateFileW(staged_w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hCheck == INVALID_HANDLE_VALUE) {
        free(staged_w);
        return 0;
    }
    uint8_t mz[2] = {0, 0};
    DWORD got = 0;
    BOOL read_ok = ReadFile(hCheck, mz, 2, &got, NULL);
    CloseHandle(hCheck);
    if (!read_ok || got != 2 || mz[0] != 'M' || mz[1] != 'Z') {
        free(staged_w);
        return 0;
    }

    wchar_t cur_exe[32768];
    DWORD cur_len = GetModuleFileNameW(NULL, cur_exe, 32760);
    if (cur_len == 0 || cur_len >= 32750) {
        free(staged_w);
        return 0;
    }

    wchar_t *bak_exe = (wchar_t *)malloc(((size_t)cur_len + 6) * sizeof(wchar_t));
    if (!bak_exe) {
        free(staged_w);
        return 0;
    }
    memcpy(bak_exe, cur_exe, (size_t)cur_len * sizeof(wchar_t));
    wcscpy(bak_exe + cur_len, L".old");

    // Remove any stale backup from an older update
    DeleteFileW(bak_exe);

    // Windows allows renaming the running executable in place
    if (!MoveFileExW(cur_exe, bak_exe, MOVEFILE_REPLACE_EXISTING)) {
        free(bak_exe);
        free(staged_w);
        return 0;
    }

    // Move or cross-volume copy the verified new executable into place
    if (!MoveFileExW(staged_w, cur_exe, MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING)) {
        // Atomic rollback on failure
        MoveFileExW(bak_exe, cur_exe, MOVEFILE_REPLACE_EXISTING);
        free(bak_exe);
        free(staged_w);
        return 0;
    }

    free(bak_exe);
    free(staged_w);

    // Release our single-instance mutex BEFORE launching the updated binary
    ytm_os_single_instance_release();

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);

    if (!CreateProcessW(cur_exe, NULL, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        return 0;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}

// ============================================================================
// Thread-Safe Tray Tooltip & SMTC Update Triggers
// ============================================================================
void ytm_os_tray_set_tooltip(const uint8_t *tip, size_t tip_len) {
    AcquireSRWLockExclusive(&g_state_lock);
    utf8_to_wide_fixed(tip, tip_len, g_pending.tooltip, 128);
    ReleaseSRWLockExclusive(&g_state_lock);

    HWND h = load_helper_hwnd();
    if (h != NULL && IsWindow(h)) {
        PostMessageW(h, WM_YTM_UPDATE_TOOLTIP, 0, 0);
    }
}

void ytm_os_smtc_update_metadata(
    const uint8_t *title, size_t title_len,
    const uint8_t *artist, size_t artist_len,
    const uint8_t *album, size_t album_len,
    const uint8_t *cover_url, size_t cover_len,
    double duration_secs
) {
    AcquireSRWLockExclusive(&g_state_lock);
    utf8_to_wide_fixed(title, title_len, g_pending.title, 256);
    utf8_to_wide_fixed(artist, artist_len, g_pending.artist, 256);
    utf8_to_wide_fixed(album, album_len, g_pending.album, 256);
    utf8_to_wide_fixed(cover_url, cover_len, g_pending.cover_url, 1024);
    g_pending.meta_duration_secs = clamp_secs(duration_secs);
    g_pending.has_pending_meta = 1;
    ReleaseSRWLockExclusive(&g_state_lock);

    HWND h = load_helper_hwnd();
    if (h != NULL && IsWindow(h)) {
        PostMessageW(h, WM_YTM_SMTC_METADATA, 0, 0);
    }
}

void ytm_os_smtc_update_playback(int32_t playing, double position_secs, double duration_secs) {
    AcquireSRWLockExclusive(&g_state_lock);
    g_pending.playing = (playing == 1) ? 1 : ((playing == 2) ? 2 : 0);
    g_pending.position_secs = clamp_secs(position_secs);
    g_pending.playback_duration_secs = clamp_secs(duration_secs);
    g_pending.has_pending_playback = 1;
    ReleaseSRWLockExclusive(&g_state_lock);

    HWND h = load_helper_hwnd();
    if (h != NULL && IsWindow(h)) {
        PostMessageW(h, WM_YTM_SMTC_PLAYBACK, 0, 0);
    }
}
