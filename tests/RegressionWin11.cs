using System;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows.Forms;

namespace TDock {
    // Runs without touching the live taskbar, Startup folder, or RunOnce registry.
    internal sealed class RegressionWin11 : NativeWindow {
        private static readonly uint MessageId = RegisterWindowMessage("TDock.Win11.Control.v5");
        private static readonly ManualResetEvent Ready = new ManualResetEvent(false);
        private static readonly ManualResetEvent Delivered = new ManualResetEvent(false);
        private static IntPtr receiver;
        private static volatile bool animation;
        private static volatile bool lostHdFlag;
        private static volatile bool stopped;
        private static volatile uint healthReply = 0x54442001u;
        private static volatile bool forceNeedsRediscoveryOnConfigure;
        private static int configurations;
        private static int lastDuration;

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern uint RegisterWindowMessage(string name);
        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern bool PostMessage(IntPtr hwnd, int msg, IntPtr w, IntPtr l);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
        private static extern IntPtr LoadLibraryEx(string path, IntPtr reserved, uint flags);
        [DllImport("kernel32.dll")]
        private static extern bool FreeLibrary(IntPtr module);

        private static void Check(bool ok, string name) {
            if (!ok) throw new Exception(name);
            Console.WriteLine("PASS: " + name);
        }

        protected override void WndProc(ref Message m) {
            if (m.Msg == 0x8012) { Application.ExitThread(); return; }
            if (m.Msg == MessageId) {
                switch (m.WParam.ToInt32()) {
                    case 2: m.Result = (IntPtr)Win11Effects.BackendVersion; return;
                    case 3:
                        stopped = true;
                        animation = false;
                        m.Result = (IntPtr)0x54440002;
                        return;
                    case 4:
                        if (forceNeedsRediscoveryOnConfigure) {
                            forceNeedsRediscoveryOnConfigure = false;
                            m.Result = (IntPtr)0x54440008;
                            return;
                        }
                        if (++configurations == 2) Thread.Sleep(1800);
                        int param = m.LParam.ToInt32();
                        animation = (param & 0x01) != 0;
                        if ((param & 0x04) == 0) lostHdFlag = true;
                        lastDuration = (param >> 8) & 0xFFFF;
                        if (configurations == 2) Delivered.Set();
                        m.Result = (IntPtr)(animation ? 0x54440001 : 0x54440002);
                        return;
                    case 5:
                        m.Result = (IntPtr)healthReply;
                        return;
                }
            }
            base.WndProc(ref m);
        }

        private static void Receive() {
            var host = new RegressionWin11();
            host.CreateHandle(new CreateParams { Parent = new IntPtr(-3) });
            receiver = host.Handle;
            Ready.Set();
            Application.Run();
            host.DestroyHandle();
        }

        private static void TestProtocolAndRediscovery() {
            var thread = new Thread(Receive) { IsBackground = true };
            thread.SetApartmentState(ApartmentState.STA);
            thread.Start();
            Check(Ready.WaitOne(5000), "win11 message-only receiver");
            try {
                var effects = new Win11Effects();
                Check(!effects.SupportsCenter, "Win11 backend hides center switch");
                int rediscoverCalls = 0;
                Func<bool> rediscover = () => {
                    Interlocked.Increment(ref rediscoverCalls);
                    healthReply = 0x54442001u;
                    return true;
                };

                Check(effects.SyncControlWindow(receiver, true, 720, rediscover).State == EffectState.On &&
                      animation && lastDuration == 720, "initial Win11 enable + duration");
                Check(effects.SyncControlWindow(receiver, true, 900, rediscover).State == EffectState.Waiting,
                      "configure timeout returns Waiting");
                Check(Delivered.WaitOne(3500) && lastDuration == 900, "late Win11 configuration delivered");
                Check(effects.SyncControlWindow(receiver, true, 900, rediscover).State == EffectState.On,
                      "reconcile after Win11 timeout");
                effects.SyncControlWindow(receiver, true, 900, rediscover);
                Check(configurations == 3, "no redundant Win11 Configure calls");

                // HealthNeedsRediscovery triggers auto-reattach once and enforces cooldown.
                healthReply = 0x54442002u;
                Check(effects.SyncControlWindow(receiver, true, 900, rediscover).State == EffectState.On &&
                      rediscoverCalls == 1 && configurations == 4,
                      "HealthNeedsRediscovery triggers auto-reattach and reapplies config");

                // Immediate repeat within 2s cooldown must NOT spam rediscovery.
                healthReply = 0x54442002u;
                effects.SyncControlWindow(receiver, true, 900, rediscover);
                Check(rediscoverCalls == 1, "rediscovery cooldown prevents polling spam");

                // Pause keeps the resident visual. Only disposal should tear it down.
                stopped = false;
                Check(effects.SyncControlWindow(receiver, false, 900, rediscover).State == EffectState.Off && !animation && !stopped,
                      "Win11 pause retains TAP resources and cancels animation");

                // Configure returning NativeNeedsRediscovery after disable triggers rediscovery once cooldown elapses.
                Thread.Sleep(2050);
                forceNeedsRediscoveryOnConfigure = true;
                healthReply = 0x54442001u;
                Check(effects.SyncControlWindow(receiver, true, 720, rediscover).State == EffectState.Waiting &&
                      rediscoverCalls == 2,
                      "Configure NativeNeedsRediscovery triggers automatic rediscovery");
                Check(effects.SyncControlWindow(receiver, true, 720, rediscover).State == EffectState.On &&
                      lastDuration == 720,
                      "subsequent sync activates cleanly after rediscovery");
                Check(effects.SyncControlWindow(receiver, false, 720, rediscover).State == EffectState.Off && !stopped,
                      "last paused window remains available for shutdown");
                Check(!lostHdFlag, "enable, duration, pause and rediscovery retain the CrossFade pipeline");
                effects.Dispose();
                Check(stopped && !animation, "Dispose after pause completely releases the resident backend");
                stopped = false;
                effects.Dispose();
                Check(!stopped, "Dispose is idempotent");
            } finally {
                PostMessage(receiver, 0x8012, IntPtr.Zero, IntPtr.Zero);
                thread.Join(2000);
            }
        }

