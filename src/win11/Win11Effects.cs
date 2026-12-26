using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;

[assembly: System.Reflection.AssemblyDescription("Windows 11 原生任务栏动画")]

namespace TDock {
    internal static class TaskbarBackendFactory {
        internal const string NativeDllName = "TDockWin11Tap.dll";
        internal const string RuntimeDllPrefix = "TDockWin11Tap-";

        internal static ITaskbarBackend Create() {
            return new Win11Effects();
        }
    }

    internal sealed class Win11Effects : ITaskbarBackend {
        internal const uint BackendVersion = 0x54441105;
        internal const string UnsupportedMessage = "此版本支持 Windows 11 22H2 及以上 x64。";

        private static readonly Guid TapClsid = new Guid("031E208E-E1EB-43F6-803F-9FB2105580D7");
        private static readonly IntPtr MessageOnlyWindow = new IntPtr(-3);

        private const uint QueryCommand = 2;
        private const uint DisableCommand = 3;
        private const uint ConfigureCommand = 4;
        private const uint HealthCommand = 5;

        private const int FlagAnimate = 0x01;
        private const int FlagTransparentHover = 0x02;
        private const int FlagHd = 0x04;

        private const ulong NativeActive = 0x54440001;
        private const ulong NativeStopped = 0x54440002;
        private const ulong NativeUnsupported = 0x54440003;
        private const ulong NativeFailed = 0x54440004;
        private const ulong NativeNeedsRediscovery = 0x54440008;

        private const ulong HealthStopped = 0x54442000;
        private const ulong HealthOk = 0x54442001;
        private const ulong HealthNeedsRediscovery = 0x54442002;

        private const string ControlMessageName = "TDock.Win11.Control.v5";
        private const string ControlWindowPrefix = "TDock.Win11.Control.v5.Window.";
        private const uint SendFlags = 0x0001 | 0x0002 | 0x0020;
        private const uint LoadLibrarySearchDllLoadDir = 0x00000100;
        private const uint LoadLibrarySearchSystem32 = 0x00000800;
        private const int RediscoveryCooldownMs = 2000;
        internal const int MaxDiagSlots = 4096;
        internal const int MaxLiveProbesPerPass = 6;
        private const int DiagProbeWaitMs = 2500;
        private const int ErrorNotFoundHr = unchecked((int)0x80070490);

        private static int readyEventSequence;

        private readonly uint controlMessage = RegisterWindowMessage(ControlMessageName);
        private string verifiedLibraryPath;
        private IntPtr appliedControlWindow;
        private IntPtr lastControlWindow;
        private int appliedSettings;
        private long lastRediscoveryTick;
        private uint diagScanPid;
        private int nextDiagSlot = 1;
        private bool diagScanInProgress;
        private readonly HashSet<int> nonTaskbarSlots = new HashSet<int>();

        public bool SupportsCenter { get { return false; } }
        public string UnsupportedWindowsMessage { get { return UnsupportedMessage; } }
        bool ITaskbarBackend.IsSupportedWindows() { return IsSupportedWindows(); }

        public void Dispose() {
            // ExitThread disposes this backend while the controller mutex is held.
            // A tray pause also clears appliedControlWindow, but must not lose this handle.
            IntPtr control = lastControlWindow;
            lastControlWindow = IntPtr.Zero;
            ulong version;
            if (control != IntPtr.Zero && IsWindow(control) &&
                Send(control, controlMessage, QueryCommand, 0, out version) && version == BackendVersion) {
                Stop(control);
            }
            appliedControlWindow = IntPtr.Zero;
            appliedSettings = 0;
        }

        internal static bool IsSupportedWindows() {
            if (!Environment.Is64BitProcess) return false;
            var info = new RtlOsVersionInfo { Size = (uint)Marshal.SizeOf(typeof(RtlOsVersionInfo)) };
            if (RtlGetVersion(ref info) == 0) {
                return info.MajorVersion == 10 && info.BuildNumber >= 22621;
            }
            Version version = Environment.OSVersion.Version;
            return version.Major == 10 && version.Build >= 22621;
        }

