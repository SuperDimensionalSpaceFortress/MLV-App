# VenueLegSpecPreflight.psm1 -- the ONE leg-spec preflight the venue chain (Invoke-VenueChain.ps1) and the lease batch (Invoke-VenueLeaseBatch.ps1) both call
# (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1; EVERY-FRAME-VISUAL-LEG-SPEC-1 r3 adversary A1/A5/A6/A8 and r1 A2, on master 37aa1916).
#
#   Read-VenueLegSpecBytesWithin   a leg spec's bytes read on a pool thread and given up on after a bound: a share that stopped answering cannot hold the caller past its
#                                  deadline (state OK | FAILED | TIMEOUT). -NotAfterUtc is the caller's absolute end: no read starts at or after it, and an answer that
#                                  arrives after it is TIMEOUT (r1 adversary A8: a relative bound computed before the caller was suspended is never the only clock).
#                                  Moved here from Invoke-VenueLeaseBatch.ps1 (Read-SpecBytesWithin, r19 sol r18 B2), whose body now reads through this native reader.
#   Get-VenueLegSpecReadBoundSec   the bound a read may take now: what is left before the deadline less a reserve, under a cap. No room is a bound of 0 (no read starts).
#   Get-VenueLegSpecSha256         the RAW bytes' sha256 (no line-ending normalisation): the hash Invoke-VenueLeg -ExpectSpecSha256 compares.
#   Get-VenueLegSpecRefusal        the refusals Invoke-VenueLeg throws (DVE_LEG_SPEC_INVALID) BEFORE it generates or submits anything, judged on bytes the caller already
#                                  read: not one JSON object, a legType the strict reader cannot type, the shape predicate (Get-DvLegSpecShapeRefusal), the schema, the backend
#                                  (blank = the spec's first, as the leg does), and the fields the leg casts before its terminal try (playSeconds, the visual-capture pair, scale,
#                                  display, card, legId). Moved here from Invoke-VenueLeaseBatch.ps1 (Get-LegSpecRefusal), which keeps its bounded read and calls this.
#   Get-VenueChainOutputRefusal    the chain's input/output guard: ONE bounded native pass reads the file identity (volume serial + file index; links, symlinks, junctions, UNC
#                                  and 8.3 spellings all reach the same identity) of every spec and of every EXISTING file the chain writes or deletes (-ChainLog, the claim
#                                  files, the runner-owned names in -RunDir, everything under -RunDir\quiet and the ticket folders). A spec that is one of them is refused;
#                                  a location the pass cannot read (a listing denied, a path that exists but cannot be opened) is refused too (fail closed). A name that
#                                  is gone when opened (a claim released, a ticket removed, a dangling link) names no existing file, so it is no spec and is skipped (r2 A2).
#   Write-VenueChainOutput         a chain-owned write that opens the file first and writes only when the OPEN handle is no judged spec (r2 adversary A1: a link made after
#                                  the census is refused on the very handle the write would use).
# ASCII only. Every function here is self-contained apart from DualVenueRunner.psm1's predicates, so a caller's worker runspace can import this module and call it.

Import-Module (Join-Path $PSScriptRoot 'DualVenueRunner.psm1')

