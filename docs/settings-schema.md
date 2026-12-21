# Plugin Settings Schema (`v1.0.0`)

Starting with **v1.0.0**, Mobile Game Streamer Toolkit (`obs-scrcpy-source`) persists a stable, versioned settings schema (`settings_schema_version = 1`) for both OBS sources. Existing scene collections saved by `0.3.x` releases upgrade automatically on load with zero breaking renames.

## Compatibility Contract (`1.x`)

- Existing setting keys and value formats will not be removed or renamed across `1.x` releases.
- New optional fields introduced in future `1.x` minor releases will always carry safe defaults when absent from older scene JSON files.
- Invalid numeric values (e.g., ports outside `1..65535`, `max_size` in `1..63`, or out-of-range FPS/buffer values) are clamped or reverted to safe defaults at load time.

---

## 1. Android Source (`obs_scrcpy_source`)

| Key | Type | Default | Valid Values / Range | Description |
| --- | --- | --- | --- | --- |
| `settings_schema_version` | `int` | `1` | `1` | Settings schema revision persisted by `v1.0.0+`. |
| `scrcpy_path` | `string` | `C:\Program Files\scrcpy\4.1\scrcpy.exe` | File path | Path to `scrcpy.exe`; `adb.exe` and `scrcpy-server` are resolved from its parent directory. |
| `serial` | `string` | `""` | ADB serial or `""` | Target Android device serial. Empty uses automatic USB device selection. |
| `connection_mode` | `string` | `"usb"` | `"usb"`, `"tcpip"` | Transport mode (`adb` USB cable or wireless TCP/IP). |
| `tcpip_address` | `string` | `""` | `host:port` | Android TCP/IP endpoint when `connection_mode` is `"tcpip"`. |
| `video_codec` | `string` | `"h264"` | `"h264"`, `"h265"`, `"av1"`, `"vp8"`, `"vp9"` | Device-side MediaCodec video codec. |
| `video_encoder` | `string` | `""` | Encoder name or `""` | Explicit Android encoder from `scrcpy --list-encoders`; empty uses device default. |
| `video_bit_rate` | `string` | `"8M"` | Bitrate (`e.g. 8M, 16M, 20000000`) | Target video bitrate passed to `scrcpy-server`. |
| `max_size` | `int` | `0` | `0` or `64..8192` | Maximum video width/height (`0` = native device resolution). |
| `max_fps` | `int` | `60` | `0..240` | Maximum capture frame rate (`0` = uncapped). |
| `video_codec_options` | `string` | `""` | Comma-separated `key:type=value` | Optional Android `MediaFormat` video encoder overrides. |
| `encoder_refresh_minutes` | `int` | `0` | `0..60` | Optional periodic device encoder recycle interval in minutes (`0` = disabled). |
| `orientation_mode` | `string` | `"fit_landscape"` | `"fit_landscape"`, `"fit_portrait"`, `"native"` | Controls how portrait/landscape rotations frame inside OBS (`"fit_landscape"` centers vertical screens inside the landscape bounding box with transparent margins; `"fit_portrait"` fits inside portrait 9:16; `"native"` resizes the OBS source dynamically). |
| `gpu_zero_copy` | `bool` | `true` | `true` / `false` | Enables LUID-matched `D3D11VA` + `ID3D11VideoProcessor` keyed-mutex shared texture import into OBS (`gs_texture_open_shared`). Automatically falls back to CPU upload if unavailable. |
| `show_disconnected_frame` | `bool` | `true` | `true` / `false` | Renders a clean aspect-aware `"Device disconnected"` frame while waiting for connection/reconnect. |
| `audio_codec` | `string` | `"opus"` | `"opus"`, `"aac"`, `"flac"`, `"raw"` | Device-side audio codec. |
| `audio_encoder` | `string` | `""` | Encoder name or `""` | Explicit Android audio encoder; empty uses device default. |
| `audio_bit_rate` | `string` | `"128K"` | Bitrate (`e.g. 128K, 256K`) | Target audio bitrate. |
| `audio_buffer_ms` | `int` | `0` | `0..100` | Intentional audio delay in milliseconds applied to OBS audio timestamps. |
| `audio_source` | `string` | `"output"` | `"output"`, `"playback"`, `"mic"`, `"mic-unprocessed"`, `"mic-camcorder"`, `"mic-voice-recognition"`, `"mic-voice-communication"` | Android audio capture source passed to `scrcpy-server`. |
| `audio_codec_options` | `string` | `""` | Comma-separated `key:type=value` | Optional Android `MediaFormat` audio encoder overrides. |
| `cv_bridge_enabled` | `bool` | `false` | `true` / `false` | Publishes throttled raw BGRA frames to `http://127.0.0.1:8787/api/capture/obs/frame.raw` for MLBB Co-Pilot. |
| `cv_bridge_fps` | `int` | `5` | `1..10` | Maximum frame publication rate for the CV bridge. |
| `cv_bridge_max_width` | `int` | `0` | `0` or `320..4096` | Optional downscale width for CV bridge frames (`0` = native width). |

---

## 2. Apple AirPlay Source (`obs_airplay_source`)

| Key | Type | Default | Valid Values / Range | Description |
| --- | --- | --- | --- | --- |
| `settings_schema_version` | `int` | `1` | `1` | Settings schema revision persisted by `v1.0.0+`. |
| `airplay_enabled` | `bool` | `false` | `true` / `false` | Enables or stops the embedded AirPlay 2 receiver. |
| `airplay_usb_tether_enabled` | `bool` | `false` | `true` / `false` | Activates session-only iPhone/iPad CDC-NCM USB Reverse Tethering while enabled. Automatically reverts to 100% stock Apple USB drivers when unchecked or when OBS exits. |
| `airplay_usb_tether_device` | `string` | `""` | Windows USB instance ID or `""` | Pins USB Reverse Tethering to a specific connected iPhone or iPad (`""` = auto-select first connected Apple USB device). |
| `airplay_receiver_name` | `string` | `"OBS AirPlay"` | Non-empty string (<= 63 chars) | Bonjour receiver name displayed in Apple Control Center -> Screen Mirroring. |
| `airplay_network_interface` | `string` | `""` | Adapter GUID, friendly name, IPv4, or `""` | Optional per-source network adapter binding for Bonjour `_airplay._tcp` / `_raop._tcp` advertisement (`""` = all active interfaces). |
| `airplay_resolution` | `string` | `"1440p"` | `"1080p"`, `"1440p"`, `"4k"`, `"portrait_2k"`, `"portrait_4k"` | Advertised AirPlay display resolution preset (`1920x1080`, `2560x1440`, `3840x2160`, `1440x2560`, `2160x3840`). Legacy `"2160p"` normalizes to `"4k"`. |
| `airplay_gpu_zero_copy` | `bool` | `true` | `true` / `false` | Enables `D3D11VA` hardware H.264/HEVC (H.265) decode + zero-copy D3D11 shared texture rendering into OBS, with seamless software/CPU fallback. |
| `show_disconnected_frame` | `bool` | `true` | `true` / `false` | Renders a clean placeholder frame while waiting for Screen Mirroring to start. |
| `airplay_dll_path` | `string` | `""` | File path or `""` | Optional override path to `airplay2dll.dll` (`""` resolves the bundled DLL beside the plugin). |
| `airplay_raop_port` | `int` | `5000` | `1..65535` | TCP/UDP RAOP audio port (set unique values when running multiple AirPlay sources concurrently). |
| `airplay_port` | `int` | `7000` | `1..65535` | TCP AirPlay mirroring port (set unique values when running multiple AirPlay sources concurrently). |