        internal static int PackSettings(bool animate, int duration) {
            // Both configurations retain the live native input and the matched HD input.
            int flags = FlagHd | (animate ? (FlagAnimate | FlagTransparentHover) : 0);
            return flags | ((duration & 0xFFFF) << 8);
        }

        public EffectResult Sync(bool animate, bool center, int duration) {
            if (!IsSupportedWindows()) {
                return new EffectResult(EffectState.Unsupported, UnsupportedMessage);
            }
            if (controlMessage == 0) {
                return new EffectResult(EffectState.Error, "无法初始化 TDock 与任务栏的通信。");
            }
            if (!EffectLimits.ValidDuration(duration)) {
                duration = EffectLimits.DefaultDuration;
            }

            IntPtr tray = FindWindow("Shell_TrayWnd", null);
            if (tray == IntPtr.Zero) {
                appliedControlWindow = IntPtr.Zero;
                appliedSettings = 0;
                return animate
                    ? new EffectResult(EffectState.Waiting, "正在等待主屏原生任务栏。")
                    : new EffectResult(EffectState.Off, "已停用");
            }

            uint pid;
            if (GetWindowThreadProcessId(tray, out pid) == 0 || pid == 0) {
                return new EffectResult(EffectState.Waiting, "正在等待任务栏重建。");
            }

            IntPtr control = FindControlWindow(pid);
            if (!animate) {
                return SyncControlWindow(control, false, duration, null);
            }

            if (control == IntPtr.Zero) {
                EffectResult check = VerifyExplorerProcess(pid);
                if (check != null) return check;
                EffectResult inject = InjectTap(pid, false);
                if (inject != null) return inject;
                control = FindControlWindow(pid);
                if (control == IntPtr.Zero) {
                    return new EffectResult(EffectState.Waiting, "正在等待任务栏动画就绪。");
                }
            }

            return SyncControlWindow(control, true, duration, () => {
                EffectResult check = VerifyExplorerProcess(pid);
                if (check != null) return false;
                return InjectTap(pid, true) == null;
            });
        }

        internal EffectResult SyncControlWindow(IntPtr controlWindow, bool animate, int duration, Func<bool> rediscover) {
            if (!animate) {
                appliedControlWindow = IntPtr.Zero;
                appliedSettings = 0;
                if (controlWindow == IntPtr.Zero) return new EffectResult(EffectState.Off, "已停用");
                ulong paused;
                lastControlWindow = controlWindow;
                if (!Send(controlWindow, controlMessage, ConfigureCommand, PackSettings(false, duration), out paused) ||
                    paused != NativeStopped) {
                    return new EffectResult(EffectState.Waiting, "正在等待任务栏暂停动画。");
                }
                return new EffectResult(EffectState.Off, "已停用");
            }

            if (controlWindow == IntPtr.Zero) {
                appliedControlWindow = IntPtr.Zero;
                appliedSettings = 0;
                return new EffectResult(EffectState.Waiting, "正在等待任务栏动画就绪。");
            }

            ulong state;
            if (!Send(controlWindow, controlMessage, QueryCommand, 0, out state)) {
                return new EffectResult(EffectState.Waiting, "任务栏暂时未响应。");
            }
            if (state != BackendVersion) {
                return new EffectResult(EffectState.Waiting, "正在等待当前版本的 TDock 后端。");
            }

            lastControlWindow = controlWindow;
            int settings = PackSettings(true, duration);
            if (appliedControlWindow != controlWindow || appliedSettings != settings) {
                appliedControlWindow = IntPtr.Zero;
                ulong applied;
                if (!Send(controlWindow, controlMessage, ConfigureCommand, settings, out applied)) {
                    return new EffectResult(EffectState.Waiting, "正在等待任务栏更新。");
                }
                if (applied == NativeNeedsRediscovery) {
                    TryRediscover(rediscover);
                    return new EffectResult(EffectState.Waiting, "正在重新连接任务栏…");
                }
                if (applied == NativeUnsupported) {
                    return new EffectResult(EffectState.Unsupported, "当前任务栏布局暂不支持 TDock 动画。", CenterState.Off, true);
                }
                if (applied == NativeFailed) {
                    return new EffectResult(EffectState.Error, "任务栏未能应用 TDock 设置。");
                }
                if (applied != NativeActive) {
                    return new EffectResult(EffectState.Waiting, "正在等待任务栏更新。");
                }
                appliedControlWindow = controlWindow;
                appliedSettings = settings;
            }

            ulong health;
            if (Send(controlWindow, controlMessage, HealthCommand, 0, out health) &&
                health == HealthNeedsRediscovery) {
                if (TryRediscover(rediscover)) {
                    appliedControlWindow = IntPtr.Zero;
                    ulong reapplied;
                    if (Send(controlWindow, controlMessage, ConfigureCommand, settings, out reapplied) &&
                        reapplied == NativeActive) {
                        appliedControlWindow = controlWindow;
                        appliedSettings = settings;
                    }
                }
            }

            return new EffectResult(EffectState.On, "已启用 · Windows 11 原生任务栏");
        }

