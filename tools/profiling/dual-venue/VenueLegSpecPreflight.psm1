# VenueLegSpecPreflight.psm1 -- the ONE leg-spec preflight the venue chain (Invoke-VenueChain.ps1) and the lease batch (Invoke-VenueLeaseBatch.ps1) both call
# (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1; EVERY-FRAME-VISUAL-LEG-SPEC-1 r3 adversary A1/A5/A6/A8 and r1 A2, on master 37aa1916).
#
#   Read-VenueLegSpecBytesWithin   a leg spec's bytes read on a pool thread and given up on after a bound: a share that stopped answering cannot hold the caller past its
#                                  deadline (state OK | FAILED | TIMEOUT). -NotAfterUtc is the caller's absolute end: no read starts at or after it, and an answer that
#                                  arrives after it is TIMEOUT (r1 adversary A8: a relative bound computed before the caller was suspended is never the only clock).
#                                  Moved here from Invoke-VenueLeaseBatch.ps1 (Read-SpecBytesWithin, r19 sol r18 B2), whose body now reads through this native reader.
#   Read-VenueLegSpecBytesHeld     the same bounded read, but the handle stays OPEN (read access, FileShare.Read) and goes back to the caller (VENUE-CHAIN-CHILD-WRITE-IDENTITY-1):
#                                  while the venue chain holds it no child can write, delete, rename or replace the judged spec through any name or link, and the
#                                  chain's own identity-checked writers read the sharing violation such a write open meets as the REFUSED the identity check gives.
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

