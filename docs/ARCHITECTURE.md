# Blippy v1.2 Architecture

Blippy is a native, single-binary clip recorder and non-linear editor built in Blood (`blippy-blood/`) on a custom D3D11/DirectComposition UI backend (`blood/pkg/ui/win/`). The design keeps the idle background tray footprint near zero while isolating GPU preview, encoding, and UI memory inside disposable child processes.

## 1. Repository & Package Map

The workspace lives under `blippy-blood/` (`workspace.blood`: `["core", "mp4_mux", "editor_core", "ui", "engine"]`), paired with the `blood` compiler/runtime checkout on branch `blippy-d3d11`.

| Path | Role | Portability |
| --- | --- | --- |
| `core/` | Replay config, game detection, i18n, ring buffer metadata (`config.blood`, `game.blood`, `i18n.blood`, `ring.blood`). | Portable |
| `mp4_mux/` | Pure Blood MP4 container muxer (`mp4_mux.blood`). | Portable |
| `editor_core/` | Timeline model, clip library, session state, shortcuts, export planner (`timeline.blood`, `library.blood`, `session.blood`, `shortcuts.blood`, `export_plan.blood`). | Portable |
| `ui/` | Editor and settings UI (`editor.blood`, `editor_modals.blood`, `editor_icons.blood`, `settings.blood`, `state.blood`, `theme.blood`). | Nearly portable (4 `\\` path joins) |
| `engine/` | Process entrypoint and native bridges (`main.blood`, `editor_bridge.blood`, `settings_bridge.blood`). | Thin host wrapper |
| `engine/native/` | OS capture, audio, tray, UI bridge, NVENC, and Media Foundation backends (`win_dxgi.c`, `win_wasapi.c`, `win_tray.c`, `win_ui_bridge.c`, `win_io.c`, `win_mf.c`, `win_editor_mf.c`, `win_editor_gpu.c`, `nvenc_host.c`, `nv12_shader.h`, `blippy_font_data.c`). | Windows-only (`linux_*.c` pending) |
| `packaging/linux/` | Desktop entry, AppStream 1.0 metadata, icons, Flatpak manifest/builder, Arch `PKGBUILD`, Ubuntu/Mint `.deb` builder. | Ready (awaiting Linux binary) |

## 2. Process Architecture

One executable dispatches into isolated OS processes by CLI flag (`engine/main.blood`):

| Mode | Purpose | Lifecycle & Resource Rationale |
| --- | --- | --- |
| `--background` | Persistent system tray + hotkey listener (`~3.65 MB` private, `29` DLLs, `BELOW_NORMAL` + EcoQoS). | Never initializes D3D11, DirectWrite, or Media Foundation (`/DELAYLOAD`); zero idle GPU RAM. |
| `--record` | Active capture/replay child (DXGI + WASAPI + NVENC). | Isolates encoder and ring-buffer allocations from tray; exits cleanly when capture stops. |
| `--settings` | Disposable Settings UI child (`blood/pkg/ui`). | Spawns on demand; OS reclaims 100% of UI/GPU memory on window close. |
| `--editor` | Disposable Editor UI + live GPU video preview/export child. | Heavy VRAM/MF resources vanish instantly on close; crashes cannot take down tray or active capture. |

Diagnostic modes (`--editor-probe`, `--editor-mix-probe`, `--record-bench`, `--save-bench`) share the same entrypoint. Double-clicking with no `--background` flag spawns `--settings`.

```text
Blippy.exe --background  (~3.65 MB private, 29 DLLs, BELOW_NORMAL + EcoQoS)
  ├── spawn --record     (DXGI + WASAPI + NVENC replay ring)
  ├── spawn --settings   (blood/pkg/ui; full OS reclaim on close)
  └── spawn --editor     (blood/pkg/ui + shared D3D11 device)
        ├── UI pass      (shaders_dxbc.inc -> dcomp_fs alpha==0 hole)
        └── Video thread (NVDEC -> g_last_nv12 / VideoProcessorBlt)
                            └── export: NVENC (fallback: win_editor_mf.c)
```

## 3. Shared D3D11 GPU Pipeline & Concurrency Invariants

### Single Shared Device

- `blood/pkg/ui/win/d3d11_win.c` creates the process's single `ID3D11Device` with `D3D11_CREATE_DEVICE_BGRA_SUPPORT` (plus `D3D11_CREATE_DEVICE_VIDEO_SUPPORT` on hardware adapters, falling back without `VIDEO_SUPPORT` if unavailable).
- Shaders use offline-compiled SM 5.0 DXBC embedded via `shaders_dxbc.inc` (`0 ms` startup compile, no runtime compiler DLLs).
- `win_editor_gpu.c` adopts that device through `blood_win_shared_d3d11_device()` after verifying `ID3D11VideoDevice` support, avoiding cross-device copies between UI and preview.
- A `D3D11CreateDevice` hardware-adapter fallback (`VIDEO_SUPPORT | BGRA_SUPPORT`) remains in `win_editor_gpu.c` for headless or probe runs where no UI window exists.

### Multithread Lock Rules

- `d3d11_win.c` enables `ID3D10Multithread` protection; `win_editor_gpu.c` enables `ID3D11Multithread` protection on the same device.
- **Acquire `Enter` / `Leave` strictly around immediate GPU work:** render passes, offscreen/swapchain resize, `CopySubresourceRegion` into `g_last_nv12`, and `ID3D11VideoProcessor` setup + `VideoProcessorBlt`.
- **Never hold the lock across blocking or external calls:** `IMFSourceReader_SetCurrentPosition`, `IMFSourceReader_ReadSample`, `IMFSourceReader_Flush`, `IDXGISwapChain*_Present`, or `Sleep` / `WaitForSingleObject`. Violating this stalls the UI frame loop or deadlocks DXGI/MF internals.

