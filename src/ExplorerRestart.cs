using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;

[assembly: DefaultDllImportSearchPaths(DllImportSearchPath.System32)]

namespace TDock {
    internal static class ExplorerRestart {
        internal static void Restart(string[] lockedFiles) {
            int pid = ShellProcessId();
            string explorerPath = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "explorer.exe");
            if (pid == 0) throw new IOException("找不到当前桌面的 Windows 资源管理器。");

            int sessionId;
            using (var shell = Process.GetProcessById(pid))
            using (var current = Process.GetCurrentProcess()) {
                sessionId = current.SessionId;
                if (shell.SessionId != sessionId ||
                    !String.Equals(shell.MainModule.FileName, explorerPath, StringComparison.OrdinalIgnoreCase)) {
                    throw new IOException("无法确认占用缓存的是当前会话的 Windows 资源管理器。");
                }

                var paths = new HashSet<string>(lockedFiles, StringComparer.OrdinalIgnoreCase);
                bool holdsCache = false;
                foreach (ProcessModule module in shell.Modules) {
                    if (paths.Contains(module.FileName)) {
                        holdsCache = true;
                        break;
                    }
                }
                if (!holdsCache) throw new IOException("资源管理器未加载待清理的缓存，可以选择下次登录自动清理。");

                // Match Task Manager's "Restart Windows Explorer": terminate the shell process with
                // a non-zero exit code so Winlogon's AutoRestartShell respawns a clean desktop shell.
                // Avoid Restart Manager (RmShutdown/RmRestart), which exits cleanly (suppressing
                // AutoRestartShell) and frequently leaves Windows 11 stuck on a black screen.
                try {
                    shell.Kill();
                } catch (Win32Exception error) {
                    throw new IOException("无法结束 Windows 资源管理器（" + error.Message + "）。", error);
                }
                if (!shell.WaitForExit(5000)) {
                    throw new IOException("Windows 资源管理器未能及时退出。");
                }
            }

            // Wait for Winlogon AutoRestartShell to bring back a new shell + taskbar.
            if (WaitForNewShell(pid, 4500)) return;
            if (HasRunningExplorer(pid, sessionId, explorerPath) && WaitForNewShell(pid, 4500)) return;

            // Fallback when AutoRestartShell is disabled: launch explorer.exe directly via
            // CreateProcess (UseShellExecute = false, never ShellExecute on a dead shell).
            var start = new ProcessStartInfo(explorerPath) {
                WorkingDirectory = Path.GetDirectoryName(explorerPath),
                UseShellExecute = false
            };
            using (Process restarted = Process.Start(start)) { }

            if (!WaitForNewShell(pid, 6000)) throw new IOException("Windows 资源管理器尚未恢复，可按 Ctrl+Shift+Esc 运行 explorer.exe。");
        }

        private static int ShellProcessId() {
            IntPtr window = GetShellWindow();
            if (window == IntPtr.Zero) window = FindWindow("Shell_TrayWnd", null);
            if (window == IntPtr.Zero) return 0;
            uint pid;
            return GetWindowThreadProcessId(window, out pid) != 0 ? (int)pid : 0;
        }

        private static bool IsNewShellReady(int previousPid) {
            IntPtr desktop = GetShellWindow();
            IntPtr tray = FindWindow("Shell_TrayWnd", null);
            if (desktop == IntPtr.Zero || tray == IntPtr.Zero) return false;
            uint pid;
            return GetWindowThreadProcessId(tray, out pid) != 0 && pid != 0 && (int)pid != previousPid;
        }

        private static bool WaitForNewShell(int previousPid, int timeoutMs) {
            int deadline = Environment.TickCount + timeoutMs;
            while (unchecked(deadline - Environment.TickCount) > 0) {
                if (IsNewShellReady(previousPid)) return true;
                Thread.Sleep(150);
            }
            return IsNewShellReady(previousPid);
        }

        private static bool HasRunningExplorer(int previousPid, int sessionId, string explorerPath) {
            foreach (Process proc in Process.GetProcessesByName("explorer")) {
                using (proc) {
                    try {
                        if (proc.Id == previousPid || proc.SessionId != sessionId || proc.HasExited) continue;
                        if (String.Equals(proc.MainModule.FileName, explorerPath, StringComparison.OrdinalIgnoreCase)) {
                            return true;
                        }
                    } catch (Win32Exception) {
                    } catch (InvalidOperationException) {
                    }
                }
            }
            return false;
        }

        [DllImport("user32.dll")]
        private static extern IntPtr GetShellWindow();

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern IntPtr FindWindow(string className, string windowName);

        [DllImport("user32.dll")]
        private static extern uint GetWindowThreadProcessId(IntPtr window, out uint processId);
    }
}