# VENUE-CHAIN-CHILD-WRITE-IDENTITY-1 r2 (adversary 83d736e1 A3): an Add-Type is process-wide and cannot be replaced, so a host that already compiled ANOTHER revision of this type
# (an older checkout's module imported first) kept it, and `Import-Module -Force` reused it: a missing member threw a raw MissingMethod on the first planning read, and a member
# that kept its name could have changed its meaning silently. The compiled type now carries the sha256 of its own source (SourceSha256, line endings normalised), and
# Get-VenueLegSpecNativeStale names a loaded type that is not this module's revision, so its callers answer a typed refusal instead.
$script:VenueLegSpecNativeSource = @'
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
    // r2 (adversary 83d736e1 A3): the sha256 of this source (the placeholder is replaced at compile time); Get-VenueLegSpecNativeStale compares it with the module's own
    public const string SourceSha256 = "@@VENUE_NATIVE_SOURCE_SHA256@@";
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
        // r11 (adversary aa9ffbb9 A2): the ONE bound starts here, before the spelling work below, so a caller suspended inside Quiet never gets a fresh budget after it
        Bound b = new Bound(timeoutMs, notAfterTicks);
        // r5 (adversary dc1a4e68 A1 sibling): the FileStream below is given a spelling it does not expand (Quiet: no I/O), so its open is the first I/O after the check
        try { path = Quiet(path); } catch (Exception e) { error = e.Message; return 1; }
        // r1 adversary pass 3 A1: the read itself starts only before the absolute end (checked again after the seam's sleep), and the wait is the shorter of the bound and what is
        // left before the absolute end, so a caller descheduled after computing its bound never waits a stale interval past it
        // r2 adversary A4: ONE bound, fixed at entry. The worker starts no read past it and gives up an answer that arrived after it (it throws instead of returning), so a caller
        // suspended between the launch and the wait can never take an answer that came after the bound.
        // r2 adversary pass 2 A5: the relative cap is counted on the MONOTONIC clock (a wall-clock step cannot stretch it), the absolute end on the wall clock, and both are checked
        // again after the wait, so a result that completed before a suspended caller resumed past the end is still TIMEOUT.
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
    // VENUE-CHAIN-CHILD-WRITE-IDENTITY-1: ReadWithin, but the handle the bytes were read through is KEPT and handed back (hold): read access with FileShare.Read only, so while
    // the caller holds it no process can open the file for writing, delete it, rename it or replace it, by this name or by any other (a hard link, symlink, junction or 8.3
    // spelling reaches the same file object, and share modes are checked per file). The caller disposes the hold. A hold the caller gave up waiting for is disposed when its
    // worker ends (never left open). Same codes as ReadWithin: 0 OK (bytes, identity, hold), 1 FAILED (error), 2 TIMEOUT.
    // r4 (adversary ae16279d A4): sink is the caller's registry of holds (the chain's $specHolds, which its finally disposes). A held handle is added to it HERE, inside this one
    // call, before the call returns: a pipeline stopped after the call returned (between statements of the caller) can no longer leave a live hold that no finally can see,
    // because there is no step between the handle existing and the registry naming it. A sink that refuses it disposes the hold (FAILED). sink null: the caller owns hold alone.
    public static int HoldWithin(string path, int delayMs, int timeoutMs, long notAfterTicks, System.Collections.IList sink, out byte[] bytes, out string error, out string identity, out SafeFileHandle hold) {
        bytes = null; error = null; identity = null; hold = null;
        if (timeoutMs <= 0 || Past(notAfterTicks)) { return 2; }
        // r6 pass 9 (adversary fcb3fa75 A3): a sink whose Add could wait is refused before any read (no hold is ever taken for it)
        if (!SinkCannotWait(sink)) { error = "the hold registry is a " + sink.GetType().FullName + ", whose Add can wait past the bound; give a plain List[object] or ArrayList"; return 1; }
        // r11 (adversary aa9ffbb9 A2): the ONE bound starts before the spelling work below (as in ReadWithin)
        Bound b = new Bound(timeoutMs, notAfterTicks);
        // r5 (adversary dc1a4e68 A1 sibling): File.OpenHandle below is given a spelling it does not expand (Quiet: no I/O), so its open is the first I/O after the check
        try { path = Quiet(path); } catch (Exception e) { error = e.Message; return 1; }
        System.Threading.Tasks.Task<object[]> t = System.Threading.Tasks.Task.Run(() => {
            if (delayMs > 0) { System.Threading.Thread.Sleep(delayMs); }
            b.Check("the bound passed before the read started");
            SafeFileHandle h = File.OpenHandle(path, FileMode.Open, FileAccess.Read, FileShare.Read);
            try {
                b.Check("the open answered after the bound");
                string key = RuntimeInformation.IsOSPlatform(OSPlatform.Windows) ? HandleKey(h, path) : "";
                MemoryStream ms = new MemoryStream();
                byte[] buf = new byte[81920];
                long off = 0;
                while (true) {
                    b.Check("the read reached its bound");
                    int n = RandomAccess.Read(h, buf, off);   // position-independent: the held handle keeps no file pointer state
                    if (n <= 0) { break; }
                    ms.Write(buf, 0, n); off += n;
                }
                b.Check("the read answered after its bound");
                return new object[] { ms.ToArray(), key, h };
            } catch { h.Dispose(); throw; }
        });
        System.Action drop = () => t.ContinueWith(x => { if (x.Status == System.Threading.Tasks.TaskStatus.RanToCompletion) { ((SafeFileHandle)x.Result[2]).Dispose(); } });
        try { if (!b.WaitFor(t)) { drop(); return 2; } }
        catch (AggregateException e) { if (b.Over() || e.InnerException is TimeoutException) { return 2; } error = e.InnerException != null ? e.InnerException.Message : e.Message; return 1; }
        if (b.Over()) { drop(); return 2; }
        SafeFileHandle got = (SafeFileHandle)t.Result[2];
        if (sink != null) {
            try { sink.Add(got); } catch (Exception e) { got.Dispose(); error = "the held read could not register its handle: " + e.Message; return 1; }
            // r4 pass 5 (adversary cf51e35c A3): a registration that waited (a synchronized sink another thread held) past the bound is TIMEOUT: the hold leaves the sink and
            // is disposed here, never handed back as OK after the deadline
            if (b.Over()) { try { sink.Remove(got); } catch (Exception) { } got.Dispose(); return 2; }
        }
        bytes = (byte[])t.Result[0]; identity = (string)t.Result[1]; hold = got;
        return 0;
    }
    // VENUE-CHAIN-CHILD-WRITE-IDENTITY-1: while the caller holds its judged specs (HoldWithin), a WRITE open of a name that became a link to one fails with a sharing violation
    // (ERROR_SHARING_VIOLATION, 32) before an identity check after it could refuse it. r1 (adversary f3d63252 A2, A3): no second lookup BY NAME (it could see another file, or
    // stall). r2 (adversary 83d736e1 A2): and a sharing violation alone proves nothing (an unrelated file another process holds open meets it too), so it is never read as the
    // spec refusal. The identity is therefore read FIRST, on a handle with attribute access only (FILE_READ_ATTRIBUTES takes no part in share checks, so it opens a held spec
    // as well), created when absent as the write open did (OPEN_ALWAYS), links followed as the write open followed them. A judged spec is REFUSED there. Otherwise the write
    // handle is re-opened from that SAME file object (ReOpenFile: no lookup by name), so a sharing violation it meets is a file that is no judged spec: FAILED, as on the base.
    // r4 (adversary ae16279d A1): that attribute-first open CREATED an absent file with no write access, so a reader taking it FileShare.Read before the write re-open made the
    // write fail (an empty file left, the first append thrown), where the base's FileStream held write access from the creating open. r4 pass 5 (adversary cf51e35c A1, A2):
    // a sharing violation classified by a SECOND open of the name judged whatever the name reached by then (a re-pointed junction), and a creating open that asked for
    // FILE_READ_ATTRIBUTES on top of GENERIC_WRITE failed where a DACL grants write alone. r4 pass 6 (adversary 382f32fa A1, A2): an attribute-only open FIRST left an
    // existing file without write access until its re-open (a reader arriving between them made the write fail where the base's first open held write access), and an
    // attribute open a DACL denied could not judge a held spec at all. So:
    //   1. The base's own open comes FIRST: GENERIC_WRITE exactly, OPEN_ALWAYS (an absent file is created WITH write access, an existing one gets it on this first open),
    //      share read, write and delete as FileShare.ReadWrite | FileShare.Delete. Its identity is read on that handle, as the base read it, and a judged spec is REFUSED
    //      before a byte is written (OPEN_ALWAYS never truncates; the caller truncates only after this returns). Any failure but a sharing violation is the base's FAILED.
    //   2. A sharing violation concludes nothing (it names no file). The file now at the name is opened with NO access (OPEN_EXISTING, links followed: no access check and
    //      no part in share checks, so a held spec opens even under a DACL that denies attribute access) and judged on THAT handle: a judged spec is REFUSED. Otherwise the
    //      write handle is re-opened from that SAME file object (ReOpenFile, no lookup by name), so a sharing violation there is the identified file, no judged spec,
    //      rejecting the write: FAILED, the base's answer; if it accepts, the write goes through the file just judged. A name that opens nothing by then starts the open
    //      again (at most 3 rounds, then FAILED with the sharing violation).
    // A2: the path reaches CreateFileW with the extended prefix the base's FileStream gave a long path (Ext).
    static FileStream OpenWriteChecked(string path, bool append, string[] specKeys, out string refusal) {
        refusal = null;
        string native = Ext(path);
        for (int round = 1; ; round++) {
            SafeFileHandle w = CreateFileW(native, 0x40000000u, 7u, IntPtr.Zero, 4u, 0u, IntPtr.Zero);   // 1: the base's open, GENERIC_WRITE, OPEN_ALWAYS
            if (!w.IsInvalid) {
                try {
                    string key = HandleKey(w, path);
                    if (IsJudged(key, specKeys)) { refusal = "'" + path + "' is a judged leg spec (file identity " + key + ")"; w.Dispose(); return null; }
                } catch { w.Dispose(); throw; }
                return WriteStream(w, append);
            }
            int code = Marshal.GetLastWin32Error(); w.Dispose();
            if (code != 32) { throw new Win32Exception(code, "'" + path + "' could not be opened for writing"); }
            SafeFileHandle a = CreateFileW(native, 0x0u, 7u, IntPtr.Zero, 3u, 0u, IntPtr.Zero);   // 2: the file now at the name, no access, OPEN_EXISTING
            if (a.IsInvalid) {
                a.Dispose();
                if (round < 3) { continue; }
                throw new Win32Exception(code, "'" + path + "' could not be opened for writing");
            }
            using (a) {
                string key = HandleKey(a, path);
                if (IsJudged(key, specKeys)) { refusal = "'" + path + "' is a judged leg spec (file identity " + key + ")"; return null; }
                SafeFileHandle rw = ReOpenFile(a, 0x40000000u, 7u, 0u);   // GENERIC_WRITE from the SAME file object
                if (rw.IsInvalid) { int rcode = Marshal.GetLastWin32Error(); rw.Dispose(); throw new Win32Exception(rcode, "'" + path + "' could not be opened for writing"); }
                return WriteStream(rw, append);
            }
        }
    }
    static bool IsJudged(string key, string[] specKeys) {
        foreach (string s in specKeys ?? new string[0]) { if (string.Equals(s, key, StringComparison.Ordinal)) { return true; } }
        return false;
    }
    static FileStream WriteStream(SafeFileHandle w, bool append) {
        try {
            FileStream fs = new FileStream(w, FileAccess.Write);
            if (append) { fs.Seek(0, SeekOrigin.End); }
            return fs;
        } catch { w.Dispose(); throw; }
    }
    // r4 (adversary ae16279d A2): the spelling a raw kernel32 call is given, as .NET's own file APIs give it (PathInternal.EnsureExtendedPrefixIfNeeded): a full path of
    // MAX_PATH (260) characters or more, or one ending in a period or a space, gets the \\?\ (UNC: \\?\UNC\) prefix, so it opens with LongPathsEnabled=0 as the base's
    // FileStream did; any other path is passed as spelled. A path already in \\?\, \\.\ or \??\ form is passed as it is.
    // r5 (adversary dc1a4e68 A1): the full path is LEXICAL (Lex), never Path.GetFullPath, which expands 8.3 short names with a filesystem query whenever the path holds a '~'.
    // r11 (adversary aa9ffbb9 A3): a prefixed path skips Lex, whose null-character check was the only one, and a kernel32 call reads its name only up to the first NUL, so
    // '\\?\C:\x\out.txt' + NUL + 'suffix' wrote C:\x\out.txt. Every spelling helper (Ext, FullPath, Quiet) refuses a NUL first, whatever the prefix.
    static string NoNul(string path) {
        if (path != null && path.IndexOf('\0') >= 0) { throw new ArgumentException("the path '" + path.Replace("\0", "") + "' holds a null character"); }
        return path;
    }
    static string Ext(string path) {
        NoNul(path);
        if (string.IsNullOrEmpty(path) || path.StartsWith(@"\\?\", StringComparison.Ordinal) || path.StartsWith(@"\\.\", StringComparison.Ordinal) || path.StartsWith(@"\??\", StringComparison.Ordinal)) { return path; }
        string full = Lex(path);
        char last = full[full.Length - 1];
        if (full.Length < 260 && last != ' ' && last != '.') { return path; }
        return Prefixed(full);
    }
    static string Prefixed(string full) {
        if (full.StartsWith(@"\\?\", StringComparison.Ordinal) || full.StartsWith(@"\\.\", StringComparison.Ordinal) || full.StartsWith(@"\??\", StringComparison.Ordinal)) { return full; }
        return full.StartsWith(@"\\", StringComparison.Ordinal) ? @"\\?\UNC\" + full.Substring(2) : @"\\?\" + full;
    }
    // r5 (adversary dc1a4e68 A1): the full path as GetFullPathNameW computes it, which is string work on the path and the current directory only (no file is opened or queried).
    // It is what .NET's Path.GetFullPath computes too, LESS the 8.3 expansion GetFullPath adds when the result holds a '~' (GetLongPathNameW, a filesystem query that can
    // block on a share for as long as the share takes to answer).
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetFullPathNameW(string name, uint size, StringBuilder buf, IntPtr filePart);
    static string Lex(string path) {
        if (path.IndexOf('\0') >= 0) { throw new ArgumentException("the path '" + path.Replace("\0", "") + "' holds a null character"); }
        StringBuilder sb = new StringBuilder(1024);
        uint n = GetFullPathNameW(path, (uint)sb.Capacity, sb, IntPtr.Zero);
        if (n >= sb.Capacity) { sb = new StringBuilder((int)n + 1); n = GetFullPathNameW(path, (uint)sb.Capacity, sb, IntPtr.Zero); }
        if (n == 0 || n >= sb.Capacity) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot compute the full path of '" + path + "'"); }
        return sb.ToString(0, (int)n);
    }
    // r6 (adversary 086717ce A1): the same lexical full path for the PowerShell wrappers (ConvertTo-VenueLexicalFullPath), which used [IO.Path]::GetFullPath after their budget
    // was computed and so sat in the 8.3 expansion before the bounded native call. Windows only (it is a kernel32 call); off Windows .NET expands nothing.
    // r6 pass 9 (adversary fcb3fa75 A1): a \\?\ or \??\ path is returned AS GIVEN, as .NET's GetFullPath returns it: GetFullPathNameW would normalise it (drop a trailing
    // dot or space, fold . and ..), so '\\?\C:\x\spec.json.' would name another file than the one spelled.
    public static string FullPath(string path) {
        NoNul(path);   // r11 (adversary aa9ffbb9 A3)
        if (!string.IsNullOrEmpty(path) && (path.StartsWith(@"\\?\", StringComparison.Ordinal) || path.StartsWith(@"\??\", StringComparison.Ordinal))) { return path; }
        return Lex(path);
    }
    // r6 pass 9 (adversary fcb3fa75 A3): a hold registry whose Add cannot wait: exactly a List<object>, List<SafeFileHandle> or ArrayList (no synchronized wrapper, whose
    // Add waits for a SyncRoot another thread may hold, and no subclass or other IList, whose Add may do anything), so registering never holds the caller past its bound.
    static bool SinkCannotWait(System.Collections.IList sink) {
        if (sink == null) { return true; }
        Type st = sink.GetType();
        return st == typeof(List<object>) || st == typeof(List<SafeFileHandle>) || st == typeof(System.Collections.ArrayList);
    }
    // r5 (adversary dc1a4e68 A1): every .NET file API (FileStream, File.OpenHandle, File.GetAttributes, DirectoryInfo, Directory.Enumerate*) first runs Path.GetFullPath on what
    // it is given, and on Windows that EXPANDS short names (GetLongPathNameW) whenever the full path holds a '~' (a long name such as job~raw.bin included). So a bounded step
    // checked its bound, then sat in that expansion on a slow share, and the open it guarded started after the bound. Quiet is a spelling of the SAME file that no .NET API
    // expands: with no '~' in the lexical full path, the path as given (GetFullPath does nothing but that lexical call); with one, the lexical full path behind the \\?\
    // (UNC: \\?\UNC\) prefix, which .NET passes through untouched and the kernel resolves to the same file. It does no I/O itself (Lex), so it may run anywhere in a bounded
    // step. Off Windows nothing is expanded and the path is given as it is.
    // r11 (adversary 35e62355 A1): .NET skips normalisation only for \\?\ and \??\; a \\.\ (dot-device) spelling IS normalised, and so expanded when it holds a '~'. It is
    // therefore made lexically full (GetFullPathNameW normalises it as .NET would, with no query) and, with a '~', respelled \\?\ + the same rest (both prefixes name \??\
    // + that rest to the kernel), which .NET passes through untouched.
    static string Quiet(string path) {
        NoNul(path);   // r11 (adversary aa9ffbb9 A3)
        if (string.IsNullOrEmpty(path) || !RuntimeInformation.IsOSPlatform(OSPlatform.Windows)) { return path; }
        if (path.StartsWith(@"\\?\", StringComparison.Ordinal) || path.StartsWith(@"\??\", StringComparison.Ordinal)) { return path; }
        string full = Lex(path);
        if (full.IndexOf('~') < 0) { return path; }
        if (full.StartsWith(@"\\.\", StringComparison.Ordinal)) { return @"\\?\" + full.Substring(4); }
        return Prefixed(full);
    }
    // the inverse for a path a kernel32 call answered in the prefixed form (\\?\UNC\ -> \\, \\?\ -> nothing)
    // (r8, adversary b3929695 A2: the NT spelling \??\ too, which Ext passes through as given)
    static string Unext(string s) {
        if (s.StartsWith(@"\\?\UNC\", StringComparison.OrdinalIgnoreCase) || s.StartsWith(@"\??\UNC\", StringComparison.OrdinalIgnoreCase)) { return @"\\" + s.Substring(8); }
        if (s.StartsWith(@"\\?\", StringComparison.Ordinal) || s.StartsWith(@"\??\", StringComparison.Ordinal)) { return s.Substring(4); }
        return s;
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
    // r5 (adversary dc1a4e68 A1 sibling): every folder is pushed in its Quiet spelling, so DirectoryInfo expands no short name between the bound check and the listing.
    static IEnumerable<string> FilesUnder(string root, Bound cutoff, string why) {
        EnumerationOptions one = new EnumerationOptions { RecurseSubdirectories = false, AttributesToSkip = 0, IgnoreInaccessible = false, MatchType = MatchType.Win32 };
        Stack<string> dirs = new Stack<string>();
        dirs.Push(Quiet(root));
        bool isRoot = true;
        while (dirs.Count > 0) {
            string dir = dirs.Pop();
            bool skipGone = !isRoot; isRoot = false;
            foreach (FileSystemInfo fi in Guarded<FileSystemInfo>(() => new DirectoryInfo(dir).EnumerateFileSystemInfos("*", one), cutoff, why, skipGone)) {
                if ((fi.Attributes & FileAttributes.Directory) != 0) { dirs.Push(Quiet(fi.FullName)); } else { yield return fi.FullName; }
            }
        }
    }
    // r2 adversary A1 (r1 pass 3 A3): a chain-owned write opens the file FIRST, then compares the OPEN handle's identity with the judged specs' identities, and only then writes
    // (append, or truncate-and-write). A name that became a link to a spec after the census is refused on the handle it would write through: no byte of the spec changes.
    // 0 written, 1 refused (spec identity; error names it), 3 FAILED (error).
    public static int WriteChecked(string path, string text, bool append, string[] specKeys, out string error) {
        error = null;
        try {
            string refusal;
            using (FileStream fs = OpenWriteChecked(path, append, specKeys, out refusal)) {
                if (fs == null) { error = refusal; return 1; }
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
            string refusal;
            fs = OpenWriteChecked(path, false, specKeys, out refusal);
            if (fs == null) { error = refusal; return 1; }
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
        string native;
        try { native = Ext(path); } catch (Exception e) { error = e.Message; return 3; }   // r4 (A2 sibling): a long path opens as FileStream would open it
        SafeFileHandle h = CreateFileW(native, 0x81u, 3u, IntPtr.Zero, 4u, 0x00200000u, IntPtr.Zero);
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
            // r11 (sol r10 B2): FinalPath answers in the root form the name was given in (a \\?\Volume{GUID}\ name keeps that root through LongPath too)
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
        try { return (File.GetAttributes(Quiet(d)) & FileAttributes.Directory) != 0; } catch (FileNotFoundException) { return false; } catch (DirectoryNotFoundException) { return false; }   // r5 A1: no expansion
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetFinalPathNameByHandleW(SafeFileHandle handle, StringBuilder buf, uint size, uint flags);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetLongPathNameW(string shortPath, StringBuilder buf, uint size);
    // r13 (adversary r12 A3): the open handle's final path (every link resolved, VOLUME_NAME_DOS), with the \\?\ (or \\?\UNC\ -> \\) prefix removed. A failure throws (fail closed).
    // r11 (sol r10 B2): a name given through its volume's GUID root (\\?\Volume{GUID}\ or \??\Volume{GUID}\) keeps that root through LongPath, while VOLUME_NAME_DOS
    // answered the drive letter, so an ordinary file under no link was REFUSED as reached through one. Such a name is answered in the same root form (VOLUME_NAME_GUID,
    // 0x1), so the two compare; a link on the way still changes the final path in either form.
    static string FinalPath(SafeFileHandle h, string path) {
        uint volumeName = Unext(path).StartsWith("Volume{", StringComparison.OrdinalIgnoreCase) ? 0x1u : 0x0u;
        StringBuilder sb = new StringBuilder(1024);
        uint n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, volumeName);
        if (n >= sb.Capacity) { sb = new StringBuilder((int)n + 1); n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, volumeName); }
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
                uint a = GetFileAttributesW(Ext(prefix));   // r4 (A2 sibling): a long prefix is read as .NET would read it
                if (a == 0xFFFFFFFFu) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the attributes of '" + prefix + "'"); }
                if ((a & 0x400u) != 0) { return prefix; }
            }
            i = j + 1;
        }
    }
    // the name as spelled with every existing 8.3 short component expanded (no link is followed); the spelling itself when it cannot be expanded
    // r4 (A2 sibling): a long path is expanded in its prefixed form and answered unprefixed, as FinalPath answers, so the two still compare
    // r8 (adversary b3929695 A2): a path GIVEN in the prefixed form (\\?\C:\run\gate.log) came back prefixed, because Ext returns such a path as it is, while FinalPath
    // always answers unprefixed, so an ordinary file under no link was REFUSED as reached through one. Both sides are now unprefixed, whatever spelling was given. The NT
    // spelling \??\ names the same object as \\?\, but GetLongPathNameW expands nothing behind it, so it is asked in the \\?\ spelling. r9: that respelling goes in Ext's
    // argument (Ext passes either prefix through as given, so the string is the same), so every raw kernel32 path is still an Ext( result (r3 A2's contract).
    static string LongPath(string path) {
        string native = Ext(path.StartsWith(@"\??\", StringComparison.Ordinal) ? @"\\?\" + path.Substring(4) : path);
        StringBuilder sb = new StringBuilder(1024);
        uint n = GetLongPathNameW(native, sb, (uint)sb.Capacity);
        if (n >= sb.Capacity) { sb = new StringBuilder((int)n + 1); n = GetLongPathNameW(native, sb, (uint)sb.Capacity); }
        if (n == 0 || n >= sb.Capacity) { return Unext(path); }
        return Unext(sb.ToString(0, (int)n));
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
        using (SafeFileHandle h = CreateFileW(Ext(path), 0, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {   // r4 (A2 sibling): a long path opens as .NET would open it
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
        try { return (File.GetAttributes(Quiet(p)) & (FileAttributes)0) == 0; } catch (FileNotFoundException) { return false; } catch (DirectoryNotFoundException) { return false; }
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
                string top = Quiet(topDirs[i]);   // r5 A1 sibling: the listing expands no short name after its check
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
$script:VenueLegSpecNativeSha = $(
    $h = [Security.Cryptography.SHA256]::Create()
    try { ([BitConverter]::ToString($h.ComputeHash([Text.Encoding]::UTF8.GetBytes(($script:VenueLegSpecNativeSource -replace "`r`n", "`n")))) -replace '-', '').ToLowerInvariant() } finally { $h.Dispose() }
)

function Initialize-VenueLegSpecNative {
    if ('VenueLegSpecNative' -as [type]) { return }
    Add-Type -TypeDefinition $script:VenueLegSpecNativeSource.Replace('@@VENUE_NATIVE_SOURCE_SHA256@@', $script:VenueLegSpecNativeSha)
}

function Get-VenueLegSpecNativeStale {
    # r2 (adversary 83d736e1 A3): '' when the process-wide VenueLegSpecNative is the revision this module compiles; otherwise the typed refusal NATIVE_TYPE_STALE (a type
    # cannot be reloaded in a process: the caller refuses before any read, probe or claim instead of throwing a raw missing-method error part way)
    Initialize-VenueLegSpecNative
    # r4 (adversary ae16279d A9): only a PUBLIC STATIC field is this module's revision mark; a stand-in's instance field (or one whose value cannot be read) is no mark at all, so
    # it is the typed stale refusal, never a GetValue(null) throw before it. (GetFields() with no argument: PowerShell binds the abstract Type.GetField(string, BindingFlags)
    # as a non-virtual call from a module, which throws BadImageFormatException.)
    # r5 (adversary dc1a4e68 A3): Select-Object -First 1, never @(...)[0]: indexing an EMPTY array (an older revision with no mark) throws under Set-StrictMode -Version 3+
    $f = ([type]'VenueLegSpecNative').GetFields() | Where-Object { $_.IsStatic -and $_.IsPublic -and $_.Name -ceq 'SourceSha256' } | Select-Object -First 1
    $have = ''
    if ($null -ne $f) { try { $have = [string]$f.GetValue($null) } catch { $have = '' } }
    # r11 (adversary aa9ffbb9 A6): ORDINAL equality; -ceq is culture-aware and ignores a soft hyphen (U+00AD) appended to a mark of this revision
    if ([string]::Equals($have, $script:VenueLegSpecNativeSha, [StringComparison]::Ordinal)) { return '' }
    "NATIVE_TYPE_STALE this PowerShell process already compiled another revision of VenueLegSpecNative (source sha256 '$have', this module's '$($script:VenueLegSpecNativeSha)'); a compiled type cannot be replaced in a process, so run the chain in a new pwsh process"
}

function Get-VenueLegSpecReadBoundSec {
    # The longest a spec read may take now: the room before -DeadlineUtc less -ReserveSec, under -CapSec. No floor: a room under the reserve is a bound <= 0, and
    # Read-VenueLegSpecBytesWithin starts no read on it (TIMEOUT at once), so the caller's typed answer lands before the deadline (lease batch r19, adversary pass 22 A1).
    param([Parameter(Mandatory)][datetime]$DeadlineUtc, [double]$CapSec = 120.0, [double]$ReserveSec = 2.0)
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

function ConvertTo-VenueLexicalFullPath {
    # VENUE-CHAIN-CHILD-WRITE-IDENTITY-1 r6 (adversary 086717ce A1): the full path of -Path as LEXICAL string work (GetFullPathNameW: the path and the process directory only).
    # [IO.Path]::GetFullPath computes the same string but on Windows also EXPANDS 8.3 short names (GetLongPathNameW, a filesystem query a share can stall) whenever the result
    # holds a '~', so a wrapper that called it after its budget was computed sat outside that budget before its bounded native call. Off Windows nothing is expanded.
    # r6 pass 9 (adversary fcb3fa75 A2): a process that compiled another revision of the type (no FullPath) keeps r5's GetFullPath, which is what that revision's own
    # reads do anyway, instead of failing every read on a missing member (the chain refuses such a process at start: NATIVE_TYPE_STALE).
    # r8 (adversary b3929695 A1): but that GetFullPath expanded an 8.3 name (a filesystem query, unbounded on a stalled share) before the bounded read, even with no room left.
    # GetFullPath queries only when its answer holds a '~', so each '~' is first swapped for a private-use character the path does not hold and put back after: the same
    # lexical full path (GetFullPathNameW), with no query. A path that holds every candidate character cannot be spelled that way and is FAILED, never expanded.
    # r11 (sol r10 B1 = key3 r10 H1): the swap sees only the '~' in -Path. A path that is not fully qualified (relative, '\x', or drive-relative 'C:x') is joined inside
    # GetFullPath to the process (or per-drive) directory, whose 8.3 name the swap cannot see and GetFullPath then expands; .NET's only reader of that directory
    # ([Environment]::CurrentDirectory) expands it too, so no lexical join exists here. On Windows such a path is therefore refused (typed, fail closed). Every tracked
    # caller passes a full path, and the chain refuses a stale type at start (NATIVE_TYPE_STALE).
    param([Parameter(Mandatory)][string]$Path)
    $win = [System.Runtime.InteropServices.RuntimeInformation]::IsOSPlatform([System.Runtime.InteropServices.OSPlatform]::Windows)
    if ([System.Runtime.InteropServices.RuntimeInformation]::IsOSPlatform([System.Runtime.InteropServices.OSPlatform]::Windows) -and $null -ne [VenueLegSpecNative].GetMethod('FullPath')) { return [VenueLegSpecNative]::FullPath($Path) }
    if ($win -and -not [IO.Path]::IsPathFullyQualified($Path)) { throw "STALE_TYPE_RELATIVE_PATH the path '$Path' is not fully qualified, and this process's VenueLegSpecNative (another revision, with no FullPath) cannot join it to the process directory without expanding that directory's 8.3 names (a filesystem query outside the bound); give a fully qualified path, or run in a new pwsh process" }
    if ($Path.IndexOf([char]'~') -lt 0) { return [IO.Path]::GetFullPath($Path) }
    $ph = 0xE000; while ($ph -le 0xF8FF -and $Path.IndexOf([char]$ph) -ge 0) { $ph++ }
    if ($ph -gt 0xF8FF) { throw "the path '$Path' cannot be made full without expanding its short names" }
    [IO.Path]::GetFullPath($Path.Replace([char]'~', [char]$ph)).Replace([char]$ph, [char]'~')
}

function ConvertTo-VenueStaleReadSpelling {
    # r11 (adversary 35e62355 A2): the spelling a STALE type's bounded call is given. That type (another revision, no FullPath) may lack Quiet, so its worker hands the path
    # to a .NET file API after its bound check, and .NET expands a '~' there (GetLongPathNameW) before the open: the open could start after the bound. On Windows, under such
    # a type, a full path holding a '~' is respelled behind \\?\ (UNC: \\?\UNC\; a \\.\ device spelling: \\?\ + the same rest), which .NET never expands and the kernel
    # opens as the same file (Quiet's rule). Any other path, the current type, or another platform: -FullPath as given.
    # r11 (adversary aa9ffbb9 A1): "stale" is ANY other revision (Get-VenueLegSpecNativeStale), not only one with no FullPath: an earlier revision of this card has
    # FullPath but a Quiet that passes a \\.\ spelling through, so it is respelled too
    param([Parameter(Mandatory)][string]$FullPath)
    if (-not [System.Runtime.InteropServices.RuntimeInformation]::IsOSPlatform([System.Runtime.InteropServices.OSPlatform]::Windows) -or -not (Get-VenueLegSpecNativeStale)) { return $FullPath }
    if ($FullPath.IndexOf([char]'~') -lt 0 -or $FullPath.StartsWith('\\?\', [StringComparison]::Ordinal) -or $FullPath.StartsWith('\??\', [StringComparison]::Ordinal)) { return $FullPath }
    if ($FullPath.StartsWith('\\.\', [StringComparison]::Ordinal)) { return '\\?\' + $FullPath.Substring(4) }
    if ($FullPath.StartsWith('\\', [StringComparison]::Ordinal)) { return '\\?\UNC\' + $FullPath.Substring(2) }
    '\\?\' + $FullPath
}

function Read-VenueLegSpecBytesWithin {
    # A leg spec's bytes read on a pool thread and given up on after -BoundSec, and never started or taken at or after -NotAfterUtc. state OK (bytes), FAILED (error: the read threw)
    # or TIMEOUT (no answer in the bound, no bound left, or the absolute end reached).
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null)
    Initialize-VenueLegSpecNative
    $ms = ConvertTo-VenueBoundMs $BoundSec
    $b = $null; $e = $null
    # r11 (adversary 35e62355 A2): under a stale type, a spelling its worker's .NET open does not expand
    $full = try { ConvertTo-VenueStaleReadSpelling (ConvertTo-VenueLexicalFullPath $Path) } catch { return [pscustomobject]@{ state = 'FAILED'; bytes = $null; error = ($_.Exception.Message -replace '\s+', ' ') } }
    $id = $null
    $rc = [VenueLegSpecNative]::ReadWithin($full, $DelayMs, $ms, (ConvertTo-VenueNotAfterTicks $NotAfterUtc), [ref]$b, [ref]$e, [ref]$id)
    # identity: the file identity of the handle the bytes were read through (r2 adversary pass 2 A4: the caller protects the identity it judged, not only the one the census sees)
    [pscustomobject]@{ state = @('OK', 'FAILED', 'TIMEOUT')[$rc]; bytes = $b; error = $e; identity = [string]$id }
}

function Read-VenueLegSpecBytesHeld {
    # VENUE-CHAIN-CHILD-WRITE-IDENTITY-1: Read-VenueLegSpecBytesWithin, but the handle the bytes were read through stays OPEN (hold: read access, FileShare.Read) so nothing can
    # write, delete, rename or replace the judged file while the caller holds it, whichever name or link a child writes through. The caller keeps hold for its life (a process
    # exit releases it). state OK (bytes, identity, hold) | FAILED (error) | TIMEOUT.
    # r4 (adversary ae16279d A4): -HoldSink is the caller's registry of holds; the native call adds the hold to it before it returns (no statement between the handle and its
    # registration that a pipeline stop could land on). Without it the caller owns hold alone.
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [System.Collections.IList]$HoldSink = $null)
    Initialize-VenueLegSpecNative
    # r2 (adversary 83d736e1 A3): another revision's type (no HoldWithin, or one with another meaning) is a typed FAILED before any read, never a raw missing-method error
    $stale = Get-VenueLegSpecNativeStale
    if ($stale) { return [pscustomobject]@{ state = 'FAILED'; bytes = $null; error = $stale; identity = ''; hold = $null } }
    $ms = ConvertTo-VenueBoundMs $BoundSec
    $b = $null; $e = $null; $id = $null; $h = $null
    # r6 (adversary 086717ce A1): the lexical full path, never [IO.Path]::GetFullPath, whose 8.3 expansion could hold this caller past -BoundSec before the bounded call
    $full = try { ConvertTo-VenueLexicalFullPath $Path } catch { return [pscustomobject]@{ state = 'FAILED'; bytes = $null; error = ($_.Exception.Message -replace '\s+', ' '); identity = ''; hold = $null } }
    $rc = [VenueLegSpecNative]::HoldWithin($full, $DelayMs, $ms, (ConvertTo-VenueNotAfterTicks $NotAfterUtc), $HoldSink, [ref]$b, [ref]$e, [ref]$id, [ref]$h)
    [pscustomobject]@{ state = @('OK', 'FAILED', 'TIMEOUT')[$rc]; bytes = $b; error = $e; identity = [string]$id; hold = $h }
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
        if ($be -notin @('cuda', 'cpu')) { throw "BAD_BACKEND backend '$be' is not one Invoke-VenueLeg runs (cuda, cpu)" }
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
    # r6 (adversary 086717ce A1 sibling): lexical full paths, so no list spelling is expanded (8.3, a filesystem query) on the caller after -BoundSec is set
    # r11 (adversary 35e62355 A2 sibling): and, under a stale type, a spelling its census worker's .NET calls do not expand
    $full = { param($List) @($List | Where-Object { $_ } | ForEach-Object { ConvertTo-VenueStaleReadSpelling (ConvertTo-VenueLexicalFullPath ([string]$_)) }) }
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
    # r6 (adversary 086717ce A1 sibling): lexical, so an 8.3 spelling is not expanded by a filesystem query here
    Initialize-VenueLegSpecNative
    try { ConvertTo-VenueLexicalFullPath $fs } catch { '' }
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
    # r6 (adversary 086717ce A1 sibling): the lexical full path (no 8.3 expansion query); one that cannot be computed is FAILED, as a pin that cannot be opened is
    $full = try { ConvertTo-VenueLexicalFullPath $Path } catch { return [pscustomobject]@{ state = 'FAILED'; reason = ($_.Exception.Message -replace '\s+', ' '); pin = $null } }
    $rc = [VenueLegSpecNative]::PinChecked($full, [string[]]@($SpecKeys), [ref]$h, [ref]$e)
    [pscustomobject]@{ state = $(switch ($rc) { 0 { 'PINNED' } 1 { 'REFUSED' } default { 'FAILED' } }); reason = [string]$e; pin = $h }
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
    #>
    param([Parameter(Mandatory)][string]$LegScript, [string]$ReceiptRoot = '')
    try {
        if ([string]::IsNullOrWhiteSpace($ReceiptRoot)) {
            # r13 (adversary r13 pass A3): a relative -LegScript is the one the child runs, which resolves it against the POWERSHELL location; GetFullPath alone used the
            # process directory, which Set-Location does not move, and so inspected another checkout
            # r13 (adversary r13 pass 3 A1): but the bounded supplementary and lease-batch children inherit the PROCESS directory and resolve the same relative text there,
            # so when the two directories differ a relative -LegScript names two scripts: that is UNKNOWN ('', which both callers refuse), never one guess
            $psHere = (Get-Location -PSProvider FileSystem).ProviderPath
            if (-not [IO.Path]::IsPathFullyQualified($LegScript) -and -not [string]::Equals([IO.Path]::GetFullPath($psHere).TrimEnd('\'), [IO.Path]::GetFullPath([Environment]::CurrentDirectory).TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase)) { return '' }
            $legFull = $(if ([IO.Path]::IsPathFullyQualified($LegScript)) { $LegScript } else { Join-Path $psHere $LegScript })
            $repo = (Resolve-Path -LiteralPath (Join-Path (Split-Path -Parent ([IO.Path]::GetFullPath($legFull))) '..\..\..') -ErrorAction Stop).Path
            $common = (& git -C $repo rev-parse --path-format=absolute --git-common-dir 2>$null)
            $mainRoot = $(if ($LASTEXITCODE -eq 0 -and $common) { Split-Path -Parent ([string]$common) } else { $repo })
            $ReceiptRoot = Join-Path (Join-Path (Join-Path $mainRoot '.claude-state') 'dual-venue') 'receipts'
        }
        $rrCert = Test-DvLocalReceiptRoot -Path $ReceiptRoot
        if (-not $rrCert) { return '' }
        [IO.Path]::GetFullPath((Join-Path (Split-Path -Parent ([string]$rrCert)) 'sheets'))
    } catch { '' }
}

# The native reader is compiled at import: the type is process-wide, so a caller's worker runspace in the same process (the lease batch's claim guard) reads through it too.
Initialize-VenueLegSpecNative
Export-ModuleMember -Function Get-VenueLegSpecReadBoundSec, Read-VenueLegSpecBytesWithin, Read-VenueLegSpecBytesHeld, Get-VenueLegSpecNativeStale, Get-VenueLegSpecSha256, Get-VenueLegSpecRefusal, Get-VenueChainOutputRefusal, Write-VenueChainOutput, Open-VenueChainOutput, Write-VenueChainOpenOutput, Get-VenueCorePartitionRefusal, Resolve-VenueFileSystemPath, Lock-VenueChainOutputName, Get-VenueLegDefaultStripDir
