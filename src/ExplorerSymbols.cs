using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Net;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

namespace TDock {
    internal enum SymbolPrepareState {
        Ready,
        Pending,
        Failed
    }

    internal struct ExplorerPeIdentity : IEquatable<ExplorerPeIdentity> {
        internal Guid PdbGuid;
        internal uint Age;
        internal uint ImageSize;
        internal uint TimeDateStamp;
        internal string PdbName;

        internal string SymbolKey {
            get {
                return PdbGuid.ToString("N").ToUpperInvariant() + "-" + Age.ToString("X", CultureInfo.InvariantCulture);
            }
        }

        internal string ServerDirectory {
            get {
                return PdbGuid.ToString("N").ToUpperInvariant() + Age.ToString("X", CultureInfo.InvariantCulture);
            }
        }

        public bool Equals(ExplorerPeIdentity other) {
            return PdbGuid == other.PdbGuid && Age == other.Age && ImageSize == other.ImageSize &&
                   TimeDateStamp == other.TimeDateStamp &&
                   String.Equals(PdbName, other.PdbName, StringComparison.OrdinalIgnoreCase);
        }
    }

    [StructLayout(LayoutKind.Sequential, Pack = 4)]
    internal struct ExplorerSymbolMap {
        internal const uint ExpectedMagic = 0x4D595354;  // "TSYM"
        internal const uint ExpectedVersion = 1;
        internal const int ByteSize = 84;

        internal uint Magic;
        internal uint Version;
        internal Guid Pdb;
        internal uint Age;
        internal uint ImageSize;
        internal uint TimeDateStamp;
        internal uint DrawButtonRva;
        internal uint RenderRva;
        internal uint GetGroupRva;
        internal uint GetAppIdRva;
        internal uint GetShortcutRva;
        internal uint TaskButtonVtableRva;
        internal uint TaskGroupVtableRva;
        internal uint OverlayDrawRva;
        internal uint GetStatesRva;
        internal uint CanAnimateRva;
        internal uint RemoveTaskItemRva;
        internal uint Reserved;

        internal bool Matches(ExplorerPeIdentity identity) {
            return Magic == ExpectedMagic && Version == ExpectedVersion &&
                   Pdb == identity.PdbGuid && Age == identity.Age &&
                   ImageSize == identity.ImageSize && TimeDateStamp == identity.TimeDateStamp &&
                   DrawButtonRva != 0;
        }

        internal byte[] ToBytes() {
            byte[] buffer = new byte[ByteSize];
            GCHandle handle = GCHandle.Alloc(buffer, GCHandleType.Pinned);
            try {
                Marshal.StructureToPtr(this, handle.AddrOfPinnedObject(), false);
            } finally {
                handle.Free();
            }
            return buffer;
        }

        internal static bool TryFromBytes(byte[] buffer, out ExplorerSymbolMap map) {
            map = default(ExplorerSymbolMap);
            if (buffer == null || buffer.Length != ByteSize) return false;
            GCHandle handle = GCHandle.Alloc(buffer, GCHandleType.Pinned);
            try {
                map = (ExplorerSymbolMap)Marshal.PtrToStructure(handle.AddrOfPinnedObject(), typeof(ExplorerSymbolMap));
                return map.Magic == ExpectedMagic && map.Version == ExpectedVersion;
            } finally {
                handle.Free();
            }
        }
    }

    internal sealed class ExplorerSymbolManager : IDisposable {
        internal const string MappingName = @"Local\TDock.ExplorerSymbols.v1";

        private const string SymbolServerBase = "https://msdl.microsoft.com/download/symbols/";
        private const long MaxPdbBytes = 64L * 1024 * 1024;
        private const uint PageReadWrite = 0x04;
        private const uint FileMapWrite = 0x0002;
        private const uint MoveFileReplaceExisting = 0x1;
        private const uint LoadLibrarySearchSystem32 = 0x00000800;
        private const uint SymOptUndname = 0x00000002;
        private const uint SymOptExactSymbols = 0x00000400;
        private const uint SymOptNoPrompts = 0x00080000;
        private const ulong SyntheticBaseAddress = 0x140000000UL;
        // The 'D' after SUB is a literal byte. A variable-width \x escape would consume it.
        private static readonly byte[] PdbMsfMagic = Encoding.ASCII.GetBytes("Microsoft C/C++ MSF 7.00\r\n\u001ADS\0\0\0");
        private static readonly object DbgHelpLock = new object();

