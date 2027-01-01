<div align="center">

<img src="resources/icons/app.png" alt="LiteShell" width="100" height="100" />

<h1>LiteShell</h1>

<p>Windows 11 自定义原生系统 Shell 替代方案。</p>

<p><strong>更轻量、更流畅的 Windows 体验</strong></p>

<p>
  <img src="https://img.shields.io/badge/C%2B%2B20-00599C?style=flat-square&logo=cplusplus&logoColor=white" alt="C++20" />
  <img src="https://img.shields.io/badge/Win32%20%2F%20WinRT-0078D4?style=flat-square" alt="Win32 / WinRT" />
  <img src="https://img.shields.io/badge/Direct2D%20%2F%20D3D11%20%2F%20DComp-0284C7?style=flat-square" alt="Direct2D / D3D11 / DirectComposition" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--3.0-14B8A6?style=flat-square" alt="GPL-3.0 License" /></a>
</p>

<p>
  <a href="README.md">English</a> &nbsp;|&nbsp; <strong>简体中文</strong>
</p>

</div>

- **运行方式**：原生替代 `explorer.exe`，一站式接管桌面、任务栏、开始菜单、文件管理器、快捷控制面板、日历通知与虚拟桌面。
- **运行环境**：Windows 11 24H2 及以上客户端版（Build 26100+，推荐 26H2），原生支持 x64 与 ARM64。
- **技术架构**：C++20 原生实现（Direct2D / D3D11 / DirectComposition），零外部运行时依赖，无需 WebView2、Electron、.NET 或 VC++ 运行库。
- **内存占用**：开机登录后基础常驻约 **30–50 MB**（专用工作集）；按需加载功能模块，空闲时随系统回收进一步降低。
- **内置工具**：集成快捷启动器、剪贴板历史、区域截图、屏幕录制与文字提取工具。
- **守护回退**：内置 Watchdog 崩溃自启守护，支持 TOML 配置自定义、热键一键恢复 `explorer.exe` 及完整卸载。

<p align="center">
  <img src="resources/screenshots/start_menu.png" alt="LiteShell 开始菜单与完整任务栏（浅色模式）" width="100%" />
</p>

<p align="center">
  <img src="resources/screenshots/this_pc.png" alt="LiteShell 文件管理器（此电脑）与半高任务栏（浅色模式）" width="100%" />
</p>

<p align="center">
  <img src="resources/screenshots/dark_mode.png" alt="LiteShell 深色模式：文件管理器、快捷控制面板与完整任务栏" width="100%" />
</p>

## 快捷键

| 快捷键 | 功能 |
| --- | --- |
| `Win` | 切换开始菜单 |
| `Win + S` / `Win + Q` | 切换快捷搜索 / 启动器 |
| `Win + V` | 切换剪贴板历史 |
| `Win + E` | 打开文件管理器 |
| `Win + A` | 切换快捷控制面板 |
| `Win + N` | 切换日历与时钟面板 |
| `Win + X` | 打开开始按钮快捷菜单（WinX） |
| `Win + R` | 打开运行对话框 |
| `Win + I` | 打开设置面板 |
| `Win + P` / `Win + K` | 打开快捷控制面板中的投影 / 投放页面 |
| `Win + Shift + S` / `PrintScreen` / `Win + PrtSc` | 区域截图 / 静默全屏截图并保存 |
| `Win + Shift + R` | 屏幕录制 |
| `Win + Shift + T` | OCR 文本提取 |
| `Win + D` | 显示 / 还原桌面 |
| `Win + M` / `Win + Shift + M` | 最小化 / 还原所有窗口 |
| `Win + Home` | 最小化除当前窗口外的其他窗口 |
| `Alt + Tab` | 切换窗口（`+Shift` 反向，`+Ctrl` 保持开启） |
| `Win + Tab` | 打开 / 关闭任务视图（虚拟桌面） |
| `Win + Ctrl + ←` / `→` | 切换上 / 下一个虚拟桌面 |
| `Win + Ctrl + D` / `F4` | 新建 / 关闭当前虚拟桌面 |
| `Win + ←` / `→` / `↑` / `↓` | 窗口贴靠 / 最大化 / 最小化 |
| `Win + Shift + ←` / `→` | 将当前窗口移至相邻显示器 |
| `Win + 1`–`9`, `0` | 切换或启动任务栏第 1–10 槽位（`+Shift` 新实例，`+Ctrl` 轮换，`+Alt` 菜单） |
| `Ctrl + Alt + Shift + R` | 强制重启 `LiteShell.Host.exe` |
| `Ctrl + Alt + Shift + E` | 退出 LiteShell 并恢复原生 `explorer.exe` |