        private static void TestStartup(string root) {
            string path = Path.Combine(root, "TDock.lnk");
            string a = Path.Combine(root, "Old", "TDock.exe");
            string b = Path.Combine(root, "New copy", "TDock.exe");
            foreach (var name in new[] { a, b }) {
                Directory.CreateDirectory(Path.GetDirectoryName(name));
                File.WriteAllText(name, "fixture");
            }
            StartupShortcut.SetEnabled(path, a, true, null);
            Check(StartupShortcut.Target(path) == a, "startup points to selected copy");
            StartupShortcut.SetEnabled(path, b, false, null);
            Check(StartupShortcut.Target(path) == a, "other shortcut survives disable");
            StartupShortcut.SetEnabled(path, b, true, old => false);
            Check(StartupShortcut.Target(path) == a, "decline switch");
            StartupShortcut.SetEnabled(path, b, true, old => old == a);
            Check(StartupShortcut.Target(path) == b, "confirm switch");
            StartupShortcut.SetEnabled(path, b, false, null);
            Check(!File.Exists(path), "remove matching shortcut");
        }

        private static void TestWin11Panel() {
            const BindingFlags flags = BindingFlags.Instance | BindingFlags.NonPublic;
            using (var panel = new TrayPanel(990, true, false)) {
                int commits = 0;
                panel.Duration.Committed += (s, e) => ++commits;
                var layout = (TableLayoutPanel)typeof(TrayPanel).GetField("layout", flags).GetValue(panel);
                Check(layout.RowCount == 8 && !layout.Controls.Contains(panel.CenterSwitch),
                      "Win11 panel omits CenterSwitch row cleanly");
                var title = (Label)layout.GetControlFromPosition(0, 0);
                Check(title.Text == "TDock", "Win11 panel title omits version number");
                var reset = (TrayResetPill)typeof(TrayPanel).GetField("resetDuration", flags).GetValue(panel);
                var durationLayout = (TableLayoutPanel)typeof(TrayPanel).GetField("durationLayout", flags).GetValue(panel);
                var getState = typeof(Control).GetMethod("GetState", flags);
                Check((bool)getState.Invoke(reset, new object[] { 2 }), "reset pill visible when duration differs");
                int pillHeightBeforeScale = reset.Height;
                panel.Scale(new System.Drawing.SizeF(1.5f, 1.5f));
                Check(reset.Height == pillHeightBeforeScale &&
                      durationLayout.RowStyles[0].Height >= reset.Height + reset.Margin.Vertical,
                      "reset pill avoids double DPI scaling on Win11 panel");
                typeof(Button).GetMethod("OnClick", flags).Invoke(reset, new object[] { EventArgs.Empty });
                Check(panel.Duration.Milliseconds == 720 && commits == 1 && !(bool)getState.Invoke(reset, new object[] { 2 }),
                      "reset duration commits once and hides pill");
            }

            using (var app = new TrayApplication(null)) {
                var ensurePanel = typeof(TrayApplication).GetMethod("EnsurePanel", flags);
                var menu = (TrayPanel)ensurePanel.Invoke(app, null);
                var layout = (TableLayoutPanel)typeof(TrayPanel).GetField("layout", flags).GetValue(menu);
                Check(layout.RowCount == 8 && !layout.Controls.Contains(menu.CenterSwitch),
                      "Win11 TrayApplication builds compact 8-row panel");
            }
        }