        private readonly object stateLock = new object();
        private readonly string mappingName;
        private readonly Action<ExplorerPeIdentity, string> customDownload;
        private readonly Func<long> timestamp;
        private string cachedPath;
        private long cachedFileLength;
        private long cachedFileTicks;
        private ExplorerPeIdentity cachedIdentity;
        private bool hasCachedIdentity;

        private ExplorerPeIdentity publishedIdentity;
        private bool hasPublished;
        private IntPtr mappingHandle;
        private IntPtr mappingView;

        private ExplorerPeIdentity pendingIdentity;
        private bool downloading;
        private int retryGeneration = 1;
        private int activeDownloadGeneration;
        private string pendingError;
        private int retrySeconds;
        private long retryAt;
        private HttpWebRequest activeRequest;
        private bool disposed;

        internal ExplorerSymbolManager(string mappingName = MappingName,
                                       Action<ExplorerPeIdentity, string> download = null, Func<long> timestamp = null) {
            this.mappingName = mappingName;
            this.customDownload = download;
            this.timestamp = timestamp ?? Stopwatch.GetTimestamp;
        }

        internal void ResetRetry() {
            HttpWebRequest requestToAbort;
            lock (stateLock) {
                if (!downloading && retryAt == 0 && retrySeconds == 0 && pendingError == null && activeRequest == null) {
                    return;
                }
                ++retryGeneration;
                downloading = false;
                activeDownloadGeneration = 0;
                retryAt = 0;
                retrySeconds = 0;
                pendingError = null;
                requestToAbort = activeRequest;
                activeRequest = null;
            }
            if (requestToAbort != null) {
                try { requestToAbort.Abort(); } catch { }
            }
        }

        internal bool TryGetWaitMessage(out string message) {
            lock (stateLock) {
                if (downloading) {
                    message = "正在获取当前 Explorer 版本的动画符号…";
                } else if (retryAt != 0 && timestamp() < retryAt) {
                    message = "动画资源下载中断，将自动重试。";
                } else {
                    message = "";
                    return false;
                }
                return true;
            }
        }

        internal static string DefaultCacheDirectory {
            get {
                return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                    "TDock", "Symbols");
            }
        }

        internal SymbolPrepareState Prepare(string explorerPath, Func<Guid, uint, uint, bool> isKnownBuild,
                                            out string waitingMessage, out string errorMessage) {
            return Prepare(explorerPath, DefaultCacheDirectory, isKnownBuild, out waitingMessage, out errorMessage);
        }

        internal SymbolPrepareState Prepare(string explorerPath, string cacheDirectory,
                                            Func<Guid, uint, uint, bool> isKnownBuild,
                                            out string waitingMessage, out string errorMessage) {
            waitingMessage = "";
            errorMessage = "";

            ExplorerPeIdentity identity;
            if (!TryGetIdentity(explorerPath, out identity)) {
                errorMessage = "无法读取当前 Explorer 的版本信息。";
                return SymbolPrepareState.Failed;
            }
            if (isKnownBuild != null && isKnownBuild(identity.PdbGuid, identity.Age, identity.ImageSize)) {
                return SymbolPrepareState.Ready;
            }

            lock (stateLock) {
                if (disposed) return SymbolPrepareState.Failed;
                if (hasPublished && publishedIdentity.Equals(identity)) {
                    return SymbolPrepareState.Ready;
                }
                if (!downloading && !pendingIdentity.Equals(identity)) ResetRetry();
                // The normal refresh loop drives retries only while animation is requested.
                if (TryGetWaitMessage(out waitingMessage)) return SymbolPrepareState.Pending;
                if (pendingError != null) {
                    errorMessage = pendingError;
                    pendingError = null;
                    return SymbolPrepareState.Failed;
                }
            }

            ExplorerSymbolMap cachedMap;
            if (TryReadCache(cacheDirectory, identity, out cachedMap)) {
                if (Publish(identity, cachedMap)) return SymbolPrepareState.Ready;
                errorMessage = "无法共享当前 Explorer 版本的动画符号。";
                return SymbolPrepareState.Failed;
            }

            int generation;
            lock (stateLock) {
                if (disposed) return SymbolPrepareState.Failed;
                if (TryGetWaitMessage(out waitingMessage)) return SymbolPrepareState.Pending;
                generation = retryGeneration;
                activeDownloadGeneration = generation;
                downloading = true;
                pendingIdentity = identity;
            }

            string targetPath = explorerPath;
            string targetCache = cacheDirectory;
            ExplorerPeIdentity targetIdentity = identity;
            int targetGeneration = generation;
            Task.Run(() => DownloadAndResolve(targetPath, targetCache, targetIdentity, targetGeneration));
            waitingMessage = "正在获取当前 Explorer 版本的动画符号…";
            return SymbolPrepareState.Pending;
        }

