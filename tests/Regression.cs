using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Net;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows.Forms;

namespace TDock {
    // No real taskbar, Startup folder, or RunOnce entry is used.
    internal sealed class Regression : NativeWindow {
        private static readonly uint MessageId = RegisterWindowMessage("TDock.Native.Control.v2");
        private static readonly ManualResetEvent Ready = new ManualResetEvent(false);
        private static readonly ManualResetEvent Delivered = new ManualResetEvent(false);
        private static IntPtr receiver;
        private static volatile bool animation;
        private static volatile bool stopped;
        private static int configurations;

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern uint RegisterWindowMessage(string name);
        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern bool PostMessage(IntPtr hwnd, int msg, IntPtr w, IntPtr l);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
        private static extern IntPtr LoadLibraryEx(string path, IntPtr reserved, uint flags);
        [DllImport("kernel32.dll", SetLastError = true, ExactSpelling = true)]
        private static extern IntPtr GetProcAddress(IntPtr module, [MarshalAs(UnmanagedType.LPStr)] string name);
        [DllImport("kernel32.dll")]
        private static extern bool FreeLibrary(IntPtr module);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr OpenFileMapping(uint access, bool inherit, string name);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern IntPtr MapViewOfFile(IntPtr mapping, uint access, uint high, uint low, UIntPtr bytes);
        [DllImport("kernel32.dll")]
        private static extern bool UnmapViewOfFile(IntPtr address);
        [DllImport("kernel32.dll")]
        private static extern bool CloseHandle(IntPtr handle);

