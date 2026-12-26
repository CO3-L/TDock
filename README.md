# TDock 1.1

TDock 为 Windows 10 与 Windows 11 原生任务栏添加图标悬停放大与点击弹跳（Windows 10 版另支持图标居中）。点击托盘图标即可调整开关与弹跳时长。

## 下载免安装版

根据系统选择一个 ZIP，完整解压后双击 `TDock.exe`。按 `Win + R`，输入 `winver` 即可查看 Windows 版本。

| 下载 TDock 1.1 | 适用系统 | 任务栏布局 |
| --- | --- | --- |
| [**Windows 11 x64**](https://github.com/CO3-L/TDock/releases/download/v1.1/TDock-1.1-win11-x64.zip) | Windows 11 22H2 及以上 | 跟随系统的居中或靠左设置 |
| [**Windows 10 x64**](https://github.com/CO3-L/TDock/releases/download/v1.1/TDock-1.1-win10-x64.zip) | Windows 10 22H2 | 支持主屏底部经典任务栏，可在 TDock 中开关居中 |

[查看发行说明和 SHA-256 校验文件](https://github.com/CO3-L/TDock/releases/tag/v1.1)

## 兼容性

**Windows 11** 版支持原生任务栏、多显示器、DPI 切换和自动隐藏，无需管理员权限或下载符号。

**Windows 10** 版的动画支持取决于资源管理器（Explorer）组件版本。它与 Windows 系统版本可以不同。

| Explorer 组件版本 | 悬停放大和点击弹跳 | 图标居中 |
| --- | --- | --- |
| 19041.7802、19041.7844、19041.7940 | 内置已验证入口，离线即用 | 可独立使用 |
| 其他 Windows 10 22H2 构建 | 首次开启动画时获取微软官方符号。校验通过后启用支持的效果，部分构建可能仅支持悬停放大 | 可独立使用 |

Explorer 属性页显示的版本文字可能和实际组件版本不同。TDock 根据组件标识自动匹配，无需手动选择版本。匹配成功后会缓存结果，后续可离线使用。临时断网时 TDock 会在后台重试，期间仍可单独开关居中。若微软尚未提供匹配符号，请稍后重新开启动画。

## 使用

点击系统托盘中的 TDock 图标可调整设置。两个版本首次运行都默认开启「动画」、关闭「开机自启」。Windows 10 版还会默认开启「居中」。

从旧版升级时，先退出旧版，把新版完整解压到单独的文件夹再启动。已保存的偏好会沿用。若要开机启动新版，请打开「开机自启」。如果原来的快捷方式指向其他目录，核对路径并确认后即可切换。无需先卸载旧版。

## 卸载

运行解压目录里的 `TDock-Uninstall.exe`。如果缓存 DLL 被占用，可在确认后重启资源管理器，或选择下次登录 Windows 时自动清理。详细步骤见 [Windows 11 版说明](README-portable-win11.md) 和 [Windows 10 版说明](README-portable.md)。

## 从源码构建

在 Windows 上准备 Visual Studio 2022 x64 C++ 工具、Windows 11 SDK（`10.0.26100.0`）、CMake 3.20 或更新版本，以及 .NET Framework 4.8。然后在项目目录运行以下命令：

**Windows 11 版（输出位于 `dist-win11/`）：**

```powershell
.\Build-TDockWin11.ps1
.\Build-TDockWin11Portable.ps1
.\Test-TDockWin11.ps1
```

**Windows 10 版（输出位于 `dist/`）：**

```powershell
.\Build-TDock.ps1
.\Build-TDockPortable.ps1
.\Test-TDock.ps1
```

两个版本各自输出免安装 ZIP 和对应的 SHA-256 校验文件。回归测试使用独立消息窗口和临时目录，检查图标缩放、配置超时、托盘状态、自启切换、清理提示和包内组件。测试不接入 Explorer，无法覆盖真实任务栏绘制。

Windows 10 版默认测试使用编译器生成的 PDB 检查文件头，并模拟断网、重试和损坏文件。运行 `.\Test-TDock.ps1 -OnlineSymbols` 可额外跳过内置适配表，从微软下载本机 Explorer 的符号并验证解析和离线复用。测试缓存会在结束后清理。

## 许可

TDock 采用 [MIT 许可证](LICENSE)。MinHook 1.3.4 的原许可和作者说明位于 [third_party/minhook-1.3.4](third_party/minhook-1.3.4)。
