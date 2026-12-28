# Heartbeat

A fast, lightweight, native Windows desktop client for **YouTube Music**, built in the **Blood** programming language (`v0.0.22`) with a **Direct3D 12 + DirectComposition + DirectWrite** event-driven GPU UI (`pkg/ui`), hardware-SIMD WIC artwork decoding (with pure-Blood `pkg/image` fallback), pure-Blood `std.json.Doc` InnerTube parsing and RFC 3174 SHA-1 authentication, and a hardened C23 Windows platform shim.

Zero Electron, zero persistent browser processes while listening — the ephemeral Edge WebView2 sign-in window captures your session, encrypts it with Windows DPAPI, and deletes its temporary profile immediately on exit.

## Download (Windows x64)

Grab the standalone prebuilt executable — no installer or extra DLLs required:

- **[Download `heartbeat.exe` (Latest Release)](https://github.com/reyjakai/heartbeat/releases/latest/download/heartbeat.exe)**
- Or browse all builds on **[GitHub Releases](https://github.com/reyjakai/heartbeat/releases)**

Requires Windows 10/11 (x64) with Direct3D 12 and the built-in Microsoft Edge WebView2 Runtime (only used ephemerally during Google Sign-In).

## Highlights & Benchmark (Blood vs Rust)

Measured side-by-side on Windows 11 (`QueryProcessCycleTime` in `Mcyc/s`, 3-run medians, live YouTube Music Opus playback) against an equivalent native Rust desktop client:

| Metric | Heartbeat (Blood) | Rust Native Client | Difference |
|---|---:|---:|---|
| Release Binary Size (`--opt=3 --lto=thin`) | **5.02 MiB** (`5.27 MB`) | 15.02 MiB | **2.99× smaller** (0 external DLLs) |
| Startup to Visible / First Paint (3-run med) | **303 ms / 352 ms** | 479 ms / 527 ms | **37% / 33% faster** |
| Visible Idle CPU (`QueryProcessCycleTime`) | **2.23–2.68 Mcyc/s** (`0.00%`) | 35.2 Mcyc/s | **13–16× fewer cycles** |
| Active Playback CPU (Visible, Opus 48kHz) | **34.38 Mcyc/s** | 50.2 Mcyc/s | **1.46× fewer cycles** (-31.5%) |
| Hidden-in-Tray CPU (Paused / Playing) | **1.67 / 14.38 Mcyc/s** | 18.8 / 30.9 Mcyc/s | **11.3× / 2.15× fewer cycles** |
| Idle Memory (Working Set / Private WS / Private Bytes) | **123.1 / 71.7 / 159.6 MB** | 143.7 / 92.6 / 192.8 MB | **-20.6 / -20.9 / -33.2 MB** |
| Active Playback Peak WS / Private Bytes | **176.0 / 198.9 MB** | 177.8 / 202.5 MB | **Lower peak & committed RAM** |
| Threads / Handles (Idle / Playing) | **33 / 758** · **38 / 916** | 100 / 842 · 106 / 1,010 | **~3× fewer threads** |
| Single-Instance Restore (3-run med) | **16.0 ms** | 24.8 ms | **35% faster** |
| Clean Exit (`Ctrl+Q`, 3-run med) | **78.9 ms** | 76.1 ms | Instant, 0 leftovers |

## Architecture

Heartbeat is organized as a 4-member Blood workspace (`workspace.blood`):

- **`core/` (`ytm_core`)** — Pure Blood domain models, config/session schemas, RFC 3174 SHA-1 & `SAPISIDHASH` header signing, strict HTTPS host allowlists & header sanitization, YouTube `base.js` cipher extraction, and `std.json.Doc` InnerTube JSON parsers (Home, Explore, Library, Liked Songs, Search, Collections, Up Next, Lyrics, Account, Audio format selection).
- **`native/` (`ytm_native`)** — Minimal, hardened C23 Windows platform shim (`ytm_http.c`, `ytm_wic.c`, `ytm_cipher.c`, `ytm_audio.c`, `ytm_os.c`, `ytm_auth_webview.c`) exposing `extern service YtmSys`:
  - WinHTTP HTTPS/HTTP2 client with pooled connections, response caps, and strict redirect/header hardening
  - Hardware-SIMD Windows Imaging Component (`windowscodecs.dll`) RGBA decode & Fant downscaler
  - Windows DPAPI (`CryptProtectData` / `CryptUnprotectData`) encrypted session storage
  - Embedded QuickJS runtime (lazy-initialized on first ciphered playback) with memory, stack, and execution-time limits for YouTube `sig`/`n` deciphering
  - Chunked HTTP/2 (256 KiB fast start + 1 MiB chunks, 2× parallel prefetch, 100 ms WASAPI buffer, mid-track rebuffer hysteresis, zero fade by default) + zero-COM EBML/WebM demuxer feeding `MSOpusDecoder` MFT directly + offline local file streaming
  - Single-instance mutex, embedded multi-resolution Windows icon, SHA-256 verified startup auto-updater (with Skip Version & Disable toggles), multi-monitor window position/size & maximized/fullscreen (`F11`) persistence, event-driven `WM_APP + 1` UI wake, System Tray icon/menu, Global Hotkeys, and Windows System Media Transport Controls (SMTC)
  - Ephemeral WebView2 Google Sign-In subprocess (`--auth-window`)
- **`ytm/` (`ytm_client`)** — Pure Blood InnerTube API client (all 11 endpoints, 4-tier audio resolver with `n`-throttle guard, bounded 20-minute stream cache), DPAPI session storage (`%LOCALAPPDATA%\heartbeat\`), offline playlist downloads (`%LOCALAPPDATA%\heartbeat\downloads\`), and SHA-1 disk-cached artwork fetcher.
- **`app/` (`ytm_app`)** — Event-driven Native Direct3D 12 + DirectWrite UI (`Obsidian & Crimson` theme, `col_rev`/`row_rev` subtree memoization, dirty-checked 1 Hz playback / 0 Hz idle & minimized GPU loop, bounded GPU LRU texture cache, dedicated Play / Browse / 3× Parallel Art / Auth / Offline Download background workers, Queue & Lyrics drawer, buffered seek bar & interactive volume controls).

## Controls & Keyboard Shortcuts

| Scope | Shortcut | Action |
|---|---|---|
| Global | `Ctrl + Alt + Space` | Play / Pause |
| Global | `Ctrl + Alt + Right` / `Left` | Next / Previous Track |
| Global | `Ctrl + Alt + Up` / `Down` | Volume +5% / -5% |
| Global | `Ctrl + Alt + M` | Mute / Unmute |
| Global | Hardware Media Keys | Play/Pause, Next, Prev, Stop, Seek (via Windows SMTC) |
| In-App | `Space` | Play / Pause |
| In-App | `/` or `Ctrl + K` | Focus Search |
| In-App | `Left` / `Right` | Seek -5s / +5s (`Shift` for Prev / Next) |
| In-App | `Up` / `Down` | Volume +5% / -5% (or mouse wheel over volume bar) |
| In-App | `M` / `Q` / `L` | Mute / Toggle Queue & Lyrics / Like Track |
| In-App | `F11` | Toggle Borderless Fullscreen (remembered across launches) |
| In-App | `Escape` | Blur search or close Sign-In modal |
| In-App | `Ctrl + Q` | Quit completely (bypasses Close-to-Tray) |

## Build, Test & Run

Requires **Blood `v0.0.22`** and the Windows MSVC / LLVM toolchain on Windows 10/11 (x64).

```powershell
# Typecheck and ownership check across all workspace members
blood check

# Run static lint checks
blood lint core ytm app native

# Run unit tests + live YouTube Music API & Opus/AAC decode tests
blood test

# Build optimized Windows GUI release executable (with embedded multi-resolution icon)
powershell -ExecutionPolicy Bypass -File scripts\build-release.ps1

# Launch Heartbeat
.\heartbeat.exe
```

## Security & Privacy Notes

- Session cookies are encrypted at rest with per-user Windows DPAPI (`CRYPTPROTECT_UI_FORBIDDEN`) in `%LOCALAPPDATA%\heartbeat\session.bin`.
- Ephemeral WebView2 sign-in profiles (`auth_webview_*`) are deleted immediately after sign-in, on sign-out, and on app startup.
- Artwork fetching, SMTC cover URIs, and audio streams are restricted to HTTPS and allowlisted Google/YouTube CDN domains.
- No telemetry, crash reporting, or third-party tracking.

## Third-Party Attributions

- **QuickJS** (`native/c/quickjs/`) — Copyright (c) Fabrice Bellard & Charlie Gordon, licensed under the MIT License (see `native/c/quickjs/LICENSE`).
- **Microsoft Edge WebView2 SDK** (`native/c/webview2/`) — Static loader (`WebView2LoaderStatic.lib`) and header (`WebView2.h`) redistributed under the Microsoft WebView2 SDK license (see `native/c/webview2/LICENSE.txt`).