        [UnmanagedFunctionPointer(CallingConvention.Winapi)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private delegate bool KnownExplorerCheck(ref Guid pdb, uint age, uint imageSize);

        private static void Check(bool ok, string name) {
            if (!ok) throw new Exception(name);
            Console.WriteLine("PASS: " + name);
        }

        protected override void WndProc(ref Message m) {
            if (m.Msg == 0x8012) { Application.ExitThread(); return; }
            if (m.Msg == MessageId) {
                switch (m.WParam.ToInt32()) {
                    case 2: m.Result = (IntPtr)NativeEffects.BackendVersion; return;
                    case 3: stopped = true; m.Result = (IntPtr)0x54440002; return;
                    case 5: m.Result = (IntPtr)CenterState.Centered; return;
                    case 4:
                        if (++configurations == 2) Thread.Sleep(1600);
                        animation = (m.LParam.ToInt32() & 0x10000) != 0;
                        if (configurations == 2) Delivered.Set();
                        m.Result = (IntPtr)0x54440001;
                        return;
                }
            }
            base.WndProc(ref m);
        }

        private static void Receive() {
            var host = new Regression();
            host.CreateHandle(new CreateParams { Parent = new IntPtr(-3) });
            receiver = host.Handle;
            Ready.Set();
            Application.Run();
            host.DestroyHandle();
        }

        private static void TestDelayedReply() {
            var thread = new Thread(Receive) { IsBackground = true };
            thread.SetApartmentState(ApartmentState.STA);
            thread.Start();
            Check(Ready.WaitOne(5000), "message-only receiver");
            try {
                var effects = new NativeEffects();
                Check(effects.SyncTaskList(receiver, true, true, 720).State == EffectState.On && animation, "initial state");
                Check(effects.SyncTaskList(receiver, false, true, 720).State == EffectState.Waiting, "timeout");
                Check(Delivered.WaitOne(3000) && !animation, "late configuration applied");
                Check(effects.SyncTaskList(receiver, true, true, 720).State == EffectState.On && animation, "reconcile after timeout");
                effects.SyncTaskList(receiver, true, true, 720);
                Check(configurations == 3, "no redundant configuration");
                var fallback = typeof(NativeEffects).GetMethod("SyncWithoutAnimation",
                    BindingFlags.Instance | BindingFlags.NonPublic);
                var waiting = (EffectResult)fallback.Invoke(effects, new object[] { receiver, true, 720, true, "retry", false });
                Check(waiting.State == EffectState.Waiting && !waiting.AnimationFailed && waiting.SymbolWaiting &&
                      waiting.Center == CenterState.Centered && !animation, "network wait preserves centering");
                waiting = (EffectResult)fallback.Invoke(effects, new object[] { receiver, false, 720, true, "retry", false });
                Check(waiting.Center == CenterState.Off && waiting.SymbolWaiting && stopped,
                      "centering can be disabled while waiting for symbols");
                stopped = false;
                var fatalCleanup = typeof(NativeEffects).GetMethod("FatalWithCleanup",
                    BindingFlags.Instance | BindingFlags.NonPublic);
                var detached = (EffectResult)fatalCleanup.Invoke(effects, new object[] {
                    receiver, true, EffectState.Unsupported, "layout unsupported"
                });
                Check(detached.State == EffectState.Unsupported && stopped,
                      "fatal layout check detaches active backend");
                effects.Dispose();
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

        private static void TestPanel() {
            const BindingFlags flags = BindingFlags.Instance | BindingFlags.NonPublic;
            using (var app = new TrayApplication(null)) {
                var show = typeof(TrayApplication).GetMethod("ShowResult", flags);
                var status = typeof(TrayApplication).GetField("panelStatus", flags);
                var failure = (EffectResult)typeof(NativeEffects).GetMethod("Failure", BindingFlags.Static | BindingFlags.NonPublic)
                    .Invoke(null, new object[] { 0x54440003UL, true, true, CenterState.Waiting });
                Check(failure.AnimationFailed, "animation-only compatibility failure");
                show.Invoke(app, new object[] { failure, true });
                var menu = (TrayPanel)typeof(TrayApplication).GetMethod("EnsurePanel", flags).Invoke(app, null);
                Check(!menu.AnimationSwitch.Enabled && (string)status.GetValue(app) == "", "no unsupported build banner");
                show.Invoke(app, new object[] { new EffectResult(EffectState.Off, "", CenterState.Centered), true });
                Check(!menu.AnimationSwitch.Enabled && (string)status.GetValue(app) == "", "centering keeps the compact menu");
                var error = new EffectResult(EffectState.Error, "Animation error", CenterState.Waiting, true);
                show.Invoke(app, new object[] { error, true });
                show.Invoke(app, new object[] { new EffectResult(EffectState.Off, "", CenterState.Centered), true });
                Check((string)status.GetValue(app) == error.Message, "actionable error survives centering");
                show.Invoke(app, new object[] { new EffectResult(EffectState.On, "", CenterState.Centered), true });
                Check((string)status.GetValue(app) == "", "successful animation clears issue");

                var centerReqField = typeof(TrayApplication).GetField("centerRequested", flags);
                var centerPendingField = typeof(TrayApplication).GetField("centerChangePending", flags);
                var centerTextField = typeof(TrayApplication).GetField("centerStatusText", flags);
                var pendingCenterMsgField = typeof(TrayApplication).GetField("pendingCenterMessage", flags);
                centerReqField.SetValue(app, false);
                centerPendingField.SetValue(app, true);
                show.Invoke(app, new object[] {
                    new EffectResult(EffectState.Waiting, "动画资源下载中断，将自动重试。", CenterState.Off, false, true),
                    false
                });
                Check(!(bool)centerPendingField.GetValue(app) && (string)centerTextField.GetValue(app) == "" &&
                      (string)status.GetValue(app) == "动画资源下载中断，将自动重试。",
                      "disabling center during symbol wait keeps retry banner without pending layout status");

                centerReqField.SetValue(app, true);
                centerPendingField.SetValue(app, true);
                show.Invoke(app, new object[] {
                    new EffectResult(EffectState.Waiting, "动画资源下载中断，将自动重试。", CenterState.Waiting, false, true),
                    true
                });
                Check((string)pendingCenterMsgField.GetValue(app) == "正在等待任务栏排版…" &&
                      (string)status.GetValue(app) == "动画资源下载中断，将自动重试。",
                      "enabling center during symbol wait keeps separate center and symbol messages");
            }
            using (var panel = new TrayPanel(990, true)) {
                int commits = 0;
                panel.Duration.Committed += (s, e) => ++commits;
                var layout = (TableLayoutPanel)typeof(TrayPanel).GetField("layout", flags).GetValue(panel);
                var title = (Label)layout.GetControlFromPosition(0, 0);
                Check(title.Text == "TDock", "panel title omits version number");
                var reset = (TrayResetPill)typeof(TrayPanel).GetField("resetDuration", flags).GetValue(panel);
                var durationLayout = (TableLayoutPanel)typeof(TrayPanel).GetField("durationLayout", flags).GetValue(panel);
                var getState = typeof(Control).GetMethod("GetState", flags);
                Check((bool)getState.Invoke(reset, new object[] { 2 }), "reset pill marked visible when duration differs");
                int pillHeightBeforeScale = reset.Height;
                panel.Scale(new System.Drawing.SizeF(1.5f, 1.5f));
                Check(reset.Height == pillHeightBeforeScale &&
                      durationLayout.RowStyles[0].Height >= reset.Height + reset.Margin.Vertical,
                      "reset pill avoids double DPI scaling and fits header row");
                typeof(Button).GetMethod("OnClick", flags).Invoke(reset, new object[] { EventArgs.Empty });
                Check(panel.Duration.Milliseconds == 720 && commits == 1 && !(bool)getState.Invoke(reset, new object[] { 2 }),
                    "reset duration commits once and hides pill");
            }
        }

        private static void TestPackage(string dir, string temp) {
            string dll = Path.Combine(dir, "TDockNative.dll");
            string fingerprint;
            using (var reader = new StreamReader(Assembly.LoadFile(Path.Combine(dir, "TDock.exe"))
                       .GetManifestResourceStream("TDock.NativeSHA256"))) fingerprint = reader.ReadToEnd().Trim();
            bool rejected = false;
            try { RuntimeLibrary.Prepare(dll, temp, new string('0', 64)); }
            catch (IOException) { rejected = true; }
            Check(rejected, "mismatched fingerprint rejected");
            string staleUnlocked = Path.Combine(temp, "TDockNative-" + new string('A', 64) + ".dll");
            string staleLocked = Path.Combine(temp, "TDockNative-" + new string('B', 64) + ".dll");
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
                  "startup prunes unlocked stale Win10 cache DLLs while skipping locked and unrelated files");
            RuntimeLibrary.Prepare(dll, temp, fingerprint);
            Check(!File.Exists(staleLocked) && File.Exists(cached),
                  "unlocked stale Win10 cache DLL is pruned automatically on next startup");
            var handle = LoadLibraryEx(cached, IntPtr.Zero, 0x1100);
            Check(handle != IntPtr.Zero, "load packaged DLL in test process");
            try {
                NativeEffects.VerifyBackend(handle);
                IntPtr knownAddr = GetProcAddress(handle, "TDockHasKnownExplorerBuild");
                Check(knownAddr != IntPtr.Zero, "export TDockHasKnownExplorerBuild");
                var knownCheck = (KnownExplorerCheck)Marshal.GetDelegateForFunctionPointer(knownAddr, typeof(KnownExplorerCheck));
                Guid bogus = Guid.NewGuid();
                Check(!knownCheck(ref bogus, 1, 0x5ca000), "reject unknown explorer GUID");
                Guid known7940 = new Guid("bd61da29-9426-e991-ee3c-c9d082775498");
                Check(knownCheck(ref known7940, 1, 0x5ca000), "recognize verified Explorer 19041.7940");
            }
            finally { FreeLibrary(handle); }
            Console.WriteLine("PASS: backend protocol");
            var uninstall = Assembly.LoadFile(Path.Combine(dir, "TDock-Uninstall.exe"));
            var cleanup = uninstall.GetType("TDock.PortableCleanup");
            const BindingFlags flags = BindingFlags.Instance | BindingFlags.NonPublic;
            var manifest = Activator.CreateInstance(cleanup, flags, null, new object[] { dir, null }, null);
            foreach (var name in new[] { "README.md", "TDock.exe", "TDockNative.dll", "MinHook-LICENSE.txt" })
                Check((bool)cleanup.GetMethod("MatchesPackageFile", flags).Invoke(manifest, new object[] { name }), "manifest " + name);
            var guard = uninstall.GetType("TDock.PortableUninstall").GetMethod("RequireCleanupLock",
                BindingFlags.Static | BindingFlags.NonPublic);
            bool busy = false;
            try { guard.Invoke(null, new object[] { null, "retry-path" }); }
            catch (TargetInvocationException e) {
                busy = e.InnerException is IOException && e.InnerException.Message.Contains("retry-path");
            }
            Check(busy, "busy cleanup stops with retry path");
            guard.Invoke(null, new object[] { new string[0], "retry-path" });

            // Verify PortableCleanup cleans cached symbol files as well as runtime cache.
            string fakeAppData = Path.Combine(temp, "uninstall-appdata");
            string symDir = Path.Combine(fakeAppData, "TDock", "Symbols");
            string symTmpDir = Path.Combine(symDir, "tmp-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(symTmpDir);
            File.WriteAllBytes(Path.Combine(symDir, "BD61DA299426E991EE3CC9D082775498-1.sym"), new byte[84]);
            File.WriteAllText(Path.Combine(symTmpDir, "explorer.pdb"), "dummy");
            string[] retained = (string[])cleanup.GetMethod("RemoveRuntime", BindingFlags.Static | BindingFlags.NonPublic)
                .Invoke(null, new object[] { fakeAppData, null });
            Check(retained.Length == 0 && !Directory.Exists(Path.Combine(fakeAppData, "TDock")),
                "uninstall removes cached symbols directory");
        }

        private sealed class FragmentedStream : MemoryStream {
            internal FragmentedStream(byte[] bytes) : base(bytes) { }
            public override int Read(byte[] buffer, int offset, int count) {
                return base.Read(buffer, offset, Position < 32 ? Math.Min(count, 3) : count);
            }
        }

        private static void TestPdbDownload(string temp) {
            // The Framework compiler generates an independent MSF 7.0 file for this test executable.
            byte[] bytes = File.ReadAllBytes(Path.Combine(temp, "Regression.pdb"));
            using (var manager = new ExplorerSymbolManager())
            using (var output = new MemoryStream()) {
                manager.CopyPdb(new FragmentedStream(bytes), output, bytes.Length);
                Check(bytes.SequenceEqual(output.ToArray()), "real compiler PDB with fragmented signature");
                bool interrupted = false;
                try { manager.CopyPdb(new MemoryStream(bytes, 0, 32), Stream.Null, bytes.Length); }
                catch (WebException e) { interrupted = e.Status == WebExceptionStatus.ReceiveFailure; }
                Check(interrupted, "incomplete HTTP response is retryable");
                bool truncated = false;
                try { manager.CopyPdb(new MemoryStream(bytes, 0, 31), Stream.Null, -1); }
                catch (InvalidDataException) { truncated = true; }
                Check(truncated, "reject a 31-byte signature");
                bytes[26] ^= 1;
                bool invalid = false;
                try { manager.CopyPdb(new FragmentedStream(bytes), Stream.Null, -1); }
                catch (InvalidDataException) { invalid = true; }
                Check(invalid, "reject corrupt PDB signature");
            }
        }

        private static void TestSymbolRetries(string explorer, string temp) {
            string cacheDir = Path.Combine(temp, "retry-cache");
            int attempts = 0;
            long now = 0;
            bool offline = true;
            using (var manager = new ExplorerSymbolManager(@"Local\TDock.Test." + Guid.NewGuid().ToString("N"),
                (id, file) => {
                    Interlocked.Increment(ref attempts);
                    if (offline) throw new WebException("Offline", WebExceptionStatus.NameResolutionFailure);
                    throw new InvalidDataException("Invalid PDB header.");
                }, () => Interlocked.Read(ref now))) {
                string wait, error;
                Check(manager.Prepare(explorer, cacheDir, (g,a,s) => true, out wait, out error) == SymbolPrepareState.Ready &&
                    attempts == 0, "known builds never download symbols");
                int[] delays = { 15, 30, 60, 120, 240, 300, 300 };
                int expected = 0;
                foreach (int seconds in delays) {
                    string initial;
                    ++expected;
                    Check(manager.Prepare(explorer, cacheDir, null, out initial, out error) == SymbolPrepareState.Pending &&
                        SpinWait.SpinUntil(() => {
                            string status;
                            return manager.TryGetWaitMessage(out status) && status != initial;
                        }, 5000) && attempts == expected, "schedule retry in " + seconds + "s");
                    now += (seconds - 1) * Stopwatch.Frequency;
                    Check(manager.Prepare(explorer, cacheDir, null, out wait, out error) == SymbolPrepareState.Pending &&
                        attempts == expected && error == "", "no extra request before retry");
                    if (expected < delays.Length) now += Stopwatch.Frequency;
                }
                offline = false;
                manager.ResetRetry();
                Check(manager.Prepare(explorer, cacheDir, null, out wait, out error) == SymbolPrepareState.Pending &&
                    SpinWait.SpinUntil(() => {
                        string status;
                        return !manager.TryGetWaitMessage(out status);
                    }, 5000) &&
                    manager.Prepare(explorer, cacheDir, null, out wait, out error) == SymbolPrepareState.Failed &&
                    attempts == expected + 1, "manual restart skips remaining delay and corrupt download stops retries");
            }
            Check(ExplorerSymbolManager.IsTransient(WebExceptionStatus.ProtocolError, 503) &&
                  ExplorerSymbolManager.IsTransient(WebExceptionStatus.ProtocolError, 429) &&
                  !ExplorerSymbolManager.IsTransient(WebExceptionStatus.ProtocolError, 404) &&
                  !ExplorerSymbolManager.IsTransient(WebExceptionStatus.TrustFailure, 0),
                  "retry temporary service failures only");

            // A stale download failing after ResetRetry must not poison a subsequent re-enable.
            string cancelCacheDir = Path.Combine(temp, "cancel-cache");
            string staleTmp = Path.Combine(cancelCacheDir, "tmp-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(staleTmp);
            Directory.SetLastWriteTimeUtc(staleTmp, DateTime.UtcNow.AddMinutes(-30));
            var firstStarted = new ManualResetEventSlim(false);
            var releaseFirst = new ManualResetEventSlim(false);
            var firstFinished = new ManualResetEventSlim(false);
            int raceAttempts = 0;
            using (var manager = new ExplorerSymbolManager(@"Local\TDock.Test." + Guid.NewGuid().ToString("N"),
                (id, file) => {
                    int call = Interlocked.Increment(ref raceAttempts);
                    if (call == 1) {
                        firstStarted.Set();
                        releaseFirst.Wait(5000);
                        try { throw new InvalidDataException("Stale failure"); }
                        finally { firstFinished.Set(); }
                    }
                    throw new WebException("Second attempt", WebExceptionStatus.Timeout);
                }, () => 0)) {
                string wait, error;
                Check(manager.Prepare(explorer, cancelCacheDir, null, out wait, out error) == SymbolPrepareState.Pending &&
                      firstStarted.Wait(5000), "in-flight download starts");
                Check(!Directory.Exists(staleTmp), "stale symbol temp directory pruned");
                manager.ResetRetry();
                releaseFirst.Set();
                Check(firstFinished.Wait(5000), "canceled download exits");
                Thread.Sleep(50);
                Check(manager.Prepare(explorer, cancelCacheDir, null, out wait, out error) == SymbolPrepareState.Pending &&
                      error == "" && SpinWait.SpinUntil(() => Volatile.Read(ref raceAttempts) == 2, 5000),
                      "stale failure after ResetRetry does not poison next enable");
            }
        }

        private static void TestOnlineSymbols(string explorer, ExplorerPeIdentity id, string temp) {
            string cacheDir = Path.Combine(temp, "online-cache");
            string mapping = @"Local\TDock.Test." + Guid.NewGuid().ToString("N");
            string wait, error;
            using (var manager = new ExplorerSymbolManager(mapping)) {
                Check(manager.Prepare(explorer, cacheDir, null, out wait, out error) == SymbolPrepareState.Pending,
                    "start real Microsoft symbol download without the known table");
                var timer = Stopwatch.StartNew();
                SymbolPrepareState result;
                do {
                    Thread.Sleep(200);
                    result = manager.Prepare(explorer, cacheDir, null, out wait, out error);
                } while (result == SymbolPrepareState.Pending && timer.Elapsed.TotalSeconds < 75);
                if (result != SymbolPrepareState.Ready) throw new Exception(error + wait);
                ExplorerSymbolMap map;
                Check(ExplorerSymbolManager.TryReadCache(cacheDir, id, out map) && map.Matches(id),
                    "resolve and cache matching Microsoft Explorer symbols");
            }
            using (var manager = new ExplorerSymbolManager(mapping, (i, file) => { throw new Exception("Offline"); })) {
                Check(manager.Prepare(explorer, cacheDir, null, out wait, out error) == SymbolPrepareState.Ready,
                    "reuse real Explorer cache offline");
            }
        }

        private static void TestExplorerSymbols(string temp, bool online) {
            Check(Marshal.SizeOf(typeof(ExplorerSymbolMap)) == ExplorerSymbolMap.ByteSize, "ExplorerSymbolMap binary size");
            string explorer = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "explorer.exe");
            ExplorerPeIdentity id;
            Check(ExplorerSymbolManager.TryReadExplorerIdentity(explorer, out id) &&
                  id.PdbGuid != Guid.Empty && id.ImageSize > 0 &&
                  String.Equals(id.PdbName, "explorer.pdb", StringComparison.OrdinalIgnoreCase),
                "read system explorer.exe CodeView identity");

            string cacheDir = Path.Combine(temp, "sym-cache");
            var sample = new ExplorerSymbolMap {
                Magic = ExplorerSymbolMap.ExpectedMagic,
                Version = ExplorerSymbolMap.ExpectedVersion,
                Pdb = id.PdbGuid,
                Age = id.Age,
                ImageSize = id.ImageSize,
                TimeDateStamp = id.TimeDateStamp,
                DrawButtonRva = 0x480f0
            };
            ExplorerSymbolManager.TryWriteCache(cacheDir, id, sample);
            ExplorerSymbolMap loaded;
            Check(ExplorerSymbolManager.TryReadCache(cacheDir, id, out loaded) &&
                  loaded.DrawButtonRva == sample.DrawButtonRva && loaded.Matches(id),
                "symbol cache round-trip");

            ExplorerPeIdentity other = id;
            other.ImageSize += 0x1000;
            Check(!ExplorerSymbolManager.TryReadCache(cacheDir, other, out loaded),
                "symbol cache rejects mismatched ImageSize");

            string testMapName = @"Local\TDock.ExplorerSymbols.Test." + Guid.NewGuid().ToString("N");
            var manager = new ExplorerSymbolManager(testMapName);
            using (manager) {
                string waitMsg, errMsg;
                Check(manager.Prepare(explorer, cacheDir, (g, a, s) => false, out waitMsg, out errMsg) == SymbolPrepareState.Ready,
                    "symbol manager publishes cached symbols offline");
                IntPtr mapping = OpenFileMapping(0x0004, false, testMapName);
                Check(mapping != IntPtr.Zero, "open published symbol mapping");
                try {
                    IntPtr view = MapViewOfFile(mapping, 0x0004, 0, 0, new UIntPtr(ExplorerSymbolMap.ByteSize));
                    Check(view != IntPtr.Zero, "map published symbol bytes");
                    try {
                        byte[] raw = new byte[ExplorerSymbolMap.ByteSize];
                        Marshal.Copy(view, raw, 0, raw.Length);
                        ExplorerSymbolMap published;
                        Check(ExplorerSymbolMap.TryFromBytes(raw, out published) &&
                              published.Matches(id) && published.DrawButtonRva == sample.DrawButtonRva,
                              "published symbol mapping matches expected layout");
                    } finally {
                        UnmapViewOfFile(view);
                    }
                } finally {
                    CloseHandle(mapping);
                }
            }
            Check(!manager.Publish(id, sample), "disposed symbol manager rejects late publish");
            TestPdbDownload(temp);
            TestSymbolRetries(explorer, temp);
            if (online) TestOnlineSymbols(explorer, id, temp);
        }

        [STAThread]
        private static int Main(string[] args) {
            try {
                TestPackage(args[0], args[1]);
                TestExplorerSymbols(args[1], args.Length > 2 && Boolean.Parse(args[2]));
                TestStartup(args[1]);
                TestPanel();
                TestDelayedReply();
                return 0;
            } catch (Exception e) {
                Console.Error.WriteLine(e);
                return 1;
            }
        }
    }
}