        private bool TryRediscover(Func<bool> rediscover) {
            if (rediscover == null) return false;
            long now = Stopwatch.GetTimestamp();
            long elapsedMs = lastRediscoveryTick == 0
                ? RediscoveryCooldownMs
                : (now - lastRediscoveryTick) * 1000 / Stopwatch.Frequency;
            if (elapsedMs < RediscoveryCooldownMs) return false;
            lastRediscoveryTick = now;
            return rediscover();
        }

        private EffectResult Stop(IntPtr controlWindow) {
            ulong state;
            for (int attempt = 0; attempt < 3; attempt++) {
                if (!IsWindow(controlWindow)) return new EffectResult(EffectState.Off, "已停用");
                if (!Send(controlWindow, controlMessage, DisableCommand, 0, out state)) {
                    return new EffectResult(EffectState.Waiting, "正在等待任务栏恢复原生绘制。");
                }
                if (state == NativeStopped || state == 0) return new EffectResult(EffectState.Off, "已停用");
                Thread.Sleep(30);
            }
            return new EffectResult(EffectState.Waiting, "正在等待任务栏恢复原生绘制。");
        }

        private static EffectResult VerifyExplorerProcess(uint pid) {
            try {
                using (var shell = Process.GetProcessById((int)pid))
                using (var current = Process.GetCurrentProcess()) {
                    if (shell.SessionId != current.SessionId) {
                        return new EffectResult(EffectState.Unsupported, "无法接入其他会话的任务栏。");
                    }
                    string systemExplorer = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "explorer.exe");
                    if (!String.Equals(shell.MainModule.FileName, systemExplorer, StringComparison.OrdinalIgnoreCase)) {
                        return new EffectResult(EffectState.Unsupported, "当前任务栏由其他程序提供。");
                    }
                }
                return null;
            } catch (ArgumentException) {
                return new EffectResult(EffectState.Waiting, "正在等待任务栏重建。");
            } catch (InvalidOperationException) {
                return new EffectResult(EffectState.Waiting, "正在等待资源管理器就绪。");
            } catch (Win32Exception error) {
                return new EffectResult(EffectState.Error, "无法检查任务栏进程（Windows 错误 " + error.NativeErrorCode + "）。");
            }
        }

        internal enum DiagProbeOutcome {
            NotFound,
            Connected,
            NoTaskbar,
            Failed
        }

