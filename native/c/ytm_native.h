#ifndef YTM_NATIVE_H
#define YTM_NATIVE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// Command IDs returned by ytm_os_poll_command
// ============================================================================
#define YTM_OS_CMD_NONE             0
#define YTM_OS_CMD_PLAY             1
#define YTM_OS_CMD_PAUSE            2
#define YTM_OS_CMD_TOGGLE_PLAY      3
#define YTM_OS_CMD_NEXT             4
#define YTM_OS_CMD_PREVIOUS         5
#define YTM_OS_CMD_STOP             6
#define YTM_OS_CMD_SEEK_SECS        7
#define YTM_OS_CMD_SEEK_REL_SECS    8
#define YTM_OS_CMD_VOLUME_DELTA     9
#define YTM_OS_CMD_TOGGLE_MUTE      10
#define YTM_OS_CMD_SHOW_WINDOW      11
#define YTM_OS_CMD_TOGGLE_VISIBLE   12
#define YTM_OS_CMD_QUIT             13

// ============================================================================
// HTTP, DPAPI, Paths, Clock, Subprocess (ytm_http.c)
// ============================================================================
int32_t  ytm_local_appdata(uint8_t *out, size_t out_len);
int32_t  ytm_dpapi_protect(const uint8_t *in_ptr, size_t in_len, uint8_t *out_ptr, size_t out_len);
int32_t  ytm_dpapi_unprotect(const uint8_t *in_ptr, size_t in_len, uint8_t *out_ptr, size_t out_len);
uint64_t ytm_http_send(
    const uint8_t *method, size_t method_len,
    const uint8_t *url, size_t url_len,
    const uint8_t *headers_crlf, size_t headers_len,
    const uint8_t *body, size_t body_len
);
int32_t  ytm_http_status(uint64_t handle);
uint64_t ytm_http_body_len(uint64_t handle);
uint64_t ytm_http_body_copy(uint64_t handle, uint8_t *out, size_t out_len);
void     ytm_http_free(uint64_t handle);
uint64_t ytm_unix_secs(void);
int32_t  ytm_spawn_auth_window(uint8_t *out_json, size_t out_len);
int32_t  ytm_get_clipboard_text(uint8_t *out, size_t out_len);
int32_t  ytm_http_download_update(
    const uint8_t *url, size_t url_len,
    const uint8_t *dest_path, size_t dest_len,
    const uint8_t *expected_sha256, size_t sha_len
);

// ============================================================================
// Hardware SIMD Image Decode & Downscale via WIC (ytm_wic.c)
// ============================================================================
int32_t  ytm_wic_decode_rgba(
    const uint8_t *in_bytes, size_t in_len,
    uint32_t max_dim,
    uint32_t *out_wh, size_t wh_len,
    uint8_t *out_rgba, size_t rgba_len
);

// ============================================================================
// QuickJS Signature & n-Parameter Cipher (ytm_cipher.c)
// ============================================================================
int32_t  ytm_cipher_init(const uint8_t *patched_js, size_t js_len);
int32_t  ytm_cipher_is_ready(void);
int32_t  ytm_cipher_resolve(
    const uint8_t *raw_url, size_t raw_url_len,
    const uint8_t *sp, size_t sp_len,
    const uint8_t *s, size_t s_len,
    uint8_t *out_url, size_t out_len
);
int32_t  ytm_cipher_last_error(uint8_t *out, size_t out_len);

// ============================================================================
// Chunked HTTP/2 + Media Foundation + WASAPI Streaming Audio (ytm_audio.c)
// ============================================================================
int32_t  ytm_audio_init(void);
void     ytm_audio_shutdown(void);
uint64_t ytm_audio_load(
    const uint8_t *url, size_t url_len,
    const uint8_t *ua, size_t ua_len,
    const uint8_t *codec_hint, size_t hint_len,
    uint64_t content_length,
    uint32_t bitrate,
    double duration_secs
);
void     ytm_audio_play(void);
void     ytm_audio_pause(void);
void     ytm_audio_stop(void);
void     ytm_audio_seek(double secs);
void     ytm_audio_set_volume(float vol);
void     ytm_audio_set_muted(int32_t muted);
void     ytm_audio_set_fade(int32_t enabled);
int32_t  ytm_audio_download_file(
    const uint8_t *url, size_t url_len,
    const uint8_t *ua, size_t ua_len,
    const uint8_t *dest_path, size_t dest_len,
    uint64_t expected_len
);
int32_t  ytm_audio_is_playing(void);
int32_t  ytm_audio_is_buffering(void);
uint64_t ytm_audio_position_ms(void);
uint64_t ytm_audio_duration_ms(void);
float    ytm_audio_peak(void);
uint64_t ytm_audio_generation(void);
uint64_t ytm_audio_finished_generation(void);
int32_t  ytm_audio_codec_label(uint8_t *out, size_t out_len);
int32_t  ytm_audio_last_error(uint8_t *out, size_t out_len);
void     ytm_audio_get_fast_state(
    uint64_t *out_u64, size_t u64_len,
    float *out_f32, size_t f32_len
);
int32_t  ytm_audio_probe_decode(
    const uint8_t *url, size_t url_len,
    const uint8_t *ua, size_t ua_len,
    const uint8_t *codec_hint, size_t hint_len,
    uint64_t content_length,
    uint64_t seek_byte_offset
);

// ============================================================================
// Windows OS Integrations: Single Instance, Tray, Hotkeys, SMTC (ytm_os.c)
// ============================================================================
int32_t  ytm_os_single_instance_acquire(
    const uint8_t *mutex_name, size_t mutex_len,
    const uint8_t *win_title, size_t title_len
);
void     ytm_os_single_instance_release(void);
int32_t  ytm_os_attach_window(const uint8_t *win_title, size_t title_len);
void     ytm_os_shutdown(void);
void     ytm_os_set_minimize_to_tray(int32_t enabled);
void     ytm_os_allow_quit(int32_t allow);
void     ytm_os_show_window(void);
void     ytm_os_hide_window(void);
int32_t  ytm_os_is_window_visible(void);
int32_t  ytm_os_get_window_placement(int32_t *out_vals, size_t len);
void     ytm_os_restore_window_placement(int32_t x, int32_t y, int32_t w, int32_t h);
void     ytm_os_maximize_window(void);
void     ytm_os_cleanup_old_update(void);
int32_t  ytm_os_apply_update_and_relaunch(const uint8_t *staged_exe_path, size_t path_len);
void     ytm_os_tray_set_tooltip(const uint8_t *tip, size_t tip_len);
void     ytm_os_smtc_update_metadata(
    const uint8_t *title, size_t title_len,
    const uint8_t *artist, size_t artist_len,
    const uint8_t *album, size_t album_len,
    const uint8_t *cover_url, size_t cover_len,
    double duration_secs
);
void     ytm_os_smtc_update_playback(int32_t playing, double position_secs, double duration_secs);
int32_t  ytm_os_poll_command(double *out_arg, size_t out_arg_len);
int32_t  ytm_os_poll_wheel(int32_t *out_xy_delta, size_t len);
void     ytm_os_wake_ui(void);

// ============================================================================
// Ephemeral WebView2 Google Sign-In Window (ytm_auth_webview.c)
// ============================================================================
int32_t  ytm_auth_webview_run(const uint8_t *profile_dir, size_t profile_len);

#ifdef __cplusplus
}
#endif

#endif // YTM_NATIVE_H
