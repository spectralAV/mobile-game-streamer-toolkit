# Support Guide

When opening a [GitHub Issue](https://github.com/spectralAV/mobile-game-streamer-toolkit/issues/new/choose), include environment details and sanitized diagnostic output so issues can be reproduced quickly.

## What To Include

1. **Plugin version** (e.g., `v1.0.0` installer, portable ZIP, or git commit SHA).
2. **Windows & OBS Studio version** (e.g., Windows 11 24H2, OBS Studio 32.1.2 x64).
3. **GPU model & Diagnostics line** (click **Refresh diagnostics** in source properties and copy the `Diagnostics:` readout, which shows whether `D3D11 Zero-Copy GPU` or CPU fallback is active).
4. **Mobile device & OS version** (e.g., Pixel 10 Pro Android 16, iPhone 15 Pro iOS 18.4, iPad 7th Gen iPadOS 18.7).
5. **Transport mode** (Android USB, Android TCP/IP, AirPlay Wi-Fi, or AirPlay + iPhone / iPad USB Reverse Tethering).

## Collecting Diagnostic Logs

- **OBS Studio Log**: In OBS Studio, open `Help -> Log Files -> View Current Log` and copy lines prefixed with `[obs-scrcpy-source]` or `[obs-airplay-source]`.
- **Installer Prerequisite Log**: `%TEMP%\obs-scrcpy-source-prereqs.log`
- **USB Reverse Tethering Helper Log**: `%APPDATA%\obs-studio\plugin_config\obs-scrcpy-source\tether_helper.log`

Quick PowerShell check for AirPlay services & connected Apple USB devices:

```powershell
Get-Service "Bonjour Service", "Apple Mobile Device Service", "libusb0" -ErrorAction SilentlyContinue |
    Select-Object Name, Status, StartType
& "C:\Program Files\obs-studio\obs-plugins\64bit\obs-airplay-tether-helper.exe" --devices | Out-String
```

Quick Android ADB & `scrcpy` check:

```powershell
& "C:\Program Files\scrcpy\4.1\adb.exe" devices -l
& "C:\Program Files\scrcpy\4.1\scrcpy.exe" --version
```

## Privacy Reminder

Before pasting logs publicly, redact personal device serial numbers, iOS UDIDs, Wi-Fi BSSIDs, and private local file paths if sensitive.
