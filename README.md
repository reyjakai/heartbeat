# Heartbeat

A fast, lightweight, native Windows desktop client for **YouTube Music**, built in the **Blood** programming language (`v0.0.22`) with a **Direct3D 12 + DirectComposition + DirectWrite** GPU UI (`pkg/ui`), pure-Blood image decoding (`pkg/image`), pure-Blood `std.json.Doc` InnerTube parsing and RFC 3174 SHA-1 authentication, and a hardened C23 Windows platform shim.

Zero Electron, zero persistent browser processes while listening — the ephemeral Edge WebView2 sign-in window captures your session, encrypts it with Windows DPAPI, and deletes its temporary profile immediately on exit.

## Highlights & Benchmark (Blood vs Rust)

Measured side-by-side on Windows 11 against an equivalent native Rust desktop client:

| Metric | Heartbeat (Blood) | Rust Native Client | Difference |
|---|---:|---:|---|
| Release Binary Size | **4.74 MB** | 15.02 MB | **3.17× smaller** |
| Cold Startup to Visible Window | **461 ms** | 474 ms | ~13 ms faster |
| Idle Threads / Handles | **33 / 778** | 107 / 887 | **3.24× fewer threads** |
| Idle Private Memory (settled) | **187.4 MB** | 188.5 MB | ~1.1 MB lower |
| Hidden-in-Tray CPU (4s) | **0.0 ms** | 0.0 ms | 0 Hz idle parity |
| Single-Instance Restore | **28 ms** | 31 ms | Instant foreground restore |

## Architecture

Heartbeat is organized as a 4-member Blood workspace (`workspace.blood`):

- **`core/` (`ytm_core`)** — Pure Blood domain models, config/session schemas, RFC 3174 SHA-1 & `SAPISIDHASH` header signing, strict HTTPS host allowlists & header sanitization, YouTube `base.js` cipher extraction, and `std.json.Doc` InnerTube JSON parsers (Home, Explore, Library, Liked Songs, Search, Collections, Up Next, Lyrics, Account, Audio format selection).
- **`native/` (`ytm_native`)** — Minimal, hardened C23 Windows platform shim (`ytm_http.c`, `ytm_cipher.c`, `ytm_audio.c`, `ytm_os.c`, `ytm_auth_webview.c`) exposing `extern service YtmSys`:
  - WinHTTP HTTPS/HTTP2 client with response caps and strict redirect/header hardening
  - Windows DPAPI (`CryptProtectData` / `CryptUnprotectData`) encrypted session storage
  - Embedded QuickJS runtime with memory, stack, and execution-time limits for YouTube `sig`/`n` deciphering
  - Chunked HTTP/2 + Windows Media Foundation (Opus & DASH fMP4 AAC) + WASAPI streaming audio engine with gapless prefetch & lock-free peak meter
  - Single-instance mutex, System Tray icon/menu, Global Hotkeys, and Windows System Media Transport Controls (SMTC)
  - Ephemeral WebView2 Google Sign-In subprocess (`--auth-window`)
- **`ytm/` (`ytm_client`)** — Pure Blood InnerTube API client (all 11 endpoints, 4-tier audio resolver, bounded 20-minute stream cache), DPAPI session storage (`%LOCALAPPDATA%\heartbeat\`, with automatic one-time import from previous `ytm-blood` / `ytm-rs` sessions), and SHA-1 disk-cached artwork fetcher.
- **`app/` (`ytm_app`)** — Native Direct3D 12 + DirectWrite UI (`Obsidian & Crimson` theme, bounded GPU LRU texture cache, non-blocking API / Artwork / Auth background workers, Queue & Lyrics drawer, interactive seek & volume controls).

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

# Build optimized Windows GUI release executable
blood build ytm_app.main --release -o heartbeat.exe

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