        private void DownloadAndResolve(string explorerPath, string cacheDirectory, ExplorerPeIdentity identity, int generation) {
            string failure = null;
            bool retry = false;
            string tempDir = null;
            try {
                ValidateCacheDirectory(cacheDirectory);
                Directory.CreateDirectory(cacheDirectory);
                PruneStaleTempDirectories(cacheDirectory);
                tempDir = Path.Combine(cacheDirectory, "tmp-" + Guid.NewGuid().ToString("N"));
                Directory.CreateDirectory(tempDir);
                string pdbPath = Path.Combine(tempDir, identity.PdbName);
                if (customDownload != null) customDownload(identity, pdbPath);
                else DownloadPdb(identity, pdbPath, generation);
                if (IsCanceled(generation)) return;

                ExplorerSymbolMap map;
                if (!ResolveFromLocalPdb(explorerPath, tempDir, identity, out map)) {
                    failure = "当前 Explorer 符号中缺少任务栏绘制入口。";
                } else if (!IsDisposed()) {
                    TryWriteCache(cacheDirectory, identity, map);
                    if (!Publish(identity, map) && !IsDisposed()) failure = "无法共享当前 Explorer 版本的动画符号。";
                }
            } catch (OperationCanceledException) {
            } catch (WebException error) {
                using (var response = error.Response as HttpWebResponse) {
                    if (IsTransient(error.Status, response == null ? 0 : (int)response.StatusCode)) {
                        retry = true;
                    } else if (response != null && response.StatusCode == HttpStatusCode.NotFound) {
                        failure = "微软符号服务器暂未提供当前 Explorer 版本的符号，请稍后重试。";
                    } else {
                        failure = "无法下载当前 Explorer 版本的动画符号，联网后可重新开启「动画」。";
                    }
                }
            } catch (Exception error) {
                System.Diagnostics.Trace.WriteLine(error);
                failure = "无法解析当前 Explorer 版本的动画符号。";
            } finally {
                if (tempDir != null) {
                    try { Directory.Delete(tempDir, true); } catch { }
                }
                lock (stateLock) {
                    if (activeDownloadGeneration == generation) {
                        downloading = false;
                        activeDownloadGeneration = 0;
                    }
                    if (retryGeneration == generation && !disposed) {
                        pendingError = failure;
                        if (retry) {
                            retrySeconds = retrySeconds == 0 ? 15 : Math.Min(300, retrySeconds * 2);
                            retryAt = timestamp() + retrySeconds * Stopwatch.Frequency;
                        } else {
                            retrySeconds = 0;
                            retryAt = 0;
                        }
                    }
                }
            }
        }

        private static void PruneStaleTempDirectories(string cacheDirectory) {
            try {
                DateTime cutoff = DateTime.UtcNow.AddMinutes(-10);
                foreach (string dir in Directory.EnumerateDirectories(cacheDirectory, "tmp-*")) {
                    string name = Path.GetFileName(dir);
                    Guid parsed;
                    if (name == null || name.Length != 36 || !Guid.TryParseExact(name.Substring(4), "N", out parsed)) {
                        continue;
                    }
                    if (!IsLink(dir) && Directory.GetLastWriteTimeUtc(dir) < cutoff) {
                        try { Directory.Delete(dir, true); } catch { }
                    }
                }
            } catch {
            }
        }

        internal static bool IsTransient(WebExceptionStatus status, int httpStatus) {
            if (httpStatus != 0) return httpStatus == 408 || httpStatus == 429 || httpStatus >= 500;
            switch (status) {
                case WebExceptionStatus.NameResolutionFailure:
                case WebExceptionStatus.ProxyNameResolutionFailure:
                case WebExceptionStatus.ConnectFailure:
                case WebExceptionStatus.Timeout:
                case WebExceptionStatus.ConnectionClosed:
                case WebExceptionStatus.ReceiveFailure:
                case WebExceptionStatus.SendFailure:
                case WebExceptionStatus.KeepAliveFailure:
                    return true;
                default:
                    return false;
            }
        }

