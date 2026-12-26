// ytm_wic.c — Hardware SIMD image decode & aspect-preserving downscale via
// Windows Imaging Component (WIC / windowscodecs.dll).
// Supports JPEG, PNG, WebP, GIF, BMP; enforces strict 4,194,304-pixel cap (M7).

#include "ytm_native.h"

#include <windows.h>
#include <objbase.h>
#include <wincodec.h>

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define YTM_WIC_MAX_INPUT_BYTES (32u * 1024u * 1024u)
#define YTM_WIC_MAX_PIXELS      4194304ULL
#define YTM_WIC_MAX_EDGE        16384u

// Local GUIDs to avoid linker export discrepancies
static const GUID YTM_CLSID_WICImagingFactory =
    { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } };
static const GUID YTM_IID_IWICImagingFactory =
    { 0xec5ec8a9, 0xc395, 0x4314, { 0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70 } };
static const GUID YTM_GUID_WICPixelFormat32bppRGBA =
    { 0xf5c7ad2d, 0x6a8d, 0x43dd, { 0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9 } };

typedef struct YtmWicTls {
    IWICImagingFactory *factory;
    int did_co_init;
} YtmWicTls;

static INIT_ONCE g_wic_fls_once = INIT_ONCE_STATIC_INIT;
static DWORD g_wic_fls_idx = FLS_OUT_OF_INDEXES;

static VOID WINAPI ytm_wic_fls_cleanup(PVOID lpFlsData) {
    YtmWicTls *tls = (YtmWicTls *)lpFlsData;
    if (!tls) return;
    if (tls->factory) {
        IWICImagingFactory_Release(tls->factory);
        tls->factory = NULL;
    }
    if (tls->did_co_init) {
        CoUninitialize();
        tls->did_co_init = 0;
    }
    free(tls);
}

static BOOL CALLBACK ytm_wic_fls_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    g_wic_fls_idx = FlsAlloc(ytm_wic_fls_cleanup);
    return g_wic_fls_idx != FLS_OUT_OF_INDEXES;
}

static IWICImagingFactory *ytm_wic_get_thread_factory(void) {
    if (!InitOnceExecuteOnce(&g_wic_fls_once, ytm_wic_fls_init_cb, NULL, NULL)) {
        return NULL;
    }
    YtmWicTls *tls = (YtmWicTls *)FlsGetValue(g_wic_fls_idx);
    if (tls && tls->factory) {
        return tls->factory;
    }

    if (!tls) {
        tls = (YtmWicTls *)calloc(1, sizeof(YtmWicTls));
        if (!tls) return NULL;
        HRESULT hr_co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr_co)) {
            tls->did_co_init = 1;
        } else if (hr_co != RPC_E_CHANGED_MODE) {
            free(tls);
            return NULL;
        }
        if (!FlsSetValue(g_wic_fls_idx, tls)) {
            if (tls->did_co_init) CoUninitialize();
            free(tls);
            return NULL;
        }
    }

    IWICImagingFactory *factory = NULL;
    HRESULT hr = CoCreateInstance(
        &YTM_CLSID_WICImagingFactory,
        NULL,
        CLSCTX_INPROC_SERVER,
        &YTM_IID_IWICImagingFactory,
        (void **)&factory
    );
    if (FAILED(hr) || !factory) {
        return NULL;
    }
    tls->factory = factory;
    return factory;
}

