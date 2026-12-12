# TDock 1.0.1

TDock 为 Windows 10 原生任务栏添加图标悬停放大、点击弹跳和居中。点击托盘图标即可调整开关与弹跳时长。

[下载最新免安装版](https://github.com/CO3-L/TDock/releases/latest)

## 兼容性

适用于 **Windows 10 22H2 x64** 的主屏底部经典任务栏。Windows 的系统版本和资源管理器（Explorer）的文件版本可以不同。

| Explorer 组件版本 | 悬停放大和点击弹跳 | 图标居中 |
| --- | --- | --- |
| 19041.7802、19041.7844、19041.7940 | 内置已验证入口，离线即用 | 可独立使用 |
| 其他 Windows 10 22H2 构建 | 首次运行时自动下载微软官方符号并本地缓存，经结构校验后启用 | 可独立使用 |

查看版本时，在资源管理器中打开 `%WINDIR%`，右键 `explorer.exe`，选择「属性 → 详细信息 → 文件版本」。例如 `10.0.19041.4522` 对应表中的 `19041.4522`。更新 Windows 后，退出并重新运行 TDock 即可重新检测。

## 使用

下载 ZIP 后完整解压，双击 `TDock.exe`。点击系统托盘中的 TDock 图标可调整设置。首次运行默认开启「动画」和「居中」，「开机自启」默认关闭。

从旧版升级时，先退出旧版，把新版完整解压到单独的文件夹再启动。已保存的偏好会沿用。若要开机启动新版，请打开「开机自启」。如果原来的快捷方式指向其他目录，核对路径并确认后即可切换。无需先卸载旧版。

## 卸载

运行解压目录里的 `TDock-Uninstall.exe`。如果缓存 DLL 被占用，可在确认后重启资源管理器，或选择下次登录 Windows 时自动清理。详细步骤见 [免安装版说明](README-portable.md)。

## 从源码构建

在 Windows 上准备 Visual Studio 2022 x64 C++ 工具、Windows SDK、CMake 3.20 或更新版本，以及 .NET Framework 4.8。然后在项目目录运行以下命令。

```powershell
.\Build-TDock.ps1
.\Build-TDockPortable.ps1
.\Test-TDock.ps1
```

输出位于 `dist/`，包括免安装 ZIP 和对应的 SHA-256 校验文件。回归测试使用独立消息窗口和临时目录，检查图标缩放、配置超时、托盘状态、自启切换、清理提示和包内组件。测试不接入 Explorer，无法覆盖真实任务栏绘制。

## 许可

TDock 采用 [MIT 许可证](LICENSE)。MinHook 1.3.4 的原许可和作者说明位于 [third_party/minhook-1.3.4](third_party/minhook-1.3.4)。