### DirectComposition Video Hole

- DComp windows render into an offscreen `B8G8R8A8_UNORM_SRGB` target and resolve into a `DXGI_ALPHA_MODE_PREMULTIPLIED` `B8G8R8A8_UNORM` composition swapchain via `dcomp_fs` (`blood/pkg/ui/win/shaders.hlsl` / `d3d11_win.c`).
- `dcomp_fs` emits `(0, 0, 0, 0)` wherever `p.a <= 0.0`, carving an exact `alpha == 0` hole that exposes the hardware video swapchain layered underneath, while converting translucent UI edges from linear-premultiplied to gamma-premultiplied to prevent `RGB > A` halos.

### Lock-Free Seek & Playback State

- UI and decode threads communicate through Win32 interlocked atomics in `win_editor_gpu.c`:
  - `g_seek_target_ms` (`LONG64`) — latest requested timeline position.
  - `g_seek_gen` (`LONG`) — monotonically incremented on every seek.
  - `g_cur_pos_ms` (`LONG64`) — active playback/seek cursor reported to UI.
  - `g_playing_atom` (`LONG`), `g_fps_x10_atom` (`LONG`), `g_dropped_atom` (`LONG`) — playback flag and telemetry.
- **Latest-seek-wins:** the `ReadSample` loop checks `g_seek_gen != local_gen` on every iteration and immediately aborts stale decode bursts to jump to the newest target.
- **UI scrub guard:** `ui/editor.blood` maintains `scrub_lock_until_ms` (`now_sc + 140u64` on scrub) so delayed `g_cur_pos_ms` readbacks cannot snap the playhead backward while scrubbing.

### Multi-Clip Export

- Primary path (`win_editor_gpu.c`): hardware `NVDEC -> VideoProcessorBlt -> NVENC` (4-surface NV12 ring), writing H.264/HEVC with **BT.709 limited range (`16–235`)**:
  - VP input/output color space: `YCbCr_Matrix = 1`, `Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235`.
  - MF output media type: `MF_MT_VIDEO_PRIMARIES = 2`, `MF_MT_TRANSFER_FN = 5`, `MF_MT_YUV_MATRIX = 1`, `MF_MT_NOMINAL_RANGE = 2`.
- Automatic fallback (`win_editor_mf.c`): if the driver lacks alpha-stream compositing or GPU export fails (or `BLIPPY_FORCE_CPU_EXPORT=1` is set), export falls back cleanly to the CPU composite path with the same BT.709 limited metadata.

### High-Water-Mark VP Sizing & Fullscreen Sync

- `gp_present_sample()` sizes `ID3D11VideoProcessor` output as a monotonic high-water mark: `max(sw_w, *p_out_w, 1920, SM_CXSCREEN)` × `max(sw_h, *p_out_h, 1080, SM_CYSCREEN)` (rounded even). Drag-resizing never reallocates the video processor unless coded input dimensions change or the window exceeds the cached ceiling.
- Fullscreen state is queried from the OS (`real_fs = EditorHost.win_is_fullscreen(s.hwnd)`) inside both `EditorMsg.ToggleFullscreen` and the periodic tick handler (`ui/editor.blood`), preventing drift when `VK_F11` toggles a maximized window without emitting `WM_SIZE`.

## 4. Build, Test & Release Commands

### Required `blood` Dependency

| Setting | Value |
| --- | --- |
| Branch | `blippy-d3d11` |
| Commit | `4d55bedc1c1ea7350016d24d6d8c0ac650610ad6` |
| Local package override | `BLOOD_PKG_ALLOW_LOCAL=1` |

### Standard Commands (run inside `blippy-blood/`)

```bash
export BLOOD_PKG_ALLOW_LOCAL=1

blood check
blood test --package core
blood test --package mp4_mux
blood test --package editor_core
blood test --package ui
blood build --release --opt z --lto full
```

PowerShell equivalent sets `$env:BLOOD_PKG_ALLOW_LOCAL = "1"` before running the same `blood` commands.

### Current Verified v1.2 Release

- Binary: `Blippy.exe` — **`2,117,632 B` (`2.02 MiB`)** (stripped release, `--opt z --lto full`).
- SHA-256: `F61B7F9A6394BCF40C1006A030AB3E41045FD43F22F26F1B0FA7EB3F0D50BFC1`.

## 5. Linux Port Status

| Area | Status | Notes |
| --- | --- | --- |
| `core/`, `mp4_mux/`, `editor_core/` | Ready | Platform-agnostic pure Blood packages. |
| `packaging/linux/` | Ready | Flatpak (`com.blippy.Blippy.yml` + `build-flatpak.sh`), Arch `PKGBUILD`, Ubuntu/Mint `build-deb.sh`, desktop entry, AppStream XML, SVG/PNG icons. |
| `engine/native/linux_*.c` | Pending | Linux equivalents for capture, audio, tray, UI bridge, encode, and video preview/export. |
| `blood/pkg/ui/linux/shell_linux.c` | Pending | Implement `blood_ui_upload_external_pixels` (currently no-op stubs at lines 2585 and 2989). |
| `ui/` path separators | Pending | Replace 4 hardcoded `\\` joins with OS-neutral path joining: `ui/editor.blood:3611`, `ui/editor.blood:3630`, `ui/editor.blood:5023`, `ui/settings.blood:728`. |
