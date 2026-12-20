# Roadmap To `1.0.0`

All planned milestones through **`v1.0.0`** are complete and shipped.

| Milestone | Focus | Status |
| --- | --- | --- |
| `0.3.x` | Native `scrcpy 4.1` read-only socket source, embedded Apple AirPlay 2 source, zero-config Windows installer with bundled Bonjour & Apple WHQL drivers, and session-only iPhone & iPad USB Reverse Tethering with full revert to stock Apple drivers | **Completed** (`v0.3.3`–`v0.3.9`) |
| `0.4.x` | Multi-iPhone/iPad selector for USB Reverse Tethering, per-source network interface binding for AirPlay (`dnssd.dll` + deterministic hardware MAC), and live in-OBS stream & recovery telemetry | **Completed** (`v1.0.0`) |
| `0.5.x` | Native zero-copy GPU texture path (`D3D11VA` + `ID3D11VideoProcessor` keyed-mutex shared texture import into OBS `gs_texture_t`) for both `scrcpy` and `AirPlay` with seamless CPU fallback | **Completed** (`v1.0.0`) |
| `0.8.x` | Authenticode SHA-256 + RFC 3161 signing pipeline (`scripts/sign-artifacts.ps1` + CI integration), versioned helper executable metadata, and automated end-to-end D3D11 / loopback / AirPlay replay / protocol / locale integration tests in CI | **Completed** (`v1.0.0`) |
| `1.0.0` | Stable production release with finalized backward-compatible settings schema (`v1`), 10-language locale pack, multi-language installer wizard, changelog, and clean-machine Windows 10 & Windows 11 QA matrix | **Released (`v1.0.0`)** |
