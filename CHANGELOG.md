# Changelog

All notable changes to **Mobile Game Streamer Toolkit (`obs-scrcpy-source`)** are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.0.1] - 2026-12-21

### Fixed
- **Critical iPhone / iPad USB Reverse Tethering Fixes**:
  - **Session-only `usbccgp.sys` CDC Union Enumerator**: Added dynamic session-only `EnumeratorClass` (`02 00 00`), `EnumeratorFlag` (`1`), and `CdcFlags` (`0x00010001`) configuration in the Apple composite device's Driver Software Key (`Control\Class\<Driver>`) during active reverse tethering (matching Microsoft inbox `wmbclass_wmc_union.inf`) so Windows groups Config 5's `MI_04` (Control) + `MI_05` (Data) interfaces via CDC Union descriptors into `CDC_0D&MI_04` (`UsbNcm Host Device`) instead of splitting them into orphaned interfaces with Code 10 (`STATUS_DEVICE_FEATURE_NOT_SUPPORTED`). All three values are automatically deleted on `StopShare()` / OBS exit alongside `libusb0` detachment so Apple drivers return to 100% stock defaults.
  - **Removed destructive composite restart during Config 5 enumeration**: Removed the 4-second `RestartDeviceNode()` call in `MonitorLoop()` and guarded `PerformModeSwitch()` with a USB `GET_CONFIGURATION` + `CDC_0D` union check so active Config 5 enumeration and first-time `usbncm.inf` binding are never aborted or reverted back to Config 3 (`nCfg=4`).
  - **Config index & `MI_04` adapter selection**: Fixed `PerformModeSwitch()` scanning with `bNumConfigurations >= 5` via `SelectAppleNcmConfigIndex()` so stock 4-config Personal Hotspot interfaces never downgrade `OriginalConfigurationValue` from `4` to `2`, and prioritized `MI_04` Reverse Tethering over `MI_02` Personal Hotspot in `FindNcmAdapter()` via `ComputeAppleNcmAdapterScore()`.
- **Installer Upgrade File Lock Fix**: Added `adb.exe` process cleanup in `installer/obs-scrcpy-source.iss` (`PrepareToInstall`) so upgrading over an existing installation no longer fails with `DeleteFile failed; code 5` on `C:\Program Files\scrcpy\4.1\adb.exe`.
- Added unit regression coverage for `SelectAppleNcmConfigIndex()`, `BuildDriverSoftwareClassKeyPath()`, and `ComputeAppleNcmAdapterScore()` in `tests/tether-protocol-and-schema-test.cpp`.

## [1.0.0] - 2026-12-20

First stable production release delivering every milestone from the `1.0.0` roadmap (`0.4.x`, `0.5.x`, `0.8.x`, and `1.0.0`).

### Added
- **Native D3D11 Zero-Copy GPU Texture Pipeline (`0.5.x`)**:
  - Added adapter-LUID-matched FFmpeg `D3D11VA` device creation (`src/d3d11-zero-copy.cpp`) and double-buffered `ID3D11VideoProcessor` GPU blitting to `DXGI` keyed-mutex shared `BGRA` textures.
  - Added unified `ObsVideoPresenter` (`src/obs-video-presenter.cpp`) importing shared textures directly into OBS Studio graphics via `gs_texture_open_shared()` + `gs_texture_acquire_sync()` / `gs_texture_release_sync()` + `obs_source_draw()`, eliminating per-frame CPU/PCIe copies at 1440p60 / 4K60 on both **scrcpy Device Source** and **Apple AirPlay Source**.
  - Added hardware `D3D11VA` H.264 decoding with automatic CPU fallback to **Apple AirPlay Source**.
  - Kept sparse CPU readback only on throttled frames when the optional MLBB Co-Pilot CV bridge is enabled.
  - Exposed **"Use D3D11 GPU zero-copy texture path"** toggles in both sources (default enabled, with seamless automatic fallback to CPU upload if unsupported).
- **Multi-Device USB Reverse Tethering Selector (`0.4.x`)**:
  - Added read-only Apple USB composite device enumeration (`IPhoneTetherManager::EnumerateAppleDevices()`, `obs-airplay-tether-helper.exe --devices`, named-pipe `DEVICES` and `START <instance_id>` commands) so multiple connected iPhones/iPads can be targeted explicitly without launching the helper or modifying drivers while idle.
  - Added **USB Reverse Tethering target device** dropdown and **Refresh USB devices & status** button in **Apple AirPlay Source** properties.
- **Per-Source AirPlay Network Interface Binding (`0.4.x`)**:
  - Added `src/airplay-dnssd.cpp` enumerating active IPv4 Windows adapters (including Apple USB NCM adapters), generating deterministic per-source locally-administered unicast AirPlay MACs (`MIRRORSIM_HARDWARE_ADDRESS`), and advertising `_airplay._tcp` and `_raop._tcp` on the selected interface via Apple Bonjour (`dnssd.dll` `DNSServiceRegister`) using `MIRRORSIM_EXTERNAL_DNSSD`.
  - Added **Network interface (Bonjour advertisement)** dropdown and **Refresh network interfaces** button in **Apple AirPlay Source** properties.