        internal bool ScanDiagSlots(uint explorerPid, Func<int, DiagProbeOutcome> probe,
                                    out bool probedAny, out bool completedSweep) {
            if (diagScanPid != explorerPid) {
                diagScanPid = explorerPid;
                nextDiagSlot = 1;
                diagScanInProgress = false;
                nonTaskbarSlots.Clear();
            } else if (!diagScanInProgress) {
                nextDiagSlot = 1;
                nonTaskbarSlots.Clear();
            }

            probedAny = false;
            completedSweep = false;
            int liveProbes = 0;
            for (int slot = nextDiagSlot; slot <= MaxDiagSlots; slot++) {
                if (nonTaskbarSlots.Contains(slot)) continue;
                DiagProbeOutcome outcome = probe(slot);
                if (outcome == DiagProbeOutcome.Connected) {
                    nextDiagSlot = 1;
                    diagScanInProgress = false;
                    nonTaskbarSlots.Clear();
                    return true;
                }
                if (outcome == DiagProbeOutcome.NotFound) continue;
                if (outcome == DiagProbeOutcome.NoTaskbar) {
                    probedAny = true;
                    nonTaskbarSlots.Add(slot);
                    if (++liveProbes >= MaxLiveProbesPerPass && slot < MaxDiagSlots) {
                        nextDiagSlot = slot + 1;
                        diagScanInProgress = true;
                        return false;
                    }
                }
            }

            nextDiagSlot = 1;
            diagScanInProgress = false;
            nonTaskbarSlots.Clear();
            completedSweep = true;
            return false;
        }

        private EffectResult InjectTap(uint explorerPid, bool rediscovery) {
            string tapPath;
            try {
                tapPath = EnsureLibraryPath();
            } catch (IOException error) {
                return new EffectResult(EffectState.Error, "无法读取 TDock 组件。" + error.Message);
            } catch (UnauthorizedAccessException) {
                return new EffectResult(EffectState.Error, "无法读取 TDock 组件。请检查安装目录权限。");
            } catch (Win32Exception error) {
                return new EffectResult(EffectState.Error, "无法加载 TDock 组件（Windows 错误 " + error.NativeErrorCode + "）。");
            }

            IntPtr xamlModule = LoadLibraryEx("Windows.UI.Xaml.dll", IntPtr.Zero, LoadLibrarySearchSystem32);
            if (xamlModule == IntPtr.Zero) {
                return new EffectResult(EffectState.Unsupported, "当前系统缺少 Windows.UI.Xaml 组件。");
            }

            try {
                IntPtr proc = GetProcAddress(xamlModule, "InitializeXamlDiagnosticsEx");
                if (proc == IntPtr.Zero) {
                    return new EffectResult(EffectState.Unsupported, "当前系统不支持 Win11 XAML 任务栏接入。");
                }
                var initDiag = (InitializeXamlDiagnosticsExDelegate)Marshal.GetDelegateForFunctionPointer(
                    proc, typeof(InitializeXamlDiagnosticsExDelegate));

                int seq = Interlocked.Increment(ref readyEventSequence);
                string eventName = "Local\\TDock.Win11.Ready." + Process.GetCurrentProcess().Id + "." + seq;
                string initData = "event=" + eventName;
                Guid clsid = TapClsid;

                using (var readyEvent = new EventWaitHandle(false, EventResetMode.ManualReset, eventName)) {
                    int lastHr = ErrorNotFoundHr;
                    bool hasRealError = false;
                    bool probedAny;
                    bool completedSweep;
                    bool connected = ScanDiagSlots(explorerPid, slot => {
                        readyEvent.Reset();
                        string endpoint = "VisualDiagConnection" + slot;
                        int hr = initDiag(endpoint, explorerPid, "", tapPath, ref clsid, initData);
                        if (hr == ErrorNotFoundHr) {
                            if (!hasRealError) lastHr = hr;
                            return DiagProbeOutcome.NotFound;
                        }
                        if (hr < 0) {
                            lastHr = hr;
                            hasRealError = true;
                            return DiagProbeOutcome.Failed;
                        }
                        readyEvent.WaitOne(DiagProbeWaitMs);

                        IntPtr control = FindControlWindow(explorerPid);
                        ulong version;
                        if (control != IntPtr.Zero &&
                            Send(control, controlMessage, QueryCommand, 0, out version) &&
                            version == BackendVersion) {
                            if (!rediscovery) return DiagProbeOutcome.Connected;
                            ulong health;
                            if (Send(control, controlMessage, HealthCommand, 0, out health) &&
                                health != HealthNeedsRediscovery) {
                                return DiagProbeOutcome.Connected;
                            }
                        }
                        return DiagProbeOutcome.NoTaskbar;
                    }, out probedAny, out completedSweep);

                    if (connected) return null;
                    if (!probedAny) {
                        return new EffectResult(EffectState.Waiting,
                            "正在等待 Win11 任务栏就绪（0x" + lastHr.ToString("X8") + "）。");
                    }
                    if (rediscovery) return null;
                    return new EffectResult(EffectState.Waiting, "正在等待任务栏动画组件完成初始化。");
                }
            } finally {
                FreeLibrary(xamlModule);
            }
        }

