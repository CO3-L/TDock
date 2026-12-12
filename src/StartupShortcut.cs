using System;
using System.IO;
using System.Runtime.InteropServices;

namespace TDock {
    internal static class StartupShortcut {
        internal const string FileName = "TDock.lnk";
        private const string StartupArgument = "--startup";

        internal static string ShortcutPath {
            get {
                string folder = Environment.GetFolderPath(Environment.SpecialFolder.Startup);
                if (String.IsNullOrEmpty(folder)) throw new IOException("无法找到启动文件夹。");
                return Path.Combine(folder, FileName);
            }
        }

        internal static string ReadTarget(string path) {
            object shell = Activator.CreateInstance(Type.GetTypeFromProgID("WScript.Shell", true));
            try {
                dynamic shortcut = ((dynamic)shell).CreateShortcut(path);
                try {
                    return (string)shortcut.TargetPath;
                } finally {
                    Marshal.FinalReleaseComObject(shortcut);
                }
            } finally {
                Marshal.FinalReleaseComObject(shell);
            }
        }

        internal static string Target(string path) {
            if (!File.Exists(path)) return null;
            if ((File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
                throw new IOException("自启快捷方式指向其他位置。");
            string target = ReadTarget(path);
            if (String.IsNullOrWhiteSpace(target) || target.IndexOfAny(Path.GetInvalidPathChars()) >= 0 ||
                !Path.IsPathRooted(target) || !String.Equals(Path.GetFileName(target), "TDock.exe", StringComparison.OrdinalIgnoreCase))
                throw new IOException("无法确认自启快捷方式的目标。");
            return target;
        }

        internal static bool IsCurrent(string target, string executable) {
            return String.Equals(target, executable, StringComparison.OrdinalIgnoreCase);
        }

        internal static void SetEnabled(string path, string executable, bool enable, Func<string, bool> confirmSwitch) {
            string existing = Target(path);
            if (!enable) {
                if (IsCurrent(existing, executable)) File.Delete(path);
                return;
            }
            if (IsCurrent(existing, executable)) return;
            if (existing != null && !confirmSwitch(existing)) return;

            string folder = Path.GetDirectoryName(path);
            Directory.CreateDirectory(folder);
            string temporary = Path.Combine(folder, "TDock-" + Guid.NewGuid().ToString("N") + ".lnk");
            try {
                WriteShortcut(temporary, executable);
                if (!IsCurrent(Target(temporary), executable) || !IsCurrent(Target(path), existing))
                    throw new IOException("自启快捷方式发生变化，请重试。");
                // A same-directory rename does not require copying the old link's ACL.
                const uint ReplaceExisting = 1;
                if (!MoveFileEx(temporary, path, existing == null ? 0u : ReplaceExisting))
                    throw new IOException("无法保存自启快捷方式。", new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error()));
            } finally {
                File.Delete(temporary);
            }
        }

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool MoveFileEx(string source, string destination, uint flags);

        private static void WriteShortcut(string path, string executable) {
            object shell = Activator.CreateInstance(Type.GetTypeFromProgID("WScript.Shell", true));
            try {
                dynamic shortcut = ((dynamic)shell).CreateShortcut(path);
                try {
                    shortcut.TargetPath = executable;
                    shortcut.Arguments = StartupArgument;
                    shortcut.WorkingDirectory = Path.GetDirectoryName(executable);
                    shortcut.Description = "TDock · Windows 任务栏动画";
                    shortcut.Save();
                } finally {
                    Marshal.FinalReleaseComObject(shortcut);
                }
            } finally {
                Marshal.FinalReleaseComObject(shell);
            }
        }
    }
}