        private static void TestWin11Package(string dir, string temp) {
            string dll = Path.Combine(dir, "TDockWin11Tap.dll");
            var controller = Assembly.LoadFile(Path.Combine(dir, "TDock.exe"));
            var pack = controller.GetType("TDock.Win11Effects").GetMethod("PackSettings",
                BindingFlags.Static | BindingFlags.NonPublic);
            foreach (int duration in new[] { 300, 720, 1200 }) {
                int enabled = (int)pack.Invoke(null, new object[] { true, duration });
                int disabled = (int)pack.Invoke(null, new object[] { false, duration });
                Check(enabled == ((duration << 8) | 0x07) && disabled == ((duration << 8) | 0x04),
                      "packaged controller retains CrossFade when paused at " + duration + " ms");
            }
            string fingerprint;
            using (var reader = new StreamReader(controller
                       .GetManifestResourceStream("TDock.NativeSHA256"))) fingerprint = reader.ReadToEnd().Trim();

            bool rejected = false;
            try { RuntimeLibrary.Prepare(dll, temp, new string('0', 64)); }
            catch (IOException) { rejected = true; }
            Check(rejected, "mismatched Win11 DLL fingerprint rejected");

            string staleUnlocked = Path.Combine(temp, "TDockWin11Tap-" + new string('A', 64) + ".dll");
            string staleLocked = Path.Combine(temp, "TDockWin11Tap-" + new string('B', 64) + ".dll");
            string staleTmp = Path.Combine(temp, new string('C', 32) + ".tmp");
            string unrelated = Path.Combine(temp, "keep-user-file.txt");
            File.WriteAllBytes(staleUnlocked, new byte[] { 1, 2, 3 });
            File.WriteAllBytes(staleLocked, new byte[] { 4, 5, 6 });
            File.WriteAllBytes(staleTmp, new byte[] { 7, 8, 9 });
            File.WriteAllText(unrelated, "keep");
            string cached;
            using (new FileStream(staleLocked, FileMode.Open, FileAccess.ReadWrite, FileShare.None)) {
                cached = RuntimeLibrary.Prepare(dll, temp, fingerprint);
            }
            Check(!File.Exists(staleUnlocked) && !File.Exists(staleTmp) &&
                  File.Exists(staleLocked) && File.Exists(unrelated) && File.Exists(cached),
                  "startup prunes unlocked stale Win11 cache DLLs while skipping locked and unrelated files");
            RuntimeLibrary.Prepare(dll, temp, fingerprint);
            Check(!File.Exists(staleLocked) && File.Exists(cached),
                  "unlocked stale Win11 cache DLL is pruned automatically on next startup");
            Check(Path.GetFileName(cached).StartsWith("TDockWin11Tap-", StringComparison.OrdinalIgnoreCase),
                  "Win11 runtime cache uses TDockWin11Tap prefix");

            IntPtr handle = LoadLibraryEx(cached, IntPtr.Zero, 0x1100);
            Check(handle != IntPtr.Zero, "load packaged TDockWin11Tap.dll in test process");
            try {
                Win11Effects.VerifyBackend(handle);
            } finally {
                FreeLibrary(handle);
            }
            Console.WriteLine("PASS: Win11 backend version export verified");

            var uninstall = Assembly.LoadFile(Path.Combine(dir, "TDock-Uninstall.exe"));
            var cleanup = uninstall.GetType("TDock.PortableCleanup");
            const BindingFlags flags = BindingFlags.Instance | BindingFlags.NonPublic;
            var manifest = Activator.CreateInstance(cleanup, flags, null, new object[] { dir, null }, null);
            foreach (var name in new[] { "README.md", "TDock.exe", "TDockWin11Tap.dll" }) {
                Check((bool)cleanup.GetMethod("MatchesPackageFile", flags).Invoke(manifest, new object[] { name }),
                      "Win11 manifest matches " + name);
            }
            cleanup.GetMethod("VerifyPackage", flags).Invoke(manifest, null);
            Console.WriteLine("PASS: Win11 PortableCleanup.VerifyPackage");

            // Verify PortableCleanup removes TDockWin11Tap-<64hex>.dll runtime cache cleanly.
            string fakeAppData = Path.Combine(temp, "uninstall-win11-appdata");
            string runtimeDir = Path.Combine(fakeAppData, "TDock", "Runtime");
            Directory.CreateDirectory(runtimeDir);
            string fakeCache = Path.Combine(runtimeDir, "TDockWin11Tap-" + fingerprint + ".dll");
            File.WriteAllBytes(fakeCache, new byte[] { 1, 2, 3, 4 });
            string[] retained = (string[])cleanup.GetMethod("RemoveRuntime", BindingFlags.Static | BindingFlags.NonPublic)
                .Invoke(null, new object[] { fakeAppData, null });
            Check(retained.Length == 0 && !Directory.Exists(Path.Combine(fakeAppData, "TDock")),
                  "Win11 uninstaller removes TDockWin11Tap runtime cache directory");
        }