        private bool TryGetIdentity(string explorerPath, out ExplorerPeIdentity identity) {
            identity = default(ExplorerPeIdentity);
            try {
                var info = new FileInfo(explorerPath);
                if (!info.Exists) return false;
                long length = info.Length;
                long ticks = info.LastWriteTimeUtc.Ticks;
                lock (stateLock) {
                    if (hasCachedIdentity && String.Equals(cachedPath, explorerPath, StringComparison.OrdinalIgnoreCase) &&
                        cachedFileLength == length && cachedFileTicks == ticks) {
                        identity = cachedIdentity;
                        return true;
                    }
                }
                if (!TryReadExplorerIdentity(explorerPath, out identity)) return false;
                lock (stateLock) {
                    cachedPath = explorerPath;
                    cachedFileLength = length;
                    cachedFileTicks = ticks;
                    cachedIdentity = identity;
                    hasCachedIdentity = true;
                }
                return true;
            } catch (IOException) {
                return false;
            } catch (UnauthorizedAccessException) {
                return false;
            } catch (ArgumentException) {
                return false;
            }
        }

        internal static bool TryReadExplorerIdentity(string explorerPath, out ExplorerPeIdentity identity) {
            identity = default(ExplorerPeIdentity);
            using (var stream = new FileStream(explorerPath, FileMode.Open, FileAccess.Read,
                FileShare.Read | FileShare.Delete))
            using (var reader = new BinaryReader(stream)) {
                if (stream.Length < 0x100) return false;
                if (reader.ReadUInt16() != 0x5A4D) return false;  // "MZ"
                stream.Position = 0x3C;
                int peOffset = reader.ReadInt32();
                if (peOffset <= 0 || peOffset + 0x108 > stream.Length) return false;

                stream.Position = peOffset;
                if (reader.ReadUInt32() != 0x00004550) return false;  // "PE\0\0"
                reader.ReadUInt16();  // Machine
                ushort sectionCount = reader.ReadUInt16();
                uint timeDateStamp = reader.ReadUInt32();
                stream.Position += 8;  // PointerToSymbolTable, NumberOfSymbols
                ushort optionalSize = reader.ReadUInt16();
                reader.ReadUInt16();  // Characteristics

                long optStart = stream.Position;
                if (optionalSize < 0xF0 || optStart + optionalSize > stream.Length) return false;
                if (reader.ReadUInt16() != 0x020B) return false;  // PE32+ (x64)

                stream.Position = optStart + 56;
                uint sizeOfImage = reader.ReadUInt32();
                stream.Position = optStart + 108;
                uint numberOfRvaAndSizes = reader.ReadUInt32();
                if (numberOfRvaAndSizes <= 6) return false;

                // IMAGE_DIRECTORY_ENTRY_DEBUG = 6
                stream.Position = optStart + 112 + 6 * 8;
                uint debugRva = reader.ReadUInt32();
                uint debugSize = reader.ReadUInt32();
                if (debugRva == 0 || debugSize < 28) return false;

                long sectionTable = optStart + optionalSize;
                if (sectionCount == 0 || sectionTable + sectionCount * 40L > stream.Length) return false;
                var vRva = new uint[sectionCount];
                var rawSize = new uint[sectionCount];
                var rawPtr = new uint[sectionCount];
                for (int i = 0; i < sectionCount; i++) {
                    stream.Position = sectionTable + i * 40L + 12;
                    vRva[i] = reader.ReadUInt32();
                    rawSize[i] = reader.ReadUInt32();
                    rawPtr[i] = reader.ReadUInt32();
                }

                long debugOffset = RvaToFileOffset(debugRva, vRva, rawSize, rawPtr);
                if (debugOffset < 0 || debugOffset + debugSize > stream.Length) return false;

                int entryCount = (int)(debugSize / 28);
                for (int i = 0; i < entryCount; i++) {
                    stream.Position = debugOffset + i * 28L + 12;
                    uint type = reader.ReadUInt32();
                    uint dataSize = reader.ReadUInt32();
                    reader.ReadUInt32();  // AddressOfRawData (RVA)
                    uint pointerToRawData = reader.ReadUInt32();
                    if (type != 2 || dataSize < 25 || dataSize > 512 ||
                        pointerToRawData == 0 || (long)pointerToRawData + dataSize > stream.Length) {
                        continue;
                    }
                    stream.Position = pointerToRawData;
                    if (reader.ReadUInt32() != 0x53445352) continue;  // "RSDS"
                    byte[] guidBytes = reader.ReadBytes(16);
                    uint age = reader.ReadUInt32();
                    byte[] nameBytes = reader.ReadBytes((int)dataSize - 24);
                    int end = Array.IndexOf(nameBytes, (byte)0);
                    string rawName = Encoding.UTF8.GetString(nameBytes, 0, end >= 0 ? end : nameBytes.Length);
                    string pdbName = Path.GetFileName(rawName);
                    if (!IsSafePdbName(pdbName)) continue;

                    identity = new ExplorerPeIdentity {
                        PdbGuid = new Guid(guidBytes),
                        Age = age,
                        ImageSize = sizeOfImage,
                        TimeDateStamp = timeDateStamp,
                        PdbName = pdbName
                    };
                    return true;
                }
            }
            return false;
        }