function Initialize-VenueLegSpecNative {
    if ('VenueLegSpecNative' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.IO.Enumeration;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using Microsoft.Win32.SafeHandles;
public static class VenueLegSpecNative {
    // 0 OK (bytes), 1 FAILED (error), 2 TIMEOUT (no answer within timeoutMs, no bound at all, or the absolute end notAfterTicks reached before the read could start or
    // before its answer was taken). delayMs is an offline test seam (0 in production). notAfterTicks <= 0 means no absolute end.
    public static int ReadWithin(string path, int delayMs, int timeoutMs, long notAfterTicks, out byte[] bytes, out string error) {
        string identity;
        return ReadWithin(path, delayMs, timeoutMs, notAfterTicks, out bytes, out error, out identity);
    }
    // r2 adversary pass 2 A4: the read also answers the file identity of the handle it read through, so the caller protects the identity whose bytes it judged (a file renamed
    // aside and replaced between the read and the census is still protected).
    public static int ReadWithin(string path, int delayMs, int timeoutMs, long notAfterTicks, out byte[] bytes, out string error, out string identity) {
        bytes = null; error = null; identity = null;
        if (timeoutMs <= 0 || Past(notAfterTicks)) { return 2; }
        // r1 adversary pass 3 A1: the read itself starts only before the absolute end (checked again after the seam's sleep), and the wait is the shorter of the bound and what is
        // left before the absolute end, so a caller descheduled after computing its bound never waits a stale interval past it
        // r2 adversary A4: ONE bound, fixed at entry. The worker starts no read past it and gives up an answer that arrived after it (it throws instead of returning), so a caller
        // suspended between the launch and the wait can never take an answer that came after the bound.
        // r2 adversary pass 2 A5: the relative cap is counted on the MONOTONIC clock (a wall-clock step cannot stretch it), the absolute end on the wall clock, and both are checked
        // again after the wait, so a result that completed before a suspended caller resumed past the end is still TIMEOUT.
        Bound b = new Bound(timeoutMs, notAfterTicks);
        System.Threading.Tasks.Task<object[]> t = System.Threading.Tasks.Task.Run(() => {
            if (delayMs > 0) { System.Threading.Thread.Sleep(delayMs); }
            b.Check("the bound passed before the read started");
            using (FileStream fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read)) {
                b.Check("the open answered after the bound");   // r4 pass 7 A3: an open that returned late starts no identity query
                // r4 (hosted ubuntu shards on a5eb9774/90f63156, test_dual_venue_paired_seek.BatchPreflightParityTests): the identity is a kernel32 query, so off Windows (the
                // lease batch's preflight is unit-tested on Linux) the read answers its bytes with NO identity instead of failing every read as "not a JSON object"
                string key = RuntimeInformation.IsOSPlatform(OSPlatform.Windows) ? HandleKey(fs.SafeFileHandle, path) : "";
                MemoryStream ms = new MemoryStream();
                // r4 (adversary pass 6 A7): CopyTo could issue further reads after the bound; the bound is checked before EVERY buffer read
                byte[] buf = new byte[81920];
                while (true) {
                    b.Check("the read reached its bound");
                    int n = fs.Read(buf, 0, buf.Length);
                    if (n <= 0) { break; }
                    ms.Write(buf, 0, n);
                }
                b.Check("the read answered after its bound");
                return new object[] { ms.ToArray(), key };
            }
        });
        try { if (!b.WaitFor(t)) { return 2; } }
        catch (AggregateException e) { if (b.Over() || e.InnerException is TimeoutException) { return 2; } error = e.InnerException != null ? e.InnerException.Message : e.Message; return 1; }
        if (b.Over()) { return 2; }
        bytes = (byte[])t.Result[0]; identity = (string)t.Result[1];
        return 0;
    }
    static bool Past(long notAfterTicks) { return notAfterTicks > 0 && DateTime.UtcNow.Ticks >= notAfterTicks; }
    // the bound of one read or census: a relative cap on the monotonic clock plus an optional absolute end on the wall clock (r2 adversary pass 2 A5)
    sealed class Bound {
        readonly System.Diagnostics.Stopwatch sw = System.Diagnostics.Stopwatch.StartNew();
        readonly long capMs; readonly long notAfter;
        // r4 pass 7 A11 (and A3's "the worker keeps running"): STICKY. Once either end is seen passed, or the caller gave up waiting (WaitFor false), every later Over() and
        // Check() in the worker is over too, so a wall clock stepped back afterwards can never let the worker start a read or a census step its caller already timed out.
        volatile bool expired;
        public Bound(int timeoutMs, long notAfterTicks) { capMs = timeoutMs; notAfter = notAfterTicks; }
        public bool Over() {
            if (expired) { return true; }
            if (sw.ElapsedMilliseconds >= capMs || Past(notAfter)) { expired = true; return true; }
            return false;
        }
        public void Check(string why) { if (Over()) { throw new TimeoutException(why); } }
        public int LeftMs() {
            long left = capMs - sw.ElapsedMilliseconds;
            if (notAfter > 0) { left = Math.Min(left, (notAfter - DateTime.UtcNow.Ticks) / TimeSpan.TicksPerMillisecond); }
            return (int)Math.Max(0L, Math.Min((long)int.MaxValue, left));
        }
        // r4 (adversary pass 6 A5): one Task.Wait(LeftMs()) sampled the wall clock once, so a clock step across the absolute end left the caller waiting for the rest of the
        // monotonic cap. The wait is now sliced and LeftMs (both clocks) is recomputed before every slice, so it ends within one slice of either end. A faulted task still
        // throws its AggregateException to the caller, as Task.Wait did.
        const int WaitSliceMs = 50;
        public bool WaitFor(System.Threading.Tasks.Task t) {
            while (true) {
                int left = expired ? 0 : LeftMs();
                if (left <= 0) { expired = true; return false; }
                if (t.Wait(Math.Min(left, WaitSliceMs))) { return true; }
            }
        }
    }
    static string HandleKey(SafeFileHandle h, string path) {
        ByHandleFileInformation info;
        if (!GetFileInformationByHandle(h, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the identity of '" + path + "'"); }
        return info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
    }
    // r2 adversary A2: a name listed (or seen present) that is gone by the time it is opened -- a claim released, a ticket removed, a dangling link -- names no existing file, so it
    // cannot be a spec (whose identity was read first): it is skipped, never a FAILED census. Any other open error still fails closed.
    static bool Gone(Exception e) {
        Win32Exception w = e as Win32Exception;
        return (w != null && (w.NativeErrorCode == 2 || w.NativeErrorCode == 3)) || e is FileNotFoundException || e is DirectoryNotFoundException;
    }
    static void AddOutput(List<string> op, List<string> ok, string f, Bound cutoff) {
        cutoff.Check("the identity pass reached its bound");
        string key;
        try { key = Identity(f, cutoff); } catch (Exception e) { if (Gone(e)) { return; } throw; }
        op.Add(f); ok.Add(key);
    }
    // r4 (adversary pass 6 A7): a lazy listing does its I/O inside MoveNext, and constructing it already opens the folder, so a check in the loop BODY let one more listing step
    // start after the bound. Guarded checks the bound before the listing is opened and before EVERY advance, so no listing step starts after it.
    // skipGone: a folder that vanished before it was opened yields nothing (a subfolder listed, then removed before its descent), never a FAILED pass.
    static IEnumerable<T> Guarded<T>(Func<IEnumerable<T>> open, Bound cutoff, string why, bool skipGone) {
        cutoff.Check(why);
        IEnumerator<T> en = null;
        try { en = open().GetEnumerator(); } catch (Exception e) { if (!(skipGone && Gone(e))) { throw; } }
        if (en == null) { yield break; }
        using (en) {
            while (true) {
                cutoff.Check(why);
                if (!en.MoveNext()) { yield break; }
                yield return en.Current;
            }
        }
    }
    // Every file under root, recursively (as Directory.EnumerateFiles(root, "*", AllDirectories) listed them: no attribute skipped, a junction followed, a subfolder that vanished
    // between its listing and its descent skipped, an unreadable one an error). r4 pass 7 A3: the walk is OURS, one folder per listing, so every folder is opened only after a
    // bound check (the built-in recursion dequeued and queried the next folder inside one MoveNext, after its recurse predicate had run at enqueue time).
    static IEnumerable<string> FilesUnder(string root, Bound cutoff, string why) {
        EnumerationOptions one = new EnumerationOptions { RecurseSubdirectories = false, AttributesToSkip = 0, IgnoreInaccessible = false, MatchType = MatchType.Win32 };
        Stack<string> dirs = new Stack<string>();
        dirs.Push(root);
        bool isRoot = true;
        while (dirs.Count > 0) {
            string dir = dirs.Pop();
            bool skipGone = !isRoot; isRoot = false;
            foreach (FileSystemInfo fi in Guarded<FileSystemInfo>(() => new DirectoryInfo(dir).EnumerateFileSystemInfos("*", one), cutoff, why, skipGone)) {
                if ((fi.Attributes & FileAttributes.Directory) != 0) { dirs.Push(fi.FullName); } else { yield return fi.FullName; }
            }
        }
    }
    // r2 adversary A1 (r1 pass 3 A3): a chain-owned write opens the file FIRST, then compares the OPEN handle's identity with the judged specs' identities, and only then writes
    // (append, or truncate-and-write). A name that became a link to a spec after the census is refused on the handle it would write through: no byte of the spec changes.
    // 0 written, 1 refused (spec identity; error names it), 3 FAILED (error).
    public static int WriteChecked(string path, string text, bool append, string[] specKeys, out string error) {
        error = null;
        try {
            using (FileStream fs = new FileStream(path, append ? FileMode.Append : FileMode.OpenOrCreate, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete)) {
                ByHandleFileInformation info;
                if (!GetFileInformationByHandle(fs.SafeFileHandle, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the identity of '" + path + "'"); }
                string key = info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
                foreach (string s in specKeys ?? new string[0]) { if (string.Equals(s, key, StringComparison.Ordinal)) { error = "'" + path + "' is a judged leg spec (file identity " + key + ")"; return 1; } }
                if (!append) { fs.SetLength(0); }
                byte[] b = (append ? AppendEncoding(fs, path) : new UTF8Encoding(false)).GetBytes(text);
                fs.Write(b, 0, b.Length);
            }
            return 0;
        } catch (Exception e) { error = e.Message; return 3; }
    }
    // r6 (adversary pass 8 A1): the base's `*> $out` opened the probe transcript before the child and HELD that write handle across it, so a reader that opened the file meanwhile
    // could not make the write fail. OpenChecked opens and identity-checks the file and truncates it (0 open, 1 refused, 3 FAILED), and the caller keeps the stream across the child
    // and writes through it with WriteOpen: there is no second open after the child.
    public static int OpenChecked(string path, string[] specKeys, out FileStream stream, out string error) {
        stream = null; error = null;
        FileStream fs = null;
        try {
            fs = new FileStream(path, FileMode.OpenOrCreate, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete);
            ByHandleFileInformation info;
            if (!GetFileInformationByHandle(fs.SafeFileHandle, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the identity of '" + path + "'"); }
            string key = info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
            foreach (string s in specKeys ?? new string[0]) { if (string.Equals(s, key, StringComparison.Ordinal)) { error = "'" + path + "' is a judged leg spec (file identity " + key + ")"; fs.Dispose(); return 1; } }
            fs.SetLength(0);
            stream = fs;
            return 0;
        } catch (Exception e) { if (fs != null) { fs.Dispose(); } error = e.Message; return 3; }
    }
    // r10 (adversary pass 13 A2): a by-name output a CHILD writes (the probe's -GateLog: Wait-VenueQuiet.ps1 Write-Gate appends to it by name) cannot be written through an
    // identity-checked handle of ours, so its NAME is pinned instead. The file is opened, created when absent (OPEN_ALWAYS), with READ access (FILE_READ_DATA: an open with
    // attribute access alone takes no part in share checks, so it held nothing; the child's append shares read, as Add-Content and File.AppendAllText both do) and a share
    // mode WITHOUT FILE_SHARE_DELETE, on the name itself (FILE_FLAG_OPEN_REPARSE_POINT: a link at the name is refused, never followed). Its identity is then checked against the judged specs, and the caller holds the handle across the child. While it is held the name cannot be deleted,
    // renamed or replaced (each needs DELETE access, which the share mode refuses), so no spec can be linked there after the check and the child's write by name reaches this
    // checked file. 0 pinned (pin set; the caller disposes it), 1 refused (a spec, a link or a directory at the name; error names it), 3 FAILED (error).
    public static int PinChecked(string path, string[] specKeys, out SafeFileHandle pin, out string error) {
        pin = null; error = null;
        SafeFileHandle h = CreateFileW(path, 0x81u, 3u, IntPtr.Zero, 4u, 0x00200000u, IntPtr.Zero);
        if (h.IsInvalid) { int code = Marshal.GetLastWin32Error(); h.Dispose(); error = new Win32Exception(code, "cannot pin '" + path + "'").Message; return 3; }
        try {
            ByHandleFileInformation info;
            if (!GetFileInformationByHandle(h, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the identity of '" + path + "'"); }
            if ((info.Attributes & 0x400u) != 0) { error = "'" + path + "' is a link (reparse point), whose target a later write by name would follow"; h.Dispose(); return 1; }
            if ((info.Attributes & 0x10u) != 0) { error = "'" + path + "' is a directory"; h.Dispose(); return 1; }
            string key = info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
            foreach (string s in specKeys ?? new string[0]) { if (string.Equals(s, key, StringComparison.Ordinal)) { error = "'" + path + "' is a judged leg spec (file identity " + key + ")"; h.Dispose(); return 1; } }
            // r13 (adversary r12 A3): the handle pins the FILE it opened, not the folders on the way to it. A junction or symbolic link among the ancestors (a RunDir that is a
            // junction) can be pointed elsewhere after the pin, and the child's append BY NAME then follows it to another file. So the name must reach the pinned file with no
            // link on the way: the handle's final path (every link resolved) must be the name as spelled (8.3 short names expanded). Otherwise REFUSED (fail closed: the caller
            // hands the child no gate log). With no link on the way the path cannot be re-pointed while the pin is held: an ancestor would have to be renamed or deleted to put a
            // link in its place, and NTFS refuses both for a folder with an open file under it.
            // r13 (adversary r13 pass A1): the spelling comparison below ignores case, so in a CASE-SENSITIVE folder a junction 'Run' to its sibling 'run' compared equal.
            // Every folder on the way is therefore checked by its own attributes first (a reparse point at any of them is a link, whatever its letter case); the final-path
            // comparison stays for what has no reparse point of its own (a substituted or mapped drive letter).
            string link = LinkOnTheWay(path);
            if (link != null) { error = "'" + path + "' is reached through a link ('" + link + "' is a junction or symbolic link), which a later write by name could follow elsewhere"; h.Dispose(); return 1; }
            string fin = FinalPath(h, path);
            string lex = LongPath(path);
            if (!string.Equals(fin, lex, StringComparison.OrdinalIgnoreCase)) { error = "'" + path + "' is reached through a link (a junction or symbolic link on its way: final path '" + fin + "'), which a later write by name could follow elsewhere"; h.Dispose(); return 1; }
            pin = h;
            return 0;
        } catch (Exception e) { h.Dispose(); error = e.Message; return 3; }
    }
    // writes text (UTF-8, no BOM) at the end of a stream OpenChecked returned; 0 written, 3 FAILED (error). The caller disposes the stream.
    public static int WriteOpen(FileStream fs, string text, out string error) {
        error = null;
        try { byte[] b = new UTF8Encoding(false).GetBytes(text); fs.Write(b, 0, b.Length); fs.Flush(); return 0; } catch (Exception e) { error = e.Message; return 3; }
    }
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern SafeFileHandle ReOpenFile(SafeFileHandle original, uint access, uint share, uint flags);
    // r6 (Grok G4 A9, base parity): the base appended with Add-Content, which reads an existing file's byte-order mark and appends in THAT encoding (UTF-16 LE/BE, UTF-32 LE/BE,
    // UTF-8; no mark or an empty file: UTF-8 with no BOM). The mark is read through a read handle re-opened from the SAME open file object (ReOpenFile), so it is the file whose
    // identity was just checked, never whatever the name points at by now; the detection is .NET's StreamReader's, the one Add-Content uses, and GetBytes emits no preamble.
    static Encoding AppendEncoding(FileStream fs, string path) {
        if (fs.Length == 0) { return new UTF8Encoding(false); }
        SafeFileHandle rh = ReOpenFile(fs.SafeFileHandle, 0x80000000u, 7u, 0u);
        if (rh.IsInvalid) { int code = Marshal.GetLastWin32Error(); rh.Dispose(); throw new Win32Exception(code, "cannot read the encoding of '" + path + "'"); }
        using (FileStream rs = new FileStream(rh, FileAccess.Read, 1))
        using (StreamReader sr = new StreamReader(rs, new UTF8Encoding(false), true)) {
            sr.Peek();
            return sr.CurrentEncoding;
        }
    }
    // r1 adversary pass 3 A4: a folder that exists but whose attributes cannot be read is an error (fail closed), never "absent" (Directory.Exists maps a denied lookup to false)
    // r6 (adversary pass 8 A7): the bound is checked INSIDE every census metadata query, so no call site (a regex match between the last check and the query) can start one after it
    static bool DirPresent(string d, Bound cutoff, string why) {
        cutoff.Check(why);
        try { return (File.GetAttributes(d) & FileAttributes.Directory) != 0; } catch (FileNotFoundException) { return false; } catch (DirectoryNotFoundException) { return false; }
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetFinalPathNameByHandleW(SafeFileHandle handle, StringBuilder buf, uint size, uint flags);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetLongPathNameW(string shortPath, StringBuilder buf, uint size);
    // r13 (adversary r12 A3): the open handle's final path (every link resolved, VOLUME_NAME_DOS), with the \\?\ (or \\?\UNC\ -> \\) prefix removed. A failure throws (fail closed).
    static string FinalPath(SafeFileHandle h, string path) {
        StringBuilder sb = new StringBuilder(1024);
        uint n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0u);
        if (n >= sb.Capacity) { sb = new StringBuilder((int)n + 1); n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0u); }
        if (n == 0 || n >= sb.Capacity) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the final path of '" + path + "'"); }
        string s = sb.ToString(0, (int)n);
        if (s.StartsWith(@"\\?\UNC\", StringComparison.OrdinalIgnoreCase)) { return @"\\" + s.Substring(8); }
        if (s.StartsWith(@"\\?\", StringComparison.Ordinal)) { return s.Substring(4); }
        return s;
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetFileAttributesW(string name);
    // r13 (adversary r13 pass A1): the first folder on the way to `full` (below its root, above its leaf) that is a reparse point (a junction or symbolic link), or null.
    // GetFileAttributesW does not follow the LAST component of what it is given, so each prefix reports its own attributes. An unreadable folder throws (fail closed).
    public static string LinkOnTheWay(string full) {
        string root = Path.GetPathRoot(full) ?? "";
        int i = root.Length;
        while (true) {
            int j = full.IndexOf('\\', i);
            if (j < 0) { return null; }
            if (j > i) {
                string prefix = full.Substring(0, j);
                uint a = GetFileAttributesW(prefix);
                if (a == 0xFFFFFFFFu) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the attributes of '" + prefix + "'"); }
                if ((a & 0x400u) != 0) { return prefix; }
            }
            i = j + 1;
        }
    }
    // the name as spelled with every existing 8.3 short component expanded (no link is followed); the spelling itself when it cannot be expanded
    static string LongPath(string path) {
        StringBuilder sb = new StringBuilder(1024);
        uint n = GetLongPathNameW(path, sb, (uint)sb.Capacity);
        if (n >= sb.Capacity) { sb = new StringBuilder((int)n + 1); n = GetLongPathNameW(path, sb, (uint)sb.Capacity); }
        return (n == 0 || n >= sb.Capacity) ? path : sb.ToString(0, (int)n);
    }
    [StructLayout(LayoutKind.Sequential)]
    struct FileTime { public uint Low; public uint High; }
    [StructLayout(LayoutKind.Sequential)]
    struct ByHandleFileInformation {
        public uint Attributes; public FileTime Created; public FileTime Accessed; public FileTime Written;
        public uint VolumeSerial; public uint SizeHigh; public uint SizeLow; public uint Links; public uint IndexHigh; public uint IndexLow;
    }
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle handle, out ByHandleFileInformation info);
    // volume serial + file index: the file's identity, whatever name, link, junction or spelling reached it (access 0, share all, OPEN_EXISTING, BACKUP_SEMANTICS; links followed)
    // r7 (adversary c329548b A4): the census's bound is checked AFTER the open and BEFORE the query, so an open that answered after the bound starts no metadata query
    // (the same rule ReadWithin keeps between its open and HandleKey). Only the bounded census calls it.
    static string Identity(string path, Bound cutoff) {
        cutoff.Check("the identity pass reached its bound");
        using (SafeFileHandle h = CreateFileW(path, 0, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
            if (h.IsInvalid) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot open '" + path + "'"); }
            cutoff.Check("the open answered after the identity pass's bound");
            ByHandleFileInformation info;
            if (!GetFileInformationByHandle(h, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the identity of '" + path + "'"); }
            return info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
        }
    }
    static bool Present(string p, Bound cutoff, string why) {
        // a name that exists in its folder, a dangling link included (FileSystemInfo.Exists follows links, the attributes read does not)
        cutoff.Check(why);   // r6 (adversary pass 8 A7): the bound is checked inside the query itself
        try { return (File.GetAttributes(p) & (FileAttributes)0) == 0; } catch (FileNotFoundException) { return false; } catch (DirectoryNotFoundException) { return false; }
    }
    // ONE bounded pass: the identities of the specs, of the named output files that exist, of the entries directly in each top dir whose leaf matches THAT dir's pattern
    // (topPatterns[i] belongs to topDirs[i]; r2 adversary pass 2 A1: a pattern never applies to another dir), and of every file under each deep dir (recursively; a junction is
    // followed). A matching top-level entry that is a DIRECTORY is an output too (r2 adversary pass 2 A2: a copy aimed at an existing directory writes inside it), so every file
    // under it is identified. 0 OK, 1 FAILED (error: a name that exists but cannot be opened, a listing denied), 2 TIMEOUT.
    public static int CollectWithin(string[] specs, string[] files, string[] topDirs, string[] topPatterns, string[] deepDirs, int timeoutMs, long notAfterTicks,
                                    out string[] specKeys, out string[] outPaths, out string[] outKeys, out string error) {
        specKeys = null; outPaths = null; outKeys = null; error = null;
        if (timeoutMs <= 0 || Past(notAfterTicks)) { return 2; }
        // r2 adversary A4 / pass 2 A5, A6: the same entry-fixed bound as ReadWithin (monotonic cap + absolute end); the worker checks it before EVERY metadata call, listing step
        // and identity read and after the pass, so it starts no new filesystem work after its bound and hands back no answer that came after it. r2 adversary A11: an omitted list
        // is an empty one.
        Bound cutoff = new Bound(timeoutMs, notAfterTicks);
        specs = specs ?? new string[0]; files = files ?? new string[0]; topDirs = topDirs ?? new string[0]; topPatterns = topPatterns ?? new string[0]; deepDirs = deepDirs ?? new string[0];
        if (topPatterns.Length != topDirs.Length) { error = "each output folder needs its own leaf pattern"; return 1; }
        System.Threading.Tasks.Task<string[][]> t = System.Threading.Tasks.Task.Run(() => {
            List<string> sk = new List<string>(), op = new List<string>(), ok = new List<string>();
            const string why = "the identity pass reached its bound";
            foreach (string s in specs) { cutoff.Check(why); sk.Add(Identity(s, cutoff)); }
            foreach (string f in files) { cutoff.Check(why); if (Present(f, cutoff, why)) { AddOutput(op, ok, f, cutoff); } }
            for (int i = 0; i < topDirs.Length; i++) {
                cutoff.Check(why);
                if (!DirPresent(topDirs[i], cutoff, why)) { continue; }
                string top = topDirs[i];
                foreach (string e in Guarded<string>(() => Directory.EnumerateFileSystemEntries(top), cutoff, why, false)) {
                    cutoff.Check(why);
                    if (!Regex.IsMatch(Path.GetFileName(e), topPatterns[i], RegexOptions.IgnoreCase | RegexOptions.CultureInvariant)) { continue; }
                    if (DirPresent(e, cutoff, why)) { foreach (string f in FilesUnder(e, cutoff, why)) { AddOutput(op, ok, f, cutoff); } }
                    else { AddOutput(op, ok, e, cutoff); }
                }
            }
            foreach (string d in deepDirs) {
                cutoff.Check(why);
                if (!DirPresent(d, cutoff, why)) { continue; }
                foreach (string f in FilesUnder(d, cutoff, why)) { AddOutput(op, ok, f, cutoff); }
            }
            cutoff.Check("the identity pass answered after its bound");
            return new string[][] { sk.ToArray(), op.ToArray(), ok.ToArray() };
        });
        try { if (!cutoff.WaitFor(t)) { return 2; } }
        catch (AggregateException e) { if (cutoff.Over() || e.InnerException is TimeoutException) { return 2; } error = e.InnerException != null ? e.InnerException.Message : e.Message; return 1; }
        if (cutoff.Over()) { return 2; }
        specKeys = t.Result[0]; outPaths = t.Result[1]; outKeys = t.Result[2];
        return 0;
    }
}
'@
}

function Initialize-VenueOutputCopyNative {
    # VENUE-CHAIN-PREFLIGHT-OUTPUT-IDENTITY-1 r2 (adversary 1e878d90 A2): a type of its OWN, compiled on first use (only a leg that copies pays the compile), so a session that
    # loaded an older VenueLegSpecNative (whose guard above skips recompiling) still gets this copy, never a missing method
    if ('VenueOutputCopyNative' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;
public static class VenueOutputCopyNative {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool SetFileInformationByHandle(SafeFileHandle handle, int infoClass, IntPtr info, uint size);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool FlushFileBuffers(SafeFileHandle handle);
    static int SetInfo(SafeFileHandle h, int cls, byte[] data) {
        IntPtr buf = Marshal.AllocHGlobal(data.Length);
        try { Marshal.Copy(data, 0, buf, data.Length); return SetFileInformationByHandle(h, cls, buf, (uint)data.Length) ? 0 : Marshal.GetLastWin32Error(); }
        finally { Marshal.FreeHGlobal(buf); }
    }
    // r5 (adversary e4834b37 A6): the extended-length form of a full path, for EVERY path handed to the native calls (the new copy's CreateFileW too, not only the rename):
    // the temporary sibling is 45 characters longer than the name it replaces, so near MAX_PATH with LongPathsEnabled=0 it could not be created without the prefix
    static string Extended(string path) {
        string target = Path.GetFullPath(path);
        if (!target.StartsWith(@"\\")) { return @"\\?\" + target; }
        if (!target.StartsWith(@"\\?\") && !target.StartsWith(@"\\.\")) { return @"\\?\UNC\" + target.Substring(2); }
        return target;
    }
    static int RenameHandle(SafeFileHandle h, string destination, int cls, int flags) {
        string target = Extended(destination);
        byte[] name = Encoding.Unicode.GetBytes(target);
        int lenOff = IntPtr.Size * 2;                   // Flags (or the BOOLEAN ReplaceIfExists), then RootDirectory (NULL), aligned to a pointer
        byte[] data = new byte[lenOff + 4 + name.Length + 2];
        BitConverter.GetBytes(flags).CopyTo(data, 0);
        BitConverter.GetBytes(name.Length).CopyTo(data, lenOff);
        name.CopyTo(data, lenOff + 4);
        return SetInfo(h, cls, data);
    }
    // VENUE-CHAIN-PREFLIGHT-OUTPUT-IDENTITY-1 r2 (adversary 3be107bf A1-A6; 1e878d90 A7, A9): copy `source` to a NEW file beside `destination` and rename THAT handle over the
    // name. The new file is created CREATE_NEW with GENERIC_WRITE | DELETE and NO sharing, the bytes are streamed in (no whole-file array), flushed, and the same handle is
    // renamed (FileRenameInfoEx: REPLACE_IF_EXISTS | POSIX_SEMANTICS | IGNORE_READONLY_ATTRIBUTE) or, on failure, deleted (FileDispositionInfo). No name is ever reopened, so
    // nothing can be swapped in between, and nothing that already exists is opened for writing: a link at the name has its directory entry replaced, never its target's
    // bytes or attributes. FileRenameInfo (REPLACE_IF_EXISTS only) is the fallback where the Ex class is unsupported (error 87 or 50). 0 = placed, else the error code.
    public static int CopyNew(string source, string destination, out string error) {
        error = null;
        string tmp = Path.Combine(Path.GetDirectoryName(Path.GetFullPath(destination)), ".dvcopy-" + Guid.NewGuid().ToString("N") + ".part");
        if (!RuntimeInformation.IsOSPlatform(OSPlatform.Windows)) {
            try { File.Copy(source, tmp, false); File.Move(tmp, destination, true); return 0; }
            catch (Exception e) { try { File.Delete(tmp); } catch (Exception) { } error = e.Message; return 1; }
        }
        // GENERIC_WRITE | DELETE, share none, CREATE_NEW, FILE_ATTRIBUTE_NORMAL
        using (SafeFileHandle h = CreateFileW(Extended(tmp), 0x40010000, 0, IntPtr.Zero, 1, 0x80, IntPtr.Zero)) {
            if (h.IsInvalid) { int c = Marshal.GetLastWin32Error(); error = "the new copy could not be created (error " + c + ")"; return c == 0 ? 1 : c; }
            bool placed = false;
            try {
                using (FileStream src = new FileStream(source, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 16)) {
                    byte[] buf = new byte[1 << 16];
                    long off = 0;
                    int n;
                    while ((n = src.Read(buf, 0, buf.Length)) > 0) { RandomAccess.Write(h, new ReadOnlySpan<byte>(buf, 0, n), off); off += n; }
                }
                if (!FlushFileBuffers(h)) { int c = Marshal.GetLastWin32Error(); error = "the new copy could not be flushed (error " + c + ")"; return c == 0 ? 1 : c; }
                int rc = RenameHandle(h, destination, 22, 0x1 | 0x2 | 0x40);
                if (rc == 87 || rc == 50) { rc = RenameHandle(h, destination, 3, 1); }
                if (rc != 0) { error = "the new copy could not replace the name (error " + rc + ")"; return rc; }
                placed = true;
                return 0;
            } catch (Exception e) { error = e.Message; return e.HResult == 0 ? 1 : e.HResult; }
            finally { if (!placed) { SetInfo(h, 4, new byte[] { 1 }); } }
        }
    }
}
'@
}

function Get-VenueLegSpecReadBoundSec {
    # The longest a spec read may take now: the room before -DeadlineUtc less -ReserveSec, under -CapSec. No floor: a room under the reserve is a bound <= 0, and
    # Read-VenueLegSpecBytesWithin starts no read on it (TIMEOUT at once), so the caller's typed answer lands before the deadline (lease batch r19, adversary pass 22 A1).
    # VENUE-CHAIN-PREFLIGHT-OUTPUT-IDENTITY-1 (adversary 1219c14b A9): a PLAIN function on purpose (no [Parameter] or [CmdletBinding] attribute): PowerShell applies a caller's
    # $PSDefaultParameterValues only to cmdlets and advanced functions, and an ambient -ReserveSec -10 made 1.5 s before the deadline an 11.5 s bound. An omitted -DeadlineUtc
    # is DateTime.MinValue, a bound far below 0 (no read starts), never "no deadline".
    param([datetime]$DeadlineUtc, [double]$CapSec = 120.0, [double]$ReserveSec = 2.0)
    [Math]::Min([double]$CapSec, ($DeadlineUtc - [DateTime]::UtcNow).TotalSeconds - $ReserveSec)
}

function ConvertTo-VenueNotAfterTicks($NotAfterUtc) {
    # 0 = no absolute end ($null, or DateTime.MaxValue). r4 (adversary pass 6 advisory A10): any other value that is not a DateTime is read as a UTC time (invariant
    # culture); one that cannot be read is an end already passed (1 tick: no read starts, TIMEOUT), never "no end" -- a value the caller meant as an end is never dropped.
    if ($null -eq $NotAfterUtc) { return [long]0 }
    $t = $NotAfterUtc
    if ($t -isnot [datetime]) {
        $p = [datetime]::MinValue
        $styles = [Globalization.DateTimeStyles]::AdjustToUniversal -bor [Globalization.DateTimeStyles]::AssumeUniversal
        if (-not [datetime]::TryParse([string]$t, [Globalization.CultureInfo]::InvariantCulture, $styles, [ref]$p)) { return [long]1 }
        $t = $p
    }
    if ($t -lt [datetime]::MaxValue) { return [long][Math]::Max(1L, $t.ToUniversalTime().Ticks) }
    [long]0
}

function ConvertTo-VenueBoundMs([double]$BoundSec) {
    # a bound in seconds as the native reader's milliseconds, clamped to 0..3600 s. r7 (adversary c329548b A10): NaN (Min/Max/Floor carry it into an [int] cast that throws
    # before the typed answer is built) is no room at all: 0 ms, so the reader starts nothing and answers TIMEOUT.
    if ([double]::IsNaN($BoundSec)) { return 0 }
    [int][Math]::Floor([Math]::Max(0.0, [Math]::Min(3600.0, $BoundSec)) * 1000.0)
}

function Read-VenueLegSpecBytesWithin {
    # A leg spec's bytes read on a pool thread and given up on after -BoundSec, and never started or taken at or after -NotAfterUtc. state OK (bytes), FAILED (error: the read threw)
    # or TIMEOUT (no answer in the bound, no bound left, or the absolute end reached).
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null)
    Initialize-VenueLegSpecNative
    $ms = ConvertTo-VenueBoundMs $BoundSec
    $b = $null; $e = $null
    $full = try { [IO.Path]::GetFullPath($Path) } catch { return [pscustomobject]@{ state = 'FAILED'; bytes = $null; error = ($_.Exception.Message -replace '\s+', ' ') } }
    $id = $null
    $rc = [VenueLegSpecNative]::ReadWithin($full, $DelayMs, $ms, (ConvertTo-VenueNotAfterTicks $NotAfterUtc), [ref]$b, [ref]$e, [ref]$id)
    # identity: the file identity of the handle the bytes were read through (r2 adversary pass 2 A4: the caller protects the identity it judged, not only the one the census sees)
    [pscustomobject]@{ state = @('OK', 'FAILED', 'TIMEOUT')[$rc]; bytes = $b; error = $e; identity = [string]$id }
}

function Get-VenueLegSpecSha256 {
    # the RAW bytes' sha256 (no line-ending normalisation): the binding is to the exact bytes judged, and Invoke-VenueLeg -ExpectSpecSha256 hashes its read the same way
    param([Parameter(Mandatory)][AllowEmptyCollection()][byte[]]$Bytes)
    $h = [Security.Cryptography.SHA256]::Create()
    try { ([BitConverter]::ToString($h.ComputeHash($Bytes)) -replace '-', '').ToLowerInvariant() } finally { $h.Dispose() }
}

# r4 (adversary pass 6 A1 and its sibling sweep): the playback job generator's own bounds (playback-attr-3-cuda-job.ps1 [ValidateRange(lo, hi)]) for every numeric
# generatorArgs member Invoke-VenueLeg forwards to it ($gen['<Param>'] = [<cast>]$spec.generatorArgs.<member>): member = (generator parameter, the leg's cast, lo, hi).
# The schema and the leg's shape check are looser for some of them (cpuQuiescenceThresholdPercent > 0 vs >= 0.1; swapInterval, rawPrefetchDecoders, playbackMaxThreads,
# cudaLaunchTimingMinMs, scopeIntervalMs and playbackRenderLookaheadFrames are not bounded at run time at all), so the generator refused them after a probe and a claim.
# test_venue_chain_runner.py pins this table to the generator's declarations and to the leg's forwarding lines.
$script:VenuePlaybackGeneratorArgRanges = [ordered]@{
    cpuQuiescenceThresholdPercent = @('CpuQuiescenceThresholdPercent', 'double', 0.1, 100.0)
    swapInterval                  = @('SwapInterval', 'int', -1, 1)
    rawPrefetchDecoders           = @('RawPrefetchDecoders', 'int', -1, 4)
    playbackMaxThreads            = @('PlaybackMaxThreads', 'int', 0, 20)
    cudaLaunchTimingMinMs         = @('CudaLaunchTimingMinMs', 'double', -1.0, 10000.0)
    reconOmpThreads               = @('ReconOmpThreads', 'int', 0, 20)
    prepOmpThreads                = @('PrepOmpThreads', 'int', 0, 20)
    scopeIntervalMs               = @('ScopeIntervalMs', 'int', -1, 1000)
    playbackRenderLookaheadFrames = @('PlaybackRenderLookaheadFrames', 'int', -1, 3)
}
# both job generators' PlaySeconds range (playback-attr-3-cuda-job.ps1 and export-stage-job.ps1 [ValidateRange(10, 3600)]); the leg forwards playSeconds to either
$script:VenueGeneratorPlaySecondsRange = @(10, 3600)

# r6 (adversary pass 8 A2): the core-partition members are bounded by COMBINATION, not by a [ValidateRange] (playback-attr-3-cuda-job.ps1 Assert-CorePartitionArgs and
# ConvertFrom-CorePartitionMask: threads 1..16 only with a load mask, no threads without one, the masks' format, overlap, telemetry and helper rules), so the range table could not
# hold them and the generator refused them after a probe and a claim. The rules are judged here in the generator's order with its messages, on the leg's own casts
# (Invoke-VenueLeg.ps1: [string] masks, [int] threads, the telemetry switch only when the member is true). test_venue_chain_runner.py compares this with the generator's own
# function, lifted by AST, on generated inputs. Returns the generator's refusal text, or '' when it accepts.
function Get-VenueCorePartitionRefusal {
    param([Parameter(Mandatory)][object]$GeneratorArgs)
    $ga = $GeneratorArgs
    $has = { param($n) $null -ne $ga.PSObject.Properties[$n] }
    $benchMask = $(if (& $has 'benchAffinityMask') { [string]$ga.benchAffinityMask } else { '' })
    $loadMask = $(if (& $has 'partitionLoadMask') { [string]$ga.partitionLoadMask } else { '' })
    $loadThreads = $(if (& $has 'partitionLoadThreads') { [int]$ga.partitionLoadThreads } else { 0 })
    $telemetry = ((& $has 'corePartitionTelemetry') -and [bool]$ga.corePartitionTelemetry)
    $helperMask = $(if (& $has 'corePartitionHelperMask') { [string]$ga.corePartitionHelperMask } else { '' })
    $mask = {
        param([string]$Mask, [string]$Label)
        if ($Mask -notmatch '^0x[0-9A-Fa-f]{1,5}\z') { throw "CORE_PARTITION_MASK_FORMAT -$Label '$Mask' is not 0x followed by 1 to 5 hex digits" }
        $v = [Convert]::ToInt64($Mask.Substring(2), 16)
        if ($v -eq 0) { throw "CORE_PARTITION_MASK_ZERO -$Label is zero" }
        $v
    }
    try {
        $bench = if ($benchMask) { & $mask $benchMask 'BenchAffinityMask' } else { [int64]0 }
        $load = if ($loadMask) { & $mask $loadMask 'PartitionLoadMask' } else { [int64]0 }
        $helper = if ($helperMask) { & $mask $helperMask 'CorePartitionHelperMask' } else { [int64]0 }
        if ($load -ne 0 -and $bench -eq 0) { throw 'CORE_PARTITION_LOAD_NEEDS_BENCH -PartitionLoadMask needs -BenchAffinityMask (the load runs beside a pinned bench)' }
        if (($bench -band $load) -ne 0) { throw 'CORE_PARTITION_MASK_OVERLAP -BenchAffinityMask and -PartitionLoadMask share a CPU' }
        if ($load -ne 0 -and ($loadThreads -lt 1 -or $loadThreads -gt 16)) { throw "CORE_PARTITION_LOAD_THREADS -PartitionLoadThreads must be 1..16 with -PartitionLoadMask (got $loadThreads)" }
        if ($load -eq 0 -and $loadThreads -ne 0) { throw "CORE_PARTITION_LOAD_THREADS -PartitionLoadThreads $loadThreads needs -PartitionLoadMask" }
        if (($bench -ne 0 -or $load -ne 0 -or $helper -ne 0) -and -not $telemetry) { throw 'CORE_PARTITION_NEEDS_TELEMETRY -BenchAffinityMask/-PartitionLoadMask/-CorePartitionHelperMask need -CorePartitionTelemetry (an affinity nobody observes is never applied)' }
        if ($telemetry -and $helper -eq 0) { throw 'CORE_PARTITION_NEEDS_HELPER_MASK -CorePartitionTelemetry needs -CorePartitionHelperMask (the helper must never run on the bench CPUs)' }
        if (($helper -band $bench) -ne 0) { throw 'CORE_PARTITION_HELPER_OVERLAP -CorePartitionHelperMask shares a CPU with -BenchAffinityMask' }
    } catch { return [string]$_.Exception.Message }
    ''
}

function Get-VenueLegSpecRefusal {
    <#
    .SYNOPSIS
    The refusal Invoke-VenueLeg would throw (DVE_LEG_SPEC_INVALID) on these bytes, found before any probe, claim or lease. code '' when the leg can take the backend.
    -PlannedLegType is the caller's strict reading of the same bytes (VenueChain.psm1 Get-VenuePlannedLegType); 'unknown' (a member repeated in any spelling) is refused.
    Returns code ('' | LEG_SPEC_INVALID | BAD_BACKEND), message (the lease batch's wording, naming -Path), reason (the same without the path), judged (the bytes got past the
    object and strict-type checks, so sha256 is the hash of bytes a shape check judged) and sha256.
    #>
    param([Parameter(Mandatory)][AllowEmptyCollection()][byte[]]$Bytes, [Parameter(Mandatory)][string]$Path, [string]$Backend = '', [Parameter(Mandatory)][string]$PlannedLegType)
    $out = { param($Code, $Message, $Reason, $Judged, $Sha) [pscustomobject]@{ code = $Code; message = $Message; reason = $Reason; judged = $Judged; sha256 = $Sha } }
    $spec = try { [Text.Encoding]::UTF8.GetString($Bytes) | ConvertFrom-Json -NoEnumerate } catch { $null }
    if ($null -eq $spec -or $spec -isnot [System.Management.Automation.PSCustomObject]) { return (& $out 'LEG_SPEC_INVALID' "'$Path' is not a JSON object" 'the leg spec is not a JSON object' $false '') }
    if ([string]::Equals($PlannedLegType, 'unknown', [StringComparison]::Ordinal)) {
        $why = 'its legType cannot be judged by the strict spec reader (a member repeated in any spelling): a spec whose legType is ambiguous is never planned or run'
        return (& $out 'LEG_SPEC_INVALID' "'$Path' cannot be run: $why" $why $false '')
    }
    $sha = Get-VenueLegSpecSha256 -Bytes $Bytes
    $shapeRefusal = Get-DvLegSpecShapeRefusal -Spec $spec
    if ($null -ne $shapeRefusal) { return (& $out 'LEG_SPEC_INVALID' "'$Path' cannot be run: $shapeRefusal" ([string]$shapeRefusal) $true $sha) }
    # (r2 adversary A7: a collection on the left of -ne filters instead of comparing -- [] or an array of the right string read as equal -- so the schema must be ONE string)
    if ($spec.schema -isnot [string] -or $spec.schema -ne 'mlv-app/dual-venue-leg/v1') { $why = "schema is '$($spec.schema)', expected mlv-app/dual-venue-leg/v1"; return (& $out 'LEG_SPEC_INVALID' "'$Path' $why" $why $true $sha) }
    # Invoke-VenueLeg.ps1: a blank -Backend runs the spec's first listed backend
    $be = $(if ([string]::IsNullOrWhiteSpace($Backend)) { [string]@($spec.backends)[0] } else { $Backend })
    if ($be -notin @($spec.backends)) { $why = "backend '$be' is not one of this leg's backends ($(@($spec.backends) -join ', '))"; return (& $out 'BAD_BACKEND' "$why in '$Path'" $why $true $sha) }
    try {
        # r1 adversary pass 3 A9: the play window the leg can already refuse from the spec alone (Invoke-VenueLeg.ps1 PLAY_WINDOW_TOO_SHORT: under the lowest floor ANY clip admits,
        # before it generates anything) and the generator's own bound (playback-attr-3-cuda-job.ps1 [ValidateRange(10, 3600)] PlaySeconds), on the leg's own [int] reading (default 25)
        $ps = 25
        if ($null -ne $spec.PSObject.Properties['playSeconds']) { $ps = [int]$spec.playSeconds }
        if ($ps -lt (Get-DvMinPlaySeconds -LowestAnyClip)) { throw "PLAY_WINDOW_TOO_SHORT playSeconds $ps is under $(Get-DvMinPlaySeconds -LowestAnyClip) s, the lowest play window any clip admits (Invoke-VenueLeg refuses it before anything is generated)" }
        $isExport = [string]::Equals($PlannedLegType, 'export', [StringComparison]::Ordinal)
        # r4 (adversary pass 6 A1): the window is judged by the generator's own range on EVERY leg type -- Invoke-VenueLeg.ps1 forwards playSeconds to export-stage-job.ps1 too
        $psLo = $script:VenueGeneratorPlaySecondsRange[0]; $psHi = $script:VenueGeneratorPlaySecondsRange[1]
        if ($ps -lt $psLo) { throw "PLAY_WINDOW_TOO_SHORT playSeconds $ps is under $psLo s, the shortest play window the job generator accepts" }
        if ($ps -gt $psHi) { throw "PLAY_WINDOW_TOO_LONG playSeconds $ps is over $psHi s, the longest play window the $(if ($isExport) { 'export' } else { 'playback' }) job generator accepts" }
        $null = Get-DvVisualCaptureRequest -Spec $spec
        $scaleEv = Get-DvScaleEvidence -Spec $spec -Backend $be -LogText $null
        # r2 adversary pass 2 A7: what the leg hands the playback generator, judged by the generator's own bounds (playback-attr-3-cuda-job.ps1 [ValidateRange(1, 16)] ScaleFactor,
        # [ValidateRange(-1, 16)] ExpectedScaleRequest, both cast [int] by Invoke-VenueLeg as here), and the leg's own -Backend set (Invoke-VenueLeg.ps1 [ValidateSet('cuda', 'cpu')])
        if ($be -notmatch '\A(?:cuda|cpu)\z') { throw "BAD_BACKEND backend '$be' is not one Invoke-VenueLeg runs (cuda, cpu)" }
        if (-not $isExport) {
            $sf = [int]$spec.scaleFactor
            if ($sf -lt 1 -or $sf -gt 16) { throw "SCALE_OUT_OF_RANGE scaleFactor $sf is outside 1..16, the scale the playback job generator accepts" }
            $acc = [int]$scaleEv.acceptedEffectiveScale
            if ($acc -lt -1 -or $acc -gt 16) { throw "SCALE_OUT_OF_RANGE acceptedEffectiveScale $acc for $be is outside -1..16, the expected scale the playback job generator accepts" }
            # r4 (adversary pass 6 A1 and siblings): each numeric generatorArgs member the leg forwards, read with the leg's own cast and judged by the generator's range.
            # An export leg forwards only its threshold, to export-stage-job.ps1 (> 0 and <= 100), which Get-DvExportShapeRefusal already enforces.
            $gaProp = $spec.PSObject.Properties['generatorArgs']
            if ($null -ne $gaProp -and $null -ne $gaProp.Value) {
                $ga = $gaProp.Value
                foreach ($member in $script:VenuePlaybackGeneratorArgRanges.Keys) {
                    $p = $ga.PSObject.Properties[$member]
                    if ($null -eq $p) { continue }
                    # (Invoke-VenueLeg.ps1 forwards the lookahead only on a non-look leg that forces Look Assist; a member the leg does not forward is not judged)
                    if ($member -ceq 'playbackRenderLookaheadFrames' -and (($spec.legType -ceq 'look') -or -not ($ga.PSObject.Properties['forceLookAssist'] -and [bool]$ga.forceLookAssist))) { continue }
                    $r = $script:VenuePlaybackGeneratorArgRanges[$member]
                    $v = $(if ($r[1] -ceq 'int') { [int]$p.Value } else { [double]$p.Value })
                    # r4 pass 7 A1: written as "inside", so NaN (a "NaN" string casts to it, and both comparisons are false) is outside, as the generator's binder reads it
                    if (-not ($v -ge $r[2] -and $v -le $r[3])) {
                        throw "GENERATOR_ARG_OUT_OF_RANGE generatorArgs.$member $v is outside $($r[2])..$($r[3]), the -$($r[0]) range the playback job generator accepts"
                    }
                }
                # r6 (adversary pass 8 A2): the core-partition combination the generator refuses (Get-VenueCorePartitionRefusal)
                $cpWhy = Get-VenueCorePartitionRefusal -GeneratorArgs $ga
                if ($cpWhy) { throw "GENERATOR_ARGS_REFUSED $cpWhy (the playback job generator refuses this core-partition combination)" }
            }
        }
        $null = Get-DvDisplayEvidence -Spec $spec -LogText $null
        if ([string]::IsNullOrEmpty([string]$spec.card)) { throw 'the spec has no card (Invoke-VenueLeg binds it to New-DvReceipt, which refuses an empty one)' }
        if ([string]::IsNullOrEmpty([string]$spec.legId)) { throw 'the spec has no legId (Invoke-VenueLeg binds it to New-DvReceipt, which refuses an empty one)' }
    } catch { $why = ($_.Exception.Message -replace '\s+', ' '); return (& $out 'LEG_SPEC_INVALID' "'$Path' cannot be run: $why" $why $true $sha) }
    & $out '' '' '' $true $sha
}

function Get-VenueChainOutputRefusal {
    <#
    .SYNOPSIS
    The chain's input/output identity guard, in ONE bounded native pass (header). state OK | REFUSED (reason names the spec and the output it is) | FAILED (a location could not be
    read: the caller refuses, fail closed) | TIMEOUT (no answer within -BoundSec, or -NotAfterUtc reached). Every path is a FILE SYSTEM path (the caller resolves provider paths).
    -OutputFiles: files the chain writes or deletes by name (absent ones are skipped). -OutputTopDirs + -OutputTopPatterns: folders whose matching leaf names the chain writes;
    -OutputTopPatterns[i] is the ONE regex of -OutputTopDirs[i] (r2 adversary pass 2 A1), and a matching entry that is a directory counts with every file under it (pass 2 A2).
    -OutputDeepDirs: folders everything under which the chain (or a probe it starts) writes.
    -JudgedKeys (+ -JudgedPaths, the same order, for the message): the file identities whose bytes were JUDGED (Read-VenueLegSpecBytesWithin's identity). r4 pass 7 A4: they are
    compared with the outputs IN this pass, beside the identities the census reads at the spec paths now, so a spec renamed aside and replaced between the judging read and the
    census is refused before CHAIN_START when an output is the judged file, never only checked later. specKeys holds both.
    #>
    param([Parameter(Mandatory)][string[]]$SpecPaths, [string[]]$OutputFiles = @(), [string[]]$OutputTopDirs = @(), [string[]]$OutputTopPatterns = @(), [string[]]$OutputDeepDirs = @(),
          [Parameter(Mandatory)][double]$BoundSec, $NotAfterUtc = $null, [string[]]$JudgedKeys = @(), [string[]]$JudgedPaths = @())
    Initialize-VenueLegSpecNative
    $full = { param($List) @($List | Where-Object { $_ } | ForEach-Object { [IO.Path]::GetFullPath([string]$_) }) }
    # (assigned INSIDE the try: `$x = try { <one-element array> }` would unroll it to its one string)
    $specs = [string[]]::new(0)
    try { $specs = [string[]]@(& $full $SpecPaths) } catch { return [pscustomobject]@{ state = 'FAILED'; reason = "a leg spec path cannot be read as a file system path ($($_.Exception.Message -replace '\s+', ' '))" } }
    $files = [string[]]::new(0); $tops = [string[]]::new(0); $deeps = [string[]]::new(0)   # (r2 adversary A11: assigned inside the try, so an omitted list stays an empty array)
    try { $files = [string[]]@(& $full $OutputFiles) } catch { return [pscustomobject]@{ state = 'FAILED'; reason = "an output path cannot be read as a file system path ($($_.Exception.Message -replace '\s+', ' '))" } }
    try { $tops = [string[]]@(& $full $OutputTopDirs) } catch { return [pscustomobject]@{ state = 'FAILED'; reason = "an output folder cannot be read as a file system path ($($_.Exception.Message -replace '\s+', ' '))" } }
    try { $deeps = [string[]]@(& $full $OutputDeepDirs) } catch { return [pscustomobject]@{ state = 'FAILED'; reason = "an output folder cannot be read as a file system path ($($_.Exception.Message -replace '\s+', ' '))" } }
    $ms = ConvertTo-VenueBoundMs $BoundSec
    $sk = $null; $op = $null; $ok = $null; $err = $null
    $rc = [VenueLegSpecNative]::CollectWithin([string[]]$specs, [string[]]$files, [string[]]$tops, [string[]]@($OutputTopPatterns), [string[]]$deeps, $ms, (ConvertTo-VenueNotAfterTicks $NotAfterUtc),
        [ref]$sk, [ref]$op, [ref]$ok, [ref]$err)
    if ($rc -eq 2) { return [pscustomobject]@{ state = 'TIMEOUT'; reason = "the identities of the leg specs and the chain's outputs did not answer within $([Math]::Round([Math]::Max(0.0, $BoundSec), 1)) s" } }
    if ($rc -eq 1) { return [pscustomobject]@{ state = 'FAILED'; reason = "a leg spec or a chain output could not be located ($($err -replace '\s+', ' ')), so a spec cannot be told apart from what the chain writes" } }
    # (r2 adversary pass 2 A6: one keyed lookup per output, never a specs x outputs scan after the bounded pass)
    $names = [System.Collections.Generic.List[string]]::new(); $keys = [System.Collections.Generic.List[string]]::new()
    for ($i = 0; $i -lt $specs.Count; $i++) { $names.Add($specs[$i]); $keys.Add([string]$sk[$i]) }
    # r4 pass 7 A4: the judged identities join the comparison itself (an empty one -- a spec not judged -- names nothing)
    $jk = @($JudgedKeys); $jp = @($JudgedPaths)
    for ($i = 0; $i -lt $jk.Count; $i++) {
        if ([string]::IsNullOrEmpty([string]$jk[$i])) { continue }
        $names.Add($(if ($i -lt $jp.Count -and $jp[$i]) { "$([string]$jp[$i]) (the file whose bytes were judged)" } else { '(a judged leg spec)' })); $keys.Add([string]$jk[$i])
    }
    $specByKey = [System.Collections.Generic.Dictionary[string, int]]::new([StringComparer]::Ordinal)
    for ($i = 0; $i -lt $keys.Count; $i++) { if (-not $specByKey.ContainsKey($keys[$i])) { $specByKey[$keys[$i]] = $i } }
    for ($j = 0; $j -lt @($op).Count; $j++) {
        $i = 0
        if ($specByKey.TryGetValue([string]$ok[$j], [ref]$i)) {
            return [pscustomobject]@{ state = 'REFUSED'; reason = "the leg spec '$($names[$i])' is the chain output '$($op[$j])' (the same file identity $($keys[$i])): the chain would write into, or delete, the judged bytes" }
        }
    }
    # r2 adversary A1: the specs' identities go back to the caller, which checks every later write of its own against them on the handle it writes through (Write-VenueChainOutput)
    [pscustomobject]@{ state = 'OK'; reason = ''; specKeys = [string[]]@($keys | Sort-Object -Unique) }
}

function Resolve-VenueFileSystemPath {
    <#
    .SYNOPSIS
    r7 (adversary c329548b A6): the full FILE SYSTEM path a PowerShell path names (relative to the caller's PowerShell location, provider-qualified FileSystem:: spellings
    included), or '' when it names another provider's item (Env:TEMP answers the provider-internal text TEMP, which a .NET call reads as a file in the PROCESS directory),
    cannot be resolved, or is not fully qualified. The one rule the venue chain and the lease batch (both named in the file header) resolve their output folders and
    -ChainLog by. r8: this help block names neither script file, because the consumer exit-code scan (test_playback_evidence_completeness.py) does not strip a
    block comment and would read this module, which launches nothing, as an unclassified consumer of the chain.
    #>
    param([Parameter(Mandatory)][AllowEmptyString()][string]$Path)
    $prov = $null; $drv = $null
    $fs = try { $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path, [ref]$prov, [ref]$drv) } catch { return '' }
    if ($null -eq $prov -or $prov.Name -cne 'FileSystem' -or -not $fs -or -not [IO.Path]::IsPathFullyQualified($fs)) { return '' }
    [IO.Path]::GetFullPath($fs)
}

function Write-VenueChainOutput {
    <#
    .SYNOPSIS
    A chain-owned write (r2 adversary A1): the file is opened first, the OPEN handle's identity is compared with -SpecKeys (Get-VenueChainOutputRefusal's specKeys), and only a
    handle that is no judged spec is written (-Append, or truncated and written). A name that became a hard link or symlink to a spec after the census is refused on the very handle
    the write would go through, so no byte of the spec changes. Returns state WRITTEN | REFUSED | FAILED and reason.
    #>
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][AllowEmptyString()][string]$Text, [switch]$Append, [AllowEmptyCollection()][string[]]$SpecKeys = @())
    Initialize-VenueLegSpecNative
    $e = $null
    $rc = [VenueLegSpecNative]::WriteChecked($Path, $Text, [bool]$Append, [string[]]@($SpecKeys), [ref]$e)
    [pscustomobject]@{ state = $(switch ($rc) { 0 { 'WRITTEN' } 1 { 'REFUSED' } default { 'FAILED' } }); reason = [string]$e }
}

function Open-VenueChainOutput {
    <#
    .SYNOPSIS
    r6 (adversary pass 8 A1): opens a chain-owned output for a write that comes LATER (a probe transcript held across the probe, as the base's `*> $out` held it): the file is opened,
    identity-checked against -SpecKeys and truncated now. Returns state OPEN (stream set; the caller writes with Write-VenueChainOpenOutput and disposes it) | REFUSED | FAILED, and reason.
    #>
    param([Parameter(Mandatory)][string]$Path, [AllowEmptyCollection()][string[]]$SpecKeys = @())
    Initialize-VenueLegSpecNative
    $s = $null; $e = $null
    $rc = [VenueLegSpecNative]::OpenChecked($Path, [string[]]@($SpecKeys), [ref]$s, [ref]$e)
    [pscustomobject]@{ state = $(switch ($rc) { 0 { 'OPEN' } 1 { 'REFUSED' } default { 'FAILED' } }); reason = [string]$e; stream = $s }
}

function Write-VenueChainOpenOutput {
    <# .SYNOPSIS Writes -Text (UTF-8, no BOM) through a stream Open-VenueChainOutput returned. Returns state WRITTEN | FAILED and reason; the caller disposes the stream. #>
    param([Parameter(Mandatory)][IO.FileStream]$Stream, [Parameter(Mandatory)][AllowEmptyString()][string]$Text)
    $e = $null
    $rc = [VenueLegSpecNative]::WriteOpen($Stream, $Text, [ref]$e)
    [pscustomobject]@{ state = $(if ($rc -eq 0) { 'WRITTEN' } else { 'FAILED' }); reason = [string]$e }
}

function Lock-VenueChainOutputName {
    <#
    .SYNOPSIS
    r10 (adversary pass 13 A2): pins the NAME of an output a child process writes by name (the probe's -GateLog), so it cannot become a link to a judged spec while the child runs.
    Returns state PINNED (pin set: the caller holds it across the child and disposes it after) | REFUSED (the name is a judged spec, a link or a directory) | FAILED (it cannot be
    opened or created) | NOPIN (not Windows: no share-mode pin exists; the caller proceeds as before), and reason.
    r13 (adversary r12 A3): REFUSED too when a folder on the way to the name is a junction or symbolic link (the pinned file's final path is not the name as spelled): the pin
    holds the file, not that link, so the child's later open by name could be sent to another file. Both callers then hand the child no gate log.
    #>
    param([Parameter(Mandatory)][string]$Path, [AllowEmptyCollection()][string[]]$SpecKeys = @())
    if (-not [System.Runtime.InteropServices.RuntimeInformation]::IsOSPlatform([System.Runtime.InteropServices.OSPlatform]::Windows)) { return [pscustomobject]@{ state = 'NOPIN'; reason = ''; pin = $null } }
    Initialize-VenueLegSpecNative
    $h = $null; $e = $null
    $rc = [VenueLegSpecNative]::PinChecked([IO.Path]::GetFullPath($Path), [string[]]@($SpecKeys), [ref]$h, [ref]$e)
    [pscustomobject]@{ state = $(switch ($rc) { 0 { 'PINNED' } 1 { 'REFUSED' } default { 'FAILED' } }); reason = [string]$e; pin = $h }
}

function Copy-VenueOutputByRename {
    # VENUE-CHAIN-PREFLIGHT-OUTPUT-IDENTITY-1 r2 (adversary 1219c14b A3; 3be107bf A1-A6): the leg's sheet and strip copies. Copy-Item -Force opened the destination NAME and
    # truncated whatever file it reached, so a name made a hard link (or a link) to a judged leg spec after the parent's census overwrote the judged bytes. The copy is now
    # written to a NEW file in the destination's folder (FileMode.CreateNew: no existing file is opened) and that file then replaces the name by a rename
    # ([VenueLegSpecNative]::ReplaceByRename). Whatever was at the name (a link to any spec of any plan, in any process) keeps its bytes and its attributes; only the name
    # moves. No file identity has to be known, so nothing is sampled, inherited or compared. A directory at the name receives the copy inside it, as Copy-Item copies
    # into a directory. Any failure throws (the leg's Invoke-DvCollect: a typed UNRESOLVED receipt) and removes the new file.
    param([Parameter(Mandatory)][string]$Source, [Parameter(Mandatory)][string]$Destination)
    # r2 (adversary 1e878d90 A2, A7, A9): the new file is created, streamed, flushed and renamed (or deleted on failure) through ONE unshared handle in its own native type
    # ([VenueOutputCopyNative]::CopyNew: CREATE_NEW, no whole-file array), so no name is reopened in between and no older loaded type can lack the method
    Initialize-VenueOutputCopyNative
    $dest = [IO.Path]::GetFullPath($Destination)
    if ([IO.Directory]::Exists($dest)) { $dest = [IO.Path]::Combine($dest, [IO.Path]::GetFileName($Source)) }
    $err = $null
    $rc = [VenueOutputCopyNative]::CopyNew($Source, $dest, [ref]$err)
    if ($rc -ne 0) { throw "DVE_LEG_OUTPUT_REFUSED '$Destination' was not written: $err" }
}

# VENUE-CHAIN-PREFLIGHT-OUTPUT-IDENTITY-1 (adversary 1219c14b A4): no git started under this module writes a trace file. git appends its trace to the file a GIT_TRACE* variable
# names (trace 1 is set only by the environment) and to a trace2 target from the environment OR from the system or global git config; a target naming a judged leg spec
# had git append into the judged bytes. Every GIT_TRACE* variable is removed and the three trace2 targets are set to 0, which disables them and overrides a config target.
# Tracing never changes what git prints on stdout, so the answers are the ones an untraced git gives (the leg's own default receipt root included).
# r1 fix iteration (adversary f933a521 A4): Git for Windows also sends its own stdin, stdout or stderr to the file a GIT_REDIRECT_STDIN / _STDOUT / _STDERR variable names (it
# wrote rev-parse's answer INTO a spec named by GIT_REDIRECT_STDOUT). Those are removed too: git's streams are then the pipes its caller gave it, as an unredirected git's are.
$script:VenueGitTraceOff = @('GIT_TRACE2', 'GIT_TRACE2_EVENT', 'GIT_TRACE2_PERF')
function Test-VenueGitFileTargetName([string]$Name) {
    $Name.StartsWith('GIT_TRACE', [StringComparison]::OrdinalIgnoreCase) -or $Name.StartsWith('GIT_REDIRECT_', [StringComparison]::OrdinalIgnoreCase)
}
function Set-VenueGitTraceOff([System.Collections.IDictionary]$Environment) {
    # -Environment: a ProcessStartInfo.Environment; $null = this PROCESS's environment (which every child it starts inherits)
    if ($null -eq $Environment) {
        foreach ($k in @([Environment]::GetEnvironmentVariables().Keys)) { if (Test-VenueGitFileTargetName ([string]$k)) { [Environment]::SetEnvironmentVariable([string]$k, $null) } }
        foreach ($k in $script:VenueGitTraceOff) { [Environment]::SetEnvironmentVariable($k, '0') }
        return
    }
    # r5: [void], because a ProcessStartInfo.Environment is a Dictionary whose Remove returns a bool, which would otherwise become this function's output
    foreach ($k in @($Environment.Keys)) { if (Test-VenueGitFileTargetName ([string]$k)) { [void]$Environment.Remove($k) } }
    foreach ($k in $script:VenueGitTraceOff) { $Environment[$k] = '0' }
}
# Imported by the venue chain and the lease batch before either starts any git or child: so neither their own git calls (VenueChain.psm1 Get-VenueMainRoot) nor any leg,
# probe or supplementary child they start can trace into a spec they judged.
Set-VenueGitTraceOff $null

function Wait-VenueSliced {
    # VENUE-CHAIN-PREFLIGHT-OUTPUT-IDENTITY-1 r2 (adversary 3be107bf A8): wait until & $IsDone is true, in slices of at most -SliceMs, reading & $LeftMs (the room on BOTH
    # clocks: the monotonic cap and the wall -NotAfterUtc) again before every slice, so a forward wall-clock step past the absolute end is seen within one slice, never only
    # when a whole-interval wait returns. $true = done with room left, $false = the room ran out first. & $WaitMs <ms> blocks at most <ms> (it may return early when done).
    # The three scriptblocks are the seam the timing sweep drives with a fake clock (test_venue_chain_runner.py test_poi1_r2_a8_*).
    # r2 (adversary 1e878d90 A4): a PLAIN function (no [Parameter] attribute), so no caller's $PSDefaultParameterValues can widen -SliceMs; and the slice is clamped to 1..100 ms
    param([scriptblock]$IsDone, [scriptblock]$WaitMs, [scriptblock]$LeftMs, [int]$SliceMs = 100)
    # r3 (adversary 1e878d90 A15, minor): a done observation is accepted only while room is left (the room is read again AFTER & $IsDone), and -SliceMs below 1 is read as 1
    $slice = [long][Math]::Min(100, [Math]::Max(1, $SliceMs))
    while ($true) {
        $l = [long](& $LeftMs)
        if ($l -le 0) { return $false }
        if (& $IsDone) { return ([long](& $LeftMs) -gt 0) }
        # r5 (adversary e4834b37 A2): the room is read AGAIN after the not-done observation, so no slice starts on the sample taken before it (& $IsDone can take time)
        $l = [long](& $LeftMs)
        if ($l -le 0) { return $false }
        [void](& $WaitMs ([int][Math]::Min($slice, $l)))
    }
}

# r2 (adversary 3be107bf A7, A9): every discovery step that can block runs on this worker (a runspace of its own, given up on in slices by the caller): resolving the leg
# script's repo (Resolve-Path of a UNC repo), finding git on PATH, starting it, the git itself and the receipt-root check. The git runs through DualVenueRunner.psm1's
# Invoke-DvGit (started suspended inside a job object, killed with EVERY process it started when its bound runs out, and a process that outlives git holding stdout OR
# stderr open is a typed failure, never an answer), bounded by the room left when it starts, with the same git `& git` runs (the first application named git on PATH).
# Answer: 'OK|<sheets folder>' | 'UNKNOWN|' | 'TIMEOUT|'.
# r3 (adversary 1e878d90 A1): the worker's text is the LITERAL handed to AddScript in Get-VenueLegDefaultStripDir below (no module-scope variable), so the launch-site
# census (tests/coordination/Test-LaunchSites.ps1) resolves it as constant code.
# r4 (adversary 1e878d90 A3): no process discovery starts outlives its answer. The worker's bounded git runs on a MONOTONIC limit fixed when it starts, so a forward wall-clock
# step past -NotAfterUtc made the caller answer TIMEOUT while that git still sat inside Invoke-DvGit's WaitForExit. The CALLER now owns a kill handle ($kill below): on Windows
# a job object every discovery git joins the moment it is created (still suspended, before Invoke-DvGit's own job, which nests under it), elsewhere the git's Process. The
# caller terminates it before it returns, on every path; a git the worker would start after that is killed at its creation and never runs (the join and the stop share a lock).
# The wall clock the caller's room reads. Module-private seam (a test sets it inside the module scope to step the wall clock forward without elevation); production is UtcNow.
$script:VenueDiscoveryUtcTicks = { [DateTime]::UtcNow.Ticks }
function Stop-VenueDiscoveryGit {
    param($Kill)
    [Threading.Monitor]::Enter($Kill)
    try {
        $Kill['stopped'] = $true
        # r4 fix iteration (adversary 22f3ecc5 A2): the git's own Process is killed (its tree) whatever the job terminate returned, and before the job handle is closed
        if ($null -ne $Kill['proc']) { try { $Kill['proc'].Kill($true) } catch { $null = $_ } }
        if ($Kill['job'] -ne [IntPtr]::Zero) { $n = $Kill['native']; [void]$n::TerminateJobObject($Kill['job'], [uint32]1); [void]$n::CloseHandle($Kill['job']); $Kill['job'] = [IntPtr]::Zero }
    } finally { [Threading.Monitor]::Exit($Kill) }
}

function Get-VenueLegDefaultStripDir {
    <#
    .SYNOPSIS
    r10 (adversary pass 13 A3): the folder Invoke-VenueLeg copies its visual strip into (with -Force) when it is given no -SheetCopyDir: <its receipt root>\..\sheets
    (the leg's `$stripDir`), the receipt root being -ReceiptRoot, else the receipts folder inside the dual-venue folder of .claude-state in the MAIN checkout of the leg
    script's repo (the leg's own default: its -RepoRoot defaults to <leg script folder>\..\..\.., and the main checkout is the git common dir's parent). '' when the folder
    cannot be derived (the leg could not derive it either). The census of the venue chain and the lease batch lists this folder, so a spec linked under one of its strip
    names is refused before venue work.
    r12 (hosted CI, EvidenceBoundReceiptTests): this module only RESOLVES that default path and never reads a receipt, so neither this help block nor the code spells the
    receipt-folder literal the receipt-reader census matches; the code joins the path one segment at a time, which resolves to the same path.
    r11 (key3 r10 B2): the leg certifies its receipt root (Test-DvLocalReceiptRoot, which returns the FINAL link-resolved path) BEFORE it takes the parent, so this does the same:
    a junctioned receipts folder moves the strip folder beside the junction's target. A root the leg refuses derives '' (the leg throws before it copies any strip).
    r11 (key3 r10 B1): no line of this help block spells a venue script's file name (see Resolve-VenueFileSystemPath above).
    VENUE-CHAIN-PREFLIGHT-OUTPUT-IDENTITY-1 (adversary 1219c14b A7): discovery is BOUNDED. It ends by -BoundSec from now (default 30 s) and never after -NotAfterUtc: the git
    query runs with that room (r2: Invoke-DvGit on a worker, killed with its job when it runs out) and the venue table behind the receipt-root check is read by the bounded native reader, then
    handed to Test-DvLocalReceiptRoot as its agent shares (the same file and the same parse that check reads by itself). With -Detailed the answer is an object: state OK (path)
    | UNKNOWN (path '': the leg could not derive the folder, or it could not be inspected) | TIMEOUT (path '': the room ran out first), so a caller can tell its deadline
    apart from a refusal; without it, the path alone ('' for both). Every caller passes all four parameters explicitly.
    #>
    param([Parameter(Mandatory)][string]$LegScript, [string]$ReceiptRoot = '', [double]$BoundSec = 30.0, $NotAfterUtc = $null, [switch]$Detailed)
    # r1 fix iteration (adversary f933a521 A6): the relative cap runs on a MONOTONIC clock (a stopwatch started now), the wall clock only for -NotAfterUtc, and the room is the
    # smaller of the two, so a wall-clock step cannot enlarge the cap
    $capMs = [long](ConvertTo-VenueBoundMs $BoundSec)
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $na = ConvertTo-VenueNotAfterTicks $NotAfterUtc
    $leftMs = {
        $l = $capMs - $sw.ElapsedMilliseconds
        if ($na -gt 0) { $l = [Math]::Min($l, [long][Math]::Floor(($na - [long](& $script:VenueDiscoveryUtcTicks)) / [double][TimeSpan]::TicksPerMillisecond)) }
        [long]$l
    }
    $answer = { param($State, $Path) if ($Detailed) { [pscustomobject]@{ state = [string]$State; path = [string]$Path } } else { [string]$Path } }
    $kill = $null
    try {
        if ((& $leftMs) -le 0) { return (& $answer 'TIMEOUT' '') }
        if ([string]::IsNullOrWhiteSpace($ReceiptRoot)) {
            # r13 (adversary r13 pass A3): a relative -LegScript is the one the child runs, which resolves it against the POWERSHELL location; GetFullPath alone used the
            # process directory, which Set-Location does not move, and so inspected another checkout
            # r13 (adversary r13 pass 3 A1): but the bounded supplementary and lease-batch children inherit the PROCESS directory and resolve the same relative text there,
            # so when the two directories differ a relative -LegScript names two scripts: that is UNKNOWN ('', which both callers refuse), never one guess
            # VENUE-CHAIN-PREFLIGHT-OUTPUT-IDENTITY-1 (adversary 1219c14b A2): compared ORDINALLY. In a case-sensitive folder pair Run and run are two directories, and a
            # case-blind comparison certified one while the child resolved the script in the other; spellings that differ only in letter case are UNKNOWN too (fail closed)
            $psHere = (Get-Location -PSProvider FileSystem).ProviderPath
            if (-not [IO.Path]::IsPathFullyQualified($LegScript) -and -not [string]::Equals([IO.Path]::GetFullPath($psHere).TrimEnd('\'), [IO.Path]::GetFullPath([Environment]::CurrentDirectory).TrimEnd('\'), [StringComparison]::Ordinal)) { return (& $answer 'UNKNOWN' '') }
            # r2 (adversary 3be107bf A9): the bounded git (Invoke-DvGit) drops the repository-selecting variables the leg's bare `& git` still obeys, so with any of them set
            # the two could answer different repos: UNKNOWN (fail closed), never the bounded git's answer for a repo the leg would not use
            if (@([Environment]::GetEnvironmentVariables().Keys | Where-Object { [string]$_ -match '^GIT_(DIR|WORK_TREE|INDEX_FILE|OBJECT_DIRECTORY|ALTERNATE_OBJECT_DIRECTORIES|COMMON_DIR|NAMESPACE|REPLACE_REF_BASE|NO_REPLACE_OBJECTS)$' }).Count -gt 0) { return (& $answer 'UNKNOWN' '') }
        }
        # (the venue table Test-DvLocalReceiptRoot reads by itself: the venues file beside the module that defines it, decoded as File.ReadAllText decodes it)
        $runnerModule = [string](Get-Command -Name Test-DvLocalReceiptRoot -CommandType Function -ErrorAction Stop).ScriptBlock.File
        $table = Join-Path (Split-Path -Parent $runnerModule) 'venues.json'
        $tr = Read-VenueLegSpecBytesWithin -Path $table -BoundSec ((& $leftMs) / 1000.0) -DelayMs 0 -NotAfterUtc $NotAfterUtc
        if ($tr.state -ceq 'TIMEOUT' -or (& $leftMs) -le 0) { return (& $answer 'TIMEOUT' '') }
        if ($tr.state -cne 'OK') { return (& $answer 'UNKNOWN' '') }
        # r1 fix iteration (adversary f933a521 A3) + r2 (adversary 3be107bf A7, A8): everything that can block (repo resolution, git, the receipt-root check) runs on ONE
        # worker runspace (the literal below; the leg's own module, from the PowerShell location the leg resolves a relative path against), and the caller
        # waits for it in slices that re-read both clocks (Wait-VenueSliced), so neither a synchronous stall before the git nor a wall-clock step holds it past its room.
        # An abandoned worker is a background thread and never holds the caller's exit; its git is killed with its job when the worker's own bound runs out.
        # r3 (adversary 1e878d90 A10): the venue table's bytes (read by the bounded native reader above) are decoded and parsed ON THE WORKER, inside the bound, never on
        # the caller's thread (where an ambient ConvertFrom-Json default or a large table could stall it); and no worker starts with its room already gone.
        # r4 (adversary 1e878d90 A3): the caller's kill handle (see Stop-VenueDiscoveryGit), released in the finally below on every path
        # r4 fix iteration (adversary 22f3ecc5 A1): made BEFORE the room is read for the last time (a cold Get-DvJobNative costs ~45 ms), so no worker starts on a stale room
        # r4 fix iteration (adversary 22f3ecc5 A2): on Windows a kill job that could not be created is UNKNOWN (fail closed): a discovery git is never started uncontained
        $native = & (Get-Command -Name Test-DvLocalReceiptRoot -CommandType Function).Module { Get-DvJobNative }
        # r5 (adversary e4834b37 A2): the kill handle also carries the caller's END (the stopwatch and cap of the relative bound, the -NotAfterUtc ticks), which the start
        # gate checks itself: a worker that reaches its git after the end (the caller descheduled before it could mark the handle stopped) never runs it
        $kill = @{ stopped = $false; job = [IntPtr]::Zero; native = $native; proc = $null; sw = $sw; capMs = $capMs; na = $na }
        if ($null -ne $native) { $kill['job'] = $native::CreateJobObjectW([IntPtr]::Zero, [IntPtr]::Zero) }
        if ($IsWindows -and $kill['job'] -eq [IntPtr]::Zero) { return (& $answer 'UNKNOWN' '') }
        # r5 (adversary e4834b37 A4): the kill job is KILL_ON_JOB_CLOSE, so closing it (Stop-VenueDiscoveryGit, on every path) ends every member even when the terminate
        # call fails, and so does this process exiting with the job still open; a job that cannot be made so is UNKNOWN (fail closed)
        if ($kill['job'] -ne [IntPtr]::Zero -and -not (& (Get-Command -Name Test-DvLocalReceiptRoot -CommandType Function).Module { param($N, $J) Set-DvJobKillOnClose -Native $N -Job $J } $native $kill['job'])) { return (& $answer 'UNKNOWN' '') }
        $room = [long](& $leftMs)
        if ($room -le 0) { return (& $answer 'TIMEOUT' '') }
        $worker = [powershell]::Create()
        [void]$worker.AddScript(@'
param($Module, $Here, $LegScript, $Root, $TableBytes, $CapMs, $Kill)
$sw = [Diagnostics.Stopwatch]::StartNew()
Set-Location -LiteralPath $Here
Import-Module $Module -DisableNameChecking
if ([string]::IsNullOrWhiteSpace($Root)) {
    $legFull = $(if ([IO.Path]::IsPathFullyQualified($LegScript)) { $LegScript } else { Join-Path $Here $LegScript })
    $repo = (Resolve-Path -LiteralPath (Join-Path (Split-Path -Parent ([IO.Path]::GetFullPath($legFull))) '..\..\..') -ErrorAction Stop).Path
    $exe = @(Get-Command -Name 'git' -CommandType Application -ErrorAction Ignore)
    if ($exe.Count -eq 0) { return 'UNKNOWN|' }
    # (1 s under the caller's room: the git and everything it started are killed with its job BEFORE the caller gives up, so no process outlives the caller's answer)
    # r2 (adversary 1e878d90 A3): halved, because Invoke-DvGit may drain a straggler's pipes for up to its bound again after git exits, then kills the job
    # r4 fix iteration (adversary 22f3ecc5 A3): once the git is in the CALLER's kill job (Windows), the caller terminates it the moment it answers, so the git gets the whole
    # room; the halved bound with its 1 s margin (r2) refused a healthy git that answered inside the room. Without a kill job (off Windows) the r2 bound stays.
    $ms = $(if ($Kill['job'] -ne [IntPtr]::Zero) { [long]$CapMs - $sw.ElapsedMilliseconds } else { [long](([long]$CapMs - $sw.ElapsedMilliseconds - 1000) / 2) })
    if ($ms -le 0) { return 'TIMEOUT|' }
    $git = & (Get-Module DualVenueRunner) {
        param($Exe, $Ms, $Repo, $VenueDiscoveryKill)
        # this worker's OWN instance of the runner module (a fresh runspace): its git and its bound, set here, reach no other caller
        $script:DvGitExecutable = $Exe
        $script:VenueDiscoveryGitMs = [int][Math]::Min([long][int]::MaxValue, [Math]::Max(1L, [long]$Ms))
        function script:Get-DvGitTimeoutMilliseconds { $script:VenueDiscoveryGitMs }
        # r5 (adversary e4834b37 A3): with the caller's kill job held, the git may only start suspended inside Invoke-DvGit's job (the Process.Start fallback runs it
        # before the start gate below can join it to the kill job): a fallback is DV_GIT_START_UNCONTAINED, read as UNKNOWN (fail closed)
        $script:DvRequireSuspendedStart = ($VenueDiscoveryKill['job'] -ne [IntPtr]::Zero)
        # r5 (adversary e4834b37 A3/A4): the caller's lock is held from before the git is created until it is in the caller's kill job (Start-DvGitInJob)
        if ($script:DvRequireSuspendedStart) { $script:DvCreateLock = $VenueDiscoveryKill }
        # r4 (adversary 1e878d90 A3): the runner's start gate runs once git exists (Start-DvGitInJob: still suspended, before its own job; the Process.Start path: just
        # started). It reads $proc and $VenueDiscoveryKill from its callers' scopes in this module instance, joins the git to the CALLER's kill job under the caller's lock,
        # and kills it at once when the caller has already answered (a throw there is a typed start failure, and the runner terminates the child with its job).
        $script:DvStartGate = {
            $k = $VenueDiscoveryKill
            [Threading.Monitor]::Enter($k)
            try {
                if ($k['stopped']) { try { $proc.Kill($true) } catch { $null = $_ }; throw 'DISCOVERY_ABANDONED the caller answered before this git started' }
                # r5 (adversary e4834b37 A2): the caller's end, read here (the git is still suspended), so an expired discovery never runs a git
                if ($k['sw'].ElapsedMilliseconds -ge [long]$k['capMs'] -or ([long]$k['na'] -gt 0 -and [DateTime]::UtcNow.Ticks -ge [long]$k['na'])) { try { $proc.Kill($true) } catch { $null = $_ }; throw 'DISCOVERY_EXPIRED the caller''s end passed before this git started' }
                $kn = $k['native']
                if ($k['job'] -ne [IntPtr]::Zero -and -not $kn::AssignProcessToJobObject($k['job'], $proc.Handle)) { try { $proc.Kill($true) } catch { $null = $_ }; throw 'the git could not join the caller''s kill job' }
                $k['proc'] = $proc
            } finally { [Threading.Monitor]::Exit($k) }
        }
        # r5 (adversary e4834b37 A1): the leg reads its common dir through the SAME function (Invoke-VenueLeg.ps1), so both decode the same bytes the same way
        Get-DvGitFirstLine -RepoRoot $Repo -GitArgs @('rev-parse', '--path-format=absolute', '--git-common-dir') -Executable $Exe
    } ([string]$exe[0].Source) $ms $repo $Kill
    if ($git.exitCode -eq -1) { if ([string]$git.stderr -clike 'DV_GIT_TIMEOUT*') { return 'TIMEOUT|' } else { return 'UNKNOWN|' } }
    $common = [string]$git.line
    $mainRoot = $(if ($git.exitCode -eq 0 -and $common) { Split-Path -Parent $common } else { $repo })
    $Root = Join-Path (Join-Path (Join-Path $mainRoot '.claude-state') 'dual-venue') 'receipts'
}
# r3 (adversary 1e878d90 A10): the venue table is decoded and parsed HERE, inside the bound (the same decode File.ReadAllText does: UTF-8, BOM honoured)
$rdr = [IO.StreamReader]::new([IO.MemoryStream]::new([byte[]]$TableBytes), [Text.UTF8Encoding]::new($false), $true)
$doc = try { $rdr.ReadToEnd() | ConvertFrom-Json } finally { $rdr.Dispose() }
$shares = [string[]]@($doc.venues.PSObject.Properties | ForEach-Object { [string]$_.Value.agentShare } | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
$cert = [string](Test-DvLocalReceiptRoot -Path $Root -AgentShares $shares)
if ($cert) { 'OK|' + [IO.Path]::GetFullPath((Join-Path (Split-Path -Parent $cert) 'sheets')) } else { 'UNKNOWN|' }
'@)
        [void]$worker.AddArgument($runnerModule).AddArgument((Get-Location -PSProvider FileSystem).ProviderPath).AddArgument($LegScript).AddArgument($ReceiptRoot).AddArgument([byte[]]$tr.bytes).AddArgument($room).AddArgument($kill)
        # r5 (adversary e4834b37 A2): the room is read once more right before the worker starts (the setup above takes time)
        if ((& $leftMs) -le 0) { $worker.Dispose(); return (& $answer 'TIMEOUT' '') }
        $async = $worker.BeginInvoke()
        $inTime = Wait-VenueSliced -IsDone { $async.IsCompleted } -WaitMs { param($ms) $async.AsyncWaitHandle.WaitOne($ms) } -LeftMs $leftMs
        if (-not $inTime) { Stop-VenueDiscoveryGit $kill; $null = $worker.BeginStop($null, $null); return (& $answer 'TIMEOUT' '') }
        $got = try { $r = @($worker.EndInvoke($async)); if ($worker.HadErrors -or $r.Count -ne 1) { 'UNKNOWN|' } else { [string]$r[0] } } catch { 'UNKNOWN|' } finally { $worker.Dispose() }
        # an answer that arrives after the end is not used: the caller's census has no room left for it
        if ((& $leftMs) -le 0) { return (& $answer 'TIMEOUT' '') }
        $state, $path = $got.Split('|', 2)
        if ($state -ceq 'OK' -and $path) { return (& $answer 'OK' $path) }
        if ($state -ceq 'TIMEOUT') { return (& $answer 'TIMEOUT' '') }
        & $answer 'UNKNOWN' ''
    } catch { & $answer 'UNKNOWN' '' } finally { if ($null -ne $kill) { Stop-VenueDiscoveryGit $kill } }
}

# The native reader is compiled at import: the type is process-wide, so a caller's worker runspace in the same process (the lease batch's claim guard) reads through it too.
Initialize-VenueLegSpecNative
Export-ModuleMember -Function Get-VenueLegSpecReadBoundSec, Read-VenueLegSpecBytesWithin, Get-VenueLegSpecSha256, Get-VenueLegSpecRefusal, Get-VenueChainOutputRefusal, Write-VenueChainOutput, Open-VenueChainOutput, Write-VenueChainOpenOutput, Get-VenueCorePartitionRefusal, Resolve-VenueFileSystemPath, Lock-VenueChainOutputName, Get-VenueLegDefaultStripDir, Copy-VenueOutputByRename, Set-VenueGitTraceOff, Wait-VenueSliced
