# Architecture (`v1.0.0`)

## Why a native source

Capturing a separate desktop `scrcpy` or AirPlay mirroring window adds compositor latency, window-occlusion fragility, and unnecessary GPU/CPU copies. Mobile Game Streamer Toolkit instead ingests Android `scrcpy` sockets and Apple AirPlay 2 H.264/PCM streams natively inside OBS Studio (`OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO`) and renders directly on the OBS graphics device.

## Data path

### Android (`obs_scrcpy_source`)

```text
Android device
  -> scrcpy-server (control=false, read-only)
  -> ADB reverse TCP sockets (video + audio)
  -> bounded OBS plugin transport reader + LiveEdgeVideoPolicy
  -> FFmpeg D3D11VA hardware decoder (matched to OBS GPU adapter LUID)
       |
       +-> [Primary: Zero-Copy GPU]
       |     ID3D11VideoProcessorBlt -> double-buffered DXGI keyed-mutex BGRA texture
       |     -> ObsVideoPresenter::render() -> gs_texture_open_shared() -> obs_source_draw()
       |
       +-> [Fallback: CPU / Software Decode]
             NV12 / I420 / P010 / YUV420P10LE -> BGRA dynamic gs_texture_t upload -> obs_source_draw()
  -> obs_source_output_audio() (device PTS anchored to OBS monotonic clock + audio_buffer_ms)
  -> optional throttled localhost raw BGRA bridge (127.0.0.1:8787) -> MLBB Co-Pilot CV
```

### Apple (`obs_airplay_source`)

```text
iPhone / iPad / Mac (Control Center -> Screen Mirroring)
  -> AirPlay 2 / RAOP over 5 GHz Wi-Fi, LAN, or session-only USB Reverse Tethering (192.168.137.1)
  -> Optional per-source Bonjour DNS-SD advertisement (dnssd.dll + deterministic hardware MAC)
  -> embedded AirPlayServer receiver (airplay2dll.dll v1.2.5 native MSVC)
  -> outputH264AccessUnit() (Annex B SPS/PPS caching & IDR prepending)
  -> FFmpeg D3D11VA hardware H.264 decoder (matched to OBS GPU adapter LUID) or software fallback
  -> ObsVideoPresenter (D3D11 zero-copy shared texture OR CPU fallback) -> obs_source_draw()
  -> obs_source_output_audio() (PCM stereo/mono)
```

## Native D3D11 Zero-Copy GPU Texture Pipeline (`0.5.x` / `1.0.0`)

1. **Adapter LUID matching (`src/d3d11-zero-copy.cpp`)**:
   At source creation inside OBS graphics context (`obs_enter_graphics` / `obs_leave_graphics`), `ObsVideoPresenter::initialize_obs_graphics_info()` checks `gs_get_device_type() == GS_DEVICE_DIRECT3D_11` and queries the `DXGI` adapter `LUID` from `gs_get_device_obj()`. FFmpeg's `AV_HWDEVICE_TYPE_D3D11VA` device is created on that exact adapter so `DXGI` shared texture handles open with zero cross-adapter copies.
2. **Double-buffered `ID3D11VideoProcessor` blitter**:
   `D3D11SharedBlitter` blits decoded `NV12` / `P010` hardware texture slices directly on the GPU into a double-buffered `DXGI_FORMAT_B8G8R8A8_UNORM` texture created with `D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX`, honoring exact visible-rect cropping (stripping 16-pixel macroblock padding), BT.709/BT.601 matrices, and Full/Studio range metadata.
3. **OBS graphics-thread import (`src/obs-video-presenter.cpp`)**:
   Inside OBS's `video_render` callback, `ObsVideoPresenter` opens the published `HANDLE` lazily via `gs_texture_open_shared()`, acquires keyed mutex key `0` via `gs_texture_acquire_sync()`, draws directly with `obs_source_draw()`, and releases sync key `0`.
4. **Automatic CPU fallback & sparse CV bridge readback**:
   If OBS runs OpenGL/non-D3D11, `gpu_zero_copy` is unchecked, or a driver refuses `VideoProcessorBlt`, `ObsVideoPresenter` seamlessly falls back to CPU upload. When the optional MLBB Co-Pilot CV bridge is enabled, `av_hwframe_transfer_data()` runs **only** on the throttled bridge frames (1–10 FPS), keeping all other frames 100% zero-copy on the GPU.

## Per-Source AirPlay Interface Binding (`src/airplay-dnssd.cpp`)

When **Network interface** is set to a specific Windows IPv4 adapter (such as Ethernet, 5 GHz Wi-Fi, or the Apple USB NCM tunnel `192.168.137.1`):

- `airplay-runtime.cpp` derives a deterministic locally-administered unicast MAC address from `(receiver_name, raop_port, airplay_port, interface_id)` and passes it to `airplay2dll.dll` via `MIRRORSIM_HARDWARE_ADDRESS` under a scoped environment lock so multiple AirPlay sources never collide on `deviceid`.
- `MIRRORSIM_EXTERNAL_DNSSD=1` suppresses `airplay2dll.dll`'s wildcard `kDNSServiceInterfaceIndexAny` registration, and `AirPlayDnssdAdvertiser` registers `_airplay._tcp` and `_raop._tcp` with RFC 6763 wire-encoded TXT records exclusively on the selected `NET_IFINDEX` via Apple's `dnssd.dll`.

## Session-Only iPhone / iPad USB Reverse Tethering (`src/iphone-tether*`)

- **Read-only discovery**: `IPhoneTetherManager::EnumerateAppleDevices()` enumerates Apple USB composite devices (`VID_05AC`, `PID_1290..12AE` excluding Apple TV) via `CfgMgr32` directly in-process without launching the elevated helper or modifying any driver state.
- **Target pinning**: Selecting a specific iPhone/iPad sends `START <instance_id>` over `\\.\pipe\obs-airplay-tether`, pinning mode-switching and ICS sharing to that exact USB device.
- **Stock Apple driver isolation**: `libusb0` stays `SERVICE_DEMAND_START` and detached from all device nodes whenever tethering is disabled or OBS exits. On stop, OBS exit, or crash, the helper disables ICS, sends `SET_MODE 2`, strips `libusb0` from `UpperFilters`, restores stock Apple `Device Parameters` and `AppleLowerFilter`, re-enables PTP, restarts the device node, and exits.

## Read-Only Capture Policy

- Android `scrcpy-server` is always launched with `control=false` (`--no-control`). No mouse/keyboard input injection is exposed.
- Apple AirPlay is screen/audio capture only; FairPlay/DRM URL playback callbacks are logged as unsupported no-ops.

## Live Telemetry & Settings Schema (`src/stream-telemetry.*`)

Both sources publish a thread-safe `StreamTelemetrySnapshot` (state, device label, active GPU/CPU path, codec, bind interface, resolution, FPS, decode avg/max ms, PTS drift, rendered/suppressed frames, reconnects, decoder resets, and last recovery reason) displayed on demand in OBS source properties, and persist `settings_schema_version = 1` (see [`docs/settings-schema.md`](settings-schema.md)).