        private static long RvaToFileOffset(uint rva, uint[] vRva, uint[] rawSize, uint[] rawPtr) {
            for (int i = 0; i < vRva.Length; i++) {
                if (rva >= vRva[i] && rva - vRva[i] < rawSize[i]) {
                    return (long)rawPtr[i] + (rva - vRva[i]);
                }
            }
            return -1;
        }

        private static bool IsSafePdbName(string name) {
            if (String.IsNullOrEmpty(name) || name.Length > 64 || name.Contains("..")) return false;
            for (int i = 0; i < name.Length; i++) {
                char c = name[i];
                bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
                if (!ok) return false;
            }
            return name.EndsWith(".pdb", StringComparison.OrdinalIgnoreCase);
        }

        private void DownloadPdb(ExplorerPeIdentity identity, string destinationPath, int generation) {
            ServicePointManager.SecurityProtocol |= SecurityProtocolType.Tls12;
            string url = SymbolServerBase + identity.PdbName + "/" + identity.ServerDirectory + "/" + identity.PdbName;
            var request = (HttpWebRequest)WebRequest.Create(url);
            request.Method = "GET";
            request.UserAgent = "Microsoft-Symbol-Server/10.0.0.0";
            request.Timeout = 20000;
            request.ReadWriteTimeout = 30000;
            request.AllowAutoRedirect = true;

            lock (stateLock) {
                if (disposed || retryGeneration != generation) throw new OperationCanceledException();
                activeRequest = request;
            }
            try {
                using (var response = (HttpWebResponse)request.GetResponse()) {
                    if (response.StatusCode != HttpStatusCode.OK) {
                        throw new IOException("Unexpected symbol server status: " + (int)response.StatusCode);
                    }
                    if (response.ContentLength > MaxPdbBytes) {
                        throw new IOException("Symbol file exceeds size limit.");
                    }
                    using (Stream input = response.GetResponseStream())
                    using (var output = new FileStream(destinationPath, FileMode.Create, FileAccess.Write, FileShare.None)) {
                        if (input == null) throw new IOException("Empty symbol response.");
                        CopyPdb(input, output, response.ContentLength, () => IsCanceled(generation));
                    }
                }
            } finally {
                lock (stateLock) {
                    if (ReferenceEquals(activeRequest, request)) activeRequest = null;
                }
            }
        }

        internal void CopyPdb(Stream input, Stream output, long expectedLength) {
            CopyPdb(input, output, expectedLength, IsDisposed);
        }

        private void CopyPdb(Stream input, Stream output, long expectedLength, Func<bool> isCanceled) {
            byte[] buffer = new byte[65536];
            long total = 0;
            while (true) {
                if (isCanceled()) throw new OperationCanceledException();
                int read;
                try {
                    read = input.Read(buffer, 0, buffer.Length);
                } catch (IOException error) {
                    if (isCanceled()) throw new OperationCanceledException();
                    throw new WebException("Symbol download interrupted.", error, WebExceptionStatus.ReceiveFailure, null);
                }
                if (read == 0) break;
                if (total + read > MaxPdbBytes) throw new IOException("Symbol file exceeds size limit.");
                // The response may split the 32-byte signature across multiple reads.
                for (int i = 0; i < read && total + i < PdbMsfMagic.Length; ++i) {
                    if (buffer[i] != PdbMsfMagic[total + i]) throw new InvalidDataException("Invalid PDB header.");
                }
                output.Write(buffer, 0, read);
                total += read;
            }
            if (expectedLength >= 0 && total != expectedLength) {
                throw new WebException("Symbol download interrupted.", WebExceptionStatus.ReceiveFailure);
            }
            if (total < PdbMsfMagic.Length) throw new InvalidDataException("Truncated symbol file.");
        }

