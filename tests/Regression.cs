using System;
using System.IO;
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
        private static int configurations;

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
                    case 2: m.Result = (IntPtr)NativeEffects.BackendVersion; return;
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
            }
            using (var panel = new TrayPanel(990, true)) {
                int commits = 0;
                panel.Duration.Committed += (s, e) => ++commits;
                var reset = (LinkLabel)typeof(TrayPanel).GetField("resetDuration", flags).GetValue(panel);
                typeof(LinkLabel).GetMethod("OnLinkClicked", flags).Invoke(reset,
                    new object[] { new LinkLabelLinkClickedEventArgs(reset.Links[0]) });
                Check(panel.Duration.Milliseconds == 720 && commits == 1, "reset duration commits once");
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
            string cached = RuntimeLibrary.Prepare(dll, temp, fingerprint);
            var handle = LoadLibraryEx(cached, IntPtr.Zero, 0x1100);
            Check(handle != IntPtr.Zero, "load packaged DLL in test process");
            try { NativeEffects.VerifyBackend(handle); }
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
        }

        [STAThread]
        private static int Main(string[] args) {
            try {
                TestPackage(args[0], args[1]);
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
