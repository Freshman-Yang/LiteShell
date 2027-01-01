<div align="center">

<img src="resources/icons/app.png" alt="LiteShell" width="100" height="100" />

<h1>LiteShell</h1>

<p>A custom native shell replacement for Windows 11.</p>

<p><strong>A lighter, smoother Windows experience</strong></p>

<p>
  <img src="https://img.shields.io/badge/C%2B%2B20-00599C?style=flat-square&logo=cplusplus&logoColor=white" alt="C++20" />
  <img src="https://img.shields.io/badge/Win32%20%2F%20WinRT-0078D4?style=flat-square" alt="Win32 / WinRT" />
  <img src="https://img.shields.io/badge/Direct2D%20%2F%20D3D11%20%2F%20DComp-0284C7?style=flat-square" alt="Direct2D / D3D11 / DirectComposition" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--3.0-14B8A6?style=flat-square" alt="GPL-3.0 License" /></a>
</p>

<p>
  <strong>English</strong> &nbsp;|&nbsp; <a href="README_zh.md">简体中文</a>
</p>

</div>

- **Shell Replacement**: Directly replaces `explorer.exe` with a unified desktop, taskbar, Start menu, file manager, Quick Settings, calendar/notifications, and virtual desktops.
- **Platform**: Windows 11 24H2 or later (Client, Build 26100+; 26H2 recommended), with native x64 and ARM64 builds.
- **Native Stack**: Built in C++20 with Direct2D / D3D11 / DirectComposition and zero external runtime dependencies—no WebView2, Electron, .NET, or VC++ Redistributable required.
- **Memory Footprint**: ~**30–50 MB** private working set after login; loads modules on demand and trims lower as Windows reclaims idle memory.
- **Built-in Tools**: Quick launcher, clipboard history, region snipping, screen recording, and text extractor.
- **Resilience & Reversibility**: Built-in Watchdog crash recovery, TOML configuration, one-hotkey fallback to `explorer.exe`, and clean uninstallation.

<p align="center">
  <img src="resources/screenshots/start_menu.png" alt="LiteShell Start Menu and Taskbar (Light Mode)" width="100%" />
</p>

<p align="center">
  <img src="resources/screenshots/this_pc.png" alt="LiteShell File Manager (This PC) and Half-Height Taskbar (Light Mode)" width="100%" />
</p>

<p align="center">
  <img src="resources/screenshots/dark_mode.png" alt="LiteShell Dark Mode: File Manager, Quick Settings, and Full Taskbar" width="100%" />
</p>

## Shortcuts

| Shortcut | Action |
| --- | --- |
| `Win` | Toggle Start Menu |
| `Win + S` / `Win + Q` | Toggle Quick Search / Launcher |
| `Win + V` | Toggle Clipboard History |
| `Win + E` | Open File Manager |
| `Win + A` | Toggle Quick Settings |
| `Win + N` | Toggle Calendar & Clock |
| `Win + X` | Open Quick Link Menu (WinX) |
| `Win + R` | Open Run Dialog |
| `Win + I` | Open Settings |
| `Win + P` / `Win + K` | Open Project / Cast in Quick Settings |
| `Win + Shift + S` / `PrintScreen` / `Win + PrtSc` | Screen Snip / Instant Fullscreen Screenshot & Save |
| `Win + Shift + R` | Screen Recording |
| `Win + Shift + T` | OCR Text Extractor |
| `Win + D` | Toggle Show Desktop |
| `Win + M` / `Win + Shift + M` | Minimize All / Restore All Windows |
| `Win + Home` | Minimize Other Windows |
| `Alt + Tab` | Switch Windows (`+Shift` reverse, `+Ctrl` keep open) |
| `Win + Tab` | Toggle Task View (Virtual Desktops) |
| `Win + Ctrl + ←` / `→` | Switch Virtual Desktop |
| `Win + Ctrl + D` / `F4` | Create / Close Virtual Desktop |
| `Win + ←` / `→` / `↑` / `↓` | Snap Window / Maximize / Minimize |
| `Win + Shift + ←` / `→` | Move Window to Adjacent Monitor |
| `Win + 1`–`9`, `0` | Focus / Launch Taskbar Slot 1–10 (`+Shift` new instance, `+Ctrl` cycle, `+Alt` menu) |
| `Ctrl + Alt + Shift + R` | Force Restart `LiteShell.Host.exe` |
| `Ctrl + Alt + Shift + E` | Exit LiteShell & Restore `explorer.exe` |