        private bool IsDisposed() {
            lock (stateLock) return disposed;
        }

        private bool IsCanceled(int generation) {
            lock (stateLock) return disposed || retryGeneration != generation;
        }

        internal static bool ResolveFromLocalPdb(string explorerPath, string pdbDirectory,
                                                 ExplorerPeIdentity identity, out ExplorerSymbolMap map) {
            map = default(ExplorerSymbolMap);
            lock (DbgHelpLock) {
                IntPtr dbgHelp = LoadLibraryEx("dbghelp.dll", IntPtr.Zero, LoadLibrarySearchSystem32);
                if (dbgHelp == IntPtr.Zero) return false;
                try {
                    var symSetOptions = GetDelegate<SymSetOptionsDelegate>(dbgHelp, "SymSetOptions");
                    var symInitialize = GetDelegate<SymInitializeWDelegate>(dbgHelp, "SymInitializeW");
                    var symLoadModule = GetDelegate<SymLoadModuleExWDelegate>(dbgHelp, "SymLoadModuleExW");
                    var symFromName = GetDelegate<SymFromNameWDelegate>(dbgHelp, "SymFromNameW");
                    var symUnloadModule = GetDelegate<SymUnloadModule64Delegate>(dbgHelp, "SymUnloadModule64");
                    var symCleanup = GetDelegate<SymCleanupDelegate>(dbgHelp, "SymCleanup");

                    IntPtr session = new IntPtr(0x54444F4B);
                    symSetOptions(SymOptExactSymbols | SymOptNoPrompts);
                    if (!symInitialize(session, pdbDirectory, false)) return false;
                    ulong loadedBase = 0;
                    try {
                        loadedBase = symLoadModule(session, IntPtr.Zero, explorerPath, null,
                            SyntheticBaseAddress, 0, IntPtr.Zero, 0);
                        if (loadedBase == 0) return false;

                        uint drawButton = LookupRva(symFromName, session, loadedBase,
                            "?_DrawRegularButton@CTaskBtnGroup@@AEAAXPEAUHDC__@@AEBUBUTTONRENDERINFO@@@Z");
                        if (drawButton == 0) return false;

                        uint removeTaskItem = LookupRva(symFromName, session, loadedBase,
                            "?RemoveTaskItem@CTaskBtnGroup@@UEAAHPEAUITaskItem@@@Z");
                        if (removeTaskItem == 0) {
                            symSetOptions(SymOptExactSymbols | SymOptNoPrompts | SymOptUndname);
                            try {
                                removeTaskItem = LookupRva(symFromName, session, loadedBase, "CTaskBtnGroup::RemoveTaskItem");
                            } finally {
                                symSetOptions(SymOptExactSymbols | SymOptNoPrompts);
                            }
                        }

                        map = new ExplorerSymbolMap {
                            Magic = ExplorerSymbolMap.ExpectedMagic,
                            Version = ExplorerSymbolMap.ExpectedVersion,
                            Pdb = identity.PdbGuid,
                            Age = identity.Age,
                            ImageSize = identity.ImageSize,
                            TimeDateStamp = identity.TimeDateStamp,
                            DrawButtonRva = drawButton,
                            RenderRva = LookupRva(symFromName, session, loadedBase,
                                "?Render@CTaskBtnGroup@@UEAAXPEAUHDC__@@HHHPEAUtagPOINT@@@Z"),
                            GetGroupRva = LookupRva(symFromName, session, loadedBase,
                                "?GetGroup@CTaskBtnGroup@@UEAAPEAUITaskGroup@@XZ"),
                            GetAppIdRva = LookupRva(symFromName, session, loadedBase,
                                "?GetAppID@CTaskGroup@@UEAAPEBGXZ"),
                            GetShortcutRva = LookupRva(symFromName, session, loadedBase,
                                "?GetShortcutIDList@CTaskGroup@@UEAAPEBU_ITEMIDLIST_ABSOLUTE@@XZ"),
                            TaskButtonVtableRva = LookupRva(symFromName, session, loadedBase,
                                "??_7CTaskBtnGroup@@6BITaskBtnGroup@@@"),
                            TaskGroupVtableRva = LookupRva(symFromName, session, loadedBase,
                                "??_7CTaskGroup@@6BITaskGroup@@@"),
                            OverlayDrawRva = LookupRva(symFromName, session, loadedBase,
                                "?DrawIcon32bpp@@YAJPEAUHDC__@@HHHHPEAUHICON__@@E@Z"),
                            GetStatesRva = LookupRva(symFromName, session, loadedBase,
                                "?_GetStatesFromRenderInfo@CTaskBtnGroup@@AEAAXAEBUBUTTONRENDERINFO@@_NPEAUITaskItem@@PEAUBUTTONRENDERINFOSTATES@@@Z"),
                            CanAnimateRva = LookupRva(symFromName, session, loadedBase,
                                "?CanAnimate@CTaskListWnd@@UEAAJW4eANIMTYPE@@@Z"),
                            RemoveTaskItemRva = removeTaskItem,
                            Reserved = 0
                        };
                        return true;
                    } finally {
                        if (loadedBase != 0) symUnloadModule(session, loadedBase);
                        symCleanup(session);
                    }
                } finally {
                    FreeLibrary(dbgHelp);
                }
            }
        }