完整默认快捷键列表与自定义配置见 `%APPDATA%\LiteShell\config\hotkeys.toml`。

## 安装部署

**系统要求**：Windows 11 24H2 及以上（Build 26100+，推荐 26H2；x64 / ARM64）。

1. 前往 [Releases](https://github.com/Freshman-Yang/LiteShell/releases) 下载对应架构的 `LiteShell-win-x64.zip` 或 `LiteShell-win-arm64.zip`。
2. 将压缩包**完整解压**至常规文件夹。
3. 在 PowerShell 中运行部署脚本并确认继续（首次从原版桌面切换需注销并重新登录生效，请先保存工作）：

```powershell
powershell -ExecutionPolicy Bypass -File .\Deploy.ps1
```

## 恢复与卸载

- **快捷退出并恢复 Explorer**：按 `Ctrl + Alt + Shift + E`。
- **完整卸载**：运行安装目录下的卸载脚本（还原注册表与策略配置、清理本机 UIAccess 证书并恢复 `explorer.exe`）：

```powershell
powershell -ExecutionPolicy Bypass -File "C:\Program Files\LiteShell\Uninstall.ps1"
```

附加 `-KeepUserConfig` 参数可保留 `%APPDATA%\LiteShell` 下的用户配置文件。

## 注意事项与已知限制

- 替换 `explorer.exe` 后，依赖原生 Shell 宿主的系统组件将失效，包括**系统设置**、**Windows 安全中心（Defender）面板**、**微软商店**及**部分 UWP 应用**；其中设置与 Defender 的常用功能已由 **LiteShell 设置面板**接管。
- 外部应用尝试打开原版系统设置（`ms-settings:` 协议）时会触发系统报错弹窗。出于安全及防误报考虑，LiteShell 不会劫持 `ms-settings:` 协议；如需调整未接管的系统设置（如更改**默认浏览器**），请先按 `Ctrl + Alt + Shift + E` 切回 Windows 资源管理器。
- 由于 Windows 11 的 **WGC 整屏采集**依赖 `explorer.exe`，第三方应用无法通过 WGC 录制或共享整个屏幕。录屏软件（如 OBS）请将采集方式改为 **DXGI**；浏览器（如 Chrome、Edge）共享屏幕时请改选**窗口**或**标签页**。
- 若使用 **Windows 11 自带微软输入法**（拼音 / 五笔），在 LiteShell 运行期间会自动回退至 **Windows 10 兼容模式**，正常退出或卸载后自动恢复。
- 部署脚本（`Deploy.ps1`）会在本机现场生成并安装每机独立的自签名代码签名证书（无共享私钥），仅用于最小权限的 `LiteShell.UIAccess.exe` 辅助进程（主进程 `LiteShell.Host.exe` 运行在标准中等完整性级别），并关闭 `AutoRestartShell`；运行 `Uninstall.ps1` 会自动还原。

## 从源码构建

需要 Visual Studio 2022+（含 C++ 生成工具）、CMake 3.24+ 与 Ninja：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\Build-Package.ps1
```

构建产物与压缩包输出至 `out\packages\`。

## 免责声明

本软件主要在 Windows 11 26H2 开发与验证，虽支持 24H2 及以上（Build 26100+），但不保证在早期版本上完全兼容；按“现状”提供，不作任何明示或暗示的担保。替换系统 Shell 涉及系统注册表及策略修改，请自行评估并承担使用风险。

## 开源协议

Copyright (c) 2026 Freshman-Yang.

本项目基于 [GNU General Public License v3.0](LICENSE)（`GPL-3.0`）开源。如需闭源或商业授权，请通过 [GitHub](https://github.com/Freshman-Yang) 联系作者。第三方开源组件声明详见 [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt)。