int32_t ytm_wic_decode_rgba(
    const uint8_t *in_bytes, size_t in_len,
    uint32_t max_dim,
    uint32_t *out_wh, size_t wh_len,
    uint8_t *out_rgba, size_t rgba_len
) {
    if (!in_bytes || in_len == 0 || in_len > YTM_WIC_MAX_INPUT_BYTES) {
        return -1;
    }

    IWICImagingFactory *factory = ytm_wic_get_thread_factory();
    if (!factory) {
        return -1;
    }

    IWICStream *stream = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapScaler *scaler = NULL;
    IWICFormatConverter *conv = NULL;
    int32_t ret = -1;

    HRESULT hr = IWICImagingFactory_CreateStream(factory, &stream);
    if (FAILED(hr) || !stream) goto cleanup;

    hr = IWICStream_InitializeFromMemory(stream, (WICInProcPointer)in_bytes, (DWORD)in_len);
    if (FAILED(hr)) goto cleanup;

    hr = IWICImagingFactory_CreateDecoderFromStream(
        factory,
        (IStream *)stream,
        NULL,
        WICDecodeMetadataCacheOnDemand,
        &decoder
    );
    if (FAILED(hr) || !decoder) goto cleanup;

    hr = IWICBitmapDecoder_GetFrame(decoder, 0, &frame);
    if (FAILED(hr) || !frame) goto cleanup;

    UINT src_w = 0, src_h = 0;
    hr = IWICBitmapFrameDecode_GetSize(frame, &src_w, &src_h);
    if (FAILED(hr) || src_w == 0 || src_h == 0) goto cleanup;

    // Enforce strict security cap: w * h <= 4,194,304 pixels (same as M7)
    if (src_w > YTM_WIC_MAX_EDGE || src_h > YTM_WIC_MAX_EDGE ||
        (uint64_t)src_w * (uint64_t)src_h > YTM_WIC_MAX_PIXELS) {
        goto cleanup;
    }

    uint32_t dst_w = (uint32_t)src_w;
    uint32_t dst_h = (uint32_t)src_h;
    if (max_dim > 0 && (dst_w > max_dim || dst_h > max_dim)) {
        if (dst_w >= dst_h) {
            uint64_t scaled_h = ((uint64_t)dst_h * (uint64_t)max_dim) / (uint64_t)dst_w;
            dst_w = max_dim;
            dst_h = (scaled_h == 0) ? 1u : (uint32_t)scaled_h;
        } else {
            uint64_t scaled_w = ((uint64_t)dst_w * (uint64_t)max_dim) / (uint64_t)dst_h;
            dst_h = max_dim;
            dst_w = (scaled_w == 0) ? 1u : (uint32_t)scaled_w;
        }
    }

    uint64_t dst_pixels = (uint64_t)dst_w * (uint64_t)dst_h;
    if (dst_pixels == 0 || dst_pixels > YTM_WIC_MAX_PIXELS) {
        goto cleanup;
    }
    uint64_t needed = dst_pixels * 4ULL;
    if (needed > (uint64_t)INT32_MAX) {
        goto cleanup;
    }

    if (out_wh && wh_len >= 2) {
        out_wh[0] = dst_w;
        out_wh[1] = dst_h;
    }

    if (!out_rgba || rgba_len < (size_t)needed) {
        ret = -(int32_t)needed;
        goto cleanup;
    }

    IWICBitmapSource *src = (IWICBitmapSource *)frame;

    if (dst_w != (uint32_t)src_w || dst_h != (uint32_t)src_h) {
        hr = IWICImagingFactory_CreateBitmapScaler(factory, &scaler);
        if (FAILED(hr) || !scaler) goto cleanup;

        hr = IWICBitmapScaler_Initialize(
            scaler,
            src,
            (UINT)dst_w,
            (UINT)dst_h,
            WICBitmapInterpolationModeFant
        );
        if (FAILED(hr)) goto cleanup;
        src = (IWICBitmapSource *)scaler;
    }

    WICPixelFormatGUID pf;
    memset(&pf, 0, sizeof(pf));
    hr = IWICBitmapSource_GetPixelFormat(src, &pf);
    if (FAILED(hr)) goto cleanup;

    if (!IsEqualGUID(&pf, &YTM_GUID_WICPixelFormat32bppRGBA)) {
        hr = IWICImagingFactory_CreateFormatConverter(factory, &conv);
        if (FAILED(hr) || !conv) goto cleanup;

        hr = IWICFormatConverter_Initialize(
            conv,
            src,
            &YTM_GUID_WICPixelFormat32bppRGBA,
            WICBitmapDitherTypeNone,
            NULL,
            0.0,
            WICBitmapPaletteTypeCustom
        );
        if (FAILED(hr)) goto cleanup;
        src = (IWICBitmapSource *)conv;
    }

    UINT stride = dst_w * 4u;
    hr = IWICBitmapSource_CopyPixels(src, NULL, stride, (UINT)needed, out_rgba);
    if (SUCCEEDED(hr)) {
        ret = (int32_t)needed;
    }

cleanup:
    if (conv) IWICFormatConverter_Release(conv);
    if (scaler) IWICBitmapScaler_Release(scaler);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (decoder) IWICBitmapDecoder_Release(decoder);
    if (stream) IWICStream_Release(stream);
    return ret;
}
