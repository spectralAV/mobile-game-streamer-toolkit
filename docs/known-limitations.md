# Known Limitations

## Platform Support

- **Windows 10 / 11 (x64)** is the primary supported and packaged platform (`OBS Studio 30+ / 32+` 64-bit).
- macOS and Linux CMake scaffolding from `obs-plugintemplate` is present in `cmake/`, but AirPlay runtime loading and iPhone USB Reverse Tethering use Windows-specific APIs (`D3D11VA`, `NetSharingManager` ICS, `CfgMgr32`, `libusb0`).

## Video Pipeline & Hardware Acceleration

- **Native D3D11 Zero-Copy GPU Rendering** requires OBS Studio's default **Direct3D 11** renderer on Windows and a GPU/driver supporting `D3D11VA` + `ID3D11VideoProcessor`. If OBS is configured for OpenGL or a headless/virtual adapter lacks `ID3D11VideoProcessor`, the plugin automatically falls back to CPU texture upload without dropping the stream.
- When the optional **MLBB Co-Pilot CV bridge** is enabled on `scrcpy Device Source`, only the throttled CV frames (1–10 FPS) perform a GPU-to-CPU readback; all other frames stay zero-copy on the GPU.

## Android `scrcpy` Source

- Capture is intentionally **read-only** (no mouse/keyboard control injection inside OBS).
- DRM-protected apps (`FLAG_SECURE` / Widevine L1 video surfaces) render black frames per Android OS security policy.
- Hardware encoder availability varies by SoC (`c2.qti.*`, `c2.google.*`, `c2.mtk.*`, `OMX.*`); leave **Video encoder** on **Auto** unless tuning for a specific device.

## Apple AirPlay & iPhone / iPad USB Reverse Tethering

- Supports **Screen Mirroring** and **device gameplay/system audio**. DRM-protected video URL casting (FairPlay streaming apps) is not supported.
- **iPhone / iPad USB Reverse Tethering** requires:
  - A data-capable USB cable (not a charge-only cable) and an iPhone or iPad running iOS / iPadOS 16+.
  - Unlocking the device screen and tapping **Trust** on first connection.
  - An active PC internet uplink (Ethernet or Wi-Fi) so Windows Internet Connection Sharing (`192.168.137.1`) can assign a DHCP lease to the device's CDC-NCM USB Ethernet interface.
- **Windows ICS sharing**: Windows Internet Connection Sharing shares one active PC uplink to one downstream Apple USB CDC-NCM adapter at a time. When multiple Apple USB devices are connected, select the specific device under **USB Reverse Tethering target device** in **Apple AirPlay Source** properties. Enabling USB Reverse Tethering reconfigures ICS only for the active session and reverts cleanly when tethering stops or OBS exits.
