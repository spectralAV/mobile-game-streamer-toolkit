# Release `1.0.0` QA Matrix & Code-Signing Guide

This document defines the release verification matrix for **Mobile Game Streamer Toolkit (`obs-scrcpy-source`) v1.0.0** across Windows 10 and Windows 11 (x64), along with the production Authenticode signing procedure.

## 1. Automated CI & Local Verification Suite (CTest)

Every commit and release tag runs all **11** C++ test suites plus PowerShell syntax and CLI metadata checks on `windows-latest`:

| # | Test Target | Scope |
| --- | --- | --- |
| 1 | `scrcpy-command-test` | `scrcpy` 4.0 / 4.1 command & MediaFormat option normalization |
| 2 | `scrcpy-disconnected-frame-test` | Aspect-aware disconnected placeholder BGRA generation |
| 3 | `scrcpy-low-latency-test` | Live-edge PTS drift, backlog catch-up, clock rebase, reconnect backoff, 3s first-frame watchdog |
| 4 | `airplay-video-format-test` | FFmpeg pixel format & full-range color space mapping |
| 5 | `airplay-log-filter-test` | Noisy upstream AirPlay log throttling & filtering |
| 6 | `airplay-h264-test` | Annex B NAL scanning, SPS/PPS parameter extraction & IDR prepending |
| 7 | `d3d11-zero-copy-test` | Real FFmpeg D3D11VA device creation, `ID3D11VideoProcessor` NV12->BGRA keyed-mutex shared blit, cross-device `OpenSharedResource` pixel verification, double-buffer slot swap, and orientation resize |
| 8 | `scrcpy-loopback-integration-test` | End-to-end localhost TCP loopback server speaking scrcpy 4.1 framing with live FFmpeg H.264/PCM decode and in-place `320x240 -> 240x320` orientation switching |
| 9 | `airplay-replay-integration-test` | End-to-end AirPlay H.264 stream replay, corruption flush recovery, deterministic AirPlay MAC derivation, and RFC 6763 DNS-SD TXT wire encoding |
| 10 | `tether-protocol-and-schema-test` | Apple USB VID/PID classification (`iPhone` vs `iPad`), JSON path escaping roundtrip, read-only device enumeration, and v1.0.0 schema telemetry formatting |
| 11 | `locale-completeness-test` | 100% key parity & UTF-8 validation across all 10 locales (`en-US`, `lt-LT`, `es-ES`, `pt-BR`, `id-ID`, `de-DE`, `fr-FR`, `ja-JP`, `ko-KR`, `zh-CN`) and verification of every C++ `obs_module_text(...)` key |

Run locally:

```powershell
.\scripts\configure-build.ps1 -Build -Configuration RelWithDebInfo
ctest --test-dir build -C RelWithDebInfo --output-on-failure
```

---

## 2. Clean-Machine OS & Hardware QA Matrix