        private static uint LookupRva(SymFromNameWDelegate symFromName, IntPtr session, ulong moduleBase, string name) {
            var symbol = new SYMBOL_INFOW {
                SizeOfStruct = 88,
                MaxNameLen = 512
            };
            if (!symFromName(session, name, ref symbol) || symbol.Address <= moduleBase) return 0;
            ulong rva = symbol.Address - moduleBase;
            return rva <= uint.MaxValue ? (uint)rva : 0;
        }

        internal static bool TryReadCache(string cacheDirectory, ExplorerPeIdentity identity, out ExplorerSymbolMap map) {
            map = default(ExplorerSymbolMap);
            try {
                if (!Directory.Exists(cacheDirectory) || IsLink(cacheDirectory)) return false;
                string file = CacheFilePath(cacheDirectory, identity);
                if (!File.Exists(file) || IsLink(file)) return false;
                byte[] bytes = File.ReadAllBytes(file);
                return ExplorerSymbolMap.TryFromBytes(bytes, out map) && map.Matches(identity);
            } catch (IOException) {
                return false;
            } catch (UnauthorizedAccessException) {
                return false;
            } catch (ArgumentException) {
                return false;
            }
        }

        internal static void TryWriteCache(string cacheDirectory, ExplorerPeIdentity identity, ExplorerSymbolMap map) {
            try {
                ValidateCacheDirectory(cacheDirectory);
                Directory.CreateDirectory(cacheDirectory);
                string target = CacheFilePath(cacheDirectory, identity);
                string temp = Path.Combine(cacheDirectory, Guid.NewGuid().ToString("N") + ".tmp");
                try {
                    File.WriteAllBytes(temp, map.ToBytes());
                    if (!MoveFileEx(temp, target, MoveFileReplaceExisting)) {
                        File.Delete(temp);
                    }
                } catch {
                    try { File.Delete(temp); } catch { }
                }
            } catch {
            }
        }

        private static void ValidateCacheDirectory(string cacheDirectory) {
            string full = Path.GetFullPath(cacheDirectory);
            string parent = Path.GetDirectoryName(full);
            if (!String.IsNullOrEmpty(parent) && Directory.Exists(parent) && IsLink(parent)) {
                throw new IOException("TDock data directory is a reparse point.");
            }
            if (Directory.Exists(full) && IsLink(full)) {
                throw new IOException("TDock symbols directory is a reparse point.");
            }
        }