        private static void TestDiagSlotScanning() {
            var effects = new Win11Effects();
            bool probedAny;
            bool completedSweep;

            // 1. Taskbar beyond slot 16 (long-running Explorer with File Explorer XAML tabs).
            int calls = 0;
            bool ok = effects.ScanDiagSlots(1001, slot => {
                ++calls;
                return slot == 42 ? Win11Effects.DiagProbeOutcome.Connected : Win11Effects.DiagProbeOutcome.NotFound;
            }, out probedAny, out completedSweep);
            Check(ok && calls == 42 && !completedSweep,
                  "ScanDiagSlots connects to taskbar slot above 16 on first pass");

            // 2. Many live non-taskbar XAML slots (1..10) + taskbar at slot 85 resumes without re-probing.
            var visited = new System.Collections.Generic.List<int>();
            ok = effects.ScanDiagSlots(2002, slot => {
                visited.Add(slot);
                if (slot <= 10) return Win11Effects.DiagProbeOutcome.NoTaskbar;
                return slot == 85 ? Win11Effects.DiagProbeOutcome.Connected : Win11Effects.DiagProbeOutcome.NotFound;
            }, out probedAny, out completedSweep);
            Check(!ok && probedAny && !completedSweep && visited.Count == Win11Effects.MaxLiveProbesPerPass &&
                  visited[visited.Count - 1] == Win11Effects.MaxLiveProbesPerPass,
                  "ScanDiagSlots yields after MaxLiveProbesPerPass live non-taskbar slots");

            var pass2 = new System.Collections.Generic.List<int>();
            ok = effects.ScanDiagSlots(2002, slot => {
                pass2.Add(slot);
                if (slot <= 10) return Win11Effects.DiagProbeOutcome.NoTaskbar;
                return slot == 85 ? Win11Effects.DiagProbeOutcome.Connected : Win11Effects.DiagProbeOutcome.NotFound;
            }, out probedAny, out completedSweep);
            Check(ok && pass2[0] == Win11Effects.MaxLiveProbesPerPass + 1 && pass2[pass2.Count - 1] == 85,
                  "ScanDiagSlots resumes from next slot without re-probing earlier non-taskbar slots");

            // 3. Explorer PID change resets scan cursor to slot 1 even mid-scan.
            ok = effects.ScanDiagSlots(3003, slot => slot <= 8 ? Win11Effects.DiagProbeOutcome.NoTaskbar : Win11Effects.DiagProbeOutcome.NotFound,
                                       out probedAny, out completedSweep);
            Check(!ok && !completedSweep, "ScanDiagSlots pauses mid-scan on PID 3003");
            int firstSlotAfterRestart = 0;
            ok = effects.ScanDiagSlots(4004, slot => {
                if (firstSlotAfterRestart == 0) firstSlotAfterRestart = slot;
                return slot == 1 ? Win11Effects.DiagProbeOutcome.Connected : Win11Effects.DiagProbeOutcome.NotFound;
            }, out probedAny, out completedSweep);
            Check(ok && firstSlotAfterRestart == 1,
                  "ScanDiagSlots resets to slot 1 when Explorer PID changes");

            // 4. Full wrap clears skipped slots so a late-initializing taskbar on slot 1 is found.
            ok = effects.ScanDiagSlots(5005, slot => slot == 1 ? Win11Effects.DiagProbeOutcome.NoTaskbar : Win11Effects.DiagProbeOutcome.NotFound,
                                       out probedAny, out completedSweep);
            Check(!ok && probedAny && completedSweep, "ScanDiagSlots completes full sweep and wraps");
            ok = effects.ScanDiagSlots(5005, slot => slot == 1 ? Win11Effects.DiagProbeOutcome.Connected : Win11Effects.DiagProbeOutcome.NotFound,
                                       out probedAny, out completedSweep);
            Check(ok, "ScanDiagSlots retries slot 1 after full sweep wrap");
        }

        [STAThread]
        private static int Main(string[] args) {
            try {
                TestWin11Package(args[0], args[1]);
                TestStartup(args[1]);
                TestWin11Panel();
                TestProtocolAndRediscovery();
                TestDiagSlotScanning();
                return 0;
            } catch (Exception e) {
                Console.Error.WriteLine(e);
                return 1;
            }
        }
    }
}