- **In-OBS Live Stream & Recovery Telemetry (`0.4.x`)**:
  - Added `StreamTelemetrySnapshot` (`src/stream-telemetry.cpp`) and live **Diagnostics** readout + **Refresh diagnostics** button in both sources showing active state, video pipeline path (e.g., `D3D11 Zero-Copy GPU` vs `CPU`), codec, resolution, measured FPS, average/max decode latency, PTS drift, reconnect/decoder-reset counts, and last recovery reason.
  - Surfaced USB Reverse Tethering mode-switch attempt and recovery counters in USB status diagnostics.
- **Authenticode Code-Signing Pipeline & Helper Version Metadata (`0.8.x`)**:
  - Added `scripts/sign-artifacts.ps1` supporting SHA-256 Authenticode signing with RFC 3161 trusted timestamping via PFX file, CI base64 secret (`CODESIGN_PFX_BASE64`), Windows certificate store thumbprint/subject (EV token / HSM), or explicit `-CreateDevCert` local QA mode.
  - Integrated optional signing into `scripts/build-installer.ps1` (`-Sign`) and `.github/workflows/release-package.yml`.
  - Embedded Windows `VERSIONINFO` (`1.0.0.0`) resource metadata into `obs-airplay-tether-helper.exe` (`cmake/windows/resources/helper-resource.rc.in`).
- **Automated End-to-End Integration Test Suite (`0.8.x`)**:
  - Added `d3d11-zero-copy-test`: cross-device keyed-mutex `ID3D11VideoProcessor` NV12->BGRA pixel accuracy, double-buffer slot flip, and orientation resize test.
  - Added `scrcpy-loopback-integration-test`: localhost TCP loopback server speaking scrcpy 4.1 framing with live FFmpeg H.264/PCM decode and in-place `320x240 -> 240x320` orientation switching.
  - Added `airplay-replay-integration-test`: Annex B H.264 SPS/PPS extraction, corruption flush recovery, deterministic AirPlay MAC generation, and RFC 6763 DNS-SD TXT wire encoding test.
  - Added `tether-protocol-and-schema-test`: Apple USB VID/PID classification, JSON path escaping roundtrip, read-only enumeration smoke test, and telemetry formatting.
  - Added `locale-completeness-test`: verifies 100% key parity across all 10 locales and validates every `obs_module_text(...)` key referenced in C++ source files.
- **Finalized Settings Schema, 10-Language Locales & QA Matrix (`1.0.0`)**:
  - Finalized backward-compatible `settings_schema_version = 1` documented in [`docs/settings-schema.md`](docs/settings-schema.md).
  - Shipped complete 10-language OBS plugin locale pack (`en-US`, `lt-LT`, `es-ES`, `pt-BR`, `id-ID`, `de-DE`, `fr-FR`, `ja-JP`, `ko-KR`, `zh-CN`) and multi-language Inno Setup installer wizard.
  - Published clean-machine Windows 10 & Windows 11 QA verification matrix in [`docs/qa-matrix-1.0.md`](docs/qa-matrix-1.0.md).

### Changed
- Converted both `obs_scrcpy_source` and `obs_airplay_source` to direct GPU `OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO` sources with `video_render` callbacks while preserving 100% compatibility with existing OBS scenes, filters, and `0.3.x` saved settings.
- Anchored `scrcpy` audio timestamps directly to OBS monotonic clock (`os_gettime_ns()`) relative to the active video device PTS baseline so `audio_buffer_ms` applies cleanly without async-video frame buffering.

## [0.3.9] - 2026-12-20

### Fixed
- Fixed iPad USB Reverse Tethering `Event ID 225` (`AppleMobileDeviceService.exe` holding `MI_01` handle open during composite device restart) by temporarily cycling `Apple Mobile Device Service` during CDC-NCM transition and restoring it automatically.
- Fixed PowerShell variable name collision (`$Action`) in `installer/setup-prerequisites.ps1`.

## [0.3.8] - 2026-12-20

### Added
- Extended USB Reverse Tethering VID/PID support to iPad (`0x1290..0x12AE`, excluding Apple TV) and updated setup documentation for both Android USB Debugging and Apple Control Center Screen Mirroring.

## [0.3.7] - 2026-12-19

### Added
- Standardized repository layout, Apache License 2.0, `NOTICE`, `SECURITY.md`, `CONTRIBUTING.md`, issue templates, and GitHub Actions CI + Release/GHCR workflows.

## [0.3.6] - 2026-12-18

### Fixed
- Enforced strict session-only `libusb0` filter lifecycle (`SERVICE_DEMAND_START`) so Apple USB drivers remain 100% stock whenever OBS USB Reverse Tethering is unchecked or OBS is closed.

## [0.3.3] - 2026-12-16

### Added
- Initial public Windows installer and portable ZIP releases bundling `obs-scrcpy-source.dll`, `scrcpy 4.1`, FFmpeg 8.0.1 `D3D11VA`, `airplay2dll.dll`, Bonjour, Apple Mobile Device Support, and Windows Firewall rules.