| Scenario | Windows 10 22H2 (x64) + OBS 30/32 | Windows 11 23H2 / 24H2 (x64) + OBS 32.1+ | Pass Criteria |
| --- | --- | --- | --- |
| **Fresh Full Installer** | Inno Setup `.exe` (Admin) | Inno Setup `.exe` (Admin) | Detects OBS dir, installs plugin + FFmpeg + `scrcpy 4.1` + Bonjour + AMDS + WHQL drivers + Firewall rules; `obs-scrcpy-source.dll` & `obs-airplay-tether-helper.exe` show version `1.0.0.0`. |
| **Portable ZIP Install** | Portable OBS extraction | Portable OBS extraction | Both sources load cleanly; `redist\setup-prerequisites.ps1` configures Bonjour/drivers/firewall idempotently. |
| **Upgrade from `0.3.x`** | Existing `0.3.9` scene collection | Existing `0.3.9` scene collection | Existing scrcpy & AirPlay sources keep settings intact, upgrade smoothly to `gpu_zero_copy = true`, and clean up obsolete legacy DLLs. |
| **Android USB (`scrcpy`)** | H.264 / H.265 / AV1 @ 60–120 FPS | H.264 / H.265 / AV1 @ 60–120 FPS | Diagnostics reports `D3D11 Zero-Copy (...)`, audio sync stays locked (`0 ms` buffer), live portrait/landscape rotation recovers in place without crash. |
| **Android Disconnect & Reconnect** | Cable unplug / replug | Cable unplug / replug | Shows disconnected frame on unplug and automatically reconnects when replugged. |
| **Apple AirPlay (5 GHz Wi-Fi)** | iPhone / iPad / Mac Control Center | iPhone / iPad / Mac Control Center | `OBS AirPlay` visible in Screen Mirroring, streams video + gameplay audio via `D3D11VA + Zero-Copy GPU` (or automatic CPU fallback). |
| **AirPlay Interface Binding** | Multi-NIC PC (Ethernet + Wi-Fi) | Multi-NIC PC (Ethernet + Wi-Fi + USB NCM) | Selecting a specific adapter advertises `_airplay._tcp` / `_raop._tcp` only on that adapter with deterministic unique hardware MAC. |
| **Multi-Device iPhone/iPad USB Reverse Tethering** | 1–2 Apple devices attached | 1–2 Apple devices attached | Dropdown lists connected devices read-only without launching helper; selecting target pins CDC-NCM switch & ICS to that device; status reaches `Active`. |
| **Stock Apple Driver Isolation (Critical)** | Uncheck tether / close OBS / kill OBS | Uncheck tether / close OBS / kill OBS | `libusb0` stays `DEMAND_START` / detached from `UpperFilters`; iPhone/iPad immediately works with Windows Photos, File Explorer, iTunes, and Apple Devices. |
| **Localization** | Switch OBS language across 10 locales | Switch OBS language across 10 locales | All property labels, buttons, help blocks, and installer wizard display cleanly with zero untranslated keys. |
| **Clean Uninstall** | Settings -> Installed apps | Settings -> Installed apps | Stops/removes `OBS-AirPlay-Tether-Helper` task, reverts tether state if active, removes firewall rule group and plugin binaries cleanly. |

---

## 3. Production Authenticode Code-Signing Workflow

The release packager supports SHA-256 Authenticode signing with RFC 3161 trusted timestamps via [`scripts/sign-artifacts.ps1`](../scripts/sign-artifacts.ps1).

### Local Release Signing (PFX or EV Hardware Token)

Sign all staged binaries (`obs-scrcpy-source.dll`, `obs-airplay-tether-helper.exe`, `setup-prerequisites.ps1`) and the final Inno Setup installer in one command:

```powershell
# Using a PFX certificate file
.\scripts\build-installer.ps1 -Build -Sign -CertificatePath C:\certs\spectralav-codesign.pfx -CertificatePassword $env:CODESIGN_PFX_PASSWORD

# Using a certificate thumbprint in Windows Certificate Store (e.g., EV USB token / HSM)
.\scripts\build-installer.ps1 -Build -Sign -CertificateThumbprint "0123456789ABCDEF0123456789ABCDEF01234567"
```

### GitHub Actions Release Signing

Configure the following encrypted repository secrets in GitHub (`Settings -> Secrets and variables -> Actions`):

- `CODESIGN_PFX_BASE64`: Base64-encoded `.pfx` code-signing certificate.
- `CODESIGN_PFX_PASSWORD`: Password protecting the `.pfx` certificate.

When configured, `.github/workflows/release-package.yml` automatically signs `obs-scrcpy-source.dll`, `obs-airplay-tether-helper.exe`, and `installer/setup-prerequisites.ps1`, verifies the Authenticode chain via `signtool verify /pa`, and wipes the temporary certificate file in a `finally` block. When those secrets are absent, unsigned release artifacts are produced cleanly without ever falling back to untrusted local test certificates.