See `%APPDATA%\LiteShell\config\hotkeys.toml` for the full default shortcut list and customization.

## Installation

**Requirements**: Windows 11 24H2 or later (Build 26100+, 26H2 recommended; x64 / ARM64).

1. Download `LiteShell-win-x64.zip` or `LiteShell-win-arm64.zip` from [Releases](https://github.com/Freshman-Yang/LiteShell/releases).
2. Extract the entire archive to a regular folder.
3. Run the deployment script in PowerShell and confirm to continue (switching from Explorer for the first time requires signing out and back in; save your work first):

```powershell
powershell -ExecutionPolicy Bypass -File .\Deploy.ps1
```

## Restore & Uninstall

- **Quick exit to Explorer**: Press `Ctrl + Alt + Shift + E`.
- **Full uninstall**: Run the installed uninstall script (reverts registry/policy changes, removes the local UIAccess certificate, and restores `explorer.exe`):

```powershell
powershell -ExecutionPolicy Bypass -File "C:\Program Files\LiteShell\Uninstall.ps1"
```

Add `-KeepUserConfig` to preserve configuration files under `%APPDATA%\LiteShell`.

## Known Limitations

- Replacing `explorer.exe` disables Windows components that depend on the Explorer shell host, including **Windows Settings**, the **Windows Security (Defender) UI**, **Microsoft Store**, and **some UWP apps**; common Settings and Defender options are taken over by **LiteShell's Settings panel**.
- External apps attempting to open Windows Settings (`ms-settings:` URIs) will trigger a native Windows error dialog. For security and to avoid antivirus false positives, LiteShell does not hijack the `ms-settings:` protocol; to change uncovered system settings (such as the **default browser**), press `Ctrl + Alt + Shift + E` to switch back to Windows Explorer.
- Because Windows 11's **WGC full-screen capture** depends on `explorer.exe`, third-party apps cannot capture or share an entire display via WGC. Switch screen recorders (such as OBS) to **DXGI**; when sharing your screen in browsers (such as Chrome or Edge), choose a **window** or **tab** instead.
- Built-in **Windows 11 Microsoft IME** (Simplified Chinese Pinyin/Wubi) automatically falls back to **Windows 10 compatibility mode** while LiteShell is active, and is restored upon clean exit or uninstallation.
- Deployment (`Deploy.ps1`) generates and installs a per-machine self-signed code-signing certificate locally (no shared private key) solely for the minimal `LiteShell.UIAccess.exe` helper—while `LiteShell.Host.exe` runs at standard Medium integrity—and disables `AutoRestartShell`. All changes are reverted by `Uninstall.ps1`.

## Build from Source

Requires Visual Studio 2022+ (with C++ build tools), CMake 3.24+, and Ninja:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\Build-Package.ps1
```

Build outputs and ZIP packages are written to `out\packages\`.

## Disclaimer

This software is primarily developed and verified on Windows 11 26H2. While Windows 11 24H2+ (Build 26100+) is supported, full compatibility on earlier releases is not guaranteed. It is provided "as is", without warranty of any kind. Replacing the Windows shell modifies system configuration and registry settings; use at your own risk.

## License

Copyright (c) 2026 Freshman-Yang.

Licensed under the [GNU General Public License v3.0](LICENSE) (`GPL-3.0`). For closed-source or commercial licensing inquiries, please contact the author via [GitHub](https://github.com/Freshman-Yang). See [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) for third-party open-source attributions.