        private string EnsureLibraryPath() {
            if (!String.IsNullOrEmpty(verifiedLibraryPath) && File.Exists(verifiedLibraryPath)) {
                return verifiedLibraryPath;
            }
            string source = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, TaskbarBackendFactory.NativeDllName);
            if (!File.Exists(source)) {
                throw new FileNotFoundException("请将 " + TaskbarBackendFactory.NativeDllName + " 与 TDock.exe 放在一起。");
            }
            string cached = RuntimeLibrary.Prepare(source);
            IntPtr module = LoadLibraryEx(cached, IntPtr.Zero, LoadLibrarySearchDllLoadDir | LoadLibrarySearchSystem32);
            if (module == IntPtr.Zero) throw new Win32Exception(Marshal.GetLastWin32Error());
            try {
                VerifyBackend(module);
            } finally {
                FreeLibrary(module);
            }
            verifiedLibraryPath = cached;
            return cached;
        }

        internal static void VerifyBackend(IntPtr module) {
            IntPtr address = GetProcAddress(module, "TDockBackendVersion");
            if (address != IntPtr.Zero) {
                var version = (ReadBackendVersion)Marshal.GetDelegateForFunctionPointer(address, typeof(ReadBackendVersion));
                if (version() == BackendVersion) return;
            }
            throw new IOException("TDock.exe 与 " + TaskbarBackendFactory.NativeDllName + " 的版本不匹配。请从同一个 ZIP 完整解压。");
        }

        private static IntPtr FindControlWindow(uint explorerPid) {
            return FindWindowEx(MessageOnlyWindow, IntPtr.Zero, null, ControlWindowPrefix + explorerPid);
        }

        private static bool Send(IntPtr window, uint message, uint command, int parameter, out ulong result) {
            UIntPtr reply;
            bool sent = SendMessageTimeout(window, message, new UIntPtr(command), new IntPtr(parameter),
                                           SendFlags, 1500, out reply) != IntPtr.Zero;
            result = reply.ToUInt64();
            return sent;
        }

        [UnmanagedFunctionPointer(CallingConvention.Winapi)]
        private delegate uint ReadBackendVersion();

        [UnmanagedFunctionPointer(CallingConvention.Winapi, CharSet = CharSet.Unicode)]
        private delegate int InitializeXamlDiagnosticsExDelegate(
            string endPointName,
            uint pid,
            string dllXamlDiagnostics,
            string tapDllName,
            ref Guid tapClsid,
            string initializationData);

        [StructLayout(LayoutKind.Sequential)]
        private struct RtlOsVersionInfo {
            internal uint Size;
            internal uint MajorVersion;
            internal uint MinorVersion;
            internal uint BuildNumber;
            internal uint PlatformId;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)]
            internal string ServicePack;
        }

        [DllImport("ntdll.dll", CharSet = CharSet.Unicode)]
        private static extern int RtlGetVersion(ref RtlOsVersionInfo versionInfo);

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern uint RegisterWindowMessage(string name);

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern IntPtr FindWindow(string className, string title);

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string className, string title);

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool IsWindow(IntPtr window);

        [DllImport("user32.dll")]
        private static extern uint GetWindowThreadProcessId(IntPtr window, out uint processId);

        [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr SendMessageTimeout(IntPtr window, uint message, UIntPtr wParam, IntPtr lParam,
                                                        uint flags, uint timeout, out UIntPtr result);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr LoadLibraryEx(string path, IntPtr reserved, uint flags);

        [DllImport("kernel32.dll", SetLastError = true, ExactSpelling = true)]
        private static extern IntPtr GetProcAddress(IntPtr module, [MarshalAs(UnmanagedType.LPStr)] string name);

        [DllImport("kernel32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool FreeLibrary(IntPtr module);
    }
}