        private static bool IsLink(string path) {
            return (File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0;
        }

        private static string CacheFilePath(string cacheDirectory, ExplorerPeIdentity identity) {
            return Path.Combine(cacheDirectory, identity.SymbolKey + ".sym");
        }

        internal bool Publish(ExplorerPeIdentity identity, ExplorerSymbolMap map) {
            if (!map.Matches(identity)) return false;
            lock (stateLock) {
                if (disposed) return false;
                if (mappingHandle == IntPtr.Zero) {
                    mappingHandle = CreateFileMapping(new IntPtr(-1), IntPtr.Zero, PageReadWrite, 0,
                        ExplorerSymbolMap.ByteSize, mappingName);
                    if (mappingHandle == IntPtr.Zero) return false;
                    mappingView = MapViewOfFile(mappingHandle, FileMapWrite, 0, 0,
                        new UIntPtr(ExplorerSymbolMap.ByteSize));
                    if (mappingView == IntPtr.Zero) {
                        CloseHandle(mappingHandle);
                        mappingHandle = IntPtr.Zero;
                        return false;
                    }
                }
                byte[] bytes = map.ToBytes();
                // Commit magic last so a concurrent reader never sees valid Magic with partial RVAs.
                Marshal.WriteInt32(mappingView, 0, 0);
                Thread.MemoryBarrier();
                Marshal.Copy(bytes, 4, IntPtr.Add(mappingView, 4), bytes.Length - 4);
                Thread.MemoryBarrier();
                Marshal.WriteInt32(mappingView, 0, unchecked((int)ExplorerSymbolMap.ExpectedMagic));
                publishedIdentity = identity;
                hasPublished = true;
                return true;
            }
        }

        public void Dispose() {
            HttpWebRequest requestToAbort;
            lock (stateLock) {
                disposed = true;
                requestToAbort = activeRequest;
                activeRequest = null;
                if (mappingView != IntPtr.Zero) {
                    UnmapViewOfFile(mappingView);
                    mappingView = IntPtr.Zero;
                }
                if (mappingHandle != IntPtr.Zero) {
                    CloseHandle(mappingHandle);
                    mappingHandle = IntPtr.Zero;
                }
                hasPublished = false;
            }
            if (requestToAbort != null) {
                try { requestToAbort.Abort(); } catch { }
            }
        }

        private static T GetDelegate<T>(IntPtr module, string name) where T : class {
            IntPtr proc = GetProcAddress(module, name);
            if (proc == IntPtr.Zero) throw new Win32Exception(Marshal.GetLastWin32Error());
            return Marshal.GetDelegateForFunctionPointer(proc, typeof(T)) as T;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct SYMBOL_INFOW {
            internal uint SizeOfStruct;
            internal uint TypeIndex;
            internal ulong Reserved0;
            internal ulong Reserved1;
            internal uint Index;
            internal uint Size;
            internal ulong ModBase;
            internal uint Flags;
            internal ulong Value;
            internal ulong Address;
            internal uint Register;
            internal uint Scope;
            internal uint Tag;
            internal uint NameLen;
            internal uint MaxNameLen;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 512)]
            internal string Name;
        }

        [UnmanagedFunctionPointer(CallingConvention.Winapi)]
        private delegate uint SymSetOptionsDelegate(uint options);

        [UnmanagedFunctionPointer(CallingConvention.Winapi, CharSet = CharSet.Unicode)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private delegate bool SymInitializeWDelegate(IntPtr process, string searchPath,
            [MarshalAs(UnmanagedType.Bool)] bool invadeProcess);

        [UnmanagedFunctionPointer(CallingConvention.Winapi, CharSet = CharSet.Unicode)]
        private delegate ulong SymLoadModuleExWDelegate(IntPtr process, IntPtr file, string imageName,
            string moduleName, ulong baseOfDll, uint dllSize, IntPtr data, uint flags);

        [UnmanagedFunctionPointer(CallingConvention.Winapi, CharSet = CharSet.Unicode)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private delegate bool SymFromNameWDelegate(IntPtr process, string name, ref SYMBOL_INFOW symbol);

        [UnmanagedFunctionPointer(CallingConvention.Winapi)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private delegate bool SymUnloadModule64Delegate(IntPtr process, ulong baseOfDll);

        [UnmanagedFunctionPointer(CallingConvention.Winapi)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private delegate bool SymCleanupDelegate(IntPtr process);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr LoadLibraryEx(string path, IntPtr reserved, uint flags);

        [DllImport("kernel32.dll", SetLastError = true, ExactSpelling = true)]
        private static extern IntPtr GetProcAddress(IntPtr module, [MarshalAs(UnmanagedType.LPStr)] string name);

        [DllImport("kernel32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool FreeLibrary(IntPtr module);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr CreateFileMapping(IntPtr file, IntPtr attributes, uint protect,
            uint maximumSizeHigh, uint maximumSizeLow, string name);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern IntPtr MapViewOfFile(IntPtr mapping, uint access,
            uint offsetHigh, uint offsetLow, UIntPtr bytesToMap);

        [DllImport("kernel32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool UnmapViewOfFile(IntPtr baseAddress);

        [DllImport("kernel32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool CloseHandle(IntPtr handle);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool MoveFileEx(string source, string destination, uint flags);
    }
}
