# PLAYBACK-CLIP-LENGTH-ENFORCE-1. The ONE place that decides whether a clip is long enough to be
# PLAYED on a venue. Dot-sourced by run-release-gui-smoke.ps1 (the choke point every venue playback
# leg goes through) and by the job generators that refuse at GENERATION time.
#
# OWNER RULE 2026-09-30 (playback-clip-length-20-30s-owner-rule-20260930): any leg that plays the
# app needs >= 20 s of real footage and a play window that never exceeds the clip. Never loop.
# Prose rules did not hold (the 2026-09-22 rule queued this enforcement card and it was never
# built), so this is code: a short, unreadable or empty clip is REFUSED before anything launches.
#
# Typed verdicts (never a path: owner footage is never named in a message):
#   OK
#   CLIP_TOO_SHORT       (clip=<s> window=<s>)  clip is shorter than max(floor, window) seconds
#   PLAY_WINDOW_TOO_SHORT (window=<s> required=<s>)  the requested PLAY WINDOW is under the floor, even
#                        on a long clip (ENFORCE-2: the window, not only the clip, must reach the floor)
# The floor is Get-GuiSmokeMinPlaySeconds of the clip's native fps: 20 s, 10 s for an HFR clip (HFR-10S-1).
#   CLIP_LENGTH_UNKNOWN  (reason=<token>)       header unreadable / wrong magic / 0 frames / bad fps
#                                               / spanned set incomplete -- FAIL CLOSED
# RUNTIME receipt verdict (not a pre-launch gate): PLAY_OVERRAN_WINDOW, exit 43, under Get-GuiSmokeLoopVerdict -RequireWindowStop:
#   source_advanced ran past required_source_frames by more than 2.0 s of source frames at native fps.
#
# Header: the 52-byte MLVI file header, mlv_file_hdr_t in src/mlv/mlv.h, little-endian:
#   0  fileMagic[4]='MLVI'  4 blockSize u32 (52)   8 versionString[8]   16 fileGuid u64
#   24 fileNum u16          26 fileCount u16       28 fileFlags u32     32 videoClass u16
#   34 audioClass u16       36 videoFrameCount u32 40 audioFrameCount u32
#   44 sourceFpsNom u32     48 sourceFpsDenom u32     (fps = nom / denom)
# Verified against the tracked fixtures: '<4sI8sQHHIHHIIII' == 52 bytes.
# ASCII only (Windows PowerShell 5.1 reads a BOM-less file as the ANSI codepage).
# The clip extension is composed, never spelled as one token: a token ending in it trips this
# repository's own NA-4 PreToolUse gate even in source text that names no real clip.

# PLAYBACK-CLIP-LENGTH-HFR-10S-1 (owner amendment 2026-10-15: "Amend rule so that hfr 60fps clips are allowed to be 10
# seconds"): the floor is a function of the clip's NATIVE fps. Mirrors platform/qt/PlaybackFrameRange.h minPlayWindowSeconds
# (kStandardMinPlayWindowSeconds, kHfrMinPlayWindowSeconds, kHfrNativeFpsThreshold); a parity test compares them.
$script:GuiSmokeStandardMinPlaySeconds = 20.0
$script:GuiSmokeHfrMinPlaySeconds = 10.0
$script:GuiSmokeHfrNativeFpsThreshold = 50.0
# Where a stage cannot see the clip yet, it refuses only what NO clip could admit (the HFR floor); the clip's own floor is
# applied wherever its fps is known (this file's gate and oracles, the app).
$script:GuiSmokeLowestMinPlaySeconds = $script:GuiSmokeHfrMinPlaySeconds

function Get-GuiSmokeMinPlaySeconds {
    # THE play floor of a clip, from its NATIVE fps: 10 s at >= 50 fps (HFR), 20 s below; an absent, non-numeric, non-finite
    # or non-positive fps is 20 s (fail closed, never 10). Seconds are source seconds at the native fps.
    param([AllowNull()]$NativeFps)
    $fps = 0.0
    if ($null -ne $NativeFps -and $NativeFps -isnot [bool] -and
        [double]::TryParse([string]$NativeFps, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$fps) -and
        -not [double]::IsNaN($fps) -and -not [double]::IsInfinity($fps) -and $fps -ge $script:GuiSmokeHfrNativeFpsThreshold) {
        return $script:GuiSmokeHfrMinPlaySeconds
    }
    return $script:GuiSmokeStandardMinPlaySeconds
}

function Get-GuiSmokeMinPlayWindowMs {
    # The same floor in ms: the lifecycle-stress switch stops Play, so it may not come sooner.
    param([AllowNull()]$NativeFps)
    return [int64][Math]::Round((Get-GuiSmokeMinPlaySeconds -NativeFps $NativeFps) * 1000.0)
}
# Environment variables that change the range the ENGINE plays, so the app's gate and the engine could disagree
# (PLAYBACK-CLIP-LENGTH-ENFORCE-2 round 2, sol B3). Enumerated from platform/qt: MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR is
# the only knob that touches the cut range (MainWindow.cpp f3CutRangeRepairDisabledByEnvironment); the others that
# mention playback (scale, quality, threads, lookahead, timer poll, preroll) change speed or quality, never the range.
$script:GuiSmokeRangeChangingEnvironment = @('MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR')
$script:GuiSmokeMlviHeaderBytes = 52
$script:GuiSmokeFirstPartExtension = '.' + 'MLV'

function Read-GuiSmokeMlviHeader {
    param([Parameter(Mandatory = $true)][string]$Path)
    # Returns @{ ok=$true; ... } or @{ ok=$false; reason=<token> }. Never throws on bad input.
    $buf = New-Object byte[] $script:GuiSmokeMlviHeaderBytes
    $read = 0
    try {
        $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open,
                                     [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
        try {
            while ($read -lt $buf.Length) {
                $n = $fs.Read($buf, $read, $buf.Length - $read)
                if ($n -le 0) { break }
                $read += $n
            }
        } finally { $fs.Dispose() }
    } catch {
        return @{ ok = $false; reason = 'unreadable' }
    }
    if ($read -lt $buf.Length) { return @{ ok = $false; reason = 'header_truncated' } }
    if ($buf[0] -ne 0x4D -or $buf[1] -ne 0x4C -or $buf[2] -ne 0x56 -or $buf[3] -ne 0x49) {
        return @{ ok = $false; reason = 'bad_magic' }
    }
    return @{
        ok          = $true
        fileGuid    = [BitConverter]::ToUInt64($buf, 16)
        fileNum     = [int][BitConverter]::ToUInt16($buf, 24)
        fileCount   = [int][BitConverter]::ToUInt16($buf, 26)
        videoFrames = [int64][BitConverter]::ToUInt32($buf, 36)
        fpsNom      = [int64][BitConverter]::ToUInt32($buf, 44)
        fpsDenom    = [int64][BitConverter]::ToUInt32($buf, 48)
    }
}

# GUI-SMOKE-LENGTH-GATE-VIDF-COUNT-1: the app plays the VIDF BLOCKS it indexes, never the MLVI header's videoFrameCount.
# src/mlv/video_mlv.c walks every part block by block (16-byte mlv_hdr_t: blockType[4] blockSize u32 timestamp u64), counts
# each "VIDF" into video_frames and assigns that to video->frames, which getMlvFrames returns; a blockSize under 16 makes the
# app refuse the file (MLV_ERR_INVALID). M16-1243's headers declared 612 frames while 937 VIDF blocks were indexed, so the
# header-only gate saw a 25.5 s clip where the app plays 39.1 s. The walk is bounded in blocks and seconds (a venue leg must
# not hang on a huge clip); a walk that cannot finish fails closed (vidf_count_unverified). The app's MAPP sidecar caches
# this same walk (load_mapp sets video->frames from it), so counting the blocks is the quantity both paths agree on.
$script:GuiSmokeBlockHeaderBytes = 16
$script:GuiSmokeVidfWalkMaxBlocks = 2000000
$script:GuiSmokeVidfWalkMaxSeconds = 30.0

function Get-GuiSmokeMlvVidfCount {
    <#
    .SYNOPSIS
    Counts the VIDF blocks of ONE part file the way the app's block walk does (start at offset 0, skip each block by its
    blockSize). Returns @{ ok; vidf; blocks; overrun; reason }. ok=$false means the walk did not finish (reason: unreadable,
    invalid_block_size, truncated_block_header, walk_bound_blocks, walk_bound_seconds); never throws. overrun=$true means some
    block's declared blockSize reaches past the end of the file (an MLVI block that swallows the file, a cut-off last block).
    #>
    param([Parameter(Mandatory = $true)][string]$Path, [AllowNull()][System.Diagnostics.Stopwatch]$Clock = $null)
    if ($null -eq $Clock) { $Clock = [System.Diagnostics.Stopwatch]::StartNew() }
    $hdr = New-Object byte[] $script:GuiSmokeBlockHeaderBytes
    $vidf = [int64]0
    $blocks = [int64]0
    $overrun = $false
    $fs = $null
    try {
        # bufferSize 1 = unbuffered: each seek reads 16 bytes, not a 4 KiB page (a clip on a share is walked block by block).
        $fs = New-Object System.IO.FileStream($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read,
                                              [System.IO.FileShare]::ReadWrite, 1)
        $size = [int64]$fs.Length
        $pos = [int64]0
        while ($pos -lt $size) {
            if ($blocks -ge $script:GuiSmokeVidfWalkMaxBlocks) { return @{ ok = $false; vidf = $vidf; blocks = $blocks; reason = 'walk_bound_blocks' } }
            if (($blocks % 256) -eq 0 -and $Clock.Elapsed.TotalSeconds -gt $script:GuiSmokeVidfWalkMaxSeconds) {
                return @{ ok = $false; vidf = $vidf; blocks = $blocks; reason = 'walk_bound_seconds' }
            }
            if (($size - $pos) -lt $script:GuiSmokeBlockHeaderBytes) { return @{ ok = $false; vidf = $vidf; blocks = $blocks; reason = 'truncated_block_header' } }
            [void]$fs.Seek($pos, [System.IO.SeekOrigin]::Begin)
            $got = 0
            while ($got -lt $hdr.Length) {
                $n = $fs.Read($hdr, $got, $hdr.Length - $got)
                if ($n -le 0) { break }
                $got += $n
            }
            if ($got -lt $hdr.Length) { return @{ ok = $false; vidf = $vidf; blocks = $blocks; reason = 'truncated_block_header' } }
            $blockSize = [int64][BitConverter]::ToUInt32($hdr, 4)
            if ($blockSize -lt $script:GuiSmokeBlockHeaderBytes) { return @{ ok = $false; vidf = $vidf; blocks = $blocks; reason = 'invalid_block_size' } }
            if ($hdr[0] -eq 0x56 -and $hdr[1] -eq 0x49 -and $hdr[2] -eq 0x44 -and $hdr[3] -eq 0x46) { $vidf++ }   # 'VIDF'
            $blocks++
            $pos += $blockSize
            if ($pos -gt $size) { $overrun = $true }
        }
    } catch {
        return @{ ok = $false; vidf = $vidf; blocks = $blocks; overrun = $overrun; reason = 'unreadable' }
    } finally {
        if ($null -ne $fs) { $fs.Dispose() }
    }
    return @{ ok = $true; vidf = $vidf; blocks = $blocks; overrun = $overrun; reason = '' }
}

function Get-GuiSmokePartFrames {
    <#
    .SYNOPSIS
    The frames the app plays from ONE part: its VIDF block count, and nothing else -- the header count is never admitted in its
    place (the app rejects a file with zero indexed frames). Returns @{ ok; frames; reason }. No VIDF block while the header
    declares frames (a file cut off after the MLVI header, an MLVI block that swallows the file, a random body) is
    header_vidf_count_mismatch; a walk that cannot finish, or whose last counted block runs past EOF, is vidf_count_unverified.
    #>
    param([Parameter(Mandatory = $true)][string]$Path, [Parameter(Mandatory = $true)][int64]$HeaderFrames,
          [AllowNull()][System.Diagnostics.Stopwatch]$Clock = $null)
    $walk = Get-GuiSmokeMlvVidfCount -Path $Path -Clock $Clock
    if (-not $walk.ok) { return @{ ok = $false; frames = [int64]0; reason = 'vidf_count_unverified' } }
    if ($walk.vidf -le 0 -and $HeaderFrames -gt 0) { return @{ ok = $false; frames = [int64]0; reason = 'header_vidf_count_mismatch' } }
    if ($walk.overrun -and $walk.vidf -gt 0) { return @{ ok = $false; frames = [int64]0; reason = 'vidf_count_unverified' } }
    return @{ ok = $true; frames = [int64]$walk.vidf; reason = '' }
}

function Get-GuiSmokeClipLength {
    <#
    .SYNOPSIS
    Length of a clip (all spanned parts): the VIDF blocks the app will play (Get-GuiSmokePartFrames), with the MLVI headers
    for identity, fps and the spanned set. Returns
    [pscustomobject]@{ known; reason; frames; fps; seconds }. known=$false means FAIL CLOSED.
    GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1: the parts are the ones the app OPENS. src/mlv/video_mlv.c load_all_chunks opens
    the path, and only when its extension is the first-part extension (any case) probes <base>.M00, .M01 ... .M98 by NAME,
    stopping at the first one missing; it reads no fileNum / fileCount. A first part whose header under-declares fileCount
    (0 or 1) is still followed by every probed part (Bachelor M16-1457: 1671 frames counted where the app plays 2859).
    #>
    param([Parameter(Mandatory = $true)][string]$Path)
    $unknown = { param($why) [pscustomobject]@{ known = $false; reason = $why; frames = 0; fps = 0.0; seconds = 0.0; parts = @() } }
    $first = Read-GuiSmokeMlviHeader -Path $Path
    if (-not $first.ok) { return (& $unknown $first.reason) }
    # Header validity precedes the block walk (as before the walk existed): a zero-fps header reports bad_fps, not the walk's verdict.
    if ($first.fpsNom -le 0 -or $first.fpsDenom -le 0) { return (& $unknown 'bad_fps') }
    $clock = [System.Diagnostics.Stopwatch]::StartNew()
    # The probed parts, in the app's order: .M00 .. .M98 up to the first number missing. Any other extension is opened alone.
    $probed = @()
    if ([IO.Path]::GetExtension($Path) -ieq $script:GuiSmokeFirstPartExtension) {
        # Exactly the NAME the app probes, whatever the header declares: the path with its last two characters replaced by the
        # two-digit number (strcpy(&filename[strlen(filename) - 2], seq_name)), so it keeps the first part's own case and base.
        # The file system answers whether that name opens, as fopen does: any case on a case-insensitive volume (the venues'
        # NTFS), only the exact case on a case-sensitive one (adversary e8eeaee1 / f408901c A1). A directory is not a part.
        $stem = $Path.Substring(0, $Path.Length - 2)
        $number = 0
        while ($number -lt 99) {
            $candidate = $stem + $number.ToString('00', [Globalization.CultureInfo]::InvariantCulture)
            if (-not [IO.File]::Exists($candidate)) { break }
            $probed += $candidate
            $number++
        }
    }
    if ($first.fileCount -gt 1) {
        # A header that declares the set: the per-file header counts only that file's frames, so the total is the sum over
        # the WHOLE set, and the set must be complete (and one recording) or the length is unknown. A gap ends the set.
        if ((1 + $probed.Count) -ne $first.fileCount) { return (& $unknown 'spanned_set_incomplete') }
        if ($first.fileNum -ne 0) { return (& $unknown 'spanned_set_mismatch') }
    }
    $partHeaders = @()
    $idx = 1
    foreach ($part in $probed) {
        $h = Read-GuiSmokeMlviHeader -Path $part
        if (-not $h.ok) { return (& $unknown "part_$($h.reason)") }
        if ($h.fileGuid -ne $first.fileGuid) { return (& $unknown 'spanned_set_mismatch') }
        # An under-declaring first part (fileCount <= 1) shows the writer did not maintain fileNum / fileCount, and the app
        # reads neither, so only one recording (the GUID) is required of its probed parts. A declared set keeps every check.
        if ($first.fileCount -gt 1 -and ($h.fileNum -ne $idx -or $h.fileCount -ne $first.fileCount)) {
            return (& $unknown 'spanned_set_mismatch')
        }
        $partHeaders += , @($part, [int64]$h.videoFrames)
        $idx++
    }
    # The first part is walked once, then every probed part, on one shared clock.
    $frames = [int64]0
    foreach ($walk in (, @($Path, [int64]$first.videoFrames)) + $partHeaders) {
        $pf = Get-GuiSmokePartFrames -Path $walk[0] -HeaderFrames ([int64]$walk[1]) -Clock $clock
        if (-not $pf.ok) { return (& $unknown $pf.reason) }
        $frames += [int64]$pf.frames
    }
    if ($frames -le 0) { return (& $unknown 'zero_frames') }
    $fps = [double]$first.fpsNom / [double]$first.fpsDenom
    # parts: the full paths of the parts counted above, first part then the probed names in probe order. A launcher that BINDS
    # the clip's parts (run-release-gui-smoke.ps1) compares its own list to this one (GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 r4).
    return [pscustomobject]@{ known = $true; reason = ''; frames = $frames; fps = $fps; seconds = ([double]$frames / $fps)
                              parts = @(@(, $Path) + @($probed) | ForEach-Object { [IO.Path]::GetFullPath([string]$_) }) }
}

function Test-GuiSmokeBindingMatchesGateParts {
    <#
    .SYNOPSIS
    GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 r4 (adversary ff851a0b A1): $true only when a launcher's bound part list IS the set
    the length gate counted -- the same count, in the same order, each bound path the very FILE the gate's name opens.
    -DirectoryEntries is the names in the clips' directory (hidden ones included, as File.Exists sees them). The gate's name opens
    the entry spelled exactly so; where the directory holds no such entry (a case-insensitive volume resolving another case) it
    opens the one entry that differs only in case; two or more case variants and no exact one is ambiguous, and so is a bound
    path that is a DIFFERENT case variant of the same name (a case-sensitive directory holding both clip.M00 and clip.m00).
    A case-folded path compare alone cannot tell those apart, which is why this compares the resolved on-disk names.
    #>
    param([AllowEmptyCollection()][string[]]$GateParts = @(), [AllowEmptyCollection()][string[]]$BoundParts = @(),
          [AllowEmptyCollection()][string[]]$DirectoryEntries = @())
    $gate = @($GateParts)
    $bound = @($BoundParts)
    if ($gate.Count -ne $bound.Count) { return $false }
    for ($i = 0; $i -lt $gate.Count; $i++) {
        $leaf = [IO.Path]::GetFileName($gate[$i])
        $exact = @($DirectoryEntries | Where-Object { $_ -ceq $leaf })
        $folded = @($DirectoryEntries | Where-Object { $_ -ieq $leaf })
        $named = $null
        if ($exact.Count -eq 1) { $named = $exact[0] } elseif ($exact.Count -eq 0 -and $folded.Count -eq 1) { $named = $folded[0] }
        if ($null -eq $named) { return $false }
        if (-not ([IO.Path]::GetFileName($bound[$i]) -ceq $named)) { return $false }
        if (-not ([IO.Path]::GetDirectoryName($gate[$i]).Equals([IO.Path]::GetDirectoryName($bound[$i]), [StringComparison]::OrdinalIgnoreCase))) {
            return $false
        }
    }
    return $true
}

function Get-GuiSmokeClipPlayFloorSeconds {
    # The play floor of ONE clip, from the Get-GuiSmokeClipLength result: Get-GuiSmokeMinPlaySeconds of its header fps, and the
    # 20 s floor when the header cannot be read (the length gate then refuses it as CLIP_LENGTH_UNKNOWN). The one place a launcher
    # that clamps its own window (validate-visible-playback.ps1, run-release-playback-profile.ps1) takes the floor from.
    param([Parameter(Mandatory = $true)]$ClipLength)
    return (Get-GuiSmokeMinPlaySeconds -NativeFps $(if ($ClipLength.known) { $ClipLength.fps } else { $null }))
}

function Test-GuiSmokeClipLength {
    <#
    .SYNOPSIS
    The length gate. Returns [pscustomobject]@{ verdict; message; clipSeconds; windowSeconds;
    requiredSeconds; frames; fps }. verdict is OK | CLIP_TOO_SHORT | PLAY_WINDOW_TOO_SHORT | CLIP_LENGTH_UNKNOWN.
    A play window may never exceed the footage that remains after -StartFrame.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][double]$WindowSeconds,
        [int]$StartFrame = 0,
        # HFR-10S-1: < 0 (the default) = the clip's own floor, Get-GuiSmokeMinPlaySeconds of its header fps.
        [double]$MinSeconds = -1,
        # -ClipOnly: the caller plays NOTHING itself (a decode-only benchmark, a clip that is only opened);
        # only the clip floor applies. Every caller that plays passes its real -WindowSeconds, and that
        # window must itself be >= MinSeconds (PLAYBACK-CLIP-LENGTH-ENFORCE-2).
        [switch]$ClipOnly,
        # --presented-frames / -TargetPresentedFrames ends the play EARLY after N presented frames, so it is
        # itself a play window of N / fps seconds and must reach MinSeconds (0 = no early stop).
        [int]$TargetPresentedFrames = 0
    )
    $inv = [System.Globalization.CultureInfo]::InvariantCulture
    $fmt = { param($v) ([double]$v).ToString('0.###', $inv) }
    $len = Get-GuiSmokeClipLength -Path $Path
    if ($MinSeconds -lt 0) { $MinSeconds = Get-GuiSmokeClipPlayFloorSeconds -ClipLength $len }
    $required = [Math]::Max($MinSeconds, $WindowSeconds)
    $out = [pscustomobject]@{
        verdict = 'OK'; message = 'OK'; clipSeconds = $len.seconds; windowSeconds = $WindowSeconds
        requiredSeconds = $required; frames = $len.frames; fps = $len.fps; minSeconds = $MinSeconds; parts = @($len.parts)
    }
    if (-not $len.known) {
        $out.verdict = 'CLIP_LENGTH_UNKNOWN'
        $out.message = "CLIP_LENGTH_UNKNOWN (reason=$($len.reason))"
        return $out
    }
    $remaining = $len.seconds - ([double][Math]::Max(0, $StartFrame) / $len.fps)
    $presentedWindowSeconds = if ($TargetPresentedFrames -gt 0) { [double]$TargetPresentedFrames / $len.fps } else { 0.0 }
    # Both the 20 s floor (whole clip) and the window (what is left after -StartFrame) must hold.
    if (-not $ClipOnly -and $TargetPresentedFrames -gt 0 -and ($presentedWindowSeconds + 1e-9) -lt $MinSeconds) {
        $out.verdict = 'PLAY_WINDOW_TOO_SHORT'
        $out.message = "PLAY_WINDOW_TOO_SHORT (presented_frames=$TargetPresentedFrames window=$(& $fmt $presentedWindowSeconds) required=$(& $fmt $MinSeconds))"
    } elseif (-not $ClipOnly -and $WindowSeconds -lt $MinSeconds) {
        # ENFORCE-2: the PLAY WINDOW of an evidence run is >= 20 s too -- a 10 s window on a 30 s clip is
        # still a run that plays less than 20 s of real footage.
        $out.verdict = 'PLAY_WINDOW_TOO_SHORT'
        $out.message = "PLAY_WINDOW_TOO_SHORT (window=$(& $fmt $WindowSeconds) required=$(& $fmt $MinSeconds))"
    } elseif ($len.seconds -lt $MinSeconds) {
        $out.verdict = 'CLIP_TOO_SHORT'
        $out.message = "CLIP_TOO_SHORT (clip=$(& $fmt $len.seconds) window=$(& $fmt $required))"
    } elseif ($remaining -lt $WindowSeconds) {
        $out.verdict = 'CLIP_TOO_SHORT'
        $out.message = "CLIP_TOO_SHORT (clip=$(& $fmt $remaining) window=$(& $fmt $WindowSeconds))"
    }
    return $out
}

# ---------------------------------------------------------------------------------------------------
# PLAYBACK-CLIP-LENGTH-ENFORCE-1 round 2 -- the rest of the CLASS: no ARGUMENT, MODE or LAUNCHER may
# make a venue play a clip under 20 s or loop. ASCII only.
# ---------------------------------------------------------------------------------------------------

# Every option the app's `--gui-smoke-playback` parser (platform/qt/main.cpp runGuiPlaybackSmoke)
# declares, classified. 'refuse' = a pass-through argument that could loop the clip, change the clip
# or the play window, or start a different playback mode, so the runner REFUSES it (the runner owns
# the window and the clip through its own parameters, which the length gate checks). 'allow' = it
# cannot change what is played or for how long. tools/repo_hygiene/test_playback_clip_length_gate.py
# compares this table with the options main.cpp really declares: a NEW app option fails that test
# until it is classified here, so a new loop/mode flag cannot slip past the gate unnoticed.
$script:GuiSmokeOptionPolicy = @{
    'h' = 'allow'; 'help' = 'allow'
    'gui-smoke-playback' = 'refuse'            # the runner passes it itself; a second one is a mode change
    'i' = 'refuse'; 'input' = 'refuse'         # the clip (the gate checked the runner's -Input, not this)
    'r' = 'allow'; 'receipt' = 'allow'
    'seconds' = 'refuse'                       # the play window the gate checked
    'start-frame' = 'refuse'                   # the window is measured from here
    'presented-frames' = 'refuse'              # ends the play window early
    'drop-frame-mode' = 'allow'
    'settle-ms' = 'allow'; 'settle-cpu-percent' = 'allow'; 'settle-cpu-stable-ms' = 'allow'; 'settle-cpu-max-ms' = 'allow'
    'screenshot-output' = 'allow'; 'window-screenshot-output' = 'allow'
    'contact-sheet-dir' = 'allow'; 'contact-sheet-frames' = 'allow'; 'contact-sheet-seek-mode' = 'allow'
    'contact-sheet-seek-dir' = 'allow'         # paired seek capture after the stop; never plays
    'contact-sheet-seek-frames' = 'allow'      # explicit seek targets for the capture after the stop; never plays, never changes what is played or for how long
    'visual-capture-dir' = 'allow'             # window captures AFTER the measured window closes: the same Play runs ~3 s on (no restart, no loop), then pauses
    'scope' = 'allow'; 'playback-debayer' = 'allow'; 'playback-processing' = 'allow'
    'gpu-viewport' = 'allow'; 'gpu-preview-processing' = 'allow'; 'gpu-bilinear-debayer' = 'allow'
    'gpu-amaze-debayer' = 'allow'; 'gpu-amaze-texture-present' = 'allow'
    'no-look-assist' = 'allow'
    'loop' = 'refuse'                          # LOOPING: never (owner rule 2026-09-30)
    'launch-only' = 'refuse'                   # the runner passes it itself, only under -LaunchOnlyProbe
    'windowed' = 'allow'; 'display-prefer' = 'allow'
    'exercise-clip-lifecycle-stress' = 'refuse'  # plays a SECOND clip; the runner's own switch is gated
    'stress-switch-input' = 'refuse'; 'stress-switch-at-ms' = 'refuse'; 'stress-seek-frame' = 'refuse'
    'enable-phase3-quality-modes' = 'allow'; 'zebras' = 'allow'; 'no-zebras' = 'allow'; 'stage-log' = 'allow'
}

# The same for the headless `--profile-playback` parser (runPlaybackProfile), used by
# run-release-playback-profile.ps1. 'play' = the option makes the profile PLAY the clip (the real Play
# action, or the Look Assist settle's warm-up play), so it is allowed only after the clip passes the
# length gate. 'refuse' = a mode/clip change the wrapper owns.
$script:PlaybackProfileOptionPolicy = @{
    'h' = 'allow'; 'help' = 'allow'
    'profile-playback' = 'refuse'
    'i' = 'refuse'; 'input' = 'refuse'
    'o' = 'allow'; 'output' = 'allow'; 'r' = 'allow'; 'receipt' = 'allow'
    'frames' = 'allow'; 'start-frame' = 'allow'; 'frame-step' = 'allow'
    'scope' = 'allow'; 'playback-debayer' = 'allow'; 'playback-processing' = 'allow'; 'zebras' = 'allow'
    'raw-cache-mb' = 'allow'; 'cache-cpu-cores' = 'allow'; 'threads' = 'allow'; 'fast-open' = 'allow'
    'gpu-viewport' = 'allow'; 'gpu-preview-processing' = 'allow'; 'gpu-bilinear-debayer' = 'allow'; 'gpu-amaze-debayer' = 'allow'
    'show-window' = 'allow'; 'wait-for-paint' = 'allow'
    'exercise-play-action' = 'play'
    'exercise-look-assist-toggle' = 'play'
    'exercise-look-assist-settle' = 'play'
    'exercise-scale-toggle' = 'allow'; 'exercise-scale-toggle-from' = 'allow'
    'stage-log' = 'allow'
}

# Options refused in EVERY context even if a future parser starts declaring them: anything that loops,
# starts a different mode, or is the launch-only marker.
$script:GuiSmokeAlwaysRefusedOptions = @('loop', 'gui-smoke-playback', 'profile-playback', 'launch-only', 'autoplay')

function Get-GuiSmokePassThroughOptionNames {
    <#
    .SYNOPSIS
    The option NAMES a pass-through argument list would hand the app, however they are spelled: any
    leading '-', '--' or '/', any case, '--name=value', several tokens in one element, comma-joined.
    A value token (no leading dash/slash) names nothing.
    #>
    param([string[]]$Arguments = @())
    $names = @()
    foreach ($element in @($Arguments)) {
        if ($null -eq $element) { continue }
        foreach ($token in ([string]$element -split '[\s,;]+')) {
            if ($token -notmatch '^[-/]+(?<name>[^=\s]+)') { continue }
            $names += $Matches['name'].ToLowerInvariant()
        }
    }
    return $names
}

function Test-GuiSmokePassThroughArguments {
    <#
    .SYNOPSIS
    The pass-through gate. Context 'gui-smoke' (run-release-gui-smoke.ps1 -AdditionalArgs) or 'profile'
    (run-release-playback-profile.ps1 -AdditionalArgs) or 'launcher' (the interactive / --batch launchers
    that forward -AdditionalArgs to the exe and must NEVER be handed a play mode: every play-capable or
    mode-changing option is refused, anything else rides through). Returns [pscustomobject]@{ verdict; option;
    message; playCapable }. verdict is OK | PASS_THROUGH_REFUSED. Fail closed: an option this policy
    does not know is refused too, so a mistyped or new flag never rides through. Path-free messages.
    #>
    param(
        [string[]]$Arguments = @(),
        [Parameter(Mandatory = $true)][ValidateSet('gui-smoke', 'profile', 'launcher')][string]$Context
    )
    $policy = if ($Context -eq 'gui-smoke') { $script:GuiSmokeOptionPolicy } else { $script:PlaybackProfileOptionPolicy }
    if ($Context -eq 'launcher') {
        # Only the options that make the app PLAY or change its mode are refused; the launcher's own
        # modes (--batch export, a plain GUI open) never play, so every other option is harmless.
        $policy = @{}
        foreach ($launcherRefused in @('exercise-play-action', 'exercise-look-assist-toggle', 'exercise-look-assist-settle',
                                       'exercise-clip-lifecycle-stress', 'stress-switch-input')) {
            $policy[$launcherRefused] = 'refuse'
        }
    }
    $result = [pscustomobject]@{ verdict = 'OK'; option = ''; message = 'OK'; playCapable = $false }
    foreach ($name in (Get-GuiSmokePassThroughOptionNames -Arguments $Arguments)) {
        $kind = if ($script:GuiSmokeAlwaysRefusedOptions -contains $name) { 'refuse' }
                elseif ($policy.ContainsKey($name)) { $policy[$name] }
                elseif ($Context -eq 'launcher') { 'allow' }
                else { 'unknown' }
        if ($kind -eq 'play') { $result.playCapable = $true; continue }
        if ($kind -eq 'allow') { continue }
        $why = if ($kind -eq 'unknown') { 'unclassified' } else { 'loop_or_clip_or_window_control' }
        $result.verdict = 'PASS_THROUGH_REFUSED'
        $result.option = $name
        $result.message = "PASS_THROUGH_REFUSED (option=$name reason=$why)"
        return $result
    }
    return $result
}

function Test-GuiSmokeEnvironmentEntries {
    <#
    .SYNOPSIS
    Refuses an -ExtraEnvironment KEY=VALUE entry that arms the app's own autoplay/loop automation hook
    (MLVAPP_AUTOPLAY_*): it plays whatever clip is opened, with no length gate and optionally looping.
    #>
    param([string[]]$Entries = @())
    $result = [pscustomobject]@{ verdict = 'OK'; option = ''; message = 'OK' }
    foreach ($entry in @($Entries)) {
        if ([string]::IsNullOrWhiteSpace($entry)) { continue }
        foreach ($pair in ([string]$entry -split ',')) {
            if ($pair.Trim() -match '^(?i)MLVAPP_AUTOPLAY_[A-Z0-9_]*\s*=') {
                $key = ($pair.Trim() -split '=', 2)[0].Trim().ToUpperInvariant()
                $result.verdict = 'PASS_THROUGH_REFUSED'
                $result.option = $key
                $result.message = "PASS_THROUGH_REFUSED (env=$key reason=autoplay_hook_has_no_length_gate)"
                return $result
            }
            $pairKey = ($pair.Trim() -split '=', 2)[0].Trim().ToUpperInvariant()
            if ($pairKey -eq $script:GuiSmokePaceModeEnvironment) {
                $result.verdict = 'PASS_THROUGH_REFUSED'
                $result.option = $pairKey
                $result.message = "PASS_THROUGH_REFUSED (env=$pairKey reason=pace_mode_is_armed_only_by_the_cpu_switch)"
                return $result
            }
            if ($script:GuiSmokeRangeChangingEnvironment -contains $pairKey) {
                $result.verdict = 'PASS_THROUGH_REFUSED'
                $result.option = $pairKey
                $result.message = "PASS_THROUGH_REFUSED (env=$pairKey reason=changes_the_effective_play_range)"
                return $result
            }
        }
    }
    return $result
}

function Get-GuiSmokeGateExitCode {
    # The runner exit code for a Test-GuiSmokeClipLength verdict: 42 for an unknowable length, 41 for every
    # "too short" verdict (clip or play window). Callers never re-spell the mapping.
    param([Parameter(Mandatory = $true)][string]$Verdict)
    if ($Verdict -eq 'CLIP_LENGTH_UNKNOWN') { return 42 }
    return 41
}

function Get-GuiSmokeMinPresentedFrames {
    # The smallest --presented-frames target that still plays the clip's floor at this frame rate (HFR-10S-1: < 0, the
    # default, = Get-GuiSmokeMinPlaySeconds of -Fps).
    param([Parameter(Mandatory = $true)][double]$Fps, [double]$MinSeconds = -1)
    if ($MinSeconds -lt 0) { $MinSeconds = Get-GuiSmokeMinPlaySeconds -NativeFps $Fps }
    return [int][Math]::Ceiling($MinSeconds * $Fps)
}

function Test-GuiSmokeParentEnvironment {
    <#
    .SYNOPSIS
    Refuses an MLVAPP_AUTOPLAY_* variable INHERITED from the parent process environment (a shell that
    exported one, or a Scheduled Task env block): the app's autoplay hook reads it and Plays whatever clip
    the launch opens, with no tool-side length gate. -ExtraEnvironment is checked by
    Test-GuiSmokeEnvironmentEntries; this covers the case where nothing was passed at all.
    #>
    param([hashtable]$Environment = $null)
    $result = [pscustomobject]@{ verdict = 'OK'; option = ''; message = 'OK' }
    $names = if ($null -ne $Environment) { @($Environment.Keys) }
             else { @([System.Environment]::GetEnvironmentVariables().Keys) }
    foreach ($name in $names) {
        if ([string]$name -match '^(?i)MLVAPP_AUTOPLAY_') {
            $key = ([string]$name).ToUpperInvariant()
            $result.verdict = 'PASS_THROUGH_REFUSED'
            $result.option = $key
            $result.message = "PASS_THROUGH_REFUSED (env=$key reason=inherited_autoplay_hook_has_no_length_gate)"
            return $result
        }
        if (([string]$name).ToUpperInvariant() -eq $script:GuiSmokePaceModeEnvironment) {
            $key = ([string]$name).ToUpperInvariant()
            $result.verdict = 'PASS_THROUGH_REFUSED'
            $result.option = $key
            $result.message = "PASS_THROUGH_REFUSED (env=$key reason=inherited_pace_mode_is_armed_only_by_the_cpu_switch)"
            return $result
        }
        if ($script:GuiSmokeRangeChangingEnvironment -contains ([string]$name).ToUpperInvariant()) {
            $key = ([string]$name).ToUpperInvariant()
            $result.verdict = 'PASS_THROUGH_REFUSED'
            $result.option = $key
            $result.message = "PASS_THROUGH_REFUSED (env=$key reason=inherited_variable_changes_the_effective_play_range)"
            return $result
        }
    }
    return $result
}

function Get-GuiSmokeRefusalReason {
    <#
    .SYNOPSIS
    The typed reason token for a runner exit code (41 CLIP_TOO_SHORT or PLAY_WINDOW_TOO_SHORT, 42
    CLIP_LENGTH_UNKNOWN, 43 INVALID_LOOPED, 44 PASS_THROUGH_REFUSED, 14 the app's own gate), taking the
    more specific token out of the message when one is given; 'NONE' for every other exit code. Exit 43 also covers
    PLAY_OVERRAN_WINDOW (a measured Play that ran past its window, Get-GuiSmokeLoopVerdict -RequireWindowStop).
    #>
    param([int]$ExitCode, [string]$Message = '')
    if (@(14, 41, 42, 43, 44) -notcontains $ExitCode) { return 'NONE' }
    if ($Message -match '(PLAY_WINDOW_TOO_SHORT|PLAY_DURATION_TOO_SHORT|PLAY_PACE_TOO_SLOW|PLAY_OVERRAN_WINDOW|CLIP_TOO_SHORT|CLIP_LENGTH_UNKNOWN|INVALID_SOURCE_FRAMES|INVALID_LOOPED|SOURCE_FRAMES_SHORT|PLAY_SAFETY_TIMEOUT|REPLAY_REFUSED|PASS_THROUGH_REFUSED)') {
        return $Matches[1]
    }
    return "EXIT_$ExitCode"
}

# ATTR-CUDA-SELFHEAL-RAW-LINE-PARSER-1 (r19 adversary af002fce A1, the length-gate sibling left OPEN by #811): the record-body rule of
# DualVenueRunner.psm1 (Test-DvConformStatusGroupAt, Get-DvLocationOpenIndex, Get-DvLogRecordBody), MIRRORED here because the gate is
# dot-sourced by launchers and staged kits that cannot import that module (the same reason the conform proof is mirrored above). A parity
# test executes both carriers on one table (test_playback_clip_length_gate.py LogRecordBodyParityTests); change them together. The two
# DECLARED divergences (a quoted value holding `=`, the app's unquoted reject-reason group) are listed at Get-GuiSmokeLocationOpenIndex.
# compare-release-gui-smoke-ab.ps1 reads the same raw lines through Get-GuiSmokeLogRecordBody too, so producer and comparator agree.
# What Get-GuiSmokeLogRecordBody puts in place of a location it cannot read: no `=` and no record marker, so it supplies no field.
$script:GuiSmokeLocationUnreadable = ' (LOCATION_UNREADABLE)'
# r1 pass 2 (adversary A7 on 2faf8a1a): every number in the group is length-bounded (the app prints QString::number(x, 'g', 5)), so one
# call is O(1) whatever the line holds. r2 (TB-01, MEASURED on 310c6f48): Regex.Match(string, int) and [string]::CompareOrdinal(a, i, b, j, n)
# cost O(line length) per call in this runtime, which made a line of n body groups cost O(n^2). Every per-candidate test below therefore cuts
# a bounded window with Substring (O(window)) and matches THAT: the group is anchored with ^ on a window of at most 96 characters (the longest
# group is 2 + 39 + 4 + 39 + 2 = 86).
$script:GuiSmokeConformStatusGroup = [regex]::new('^ \((?:[0-9]{1,16}(?:\.[0-9]{1,16})?(?:e[+-][0-9]{1,4})?) -> (?:[0-9]{1,16}(?:\.[0-9]{1,16})?(?:e[+-][0-9]{1,4})?)\)"', [System.Text.RegularExpressions.RegexOptions]::CultureInvariant)
$script:GuiSmokeConformStatusKey = 'gui_fps_status_text="Playback: '
$script:GuiSmokeConformStatusMeasured = [regex]::new('^[0-9]+(?:\.[0-9])? fps$', [System.Text.RegularExpressions.RegexOptions]::CultureInvariant)
# r1 pass 2 (adversary A2 on 2faf8a1a): the ONE unquoted ` (` the app writes inside a record body. GpuPreviewProcessing.cpp rejects an Upside
# Down transform with the reason "transform (upside down) enabled" (the only reject text with a ` (`, GpuPreviewProcessing.cpp:3688-3769), and
# gui_smoke.visual_state prints it raw. r5 (fable r4 B1 on cd265aa1): it prints the SAME text under TWO keys, one after the other
# (`playback_processing_reason=%46 gpu_preview_processing_reject_reason=%47`, MainWindow.cpp:11909-11910: both come from the same reject()). The
# group is recognised only in those exact places: directly after `<key>=transform` (the key at the line start or after a space) and followed by a
# space or the line end. A location path that merely holds the text is never reached: the location's own ` (` comes first.
$script:GuiSmokeRejectReasonKeys = @('gpu_preview_processing_reject_reason=transform', 'playback_processing_reason=transform')
$script:GuiSmokeRejectReasonGroup = ' (upside down) enabled'

function Test-GuiSmokeKnownBodyParenAt {
    # r1 pass 2 (adversary A2): is the ` (` at $Index the app's unquoted reject-reason group above, not a Qt location? O(1) (two keys).
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line, [Parameter(Mandatory = $true)][int]$Index)
    $groupLength = $script:GuiSmokeRejectReasonGroup.Length
    $end = $Index + $groupLength
    if ($Index -lt 0 -or $end -gt $Line.Length) { return $false }
    # r2 (TB-01): Substring + ordinal Equals, never CompareOrdinal(string, int, string, int, int) (O(line length) per call here)
    if (-not [string]::Equals($Line.Substring($Index, $groupLength), $script:GuiSmokeRejectReasonGroup, [StringComparison]::Ordinal)) { return $false }
    if ($end -lt $Line.Length -and $Line[$end] -cne [char]' ') { return $false }
    foreach ($key in $script:GuiSmokeRejectReasonKeys) {
        $keyLength = $key.Length
        if ($Index -lt $keyLength) { continue }
        $keyAt = $Index - $keyLength
        if (-not [string]::Equals($Line.Substring($keyAt, $keyLength), $key, [StringComparison]::Ordinal)) { continue }
        if ($keyAt -eq 0 -or $Line[$keyAt - 1] -ceq [char]' ') { return $true }
    }
    $false
}

# r2 (sol r1 B1 on 310c6f48; adversary pass 2 A1/A2/A3 on 82f03d20): the app prints one reason RAW (unquoted free text) mid-record, and the text can
# hold a ` (` and any other character (the DLL path is interpolated verbatim):
#   gpu_amaze_texture_present_fallback_reason=GPU AMaZE debayer backend DLL load failed (<dll path>): <qt error>   (GpuDebayer.cpp:497)
# printed by MainWindow.cpp (gui_smoke.visual_state, `<key>=%34`) and ALWAYS followed, in the writer's fixed order, by
#   gpu_amaze_texture_present_cpu_readback_fallback_active=<0|1> gpu_viewport_installed=<0|1>
# A ` (` inside the raw value is the app's text, not the Qt location. The value ends at that two-key ANCHOR (both keys, in order, each with a 0 or 1,
# the second followed by a space or the line end), never at a lone key (adversary pass 2 A3: a path holding ` gpu_viewport_installed=9 (qa)`).
# r3 (A3): the writer prints the anchor EXACTLY ONCE after the key, so the anchor is a boundary free text cannot supply: when the text after the key
# holds it MORE than once (a DLL path, a Qt error or a Qt location that copies it), nothing says which one is the writer's, and the record is
# REFUSED (Get-GuiSmokeLocationOpenIndex -2), never guessed. With no anchor after the key the value is NOT stepped over (the scan cuts at its first
# ` (`, which drops fields and never forges). The key counts only in the writer's own record (`event=gui_smoke.visual_state ` before it) and only
# before any quoted value (the writer prints none before it; adversary pass 2 A2: a quoted screenshot path holding the key text is one quoted
# value, never a raw field). A record with no Qt location (a release build prints none) returns -1 as before (A1). The key must follow a space.
# Get-GuiSmokeFieldBody then reads NO field from the raw text itself (A4). Dv has no such rule (it refuses these records through
# Get-DvLogRecordDiscardedText): a DECLARED divergence, pinned by LogRecordBodyParityTests.
$script:GuiSmokeRawTextKeys = @(' gpu_amaze_texture_present_fallback_reason=')
# r5 (fable r4 H1 on cd265aa1): the renderer is raw text too, printed (MainWindow.cpp:11896, `gpu_amaze_texture_present_renderer=%33`) directly
# before the reason: `OpenGL 4.3 Compute AMaZE (<GL_RENDERER>)` (GpuGlComputeAmaze.cpp:2048) or a CUDA backend's own describe text. Its value ends
# at the writer's NEXT key, the fallback reason (no anchor needed: that key is the writer's next field), and is stepped over like the reason. The
# fallback key must then occur ONCE after the renderer key; twice (the renderer text copies it) nothing says which is the writer's, and the record
# is REFUSED like a doubled anchor. Get-GuiSmokeFieldBody cuts the renderer to its first word, so its text supplies no field.
$script:GuiSmokeRawRendererKey = ' gpu_amaze_texture_present_renderer='
$script:GuiSmokeRawTextEvent = 'event=gui_smoke.visual_state '
$script:GuiSmokeRawTextAnchor = [regex]::new(' gpu_amaze_texture_present_cpu_readback_fallback_active=[01] gpu_viewport_installed=[01](?= |$)', [System.Text.RegularExpressions.RegexOptions]::CultureInvariant)

function Get-GuiSmokeRawTextKeyIndex {
    # r3 (adversary pass 2 A2/A3): the index of the raw key the writer printed in $Line, or -1: its first occurrence, in a gui_smoke.visual_state
    # record, with no `="` (a quoted value) before it. Two IndexOf per line, so O(n) once per LINE.
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line, [Parameter(Mandatory = $true)][string]$Key)
    $at = $Line.IndexOf($Key, [StringComparison]::Ordinal)
    if ($at -lt 0) { return -1 }
    $event = $Line.IndexOf($script:GuiSmokeRawTextEvent, [StringComparison]::Ordinal)
    if ($event -lt 0 -or $event -gt $at) { return -1 }
    $quote = $Line.IndexOf('="', [StringComparison]::Ordinal)
    if ($quote -ge 0 -and $quote -lt $at) { return -1 }
    $at
}

function Get-GuiSmokeRawTextSpans {
    # The [from, to) character spans of the raw free-text values in $Line (Get-GuiSmokeRawTextKeyIndex): `from` is the key's index, `to` the
    # index of the first anchor that follows it. A key with no anchor yields NO span. One IndexOf pair and one Regex.Match per key per LINE (not
    # per candidate). A second anchor in the BODY is refused by Get-GuiSmokeLogRecordBody (Test-GuiSmokeRawTextAmbiguous); one in the Qt location
    # after the body is cut off with the location and supplies nothing.
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line)
    $spans = @()
    # r5 (fable r4 H1): the raw renderer, from its key to the writer's next key (the fallback reason); none when that key does not follow
    $rendererAt = Get-GuiSmokeRawTextKeyIndex -Line $Line -Key $script:GuiSmokeRawRendererKey
    if ($rendererAt -ge 0) {
        $rendererEnd = $Line.IndexOf($script:GuiSmokeRawTextKeys[0], $rendererAt + $script:GuiSmokeRawRendererKey.Length, [StringComparison]::Ordinal)
        if ($rendererEnd -ge 0) { $spans += , @($rendererAt, $rendererEnd) }
    }
    foreach ($key in $script:GuiSmokeRawTextKeys) {
        $at = Get-GuiSmokeRawTextKeyIndex -Line $Line -Key $key
        if ($at -lt 0) { continue }
        $next = $script:GuiSmokeRawTextAnchor.Match($Line, $at + $key.Length)
        if ($next.Success) { $spans += , @($at, $next.Index) }
    }
    , $spans
}

function Test-GuiSmokeRawTextAmbiguous {
    # r3 (adversary pass 2 A3): does the record hold the anchor MORE than once after the raw key? The writer prints it once, so a second one
    # came from the raw text (a DLL path or Qt error that copies it) or from the Qt location (r6, adversary A1: the argument is the WHOLE LINE) and
    # nothing says which is the writer's: Get-GuiSmokeLogRecordBody REFUSES the record. At most two Regex matches per line.
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Body)
    # r5 (fable r4 H1): a raw renderer followed by the fallback key TWICE (the renderer text copies the writer's next key) is refused the same way
    $rendererAt = Get-GuiSmokeRawTextKeyIndex -Line $Body -Key $script:GuiSmokeRawRendererKey
    if ($rendererAt -ge 0) {
        $reasonKey = $script:GuiSmokeRawTextKeys[0]
        $firstReason = $Body.IndexOf($reasonKey, $rendererAt + $script:GuiSmokeRawRendererKey.Length, [StringComparison]::Ordinal)
        if ($firstReason -ge 0 -and $Body.IndexOf($reasonKey, $firstReason + $reasonKey.Length, [StringComparison]::Ordinal) -ge 0) { return $true }
    }
    foreach ($key in $script:GuiSmokeRawTextKeys) {
        $at = Get-GuiSmokeRawTextKeyIndex -Line $Body -Key $key
        if ($at -lt 0) { continue }
        $first = $script:GuiSmokeRawTextAnchor.Match($Body, $at + $key.Length)
        if ($first.Success -and $first.NextMatch().Success) { return $true }
    }
    $false
}

function Test-GuiSmokeConformStatusKeyBefore {
    # The look-back half of Test-GuiSmokeConformStatusGroupAt: does `gui_fps_status_text="Playback: <n> fps` (the key at the line start or after a
    # space) end exactly at $Index? Bounded look-back (96 characters), so O(1).
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line, [Parameter(Mandatory = $true)][int]$Index)
    if ($Index -lt 0 -or $Index -gt $Line.Length) { return $false }
    $from = [Math]::Max(0, $Index - 96)
    $before = $Line.Substring($from, $Index - $from)
    $k = $before.LastIndexOf($script:GuiSmokeConformStatusKey, [StringComparison]::Ordinal)
    if ($k -lt 0) { return $false }
    if ($from + $k -gt 0 -and ($k -eq 0 -or $before[$k - 1] -cne [char]' ')) { return $false }
    $script:GuiSmokeConformStatusMeasured.IsMatch($before.Substring($k + $script:GuiSmokeConformStatusKey.Length))
}

function Test-GuiSmokeConformStatusGroupAt {
    # Mirror of Test-DvConformStatusGroupAt: is the ` (` at $Index the conform group the app writes inside its own
    # gui_fps_status_text="Playback: <n> fps (<clip> -> <rate>)" value, not a Qt location? Bounded window and look-back (96 characters), so O(1).
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line, [Parameter(Mandatory = $true)][int]$Index)
    # r1 pass 2 (adversary A6 on 2faf8a1a): an index outside the line is no group (Regex.Match would throw on it)
    if ($Index -lt 0 -or $Index -ge $Line.Length) { return $false }
    $window = $Line.Substring($Index, [Math]::Min(96, $Line.Length - $Index))
    if (-not $script:GuiSmokeConformStatusGroup.IsMatch($window)) { return $false }
    Test-GuiSmokeConformStatusKeyBefore -Line $Line -Index $Index
}

function Test-GuiSmokeLocationShapedTail {
    # r6 (adversary A2 on d249ad9b): does $Line END like a Qt location -- `:<digits>)`, or the old writer's `:%2)`? Once per line; the digit run
    # is walked back from the end, so it is O(tail) and never re-run per candidate.
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line)
    $end = $Line.Length - 1
    if ($end -lt 1 -or $Line[$end] -cne [char]')') { return $false }
    if ($Line.EndsWith(':%2)', [StringComparison]::Ordinal)) { return $true }
    $i = $end - 1
    while ($i -ge 0 -and $Line[$i] -ge [char]'0' -and $Line[$i] -le [char]'9') { $i-- }
    $i -ge 0 -and $i -lt $end - 1 -and $Line[$i] -ceq [char]':'
}

function Get-GuiSmokeNoOpenerResult {
    # r6 (adversary A2 on d249ad9b): the scan found no location opener. -1 (no location) normally. But when a raw span stepped over at least one
    # ` (` and the line still ENDS like a location, the location's own opener was swallowed by the raw text (the writer's anchor can then sit
    # inside the location): nothing says which reading is the writer's, so the record is REFUSED (-2), never read. A release build's line (no
    # location, so no location-shaped tail) keeps -1.
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line, [Parameter(Mandatory = $true)][bool]$Swallowed)
    if ($Swallowed -and (Test-GuiSmokeLocationShapedTail -Line $Line)) { return -2 }
    -1
}

function Get-GuiSmokeLocationOpenIndex {
    # Mirror of Get-DvLocationOpenIndex: the index of the ` (` that starts the Qt location, or -1 when the line has none. A ` (` inside a
    # `<key>="<text>"` value (key at the line start or after a space, closed by the first `"` that ends the line or precedes a space) is never
    # the location; the conform status group is stepped over once, in its place. Linear: each IndexOf is reused.
    # THREE DECLARED DIVERGENCES from the Dv rule (r1 pass 2, adversary A1 and A2 on 2faf8a1a, r2 sol B1 and B4 on 310c6f48; LogRecordBodyParityTests pins all):
    # (1) a quoted value is stepped over EVEN when it holds `=` (gui_smoke.screenshot path="C:/shots/day (take=2)/clip.png"). The Dv rule
    #     refuses that because its readers match keys anywhere in a body; Convert-PlaybackLogLineToObject's tokenizer reads `<key>="<text>"`
    #     as ONE token, so an `=` inside the quotes never becomes a field here.
    # (2) the app's one unquoted body group, `transform (upside down) enabled`, is stepped over in its place under BOTH keys the writer prints it
    #     under, `gpu_preview_processing_reject_reason=` and (r5) `playback_processing_reason=` (Test-GuiSmokeKnownBodyParenAt). The Dv rule cuts
    #     there and refuses through Get-DvLogRecordDiscardedText instead.
    # (3) r2 (sol r1 B1 and B4 on 310c6f48): the app's RAW free-text reason (Get-GuiSmokeRawTextSpans) is stepped over from its key to the
    #     writer's two-key anchor, which the Dv rule does not do (r3: a body holding it twice is refused by Get-GuiSmokeLogRecordBody); r5: so is
    #     the raw renderer printed before it, from its key to the reason's key. And a ` (` that follows `gui_fps_status_text="Playback: <n> fps` but is NOT the
    #     conform group (a number longer than the gate's 16-digit bound, which the app never prints, in a quoted value no space closes) is no
    #     location and no body text: the record is REFUSED (-2, Get-GuiSmokeLogRecordBody then returns it unreadable) where the Dv rule keeps its
    #     fields. Returns -1 for a line with no location and -2 for a refused record.
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line)
    $n = $Line.Length
    $i = 0
    $p = -2
    $q = -2
    $conformSkipped = $false
    $rawSwallowed = $false
    $rawSpans = Get-GuiSmokeRawTextSpans -Line $Line
    while ($i -lt $n) {
        if ($p -ne -1 -and $p -lt $i) { $p = $Line.IndexOf(' (', $i, [StringComparison]::Ordinal) }
        if ($p -lt 0) { return (Get-GuiSmokeNoOpenerResult -Line $Line -Swallowed $rawSwallowed) }
        if ($q -ne -1 -and $q -lt $i) { $q = $Line.IndexOf('="', $i, [StringComparison]::Ordinal) }
        if ($q -ge 0 -and $q -lt $p) {
            $k = $q - 1
            while ($k -ge 0 -and (($Line[$k] -ge [char]'A' -and $Line[$k] -le [char]'Z') -or ($Line[$k] -ge [char]'a' -and $Line[$k] -le [char]'z') -or ($Line[$k] -ge [char]'0' -and $Line[$k] -le [char]'9') -or $Line[$k] -ceq [char]'_')) { $k-- }
            if ($k -lt $q - 1 -and ($k -lt 0 -or $Line[$k] -ceq [char]' ')) {
                $c = $Line.IndexOf('"', $q + 2, [StringComparison]::Ordinal)
                if ($c -ge 0 -and ($c -eq $n - 1 -or $Line[$c + 1] -ceq [char]' ')) { $i = $c + 1; continue }
            }
            $i = $q + 2
            continue
        }
        # r2 (adversary pass 2 A2): AFTER the quoted-value rule, so a quoted path holding the raw key's text stays one quoted value
        $rawEnd = -1
        foreach ($span in $rawSpans) { if ($p -gt $span[0] -and $p -lt $span[1]) { $rawEnd = $span[1] } }
        if ($rawEnd -ge 0) { $rawSwallowed = $true; $i = $rawEnd; continue }
        if (-not $conformSkipped -and (Test-GuiSmokeConformStatusKeyBefore -Line $Line -Index $p)) {
            if (-not (Test-GuiSmokeConformStatusGroupAt -Line $Line -Index $p)) { return -2 }
            $conformSkipped = $true; $i = $p + 2; continue
        }
        if (Test-GuiSmokeKnownBodyParenAt -Line $Line -Index $p) { $i = $p + 2; continue }
        return $p
    }
    Get-GuiSmokeNoOpenerResult -Line $Line -Swallowed $rawSwallowed
}

function Get-GuiSmokeLogRecordBody {
    <#
    .SYNOPSIS
    Mirror of Get-DvLogRecordBody: one app log line without the Qt location suffix CrashForensics::writeLogLine appends (` (<file>:<line>)`).
    The location starts at the first ` (` outside a quoted value (Get-GuiSmokeLocationOpenIndex). No such ` (`: the line, unchanged. A readable
    tail -- ` (<non-empty path>:<digits>)` or the old writer's `:%2)` at the very end -- is cut and the body returned. Any other tail returns the
    body plus ' (LOCATION_UNREADABLE)': the record is UNREADABLE (Convert-PlaybackLogLineToObject then reads no field from it). A record the
    scan REFUSES (Get-GuiSmokeLocationOpenIndex -2: a malformed conform group; r3: a body holding the raw reason's anchor twice,
    Test-GuiSmokeRawTextAmbiguous) returns just ' (LOCATION_UNREADABLE)'.
    It may refuse; it never forges. Linear: no regex over the tail.
    #>
    param([AllowNull()][AllowEmptyString()][string]$Line)
    if ([string]::IsNullOrEmpty($Line)) { return $Line }
    $open = Get-GuiSmokeLocationOpenIndex -Line $Line
    if ($open -eq -2) { return $script:GuiSmokeLocationUnreadable }
    # r3 (adversary pass 2 A3): a record holding the raw reason's anchor twice is REFUSED, never guessed. r6 (adversary A1 on d249ad9b): counted
    # over the WHOLE LINE, location included, not over the cut body: a raw text that copies the anchor makes the scan cut early, and the cut body
    # then no longer held the writer's real anchor. A location that copies it is ambiguous the same way (both readings are writer-producible), so it
    # is refused too (r3 left it readable: DECLARED tie-break, pinned by LogRecordBodyParityTests).
    if (Test-GuiSmokeRawTextAmbiguous -Body $Line) { return $script:GuiSmokeLocationUnreadable }
    if ($open -lt 0) { return $Line }
    $body = $Line.Substring(0, $open)
    $end = $Line.Length - 1
    $colon = -1
    if ($Line[$end] -ceq [char]')') {
        $i = $end - 1
        while ($i -gt $open + 1 -and $Line[$i] -ge [char]'0' -and $Line[$i] -le [char]'9') { $i-- }
        if ($i -lt $end - 1 -and $Line[$i] -ceq [char]':') { $colon = $i }
        elseif ($Line.EndsWith(':%2)', [StringComparison]::Ordinal)) { $colon = $end - 3 }
    }
    if ($colon -gt $open + 2) { return $body }
    $body + $script:GuiSmokeLocationUnreadable
}

function Get-GuiSmokeFieldBody {
    <#
    .SYNOPSIS
    r2 (adversary pass 2 A4 on 82f03d20): the text a tokenizer may read fields from -- the record body (Get-GuiSmokeLogRecordBody) with the RAW free-text
    reason cut down to its first word (`gpu_amaze_texture_present_fallback_reason=GPU`), so the app's interpolated DLL path or Qt error can never supply
    or override a field (`... (C:/kit look_assist_enabled=0 bin/amaze.dll) ...`). $null for an unreadable or refused record. Both the gate's and the A/B
    comparator's converters read through it, so producer and comparator agree. r3: with no anchor after the raw key (not the writer's shape) the
    body ends after that first word: whatever follows may be the raw text, so it supplies no field (later fields dropped, nothing forged).
    #>
    param([AllowNull()][AllowEmptyString()][string]$Line)
    $body = Get-GuiSmokeLogRecordBody -Line $Line
    if ($null -eq $body -or $body.EndsWith($script:GuiSmokeLocationUnreadable, [StringComparison]::Ordinal)) { return $null }
    # r5 (fable r4 H1): the raw renderer is cut to its first word the same way (up to the writer's next key, the reason); with no reason key after
    # it (not the writer's shape) the body ends after that first word, so the renderer text supplies no field either way
    $rendererAt = Get-GuiSmokeRawTextKeyIndex -Line $body -Key $script:GuiSmokeRawRendererKey
    if ($rendererAt -ge 0) {
        $valueAt = $rendererAt + $script:GuiSmokeRawRendererKey.Length
        $reasonAt = $body.IndexOf($script:GuiSmokeRawTextKeys[0], $valueAt, [StringComparison]::Ordinal)
        $rendererSpace = $body.IndexOf(' ', $valueAt, [StringComparison]::Ordinal)
        if ($reasonAt -lt 0 -and $rendererSpace -ge 0) { $body = $body.Substring(0, $rendererSpace) }
        elseif ($reasonAt -ge 0 -and $rendererSpace -ge 0 -and $rendererSpace -lt $reasonAt) { $body = $body.Remove($rendererSpace, $reasonAt - $rendererSpace) }
    }
    $key = $script:GuiSmokeRawTextKeys[0]
    $at = Get-GuiSmokeRawTextKeyIndex -Line $body -Key $key
    if ($at -lt 0) { return $body }
    $firstSpace = $body.IndexOf(' ', $at + $key.Length, [StringComparison]::Ordinal)
    if ($firstSpace -lt 0) { return $body }
    $anchor = $script:GuiSmokeRawTextAnchor.Match($body, $at + $key.Length)
    if (-not $anchor.Success) { return $body.Substring(0, $firstSpace) }
    if ($firstSpace -lt $anchor.Index) { $body = $body.Remove($firstSpace, $anchor.Index - $firstSpace) }
    $body
}

function Test-GuiSmokeLogRecordEventIs {
    # r3 (adversary pass 2 A5): is $Line the record named $EventName -- its FIRST occurrence followed by a space or the line end? The record name is
    # printed before any free text, so a sibling record (`playback_smoke.gl_probe_detail`, `playback_smoke.gl_probe_live_vector_dump`) or a later
    # path that holds the name never counts.
    param([AllowNull()][AllowEmptyString()][string]$Line, [Parameter(Mandatory = $true)][string]$EventName)
    if ([string]::IsNullOrEmpty($Line)) { return $false }
    $at = $Line.IndexOf($EventName, [StringComparison]::Ordinal)
    if ($at -lt 0) { return $false }
    if ($at -gt 0 -and -not [char]::IsWhiteSpace($Line[$at - 1])) { return $false }
    # r5 (adversary A3 on d249ad9b): a record name is printed before any field, so a `=` or a quote ahead of it (the log prefix `[utc] [LEVEL] [0x..]`
    # has neither) means the text is a later field's value: `gui_smoke.screenshot path="C:/shots/day playback_smoke.gl_probe take.png"` is no probe
    $ahead = $Line.IndexOf('=', [StringComparison]::Ordinal)
    if ($ahead -ge 0 -and $ahead -lt $at) { return $false }
    $ahead = $Line.IndexOf('"', [StringComparison]::Ordinal)
    if ($ahead -ge 0 -and $ahead -lt $at) { return $false }
    $end = $at + $EventName.Length
    $end -eq $Line.Length -or $Line[$end] -ceq [char]' '
}

function Convert-PlaybackLogLineToObject {
    # key=value / key="quoted value" tokens of one app log line, as a PSCustomObject. Integers and
    # doubles are converted; everything else stays a string. Shared so the loop verdict below is tested
    # against the SAME parser the runner uses on the app's real playback_smoke.summary line.
    # ATTR-CUDA-SELFHEAL-RAW-LINE-PARSER-1 (r19 adversary af002fce A1): only the record BODY is tokenized (Get-GuiSmokeLogRecordBody), so a
    # key=value inside the Qt location path never overrides the record's own field. An UNREADABLE line (a tail that is no readable location)
    # yields an EMPTY object -- no field from the line -- so every oracle fails closed on RECEIPT_FIELD_ABSENT. Empty object, not $null: every
    # caller already handles a line that carries no key (the oracles read through PSObject.Properties; run-release-gui-smoke.ps1 enumerates
    # $cpuSummaryExt.PSObject.Properties), and a $null would read as "no line at all" to Read-GuiSmokePlaybackSummaryFromLogDir's callers.
    param([string]$Line)

    $result = [ordered]@{}
    $body = Get-GuiSmokeFieldBody -Line $Line
    if ($null -eq $body) { return [pscustomobject]$result }
    $matches = [regex]::Matches($body, '(?<key>[A-Za-z0-9_]+)=(?<value>"[^"]*"|\S+)')
    foreach ($match in $matches) {
        $key = $match.Groups["key"].Value
        $rawValue = $match.Groups["value"].Value.Trim('"')

        $intValue = 0L
        $doubleValue = 0.0
        if ($key -ceq 'run_nonce') {
            # ENFORCE-4 r2: a nonce is an opaque STRING, never a number (an all-digit one must keep its digits).
            $result[$key] = $rawValue
        }
        elseif ([long]::TryParse($rawValue, [ref]$intValue)) {
            $result[$key] = $intValue
        }
        elseif ([regex]::IsMatch($rawValue, '^[+-]?[0-9]+\.0+$') -and
               [long]::TryParse($rawValue.Substring(0, $rawValue.IndexOf('.')), [ref]$intValue)) {
            # GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 r7 (sol r1 B1): an integral counter printed in decimal form ("...1041.0") is
            # an exact integer, not a double: a double rounds above 2^53 (the difference of two such counters read 48, not 49).
            $result[$key] = $intValue
        }
        elseif ([double]::TryParse(
            $rawValue,
            [System.Globalization.NumberStyles]::Float,
            [System.Globalization.CultureInfo]::InvariantCulture,
            [ref]$doubleValue)) {
            # r8 (adversary accac79e A1): a fractional literal the double parser rounded to a whole number stays TEXT, so the gate's
            # exact reader refuses it; a double here would read as an integer the receipt never held.
            if ([Math]::Floor($doubleValue) -eq $doubleValue -and [Math]::Abs($doubleValue) -lt 9007199254740992.0 -and
                -not (Test-GuiSmokeIntegerLiteral -Text $rawValue)) { $result[$key] = $rawValue }
            else { $result[$key] = $doubleValue }
        }
        else {
            $result[$key] = $rawValue
        }
    }
    [pscustomobject]$result
}

function Test-GuiSmokeLogRecordReadable {
    # r2 (sol r1 B2/B3 on 310c6f48): is this one log line a readable record -- non-empty and with a Qt location (or none) that
    # Get-GuiSmokeLogRecordBody could cut? $false for an empty line and for an unreadable tail or a refused record.
    param([AllowNull()][AllowEmptyString()][string]$Line)
    if ([string]::IsNullOrEmpty($Line)) { return $false }
    $body = Get-GuiSmokeLogRecordBody -Line $Line
    $null -ne $body -and -not $body.EndsWith($script:GuiSmokeLocationUnreadable, [StringComparison]::Ordinal)
}

function Convert-PlaybackLogLineToReadableObject {
    # r2 (sol r1 B2/B3 on 310c6f48): Convert-PlaybackLogLineToObject returns an EMPTY object for an unreadable line, which a caller that tests
    # only PRESENCE (`$null -ne $record`, `-not $record`, a count of rows) read as evidence (Look Assist applied or disabled, a GL parity row, a
    # no-readback summary). A caller of POSITIVE evidence reads through this wrapper instead: $null for an unreadable (or empty) line, the parsed
    # object for a readable one, so an unreadable record is the same as an absent one and the caller's missing-record rule fails it closed.
    param([AllowNull()][AllowEmptyString()][string]$Line)
    if (-not (Test-GuiSmokeLogRecordReadable -Line $Line)) { return $null }
    Convert-PlaybackLogLineToObject -Line $Line
}

function Test-GuiSmokeIntegerLiteral {
    <#
    .SYNOPSIS
    GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 r8 (adversary accac79e A1): $true when the TEXT spells an integer -- digits, an optional
    fraction of zeros only, an optional exponent. A parser rounds a long fraction ("599.99999999999999999999999999999" -> 600), after which
    "is it integral" is true of a value the receipt never held; only the text can say. r8b (adversary 820377cc A1): the exponent counts --
    "59999999999999999999999999999999e-29" is a fraction, "6.48e2" and "648e0" are 648. The digits and the exponent are evaluated
    EXACTLY (BigInteger), so no parser rounding can hide a fraction. An exponent of more than four digits is not an integer here.
    #>
    param([AllowNull()][string]$Text)
    if ($null -eq $Text) { return $false }
    $t = [regex]::Match($Text, '^\s*[+-]?([0-9]*)(?:\.([0-9]*))?(?:[eE]([+-]?[0-9]{1,4}))?\s*$')
    if (-not $t.Success -or ($t.Groups[1].Value.Length + $t.Groups[2].Value.Length) -eq 0) { return $false }
    $digits = $t.Groups[1].Value + $t.Groups[2].Value
    $shift = $(if ($t.Groups[3].Success) { [int]$t.Groups[3].Value } else { 0 }) - $t.Groups[2].Value.Length
    if ($shift -ge 0) { return $true }                  # digits x 10^shift is a whole number
    $trimmed = $digits.TrimStart('0')
    if ($trimmed.Length -eq 0) { return $true }         # zero
    if (-$shift -gt $trimmed.Length) { return $false }  # fewer digits than the places to drop, and not zero: a fraction
    $mantissa = [Numerics.BigInteger]::Parse($trimmed, [Globalization.CultureInfo]::InvariantCulture)
    $remainder = [Numerics.BigInteger]::Zero
    [void][Numerics.BigInteger]::DivRem($mantissa, [Numerics.BigInteger]::Pow([Numerics.BigInteger]10, -$shift), [ref]$remainder)
    return $remainder.IsZero
}

function Get-GuiSmokeExactCounter {
    <#
    .SYNOPSIS
    GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 r7 (sol r1 B3): reads a Summary field that must be an EXACT INTEGER within [-Min, -Max]
    (default: signed 64-bit) before any narrowing cast sees it. Returns [pscustomobject]@{ present; ok; value; reason }.
    $null is present=false, ok=true (the caller's absent-field rule judges it). A value that is not an integer (1.5, NaN, text), is
    a double past 2^53 (the parser rounded it, so its digits are unknown), or lies outside the range is ok=false with a typed
    reason, so the caller returns a typed refusal instead of a cast that throws under $ErrorActionPreference = 'Stop'.
    #>
    param([AllowNull()]$Value, [int64]$Min = [int64]::MinValue, [int64]$Max = [int64]::MaxValue)
    if ($null -eq $Value) { return [pscustomobject]@{ present = $false; ok = $true; value = $null; reason = '' } }
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $exact = $null
    $reason = 'not_an_integer'
    $d = 0.0
    $m = [decimal]0
    if ($Value -is [bool]) {
        $reason = 'not_an_integer'
    } elseif ($Value -is [double] -or $Value -is [single]) {
        $d = [double]$Value
        if ([double]::IsNaN($d) -or [double]::IsInfinity($d) -or [Math]::Floor($d) -ne $d) { $reason = 'not_an_integer' }
        elseif ([Math]::Abs($d) -ge 9007199254740992.0) { $reason = 'inexact_double' }    # r8 (adversary A1): 2^53 itself is where 2^53+1 rounds to
        else { $exact = [decimal][int64]$d }    # r8 (adversary A1): [decimal]$d rounds a double to 15 digits; the int64 cast of an integral |d| < 2^53 is exact
    } elseif ([decimal]::TryParse([string]$Value, [Globalization.NumberStyles]::Float, $inv, [ref]$m)) {
        if ([decimal]::Truncate($m) -eq $m -and (Test-GuiSmokeIntegerLiteral -Text ([string]$Value))) { $exact = $m }    # r8 A1: the TEXT must spell an integer
    } elseif ([double]::TryParse([string]$Value, [Globalization.NumberStyles]::Float, $inv, [ref]$d) -and
              -not [double]::IsNaN($d) -and -not [double]::IsInfinity($d)) {
        $reason = 'out_of_range'    # a finite number past the range of a decimal
    }
    if ($null -eq $exact) { return [pscustomobject]@{ present = $true; ok = $false; value = $null; reason = $reason } }
    if ($exact -lt [decimal]$Min -or $exact -gt [decimal]$Max) {
        return [pscustomobject]@{ present = $true; ok = $false; value = $null; reason = 'out_of_range' }
    }
    return [pscustomobject]@{ present = $true; ok = $true; value = [int64]$exact; reason = '' }
}

function Get-GuiSmokeAbsentReceiptFields {
    <#
    .SYNOPSIS
    PLAYBACK-CLIP-LENGTH-ENFORCE-4. The receipt oracle's FIELD-ABSENCE rule: evidence is valid only when every required
    field is PRESENT. A field a build does not write (a master-era binary writes none of the ENFORCE-1..3 fields) is
    ABSENT -- never "not played", never "no override", never "pace unchecked", never "no wrap". Returns the names, in the
    order given, of the -Names that -Summary does not carry (all of them for a null summary).
    #>
    param([AllowNull()]$Summary, [Parameter(Mandatory = $true)][string[]]$Names)
    $missing = @()
    foreach ($name in $Names) {
        if ($null -eq $Summary -or -not $Summary.PSObject.Properties[$name] -or $null -eq $Summary.$name) { $missing += $name }
    }
    return $missing
}

function Get-GuiSmokeQuoteStates {
    <#
    .SYNOPSIS
    DVE-LOOK-ASSIST-OFF-RUNLOG-EVIDENCE-1 r2 (adversary pass 3 A1): ONE left-to-right scan of -Text. The state starts at none (0); outside a span,
    a '"' (34) or "'" (39) opens one; inside a span, only the SAME char closes it. Returns Text.Length + 1 ints: element k is the state BEFORE
    index k (element Text.Length is the state at the end). Ordinal, culture-free (chars compared by code, never by PowerShell -eq).
    #>
    param([AllowNull()][AllowEmptyString()][string]$Text)
    if ($null -eq $Text) { $Text = '' }
    $states = [int[]]::new($Text.Length + 1)
    $open = 0
    for ($k = 0; $k -lt $Text.Length; $k++) {
        $code = [int]$Text[$k]
        if ($open -eq 0) { if ($code -eq 34 -or $code -eq 39) { $open = $code } }
        elseif ($code -eq $open) { $open = 0 }
        $states[$k + 1] = $open
    }
    $states
}

function Get-GuiSmokeUnquotedFieldKeys {
    <#
    .SYNOPSIS
    DVE-LOOK-ASSIST-OFF-RUNLOG-EVIDENCE-1 r2 (adversary pass 3 A2): every FIELD-SHAPED token of -Text, as [pscustomobject]@{ start; key }. A field
    starts outside every quoted span (-States from Get-GuiSmokeQuoteStates) at the line start or after whitespace, on a char that is neither
    whitespace nor a quote; its key part runs up to the first whitespace, '=', ':' or quote. A source path "(C:/build/assist_enabled/x.cpp:1)"
    has the key part "(C", so it is no mention of a key that ends in assist_enabled.
    #>
    param([AllowNull()][AllowEmptyString()][string]$Text, [int[]]$States)
    if ([string]::IsNullOrEmpty($Text)) { return }
    if ($null -eq $States -or $States.Count -ne $Text.Length + 1) { $States = @(Get-GuiSmokeQuoteStates -Text $Text) }
    for ($k = 0; $k -lt $Text.Length; $k++) {
        $code = [int]$Text[$k]
        if ($States[$k] -ne 0 -or [char]::IsWhiteSpace($Text[$k]) -or $code -eq 34 -or $code -eq 39) { continue }
        if ($k -gt 0 -and -not [char]::IsWhiteSpace($Text[$k - 1])) { continue }
        $end = $k
        while ($end -lt $Text.Length) {
            $c = [int]$Text[$end]
            if ([char]::IsWhiteSpace($Text[$end]) -or $c -eq 61 -or $c -eq 58 -or $c -eq 34 -or $c -eq 39) { break }
            $end++
        }
        [pscustomobject]@{ start = $k; key = $Text.Substring($k, $end - $k) }
    }
}

function Test-GuiSmokePathMention {
    <#
    .SYNOPSIS
    DVE-LOOK-ASSIST-OFF-RUNLOG-EVIDENCE-1 r3 (adversary pass 6 A1, its input: `(C:/build/look_assist_enabled-build/MainWindow.cpp:10716)`): is the
    mention of a key at -At (-Length chars) in -Text PATH TEXT? True when a '/' or '\' sits earlier in its whitespace-delimited token or right after
    it, and what follows it is none of '=' (a value: Convert-PlaybackLogLineToObject reads `[A-Za-z0-9_]+=` anywhere), U+001A (a masked '='), ')' or
    the end of the text. So a mention any reader can take a value from is never path text. Same rule as Remove-DvKeyPathSegments (DualVenueRunner.psm1).
    #>
    # r5 (hub ruling on adversary pass 11 A1 on a75d5144): r3/r4 also read a WHOLE WORD of a path with spaces as path text, inside a location span
    # that three rules (last ' (', first ' (' after '=', balanced parens) each failed to bound. That clause is DROPPED, here, in
    # Remove-DvKeyPathSegments (DualVenueRunner.psm1) and in the test's Python reference: only the path TOKEN below is path text, so any other mention
    # counts. The trade: a benign `(C:/build/my look_assist_enabled files/...)` location now refuses OFF (completeness, never a forgery).
    param([string]$Text, [int]$At, [int]$Length)
    $end = $At + $Length
    if ($end -ge $Text.Length) { return $false }
    $next = [int]$Text[$end]
    if ($next -eq 61 -or $next -eq 26 -or $next -eq 41) { return $false }
    if ($next -eq 47 -or $next -eq 92) { return $true }
    for ($k = $At - 1; $k -ge 0 -and -not [char]::IsWhiteSpace($Text[$k]); $k--) {
        if ([int]$Text[$k] -eq 47 -or [int]$Text[$k] -eq 92) { return $true }
    }
    return $false
}

function Test-GuiSmokeLookPrefix {
    <#
    .SYNOPSIS
    DVE-LOOK-ASSIST-OFF-RUNLOG-EVIDENCE-1 r3 (adversary pass 6 A1): is -Prefix a spelling of `look`? After NFKC (U+212A KELVIN SIGN folds to K) and
    dropping format and combining characters (a zero-width space, a combining accent), it is exactly four chars and each one is the ASCII letter of
    `look` at its place (any case) or a non-ASCII char (a homoglyph such as Cyrillic o). cafe with e-acute, my, a/look are not.
    #>
    param([AllowEmptyString()][string]$Prefix)
    $kept = [System.Text.StringBuilder]::new()
    foreach ($ch in $Prefix.Normalize([Text.NormalizationForm]::FormKC).ToCharArray()) {
        $cat = [Globalization.CharUnicodeInfo]::GetUnicodeCategory($ch)
        if ($cat -ne [Globalization.UnicodeCategory]::Format -and $cat -ne [Globalization.UnicodeCategory]::NonSpacingMark -and
            $cat -ne [Globalization.UnicodeCategory]::SpacingCombiningMark -and $cat -ne [Globalization.UnicodeCategory]::EnclosingMark) { [void]$kept.Append($ch) }
    }
    $q = $kept.ToString()
    if ($q.Length -ne 4) { return $false }
    for ($j = 0; $j -lt 4; $j++) {
        if ([int]$q[$j] -le 127 -and -not [string]::Equals([string]$q[$j], 'look'.Substring($j, 1), [StringComparison]::OrdinalIgnoreCase)) { return $false }
    }
    return $true
}

function Test-GuiSmokeLookAssistOff {
    <#
    .SYNOPSIS
    DVE-LOOK-ASSIST-OFF-RUNLOG-EVIDENCE-1 r1b (adversary A1): the -DisableLookAssist gate of run-release-gui-smoke.ps1 as a pure function of
    the app's LAST gui_smoke.visual_state line, so the class test feeds it lying records. Off is shown only when look_assist_enabled is named
    exactly ONCE in the line (any case: Convert-PlaybackLogLineToObject keeps the LAST of two keys in a case-insensitive table, so
    "look_assist_enabled=1 look_assist_enabled=0" read as off), its text is exactly "0" (as Get-DvLookAssistEvidence reads it; "00", "-0",
    "0.0" are not the app's spelling), and the runner's parser reads that key as the integer 0. An absent field ([int] of it read 0), a 1 or
    any other value is not off. r6: the one mention must also be the record's first field, where the app writes it. Returns
    [pscustomobject]@{ off; reason }.
    #>
    # r1b pass 2 (A1 tr-TR, A2 quoted span, A3 a mention without "="): every count and comparison is ORDINAL (no culture, no regex IgnoreCase),
    # any mention counts whatever follows it (=, :, " =", nothing), and the one mention must be a bare field: preceded by whitespace or the line
    # start, outside any quoted span ("..." or '...') of the text before it.
    # r2 (pass 3 A1): the quoted-span test is ONE left-to-right scan (Get-GuiSmokeQuoteStates), not two independent parity counts, which both read
    # even for diagnostic="'"' look_assist_enabled=0 end'. r2 (pass 3 A2): the bare 'assist_enabled' needle also counted a source path such as
    # (C:/build/assist_enabled/MainWindow.cpp:10716); now a second mention is the whole name look_assist_enabled (any case, quoted or not) or a
    # FIELD-SHAPED key outside every quoted span whose key part ends in assist_enabled (which keeps a U+212A Kelvin homoglyph key refused).
    param([AllowNull()][AllowEmptyString()][string]$Line)
    if ([string]::IsNullOrEmpty($Line)) { return [pscustomobject]@{ off = $false; reason = 'no gui_smoke.visual_state line' } }
    # r5 pass 13 A2 (its input: `interaction_trace event=other diagnostic=gui_smoke.visual_state look_assist_enabled=0 (C:/b/MainWindow.cpp:1)`,
    # which the runner's substring selector picks after a real record): the line counts only when its record STARTS with the visual_state event,
    # after at most three log-prefix bracket groups ($script:DvRecordStart in DualVenueRunner.psm1), any case, culture-free
    $head = [regex]::Match($Line, '^(?:\[[^\]]*\] ){0,3}interaction_trace event=gui_smoke\.visual_state(\s|$)',
        [System.Text.RegularExpressions.RegexOptions]'IgnoreCase, CultureInvariant')
    if (-not $head.Success) {
        return [pscustomobject]@{ off = $false; reason = 'the line is no gui_smoke.visual_state record (it does not start interaction_trace event=gui_smoke.visual_state)' }
    }
    $oic = [StringComparison]::OrdinalIgnoreCase
    # r2 pass 4 A1 (its input: `... look_assist_flavor=none (C:/build/look_assist_enabled/MainWindow.cpp:10716)`): a PATH-SEGMENT mention -- preceded
    # by '/' or '\' AND followed by '/', '\' or '.' -- can hold no value for any reader (no '=', ':', space or end follows it), so it is not counted
    # r3 pass 6 A1 (its input: `(C:/build/look_assist_enabled-build/MainWindow.cpp:10716)`): the rule is the token, not the two neighbours
    # (Test-GuiSmokePathMention): a '/' or '\' earlier in the mention's token or right after it makes it path text, unless '=', ')' or the end follows it
    # r7b (sol B1 on 1a818f59, its input: `... look_assist_enabled=0 (C:/build/xlook_assist_enabled=1/MainWindow.cpp:10716)`): the key inside a longer
    # name is another name. A mention is the WHOLE name, with no ASCII letter, digit or underscore before or after it: the boundary of
    # Get-DvLookKeyTokens (DualVenueRunner.psm1) and the key charset of Convert-PlaybackLogLineToObject, so no key the parser reads is skipped
    # r7b pass 17 A2 (its input: `... look_assist_enabled=0 (C:/my' dir loo<U+212A>_assist_enabled=1 x/MainWindow.cpp:10716)`): the ordinal search missed a
    # Kelvin spelling and the field-key scan below skips quoted text, so this is the venue reader's own pattern and options ($script:DvCi)
    $mentions = [System.Collections.Generic.List[int]]::new()
    foreach ($m in [regex]::Matches($Line, '(?<!(?-i:[A-Za-z0-9_]))look_assist_enabled(?!(?-i:[A-Za-z0-9_]))',
        [System.Text.RegularExpressions.RegexOptions]'IgnoreCase, CultureInvariant')) {
        if (-not (Test-GuiSmokePathMention -Text $Line -At $m.Index -Length $m.Length)) { $mentions.Add($m.Index) }
    }
    $lookCount = $mentions.Count
    $states = [int[]]@(Get-GuiSmokeQuoteStates -Text $Line)
    # r2 pass 5 A1 (its input: `... (C:/build/my assist_enabled files/MainWindow.cpp:10716)`): a field key counts only when it ends in
    # _assist_enabled and its prefix is a spelling of `look`; a bare path word assist_enabled or my_assist_enabled is no look_assist_enabled key.
    # r3 pass 6 A1 (its input: `(C:/build/my caf<U+00E9>_assist_enabled files/...)`): "carries a non-ASCII char" also took cafe with e-acute; the
    # prefix must now BE look letter for letter (Test-GuiSmokeLookPrefix), a non-ASCII char standing for any one letter
    $fieldKeys = @(Get-GuiSmokeUnquotedFieldKeys -Text $Line -States $states | Where-Object {
        $k = [string]$_.key
        if ($k.Length -le 15 -or -not $k.EndsWith('_assist_enabled', $oic)) { return $false }
        # r3 pass 7 A1: a field-shaped word that is path text (Test-GuiSmokePathMention) is no key either
        (Test-GuiSmokeLookPrefix -Prefix $k.Substring(0, $k.Length - 15)) -and -not (Test-GuiSmokePathMention -Text $Line -At ([int]$_.start) -Length $k.Length)
    })
    if ($lookCount -eq 0 -and $fieldKeys.Count -eq 0) { return [pscustomobject]@{ off = $false; reason = 'look_assist_enabled is absent' } }
    $named = [Math]::Max($lookCount, $fieldKeys.Count)
    if ($named -ne 1) { return [pscustomobject]@{ off = $false; reason = "look_assist_enabled is named $named times" } }
    # r5 (adversary pass 11 A2 on a75d5144, its input: `interaction_trace event=gui_smoke.visual_state look_assist_flavor=none (C:/build/my
    # look_assist_enabled=0 files/MainWindow.cpp:1)`): the gate judged the RAW line, so a key=value in the Qt location supplied the only
    # look_assist_enabled and the parser read it as 0. The record is now judged with its location cut off by the Get-DvLogRecordBody rule
    # (r9: from the line's first ' ('; its unreadable-tail refusal is gone, see r9 below): any counted mention or look-spelled field key in the cut text refuses OFF (INV-1, as
    # the DVE arm's discarded-text rule); the parser reads the BODY only. A line whose only gui_smoke.visual_state marker sits in the cut text (the
    # runner selects the line by a substring match) is no visual_state record.
    # r5 pass 12 A1 (its input: `... diagnostic=' (C:/build/' look_assist_enabled=0 /MainWindow.cpp:1)`): a body quote closed inside the path hid
    # the location opener, so the raw line was parsed. The quote state is the writer's to forge, so the refusal and the parse both stop at the
    # EARLIEST ' (' of the line, quoted or not ($first): a mention or key at or after it refuses, and the parser reads only the text before it.
    # r5 pass 12 A2 (its input: `other_record look_assist_enabled=0 (C:/GUI_SMOKE.VISUAL_STATE/x.cpp:1)`): a marker only in the location; refused by
    # the record-start rule at the top (pass 13 A2), which needs the visual_state event at the record start, before any ' ('
    # r9 (adversary pass 19 A1 + A2 on f977473e, inputs: `... look_assist_enabled=0 ... reject_reason=transform (upside down) enabled
    # look_assist_flavor=none` with no Qt suffix, and the old writer's `... look_assist_flavor=none (C:/build 1441/MainWindow.cpp:%2)`): an unquoted ' (' whose
    # tail is no `:<digits>)` no longer refuses on its own. That rule (Get-GuiSmokeLocationCut, now gone) guarded nothing the counts above miss: they run
    # over the WHOLE line, so a tail can hide a second value only by naming the key, which counts; and the parser reads only the text before the first
    # ' ('. It refused honest records (A1), and the old writer's `:%2)` ending, which the venue reader reads (A2)
    $first = $Line.IndexOf(' (', [StringComparison]::Ordinal)
    $body = $Line
    if ($first -ge 0) {
        if (@($mentions | Where-Object { $_ -ge $first }).Count -gt 0 -or @($fieldKeys | Where-Object { [int]$_.start -ge $first }).Count -gt 0) {
            return [pscustomobject]@{ off = $false; reason = "the line names look_assist_enabled in the text cut at its location (at or after its first ' (', quoted or not), so whether Look Assist was off is unreadable" }
        }
        $body = $Line.Substring(0, $first)
    }
    if ($lookCount -eq 0) { return [pscustomobject]@{ off = $false; reason = "the key is spelled $($fieldKeys[0].key), not look_assist_enabled" } }
    $i = $mentions[0]
    $key = $Line.Substring($i, 19)
    if (-not [string]::Equals($key, 'look_assist_enabled', [StringComparison]::Ordinal)) {
        return [pscustomobject]@{ off = $false; reason = "the key is spelled $key, not look_assist_enabled" }
    }
    if ($i -gt 0 -and -not [char]::IsWhiteSpace($Line[$i - 1])) { return [pscustomobject]@{ off = $false; reason = "look_assist_enabled is not a field (preceded by '$($Line[$i - 1])')" } }
    if ($states[$i] -ne 0) {
        return [pscustomobject]@{ off = $false; reason = 'look_assist_enabled sits inside a quoted span, so it is no field of the record' }
    }
    # r6 (adversary pass 14 A1 on 4864181c, its input: `[INFO look_assist_enabled=0 ] interaction_trace event=gui_smoke.visual_state
    # look_assist_flavor=none`): log-prefix text supplied the only look_assist_enabled. The app writes it as the record's FIRST field
    # (MainWindow.cpp gui_smoke.visual_state, %1; every build that writes the record), so it is taken only from there: directly after the
    # record-start match. Nothing before it (the prefix) or after it (quoted text, a location) can supply it
    if ($i -ne $head.Length) {
        return [pscustomobject]@{ off = $false; reason = "look_assist_enabled is not the record's first field (where the app writes it)" }
    }
    $rest = $Line.Substring($i + 19)
    if (-not $rest.StartsWith('=', [StringComparison]::Ordinal)) { return [pscustomobject]@{ off = $false; reason = 'look_assist_enabled is not written as key=value' } }
    $text = [regex]::Match($rest.Substring(1), '^\S*').Value
    if (-not [string]::Equals($text, '0', [StringComparison]::Ordinal)) { return [pscustomobject]@{ off = $false; reason = "look_assist_enabled=$text" } }
    $parsed = (Convert-PlaybackLogLineToObject $body.Substring($head.Length)).PSObject.Properties['look_assist_enabled']
    if ($null -eq $parsed -or -not (($parsed.Value -is [long]) -and $parsed.Value -eq 0L)) {
        return [pscustomobject]@{ off = $false; reason = 'the parser does not read look_assist_enabled as the integer 0' }
    }
    return [pscustomobject]@{ off = $true; reason = '' }
}

# ---------------------------------------------------------------------------------------------------
# PLAYBACK-CLIP-LENGTH-ENFORCE-4 round 2 -- "a receipt counts only if it was written by THIS invocation of the app, for
# THIS run" (sol r1 BLOCKER: the profile launcher read -Output and judged a PREVIOUS run's valid receipt when the app exited
# 0 without playing, e.g. --exercise-play-action --help). Three layers, each sufficient alone against the stale-receipt repro:
#   1. SET ASIDE: any pre-existing receipt / output is renamed (STALE-<utc>-<name>, never destroyed) BEFORE the launch, so
#      what a reader finds afterwards is something this run wrote, or nothing;
#   2. NONCE: the launcher generates a per-run nonce, hands it to the app (MLVAPP_RUN_NONCE), and the app echoes it on every
#      receipt it writes; a missing, mismatched or unbound nonce is INVALID (RECEIPT_NOT_THIS_RUN, exit 43);
#   3. FRESHNESS: a receipt FILE last written before the launch is INVALID.
# On any INVALID the rejected receipt is renamed <name>.INVALID<ext> (a JSON one is also stamped "invalid": true), so an offline
# reader cannot mistake it for evidence. ASCII only.
# ---------------------------------------------------------------------------------------------------

$script:GuiSmokeRunNonceEnvironmentName = 'MLVAPP_RUN_NONCE'
$script:GuiSmokeReceiptClockSlackSeconds = 2   # file-system timestamp granularity
# Profile options whose Play is a Look Assist warm-up: it only happens in Auto playback quality mode (fable H1).
$script:PlaybackProfileSettleOptions = @('exercise-look-assist-settle', 'exercise-look-assist-toggle')

function New-GuiSmokeRunNonce {
    # 'n' + a GUID: always a STRING token (Convert-PlaybackLogLineToObject turns an all-digit token into a number), letters
    # and digits only (the app's sanitizeRunNonce accepts 8..64 of them and writes anything else as `none`).
    return 'n' + [Guid]::NewGuid().ToString('N')
}

function Get-GuiSmokeRunNonceFailure {
    <#
    .SYNOPSIS
    $null when -Summary carries the nonce THIS launch generated; otherwise the RECEIPT_NOT_THIS_RUN failure text. A launcher
    that bound no nonce (-ExpectedRunNonce empty) can show no receipt to be its own, so it fails too. A null summary is
    reported by the oracle's own no-receipt failure.
    #>
    param([AllowNull()]$Summary, [AllowNull()][string]$ExpectedRunNonce = '')
    if ($null -eq $Summary) { return $null }
    if ([string]::IsNullOrWhiteSpace($ExpectedRunNonce)) {
        return "RECEIPT_NOT_THIS_RUN: the launcher bound no run nonce to this run, so no receipt can be shown to be this run's."
    }
    $receiptNonce = if ($Summary.PSObject.Properties['run_nonce']) { $Summary.run_nonce } else { $null }
    if ([string]::IsNullOrWhiteSpace([string]$receiptNonce)) {
        return "RECEIPT_NOT_THIS_RUN: the receipt carries no run_nonce (a build that predates the run nonce, or an app that was not handed one); it cannot be shown to be this run's."
    }
    if ([string]$receiptNonce -cne $ExpectedRunNonce) {
        return "RECEIPT_NOT_THIS_RUN: the receipt's run_nonce ($receiptNonce) is not the nonce this launch handed the app; an earlier run (or another process) wrote it."
    }
    return $null
}

function Get-GuiSmokeReceiptStaleFailure {
    # A receipt FILE last written before the launch is not this run's. $null when it is fresh (or absent: no receipt is
    # reported by the oracle itself).
    param([Parameter(Mandatory = $true)][string]$Path, [AllowNull()][object]$LaunchedUtc = $null)
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
    if ($null -eq $LaunchedUtc) {
        return "RECEIPT_NOT_THIS_RUN: the launcher recorded no launch time, so the receipt file's age cannot be judged."
    }
    $written = (Get-Item -LiteralPath $Path).LastWriteTimeUtc
    if ($written -lt ([datetime]$LaunchedUtc).AddSeconds(-$script:GuiSmokeReceiptClockSlackSeconds)) {
        return "RECEIPT_NOT_THIS_RUN: the receipt file was last written $($written.ToString('o')), before this launch ($(([datetime]$LaunchedUtc).ToString('o')))."
    }
    return $null
}

function Move-GuiSmokeStaleReceiptAside {
    <#
    .SYNOPSIS
    Layer 1: renames a PRE-EXISTING receipt / output to STALE-<utc>-<name> in the same directory before the launch (never
    deletes it: it may be somebody's evidence). Returns [pscustomobject]@{ ok; moved; asidePath; message }; ok=$false means
    the stale file could not be moved and the launcher must not run.
    #>
    param([Parameter(Mandatory = $true)][string]$Path)
    $none = { param($okValue, $text) [pscustomobject]@{ ok = $okValue; moved = $false; asidePath = $null; message = $text } }
    if (-not (Test-Path -LiteralPath $Path)) { return (& $none $true 'OK') }
    if (Test-Path -LiteralPath $Path -PathType Container) {
        return (& $none $false 'RECEIPT_NOT_THIS_RUN: the receipt path is a directory, not a file this run can own.')
    }
    try {
        $directory = Split-Path -Parent $Path
        $stamp = [DateTime]::UtcNow.ToString('yyyyMMddTHHmmssfff') + '-' + [Guid]::NewGuid().ToString('N').Substring(0, 6)
        $aside = Join-Path $directory ("STALE-$stamp-" + (Split-Path -Leaf $Path))
        Move-Item -LiteralPath $Path -Destination $aside -ErrorAction Stop
        return [pscustomobject]@{ ok = $true; moved = $true; asidePath = $aside; message = 'OK' }
    } catch {
        return (& $none $false 'RECEIPT_NOT_THIS_RUN: a receipt from an earlier run exists at the output path and could not be set aside, so nothing this run writes could be told from it.')
    }
}

function Set-GuiSmokeReceiptInvalid {
    <#
    .SYNOPSIS
    Quarantine of a rejected receipt (fable H2): renames <dir>\<name><ext> to <name>.INVALID<ext> (numbered when that exists;
    nothing is overwritten) and, for a JSON receipt, stamps "invalid": true and "invalid_reasons". Returns the new path, or
    $null when there was nothing to rename or the rename failed. Never throws: the caller is about to exit 43 anyway.
    #>
    param([Parameter(Mandatory = $true)][string]$Path, [string[]]$Failures = @())
    try {
        if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
        $directory = Split-Path -Parent $Path
        $stem = [IO.Path]::GetFileNameWithoutExtension($Path)
        $extension = [IO.Path]::GetExtension($Path)
        $target = Join-Path $directory ("$stem.INVALID$extension")
        $counter = 1
        while (Test-Path -LiteralPath $target) { $target = Join-Path $directory ("$stem.INVALID.$counter$extension"); $counter++ }
        Move-Item -LiteralPath $Path -Destination $target -ErrorAction Stop
        if ($extension -ieq '.json') {
            try {
                $document = Get-Content -LiteralPath $target -Raw | ConvertFrom-Json
                $document | Add-Member -NotePropertyName invalid -NotePropertyValue $true -Force
                $document | Add-Member -NotePropertyName invalid_reasons -NotePropertyValue @($Failures | ForEach-Object { [string]$_ }) -Force
                [IO.File]::WriteAllText($target, ($document | ConvertTo-Json -Depth 64), (New-Object System.Text.UTF8Encoding($false)))
            } catch { }   # the rename alone already keeps a reader from trusting it
        }
        return $target
    } catch { return $null }
}

function Write-GuiSmokeInvalidMarker {
    # <Directory>\INVALID.json: the run that produced everything in this directory is INVALID evidence, and why. Best effort.
    param([Parameter(Mandatory = $true)][string]$Directory, [string[]]$Failures = @())
    try {
        $document = [ordered]@{ invalid = $true; utc = [DateTime]::UtcNow.ToString('o'); reasons = @($Failures | ForEach-Object { [string]$_ }) }
        [IO.File]::WriteAllText((Join-Path $Directory 'INVALID.json'), ($document | ConvertTo-Json -Depth 4), (New-Object System.Text.UTF8Encoding($false)))
    } catch { }
}

function Test-GuiSmokeProfileModeAdmitsPlay {
    <#
    .SYNOPSIS
    fable H1: the Look Assist settle / toggle options only Play (their warm-up) in AUTO playback quality mode. In any other mode
    the app admits no Play and writes programmatic_play_admitted=0, so the run could only end in exit 43 AFTER the whole run.
    Refused UP FRONT instead, typed and path-free (PASS_THROUGH_REFUSED, exit 44). -QualityMode is the effective mode (the
    wrapper's -QualityMode, overridden by a later MLVAPP_PLAYBACK_QUALITY_MODE=<mode> in -ExtraEnvironment).
    #>
    param([string[]]$Arguments = @(), [string]$QualityMode = '', [string[]]$ExtraEnvironment = @())
    $effective = $QualityMode
    foreach ($entry in @($ExtraEnvironment)) {
        foreach ($pair in ([string]$entry -split ',')) {
            if ($pair.Trim() -match '^(?i)MLVAPP_PLAYBACK_QUALITY_MODE\s*=(?<mode>.*)$') { $effective = $Matches['mode'] }
        }
    }
    $result = [pscustomobject]@{ verdict = 'OK'; option = ''; message = 'OK' }
    foreach ($name in (Get-GuiSmokePassThroughOptionNames -Arguments $Arguments)) {
        if ($script:PlaybackProfileSettleOptions -contains $name -and ([string]$effective).Trim() -ine 'auto') {
            $result.verdict = 'PASS_THROUGH_REFUSED'
            $result.option = $name
            $result.message = "PASS_THROUGH_REFUSED (option=$name reason=needs_auto_quality_mode_to_admit_a_play)"
            return $result
        }
    }
    return $result
}

function Get-GuiSmokeConformPaceProof {
    <#
    .SYNOPSIS
    HFR-CONFORM-AWARE-RECEIPT-ORACLES-1. Did the run PROVE it was conformed? PLAYBACK-HFR-CONFORM-DEFAULT-1 plays a clip above 30 fps
    as slow motion at the conform target, so the engine's pace_fps is the conform rate, not the clip's native fps, and the native-pace
    rule of the source-frame oracle would reject every conformed run. The pace rule is relaxed ONLY on proof; proof is a PRESENT
    `playback_smoke.conform` line for the MEASURED session (-SummarySession) with conform_active=1, clip_fps EQUAL to native_fps at print
    precision (r8), playback_fps > 0 and within 0.5 % of pace_fps, playback_fps not above clip_fps (conform never speeds a clip up), playback_fps
    below clip_fps by more than the reduction margin (r7), and pace_fps below native_fps by more than the same margin (r8: native engine pace is
    never a conform, however the clip / playback tolerances stack).
    Absent, malformed, inactive, another session's, or inconsistent -> proven=$false and `reason` says why (absence never helps).
    The 20 s floor is NOT touched here. Same decision as Get-AttrCudaConformAwareSourceFramesVerdict (AttrCudaArtifacts.psm1) and
    Get-DvConformPaceProof (DualVenueRunner.psm1); a parity test executes all three on one table, and another pins their two named margins equal.
    Returns [pscustomobject]@{ proven; reason; present; session; clipFps; playbackFps }.
    #>
    param([AllowNull()][AllowEmptyString()][string]$ConformLine, [AllowNull()][string]$SummarySession, $NativeFps, $PaceFps)
    # MERGE-MASTER r8 (sol r7 B1, key3 CONFORM-PROOF-CLIP-NATIVE-EXACT-1): the conform proof's two named margins, mirrored verbatim in
    # Get-DvConformPaceProof and Get-AttrCudaConformAwareSourceFramesVerdict (ConformAwareReceiptOracleTests pins the three equal).
    $conformReductionMargin = 0.005   # a conform lowers playback_fps below clip_fps AND the engine pace below native_fps by more than this fraction
    $conformPrintTolerance = 0.0005   # clip_fps and native_fps print one value to 3 decimals, so they agree within half a print unit
    $out = [pscustomobject]@{ proven = $false; reason = ''; present = $false; session = $null; clipFps = $null; playbackFps = $null }
    if ([string]::IsNullOrWhiteSpace($ConformLine)) { $out.reason = 'no playback_smoke.conform line for the run'; return $out }
    $out.present = $true
    $inv = [System.Globalization.CultureInfo]::InvariantCulture
    $f = @{}
    foreach ($m in [regex]::Matches($ConformLine, '(?<k>[A-Za-z0-9_]+)=(?<v>\S+)')) { $f[$m.Groups['k'].Value] = $m.Groups['v'].Value }
    $num = { param($name) $d = 0.0; if ($f.ContainsKey($name) -and [double]::TryParse([string]$f[$name], [System.Globalization.NumberStyles]::Float, $inv, [ref]$d)) { $d } else { $null } }
    $absent = @('session', 'clip_fps', 'playback_fps', 'conform_active' | Where-Object { $null -eq (& $num $_) })
    if ($ConformLine -notmatch 'playback_smoke\.conform\s' -or $absent.Count -gt 0) {
        $out.reason = "the playback_smoke.conform line is malformed (absent or unreadable: $($absent -join ' / '))"
        return $out
    }
    $out.session = [string]$f['session']
    $clip = [double](& $num 'clip_fps'); $play = [double](& $num 'playback_fps'); $active = [double](& $num 'conform_active')
    $out.clipFps = $clip; $out.playbackFps = $play
    $native = $null; $pace = $null
    if ($null -ne $NativeFps) { $native = [double]$NativeFps }
    if ($null -ne $PaceFps) { $pace = [double]$PaceFps }
    # MERGE-MASTER r4 (Grok G1 / adversary A3): NaN / Infinity parse as doubles and fail every ordered comparison, so the rate checks below
    # reject them first -- the same guard Get-DvConformPaceProof carries (the parity contract). IsNaN / IsInfinity: Windows PowerShell 5.1 has no IsFinite.
    $nonFinite = { param($v) [double]::IsNaN([double]$v) -or [double]::IsInfinity([double]$v) }
    if ([string]::IsNullOrWhiteSpace($SummarySession) -or $out.session -cne [string]$SummarySession) {
        $out.reason = "the playback_smoke.conform line is for session $($out.session), not the measured session $SummarySession"
    } elseif ($active -ne 1) {
        $out.reason = "conform_active=$($f['conform_active']); the run was not conformed"
    } elseif ($null -eq $native -or (& $nonFinite $native) -or (& $nonFinite $clip) -or $native -le 0 -or $clip -le 0 -or [Math]::Abs($clip - $native) -gt $conformPrintTolerance) {
        $out.reason = "conform clip_fps=$clip does not match native_fps=$native"
    } elseif ($null -eq $pace -or (& $nonFinite $pace) -or (& $nonFinite $play) -or $pace -le 0 -or $play -le 0 -or [Math]::Abs($play - $pace) -gt (0.005 * $pace)) {
        $out.reason = "conform playback_fps=$play does not match pace_fps=$pace"
    } elseif ($play -gt ($clip * 1.005)) {
        $out.reason = "conform playback_fps=$play is above clip_fps=$clip; conform never speeds a clip up"
    } elseif ($play -ge ($clip * (1 - $conformReductionMargin))) {
        # MERGE-MASTER r7 (sol r6 B1, Dot ask 6545453593): an active conform at the clip rate is native-rate playback; the parity contract with Get-DvConformPaceProof.
        $out.reason = "conform active but playback_fps=$play is within $($conformReductionMargin * 100) % of clip_fps=${clip}: indistinguishable from native pace, so no conform is proven"
    } elseif ($pace -ge ($native * (1 - $conformReductionMargin))) {
        # MERGE-MASTER r8 (sol r7 B1): stacked clip / playback tolerances never let native engine pace prove a conform; the parity contract with Get-DvConformPaceProof.
        $out.reason = "conform active but pace_fps=$pace is within $($conformReductionMargin * 100) % of native_fps=${native}: the engine ran at native pace, so no conform is proven"
    } else {
        $out.proven = $true
    }
    return $out
}

function Get-GuiSmokeSourceFramesVerdict {
    # GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 r7 (sol r1 B3): the typed-refusal safety net around the decision below. The counters are
    # bounds-checked inside it; anything else a cast or an operator throws (a text where a rate belongs) is still a typed
    # INVALID_SOURCE_FRAMES verdict, so the runner's $ErrorActionPreference = 'Stop' can never lose the verdict and exit 43.
    param([AllowNull()]$Summary, [AllowNull()][string]$ExpectedRunNonce = '', [AllowNull()][AllowEmptyString()][string]$ConformLine = '')
    try {
        return Get-GuiSmokeSourceFramesVerdictCore -Summary $Summary -ExpectedRunNonce $ExpectedRunNonce -ConformLine $ConformLine
    } catch {
        return [pscustomobject]@{
            invalid = $true
            failures = @("INVALID_SOURCE_FRAMES: the playback_smoke.summary could not be judged ($($_.Exception.GetType().Name): $($_.Exception.Message)); a receipt the oracle cannot read is never playback evidence.")
            sourceAdvanced = $null; requiredSourceFrames = $null
            paceRule = 'native'; conformPlaybackFps = $null; conformClipFps = $null
        }
    }
}

function Get-GuiSmokeSourceFramesVerdictCore {
    <#
    .SYNOPSIS
    PLAYBACK-CLIP-LENGTH-ENFORCE-3 RECEIPT ORACLE. "20 s of real footage" is a SOURCE-FRAME quantity: the app
    counts the distinct source frames its engine advanced (source_advanced) and the frames the admitted Play had
    to consume (required_source_frames = ceil(window x NATIVE fps)) on playback_smoke.summary. A receipt is
    INVALID_SOURCE_FRAMES -- never a PASS -- when the counter is absent (a build that cannot prove it), the
    requirement is unknown, source_advanced is under it, the run was paced by a persisted fps override, or the
    engine's pace differs from the clip's native fps. ENFORCE-4: EVERY field it judges must be PRESENT -- an absent
    native_fps / pace_fps / fps_override is INVALID (RECEIPT_FIELD_ABSENT), not "no override" / "pace unchecked".
    ENFORCE-4 r2: the receipt must also be THIS run's (-ExpectedRunNonce, RECEIPT_NOT_THIS_RUN), and a PRESENT pace_fps <= 0 is
    INVALID (the engine's pace is unknown, so wall clock cannot be tied to footage).
    HFR-CONFORM-AWARE-RECEIPT-ORACLES-1: -ConformLine is the run's `playback_smoke.conform` line. Only a PROVEN conform
    (Get-GuiSmokeConformPaceProof) changes the pace rule -- pace_fps is then compared to the conform playback_fps instead of native_fps;
    the 20 s floor (source_advanced >= required_source_frames >= ceil(20 s x native_fps)) is never relaxed. paceRule says which judged.
    Returns [pscustomobject]@{ invalid; failures; sourceAdvanced; requiredSourceFrames; paceRule; conformPlaybackFps; conformClipFps }.
    #>
    param([AllowNull()]$Summary, [AllowNull()][string]$ExpectedRunNonce = '', [AllowNull()][AllowEmptyString()][string]$ConformLine = '')
    $paceRule = 'native'
    $conformProof = [pscustomobject]@{ proven = $false; reason = ''; present = $false; session = $null; clipFps = $null; playbackFps = $null }
    $failures = @()
    $nonceFailure = Get-GuiSmokeRunNonceFailure -Summary $Summary -ExpectedRunNonce $ExpectedRunNonce
    if ($null -ne $nonceFailure) { $failures += $nonceFailure }
    $prop = { param($name) if ($null -ne $Summary -and $Summary.PSObject.Properties[$name]) { $Summary.$name } else { $null } }
    $advanced = & $prop 'source_advanced'
    $required = & $prop 'required_source_frames'
    $nativeFps = & $prop 'native_fps'
    $paceFps = & $prop 'pace_fps'
    $fpsOverride = & $prop 'fps_override'
    # GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 r7 (sol r1 B3): the counters are read EXACTLY before any narrowing cast sees them. A
    # value that is not an integer in range is a typed refusal below, never a cast that throws (the runner runs under
    # $ErrorActionPreference = 'Stop', where a throw loses this verdict and exit 43).
    $advancedRead = Get-GuiSmokeExactCounter -Value $advanced
    $requiredRead = Get-GuiSmokeExactCounter -Value $required
    $overrideRead = Get-GuiSmokeExactCounter -Value $fpsOverride -Min ([int64][int]::MinValue) -Max ([int64][int]::MaxValue)
    # r10 (adversary A2): the decision below compares the values the exact read produced, not a cast of the original text -- a
    # decimal text such as "9007199254741040.0" would otherwise pass through a double and round.
    if ($advancedRead.present -and $advancedRead.ok) { $advanced = $advancedRead.value }
    if ($requiredRead.present -and $requiredRead.ok) { $required = $requiredRead.value }
    # HFR-10S-1: the floor is the clip's own, Get-GuiSmokeMinPlaySeconds of native_fps (10 s at >= 50 fps, else 20 s).
    $floorSeconds = Get-GuiSmokeMinPlaySeconds -NativeFps $nativeFps
    if ($null -eq $Summary) {
        $failures += "INVALID_SOURCE_FRAMES: the run produced no playback_smoke.summary, so no source frames can be proven."
    } elseif ($null -eq $advanced -or $null -eq $required) {
        $missingCount = @(Get-GuiSmokeAbsentReceiptFields -Summary $Summary -Names @('source_advanced', 'required_source_frames'))
        $failures += "INVALID_SOURCE_FRAMES: RECEIPT_FIELD_ABSENT: playback_smoke.summary carries no $($missingCount -join ' / ') (a build that predates PLAYBACK-CLIP-LENGTH-ENFORCE-3 writes neither); the footage played cannot be proven."
    } elseif (-not $advancedRead.ok -or -not $requiredRead.ok) {
        $failures += "INVALID_SOURCE_FRAMES: source_advanced=$advanced required_source_frames=$required is not an exact integer within the signed 64-bit range ($($advancedRead.reason) / $($requiredRead.reason)); the footage played cannot be proven."
    } elseif ([int64]$required -le 0) {
        $failures += "INVALID_SOURCE_FRAMES: required_source_frames=$required; the admitted window is unknown."
    } elseif ([int64]$advanced -lt [int64]$required) {
        $failures += "INVALID_SOURCE_FRAMES: the engine advanced source_advanced=$advanced distinct source frames but the Play had to consume required_source_frames=$required; under $floorSeconds s of real footage is never playback evidence."
    }
    # ENFORCE-4: the oracle re-derives the floor itself and does not trust the app's own requirement. A receipt
    # whose required_source_frames is under ceil(floor x native fps) (the 0.02 absorbs the fps printed to 3 decimals) was
    # admitted for less than the floor of footage, and a native_fps of 0 cannot say what the floor is.
    # MERGE-MASTER r4 (Grok G1): a NaN / Infinity rate fails every ordered comparison, so it is unknown, never a pass (5.1-safe: no IsFinite).
    $nonFinite = { param($v) [double]::IsNaN([double]$v) -or [double]::IsInfinity([double]$v) }
    if ($null -ne $Summary -and $null -ne $nativeFps -and ((& $nonFinite $nativeFps) -or [double]$nativeFps -le 0)) {
        $failures += "INVALID_SOURCE_FRAMES: native_fps=$nativeFps; the clip's native frame rate is unknown, so 20 s of footage cannot be measured."
    } elseif ($null -ne $Summary -and $null -ne $nativeFps -and $null -ne $required -and $requiredRead.ok -and [int64]$required -gt 0 -and
              [Numerics.BigInteger]$requiredRead.value -lt [Numerics.BigInteger][Math]::Min([Math]::Ceiling($floorSeconds * [double]$nativeFps - 0.02), 9223372036854775808.0)) {
        $failures += "INVALID_SOURCE_FRAMES: required_source_frames=$required is under ceil($floorSeconds s x native_fps=$nativeFps); the Play was admitted for less than $floorSeconds s of source footage."
    }
    # ENFORCE-4: the pace and override fields are REQUIRED, not optional extras of a source-frame count.
    $absent = @(Get-GuiSmokeAbsentReceiptFields -Summary $Summary -Names @('native_fps', 'pace_fps', 'fps_override'))
    if ($null -ne $Summary -and $absent.Count -gt 0) {
        $failures += "INVALID_SOURCE_FRAMES: RECEIPT_FIELD_ABSENT: the receipt carries no $($absent -join ' / '); a run whose pace or override cannot be read is not proven to have played the footage at its native fps."
    }
    if ($null -ne $Summary -and $null -ne $fpsOverride -and -not $overrideRead.ok) {
        $failures += "INVALID_SOURCE_FRAMES: fps_override=$fpsOverride is not an exact integer flag ($($overrideRead.reason)); a run whose pace override cannot be read is not proven to have played at the clip's native fps."
    } elseif ($null -ne $Summary -and $null -ne $fpsOverride -and [int]$fpsOverride -ne 0) {
        $failures += "INVALID_SOURCE_FRAMES: the run was paced by a persisted fps override (fps_override=$fpsOverride); evidence is paced at the clip's native fps."
    }
    if ($null -ne $Summary -and $null -ne $paceFps -and ((& $nonFinite $paceFps) -or [double]$paceFps -le 0)) {
        $failures += "INVALID_SOURCE_FRAMES: pace_fps=$paceFps; a present engine pace that is not positive is unknown, so wall clock cannot be tied to the footage played."
    } elseif ($null -ne $Summary -and $null -ne $nativeFps -and $null -ne $paceFps -and -not (& $nonFinite $nativeFps) -and [double]$nativeFps -gt 0) {
        # HFR-CONFORM-AWARE-RECEIPT-ORACLES-1: only a PROVEN conform moves the pace comparison off the native fps.
        $conformProof = Get-GuiSmokeConformPaceProof -ConformLine $ConformLine -SummarySession ([string](& $prop 'session')) -NativeFps $nativeFps -PaceFps $paceFps
        if ($conformProof.proven) {
            $paceRule = 'conform'
            if ([Math]::Abs([double]$paceFps - [double]$conformProof.playbackFps) -gt (0.005 * [double]$conformProof.playbackFps)) {
                $failures += "INVALID_SOURCE_FRAMES: the engine paced at pace_fps=$paceFps but the conformed playback_fps is $($conformProof.playbackFps); 20 s of wall clock is not 20 s of footage."
            }
        } elseif ([Math]::Abs([double]$paceFps - [double]$nativeFps) -gt (0.005 * [double]$nativeFps)) {
            $why = if ($conformProof.present) { " (conform relaxation not applied: $($conformProof.reason))" } else { '' }
            $failures += "INVALID_SOURCE_FRAMES: the engine paced at pace_fps=$paceFps but the clip's native fps is native_fps=$nativeFps; 20 s of wall clock is not 20 s of footage.$why"
        }
    }
    return [pscustomobject]@{
        invalid = ($failures.Count -gt 0); failures = $failures
        sourceAdvanced = $advanced; requiredSourceFrames = $required
        paceRule = $paceRule; conformPlaybackFps = $conformProof.playbackFps; conformClipFps = $conformProof.clipFps
    }
}

function Get-GuiSmokeLoopVerdict {
    <#
    .SYNOPSIS
    The RUNTIME BACKSTOP decision, run on the app's parsed playback_smoke.summary object. Returns
    [pscustomobject]@{ invalid; failures }. invalid is $true when the app's own timeline wrapped
    (wrapped=1, or any wrap_count > 0 -- the count is taken in the engine's actual wrap branches and
    outranks the presented-frame heuristic behind wrapped), or when the app reports a clip shorter than
    max(20 s, window). A launch-only probe never plays, so a wrap or any presented frame there is
    itself a failure. A binary that predates the wrap fields reports $null for each, and since ENFORCE-4 that is
    INVALID (RECEIPT_FIELD_ABSENT), not "no wrap". Two checks that need nothing from the app also apply, from the
    clip's header frame count (-ClipFrames, 0 = unknown): more frames presented than the clip holds, or a
    last presented frame BEFORE the first, can only mean the timeline went round again.
    GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1: -RequireWindowStop (default off; the runner sets it for a measured Play, not for a
    launch-only probe or a lifecycle-stress run) adds PLAY_OVERRAN_WINDOW: source_advanced past required_source_frames by more
    than $script:GuiSmokePlayOverrunToleranceSeconds of source frames at native_fps means the Play ran past its window, so the
    receipt does not measure the window requested. When it fires and the app reports wrapped=0 and wrap_count=0, more frames
    presented than -ClipFrames is a clip-count disagreement, not a loop, and the overrun is the verdict.
    #>
    param(
        [AllowNull()]$Summary,
        [Parameter(Mandatory = $true)][double]$WindowSeconds,
        [bool]$LaunchOnlyProbe = $false,
        [int64]$ClipFrames = 0,
        # ENFORCE-4 r2: the per-run nonce THIS launch handed the app; the receipt must echo it (RECEIPT_NOT_THIS_RUN).
        [AllowNull()][string]$ExpectedRunNonce = '',
        # HFR-CONFORM-AWARE-RECEIPT-ORACLES-1: the run's playback_smoke.conform line, handed on to the source-frame oracle.
        [AllowNull()][AllowEmptyString()][string]$ConformLine = '',
        # GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1: opt in to PLAY_OVERRAN_WINDOW (off: Get-GuiSmokeEvidencePlayVerdict and its launchers).
        [bool]$RequireWindowStop = $false
    )
    $failures = @()
    $paceRule = 'native'; $conformPlaybackFps = $null; $conformClipFps = $null
    $prop = { param($name) if ($null -ne $Summary -and $Summary.PSObject.Properties[$name]) { $Summary.$name } else { $null } }
    # GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 r7 (sol r1 B3): every counter this verdict narrows to [int] / [int64] is read EXACTLY
    # first. One that is not an integer in range is named in $unreadable and read as absent below (so no cast sees it), and the
    # verdict then carries a typed failure for it: under the runner's $ErrorActionPreference = 'Stop' a throwing cast would lose
    # the verdict and exit 43.
    $unreadable = New-Object System.Collections.Generic.List[string]
    $i32Lo = [int64][int]::MinValue; $i32Hi = [int64][int]::MaxValue
    $i64Lo = [int64]::MinValue; $i64Hi = [int64]::MaxValue
    $exactOrNull = { param($name, $value, $lo, $hi)
        $read = Get-GuiSmokeExactCounter -Value $value -Min $lo -Max $hi
        if ($read.ok) { $read.value } else { $unreadable.Add("$name=$value"); $null } }
    $wrapped = & $exactOrNull 'wrapped' (& $prop 'wrapped') $i32Lo $i32Hi
    $wrapCount = & $exactOrNull 'wrap_count' (& $prop 'wrap_count') $i64Lo $i64Hi
    $totalFrames = & $prop 'total_frames'
    $clipSeconds = & $prop 'clip_seconds'
    $clipSecondsNumber = 0.0
    if ($null -ne $clipSeconds) {
        if ([double]::TryParse([string]$clipSeconds, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$clipSecondsNumber)) {
            $clipSeconds = $clipSecondsNumber
        } else { $unreadable.Add("clip_seconds=$clipSeconds"); $clipSeconds = $null }
    }
    $presented = & $exactOrNull 'presented_frames' (& $prop 'presented_frames') $i64Lo $i64Hi
    $firstPresented = & $exactOrNull 'first_presented_frame' (& $prop 'first_presented_frame') $i64Lo $i64Hi
    $lastPresented = & $exactOrNull 'last_presented_frame' (& $prop 'last_presented_frame') $i64Lo $i64Hi
    if ($LaunchOnlyProbe) {
        if (($null -ne $presented -and [int64]$presented -gt 0) -or
            ($null -ne $wrapped -and [int]$wrapped -ne 0) -or
            ($null -ne $wrapCount -and [int64]$wrapCount -gt 0)) {
            $failures += "LAUNCH_ONLY_PROBE_PLAYED: a launch-only probe must present zero playback frames and never wrap (presented_frames=$presented wrapped=$wrapped wrap_count=$wrapCount)."
        }
        if ($unreadable.Count -gt 0) {
            $failures += "LAUNCH_ONLY_PROBE_PLAYED: $($unreadable -join ' ') is not an exact integer within range; a launch-only probe whose counters cannot be read is not proven to have presented nothing."
        }
    } else {
        if ($unreadable.Count -gt 0) {
            $failures += "INVALID_LOOPED: $($unreadable -join ' ') is not an exact integer within range (a count that large is a wrap or a corrupt receipt); a run whose wrap and frame counters cannot be read is never playback evidence."
        }
        # ENFORCE-4: the app's own wrap signal must be PRESENT. A build that predates the wrap fields cannot say it did
        # not wrap; "silent" is not "no wrap". (The header-based checks below remain as a second, independent signal.)
        $absent = @(Get-GuiSmokeAbsentReceiptFields -Summary $Summary -Names @('wrapped', 'wrap_count'))
        if ($absent.Count -gt 0) {
            $failures += "INVALID_LOOPED: RECEIPT_FIELD_ABSENT: the receipt carries no $($absent -join ' / '); a run whose wrapping cannot be read is never playback evidence."
        }
        if (($null -ne $wrapped -and [int]$wrapped -ne 0) -or
            ($null -ne $wrapCount -and [int64]$wrapCount -gt 0)) {
            $failures += "INVALID_LOOPED: the playback timeline wrapped (wrapped=$wrapped wrap_count=$wrapCount total_frames=$totalFrames clip_seconds=$clipSeconds); a looped short clip is never playback evidence."
        }
        # GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1: the measured Play must stop at its window. An absent or unreadable field adds
        # nothing here: the source-frame oracle below already fails it. No [int64] cast, so no counter, however large, can overflow
        # and skip the check (adversary e8eeaee1 A2: a 9e15 counter is an overrun); a value is read as [decimal], exact to 28
        # digits, so the difference stays exact past 2^53 (f408901c A2), and only a value beyond decimal range falls back to a double.
        $overranWindow = $false
        $frameNumber = { param($v) $m = [decimal]0; $d = 0.0
            if ($null -eq $v -or $v -is [bool]) { $null }
            # r8 (adversary A1 sibling): [string] of a double keeps 15 digits, so an integral double below 2^53 is cast, not printed.
            elseif (($v -is [double] -or $v -is [single]) -and -not [double]::IsNaN([double]$v) -and -not [double]::IsInfinity([double]$v) -and
                    [Math]::Floor([double]$v) -eq [double]$v -and [Math]::Abs([double]$v) -lt 9007199254740992.0) { [decimal][int64][double]$v }
            elseif ([decimal]::TryParse([string]$v, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$m) -and
                    [Math]::Abs($m) -le [decimal]1e27) { $m }    # r7: past 1e27 the decimal difference / product could overflow, so a double
            elseif ([double]::TryParse([string]$v, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$d) -and
                    -not [double]::IsNaN($d) -and -not [double]::IsInfinity($d)) { $d }
            else { $null } }
        $overrunAdvanced = & $frameNumber (& $prop 'source_advanced')
        $overrunRequired = & $frameNumber (& $prop 'required_source_frames')
        $overrunFps = & $frameNumber (& $prop 'native_fps')
        # r11 (adversary c99c0084 A3 sibling): the decisions below use these exact reads; a fractional native_fps (59.94, a double) must
        # not turn a 2^54 count into a double before it is compared.
        $advancedExactSource = $overrunAdvanced
        $requiredExactSource = $overrunRequired
        # The least whole number >= v, as a BigInteger (a finite double of any size converts exactly). An infinite double (only a difference
        # or a product can overflow; the reads above are finite) is +-2^1025, past every finite double, so it never throws a conversion.
        $exactWhole = { param($v)
            if ($v -is [decimal]) { [Numerics.BigInteger][Math]::Ceiling($v) }
            elseif ([double]::IsPositiveInfinity([double]$v)) { [Numerics.BigInteger]::Pow([Numerics.BigInteger]2, 1025) }
            elseif ([double]::IsNegativeInfinity([double]$v)) { -[Numerics.BigInteger]::Pow([Numerics.BigInteger]2, 1025) }
            else { [Numerics.BigInteger][Math]::Ceiling([double]$v) } }
        # One numeric type for all three: PowerShell turns a decimal-and-double operation into decimal, which overflows.
        if (@($overrunAdvanced, $overrunRequired, $overrunFps | Where-Object { $_ -is [double] }).Count -gt 0) {
            if ($null -ne $overrunAdvanced) { $overrunAdvanced = [double]$overrunAdvanced }
            if ($null -ne $overrunRequired) { $overrunRequired = [double]$overrunRequired }
            if ($null -ne $overrunFps) { $overrunFps = [double]$overrunFps }
        }
        if ($RequireWindowStop -and $null -ne $overrunAdvanced -and $null -ne $overrunRequired -and $null -ne $overrunFps -and
            $overrunRequired -ge 1 -and $overrunFps -gt 0) {
            $tolerance = [Math]::Ceiling($script:GuiSmokePlayOverrunToleranceSeconds * $overrunFps)
            # r10 (adversary cfd11300 A1): the receipt's own requirement is ceil(window x NATIVE fps) (one frame of slack for the fps the app
            # prints to 3 decimals). A requirement past that is not the window asked for, and an overrun measured against it would let a
            # Play of 2x the window read as clean (advanced = required = 1200 for a 25 s window at 24 fps).
            # r11 (adversary c99c0084 A3): compared as BigInteger, like the footage floor (a double compare reads a 2-frame excess at
            # 18014398509482002 as equal). A decimal or a double converts exactly, and ceil(required) > window + 1 is the same test as
            # required > window + 1 for a whole window. The window is NOT capped (a cap at 2^63 would shrink a 9.6e18-frame window and call a
            # 2^63 requirement past it, OVERRUN_CASES O14); a window that overflows a double to infinity holds every finite requirement.
            $windowFrames = [Math]::Ceiling($WindowSeconds * [double]$overrunFps)
            $windowFinite = -not [double]::IsInfinity($windowFrames) -and -not [double]::IsNaN($windowFrames)
            $windowFramesExact = if ($windowFinite) { [Numerics.BigInteger]$windowFrames } else { $null }
            $requiredFramesExact = & $exactWhole $requiredExactSource
            $frameWhole = { param($v) $(if ($v -is [decimal]) { $v } else { [double]$v }).ToString('0', [Globalization.CultureInfo]::InvariantCulture) }
            if ($windowFinite -and $requiredFramesExact -gt $windowFramesExact + 1) {
                # r13 (sol r12 B1): every branch that adds PLAY_OVERRAN_WINDOW also sets the flag the loop diagnosis below reads, so a receipt
                # with an enlarged requirement and zero wrap evidence is an overrun, never INVALID_LOOPED.
                $overranWindow = $true
                $failures += "PLAY_OVERRAN_WINDOW: required_source_frames=$(& $frameWhole $requiredExactSource) is past ceil(window=$WindowSeconds s x native_fps=$overrunFps)=$windowFramesExact; the receipt's requirement is not the window requested, so the Play ran past it."
            }
            # r11 (A3 sibling): the overrun is the exact difference of the exact reads (decimal when both are), and overrun > tolerance is
            # decided on whole BigIntegers (ceil(x) > k is x > k for a whole k), so no double rounds a 2-frame excess away.
            $overrunDifference = if ($advancedExactSource -is [decimal] -and $requiredExactSource -is [decimal]) { $advancedExactSource - $requiredExactSource }
                                 else { [double]$advancedExactSource - [double]$requiredExactSource }
            $overrun = & $exactWhole $overrunDifference
            $tolerance = & $exactWhole $tolerance
            if ($overrun -gt $tolerance) {
                $overranWindow = $true
                $overrunReason = & $prop 'reason'
                $overrunElapsed = & $prop 'elapsed_ms'
                $overrunContext = @()
                if ($null -ne $overrunReason) { $overrunContext += "reason=$overrunReason" }
                if ($null -ne $overrunElapsed) { $overrunContext += "elapsed_ms=$overrunElapsed" }
                $overrunTail = if ($overrunContext.Count -gt 0) { " ($($overrunContext -join ' '))" } else { '' }
                $whole = { param($v) if ($v -is [Numerics.BigInteger]) { $v.ToString([Globalization.CultureInfo]::InvariantCulture) }
                    else { $(if ($v -is [decimal]) { $v } else { [double]$v }).ToString('0', [Globalization.CultureInfo]::InvariantCulture) } }
                $failures += "PLAY_OVERRAN_WINDOW: the measured Play ran past its window: source_advanced=$(& $whole $advancedExactSource) required_source_frames=$(& $whole $requiredExactSource) overrun=$(& $whole $overrunDifference) source frames, over tolerance=$(& $whole $tolerance) frames ($($script:GuiSmokePlayOverrunToleranceSeconds) s at native_fps=$overrunFps)$overrunTail; the receipt does not measure the requested window."
            }
        }
        # An overrun with the app's own wrap signals present and zero: more presented frames than -ClipFrames is a clip-count
        # disagreement, not a loop, and the overrun above is the verdict (a real wrap is still INVALID_LOOPED, reported first).
        $overranWithoutWrap = $overranWindow -and $null -ne $wrapped -and $null -ne $wrapCount -and [int]$wrapped -eq 0 -and [int64]$wrapCount -eq 0
        if ($ClipFrames -gt 0 -and $null -ne $presented -and [int64]$presented -gt $ClipFrames -and -not $overranWithoutWrap) {
            $failures += "INVALID_LOOPED: $presented frames were presented from a clip of $ClipFrames frames; the timeline went round again."
        }
        if ($null -ne $firstPresented -and $null -ne $lastPresented -and [int64]$lastPresented -lt [int64]$firstPresented) {
            $failures += "INVALID_LOOPED: the last presented frame ($lastPresented) is before the first ($firstPresented); the timeline wrapped."
        }
        # HFR-10S-1: the clip's own floor, from the native_fps the app reported (absent = 20 s).
        $clipFloorSeconds = Get-GuiSmokeMinPlaySeconds -NativeFps (& $prop 'native_fps')
        if ($null -ne $clipSeconds -and [double]$clipSeconds -gt 0 -and
            [double]$clipSeconds -lt [Math]::Max($clipFloorSeconds, $WindowSeconds)) {
            $failures += "INVALID_LOOPED: the app reports clip_seconds=$clipSeconds, under max($clipFloorSeconds, window=$WindowSeconds)."
        }
        # ENFORCE-3: the source-frame oracle (source_advanced >= required_source_frames, native pace, no override).
        $sourceFramesVerdict = Get-GuiSmokeSourceFramesVerdict -Summary $Summary -ExpectedRunNonce $ExpectedRunNonce -ConformLine $ConformLine
        $failures += @($sourceFramesVerdict.failures)
        $paceRule = $sourceFramesVerdict.paceRule
        $conformPlaybackFps = $sourceFramesVerdict.conformPlaybackFps
        $conformClipFps = $sourceFramesVerdict.conformClipFps
    }
    return [pscustomobject]@{ invalid = ($failures.Count -gt 0); failures = $failures; paceRule = $paceRule; conformPlaybackFps = $conformPlaybackFps; conformClipFps = $conformClipFps }
}

# ---------------------------------------------------------------------------------------------------
# PLAYBACK-CLIP-LENGTH-ENFORCE-3 round 2 -- THE RECEIPT ORACLE FOR EVERY LAUNCHER THAT STARTS THE APP FOR AN
# EVIDENCE PLAY ITSELF (fable BLOCKER + H3). "No tracked tool or app path can end an evidence Play -- or report a
# normal result -- having consumed < 20 s of source footage, without the result being INVALID." The app counts the
# source frames its engine advanced; a launcher may not stop the app on a clock of its own, and may not trust the
# app's exit code alone (a binary that predates ENFORCE-3 exits 0 after a wall-clock hold). Instead it
#   1. WAITS for the app to end its own Play (a kill by the launcher is a typed PLAY_SAFETY_TIMEOUT failure), and
#   2. reads the app's playback_smoke.summary (or the profile receipt's metadata) and applies
#      Get-GuiSmokeEvidencePlayVerdict: no summary, no source_advanced, source_advanced < required_source_frames,
#      a wrap, an fps override or a non-native pace is INVALID (exit 43), never a normal result.
# tools/repo_hygiene/test_playback_clip_length_gate.py pins which launchers carry this and mutation-tests it.
# ---------------------------------------------------------------------------------------------------

# Mirrors platform/qt/PlaybackFrameRange.h (kMinSustainedPaceFraction, kPlaySafetyMarginMs); a parity test compares them.
$script:GuiSmokeMinSustainedPaceFraction = 0.5
$script:GuiSmokePlaySafetyMarginMs = 15000
# GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1: how far past required_source_frames a measured Play may run, in seconds of source
# frames at native_fps (ceil(2.0 x 59.94) = 120 frames), before Get-GuiSmokeLoopVerdict -RequireWindowStop calls it
# PLAY_OVERRAN_WINDOW. The 8 valid M16-1457 legs overshot by 0-26 source frames at 59.94 fps; the two overrun legs by 1360. The
# app's own pinned-window allowance is kMeasuredPlayMaxFramesInFlight = 16 (platform/qt/PlaybackFrameRange.h). Runner-only: no
# app mirror and no parity test.
$script:GuiSmokePlayOverrunToleranceSeconds = 2.0

# CPU-LOOK-LEG-PACE-ABORT-1: mirrors platform/qt/PlaybackFrameRange.h kCpuInformationalMinPaceFraction (a parity test compares them).
# A CPU-backend leg's pace is MEASURED and informational: the app's pace probe never ends it, and its wall budget is this CEILING
# (25 s of footage: 25 / (1/30) + 15 s = 765 s = 12.75 min). Only the runner's -CpuPlayPaceInformational selects it.
$script:GuiSmokeCpuInformationalMinPaceFraction = 1.0 / 30.0
# The ONE environment variable that switches the app's pace gate to informational. The runner sets it from its switch alone; a
# caller passing it as -ExtraEnvironment, or inheriting it from the parent process, is refused (it would switch a CUDA run's gate off).
$script:GuiSmokePaceModeEnvironment = 'MLVAPP_PLAY_PACE_MODE'

function Get-GuiSmokePlaySafetyMs {
    # The wall-clock safety net of an evidence Play of `Seconds` of footage: requested / 0.5 + 15 s. The app ends the
    # Play on its own typed failure inside this; a launcher's own process budget is this plus the open/settle time.
    # -CpuPaceInformational: the CPU leg's ceiling instead (requested / (1/30) + 15 s); the one derivation the runner, the
    # dual-venue job's smoke timeout and its um-run timeout all read.
    param([Parameter(Mandatory = $true)][double]$Seconds, [switch]$CpuPaceInformational)
    $fraction = if ($CpuPaceInformational) { $script:GuiSmokeCpuInformationalMinPaceFraction } else { $script:GuiSmokeMinSustainedPaceFraction }
    return [int64][Math]::Ceiling([Math]::Max(0.0, $Seconds) * 1000.0 / $fraction) + $script:GuiSmokePlaySafetyMarginMs
}

function Read-GuiSmokePlaybackSummaryFromLogDir {
    # The last playback_smoke.summary line of the newest app log in -LogDir written at or after -SinceUtc, parsed
    # like the runner parses it. $null when there is none (an app that never finished its session writes none).
    param([Parameter(Mandatory = $true)][string]$LogDir, [datetime]$SinceUtc = [datetime]::new(2000, 1, 1, 0, 0, 0, [DateTimeKind]::Utc))
    if (-not (Test-Path -LiteralPath $LogDir -PathType Container)) { return $null }
    # two seconds of slack for file-system timestamp granularity; MinValue (no lower bound) cannot be moved back
    $threshold = if ($SinceUtc.Ticks -gt 100000000) { $SinceUtc.AddSeconds(-2) } else { $SinceUtc }
    $logs = @(Get-ChildItem -LiteralPath $LogDir -Filter 'mlvapp-*.log' -File -ErrorAction SilentlyContinue |
        Where-Object { $_.LastWriteTimeUtc -ge $threshold } | Sort-Object LastWriteTimeUtc -Descending)
    foreach ($log in $logs) {
        $line = @(Get-Content -LiteralPath $log.FullName -ErrorAction SilentlyContinue |
            Where-Object { $_ -cmatch '(?:^|\s)playback_smoke\.summary(?:\s|$)' } | Select-Object -Last 1)
        if ($line.Count -gt 0 -and $line[0]) { return (Convert-PlaybackLogLineToObject -Line ([string]$line[0])) }
    }
    return $null
}

function Get-GuiSmokeProfileReceiptSummary {
    # The profile receipt (--profile-playback --output <json>) carries the same oracle fields in its metadata; shaped
    # here like a playback_smoke.summary so ONE decision (Get-GuiSmokeLoopVerdict) judges both. $null when the receipt
    # is missing / unreadable / has no metadata. A field the receipt does not write stays ABSENT in the summary
    # (ENFORCE-4): this reader is only ever called for a PLAY-CAPABLE profile, so an absent admission is "cannot prove
    # it played", never "did not play" (the ENFORCE-3 reader inferred play_performed=false from it, so a master-era
    # binary's receipt -- which has no admission field -- skipped the oracle and exited 0).
    param([Parameter(Mandatory = $true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
    try { $rawJson = Get-Content -LiteralPath $Path -Raw; $document = $rawJson | ConvertFrom-Json } catch { return $null }
    if ($null -eq $document -or $null -eq $document.PSObject.Properties['metadata'] -or $null -eq $document.metadata) { return $null }
    $m = $document.metadata
    $get = { param($name) if ($m.PSObject.Properties[$name]) { $m.$name } else { $null } }
    # r10b (adversary 2ff25b99 A1, A2): the JSON TEXT of each count in the receipt's own `metadata` object, read with a real JSON reader
    # (System.Text.Json, PowerShell 7+) -- not a text scan, so an escaped key ("sourceadvanced") decodes to its name and a same-named
    # key in another object ("extra") is never mistaken for the metadata one. Where the reader is unavailable the table stays empty and
    # the parser's value is used as before.
    # r11 (adversary c99c0084 A1, A2): the reader finds each member the way PowerShell's property lookup does (case-insensitive, by
    # walking the members; a one-element root array is its element, as ConvertFrom-Json enumerates it), and accepts what
    # ConvertFrom-Json accepts (depth 1024, comments, trailing commas). A name matched by more than one member has no text. A COUNT the
    # parser handed back as a [double] whose own text was not found, for ANY reason, is never trusted: see $countValue below.
    $metadataNumberText = @{}
    $memberOf = { param($element, $name)
        $found = @(foreach ($member in $element.EnumerateObject()) { if ($member.Name -ieq $name) { $member.Value } })
        if ($found.Count -eq 1) { $found[0] } else { $null } }
    try {
        $jsonOptions = [System.Text.Json.JsonDocumentOptions]@{ MaxDepth = 1024; CommentHandling = 'Skip'; AllowTrailingCommas = $true }
        $jsonDocument = [System.Text.Json.JsonDocument]::Parse($rawJson, $jsonOptions)
        try {
            $rootElement = $jsonDocument.RootElement
            if ($rootElement.ValueKind -eq 'Array' -and $rootElement.GetArrayLength() -eq 1) { $rootElement = $rootElement[0] }
            $metadataElement = if ($rootElement.ValueKind -eq 'Object') { & $memberOf $rootElement 'metadata' } else { $null }
            if ($null -ne $metadataElement -and $metadataElement.ValueKind -eq 'Object') {
                foreach ($countName in @('source_advanced', 'required_source_frames', 'play_wrap_count', 'programmatic_play_admitted')) {
                    $countElement = & $memberOf $metadataElement $countName
                    if ($null -ne $countElement -and $countElement.ValueKind -eq 'Number') {
                        $metadataNumberText[$countName] = $countElement.GetRawText()
                    }
                }
            }
        } finally { $jsonDocument.Dispose() }
    } catch { $metadataNumberText = @{} }
    # A count read as a [double] is kept only when its own JSON text spells an integer; a fractional text stays that text, and a double
    # with no text at all becomes a marker the exact reader refuses (never the rounded number).
    $countValue = { param($value, $jsonName)
        if ($value -isnot [double]) { $value }
        elseif (-not $metadataNumberText.ContainsKey($jsonName)) { "unverified-json-number($jsonName)" }
        elseif (Test-GuiSmokeIntegerLiteral -Text $metadataNumberText[$jsonName]) { $value }
        else { $metadataNumberText[$jsonName] } }
    $summary = [ordered]@{}
    # ENFORCE-4 r2: the per-run nonce the app echoed; absent stays absent (RECEIPT_NOT_THIS_RUN downstream).
    $receiptNonce = & $get 'run_nonce'
    if ($null -ne $receiptNonce) { $summary['run_nonce'] = [string]$receiptNonce }
    foreach ($pair in @(@('source_advanced', 'source_advanced'), @('required_source_frames', 'required_source_frames'),
                        @('native_fps', 'native_fps'), @('pace_fps', 'pace_fps'), @('wrap_count', 'play_wrap_count'))) {
        $value = & $get $pair[1]
        # r10 (adversary cfd11300 A2): ConvertFrom-Json hands a long fraction ("479.99999999999999999999999999999") back as the double 480,
        # which the exact reader then accepts as an integer the receipt never held. A COUNT whose own JSON text is not an integer literal
        # stays that text, so the exact reader refuses it (native_fps / pace_fps are legitimately fractional and are left alone).
        if (@('source_advanced', 'required_source_frames', 'wrap_count') -contains $pair[0]) { $value = & $countValue $value $pair[1] }
        if ($null -ne $value) { $summary[$pair[0]] = $value }
    }
    $override = & $get 'fps_override_active'
    if ($null -ne $override) { $summary['fps_override'] = [int][bool]$override }
    # the receipt has the engine's wrap COUNT only; "wrapped" is derived from it, and absent when the count is absent
    # r7 (sol r1 B3): a count that is not an exact integer in range is never cast here (a throw under the runner's
    # $ErrorActionPreference = 'Stop' loses the verdict). It stays as the receipt wrote it, "wrapped" fails closed (1), and
    # Get-GuiSmokeLoopVerdict names the unreadable count.
    if ($summary.Contains('wrap_count')) {
        $wrapRead = Get-GuiSmokeExactCounter -Value $summary['wrap_count']
        $summary['wrapped'] = if ($wrapRead.ok) { [int]($wrapRead.value -gt 0) } else { 1 }
    }
    $admitted = & $countValue (& $get 'programmatic_play_admitted') 'programmatic_play_admitted'
    if ($null -ne $admitted) {
        $admittedRead = Get-GuiSmokeExactCounter -Value $admitted
        $summary['play_admitted'] = if ($admittedRead.ok) { $admittedRead.value } else { $admitted }
    }
    return [pscustomobject]$summary
}

function Get-GuiSmokeEvidencePlayVerdict {
    <#
    .SYNOPSIS
    The verdict a launcher gives an evidence Play it started itself. Returns [pscustomobject]@{ invalid; failures;
    exitCode; summary }. invalid when the launcher had to kill the app (PLAY_SAFETY_TIMEOUT), the app did not exit
    (PLAY_NOT_FINISHED), exited non-zero (APP_EXIT_NONZERO with the typed reason), or the receipt fails
    Get-GuiSmokeLoopVerdict (no summary, no source_advanced, source_advanced < required_source_frames, a wrap, an fps
    override, a non-native pace, ANY required field absent). exitCode is 43 for every INVALID verdict.
    ENFORCE-4: there is no "not played" escape. A launcher that started the app for an evidence Play gets the
    receipt oracle unconditionally; -RequireAdmission (the profile wrapper) additionally requires the receipt to
    carry play_admitted and for it to be > 0 -- an absent admission is RECEIPT_FIELD_ABSENT, an admission of 0 is
    PLAY_NOT_ADMITTED, and both are INVALID.
    #>
    param(
        [AllowNull()]$Summary,
        [AllowNull()][object]$ExitCode,
        [bool]$KilledByLauncher = $false,
        # HFR-10S-1: 0 (the default) = no window of the caller's own; the clip's floor (from native_fps) still applies.
        [double]$WindowSeconds = 0.0,
        [int64]$ClipFrames = 0,
        [string]$AppMessage = '',
        [bool]$RequireAdmission = $false,
        # ENFORCE-4 r2: the receipt must be THIS run's. -ExpectedRunNonce is the nonce this launch generated and handed the app
        # (an empty one is itself INVALID); -ReceiptPath / -LaunchedUtc (a profile receipt FILE) add the freshness layer.
        [AllowNull()][string]$ExpectedRunNonce = '',
        [string]$ReceiptPath = '',
        [AllowNull()][object]$LaunchedUtc = $null,
        # HFR-CONFORM-AWARE-RECEIPT-ORACLES-1: the run's playback_smoke.conform line (absent = the native-pace rule, unchanged).
        [AllowNull()][AllowEmptyString()][string]$ConformLine = ''
    )
    $failures = @()
    if (-not [string]::IsNullOrWhiteSpace($ReceiptPath)) {
        $staleFailure = Get-GuiSmokeReceiptStaleFailure -Path $ReceiptPath -LaunchedUtc $LaunchedUtc
        if ($null -ne $staleFailure) { $failures += $staleFailure }
    }
    if ($KilledByLauncher) {
        $failures += "PLAY_SAFETY_TIMEOUT: the launcher had to end the app itself; a Play ended by a clock the app did not choose is never playback evidence."
    } elseif ($null -eq $ExitCode) {
        $failures += "PLAY_NOT_FINISHED: the app never reported an exit code, so the footage it played cannot be proven."
    } elseif ([int]$ExitCode -ne 0) {
        $reason = Get-GuiSmokeRefusalReason -ExitCode ([int]$ExitCode) -Message $AppMessage
        $failures += "APP_EXIT_NONZERO: the app exited $ExitCode ($reason); a Play the app did not finish is never playback evidence."
    }
    if ($RequireAdmission) {
        $absentAdmission = @(Get-GuiSmokeAbsentReceiptFields -Summary $Summary -Names @('play_admitted'))
        if ($null -eq $Summary) {
            $failures += "RECEIPT_FIELD_ABSENT: no receipt, so no Play admission can be proven."
        } elseif ($absentAdmission.Count -gt 0) {
            $failures += "RECEIPT_FIELD_ABSENT: the receipt carries no programmatic_play_admitted; a build that does not write it cannot prove an evidence Play was admitted."
        } elseif (-not (Get-GuiSmokeExactCounter -Value $Summary.play_admitted).ok) {
            $failures += "PLAY_NOT_ADMITTED: programmatic_play_admitted=$($Summary.play_admitted) is not an exact integer within range; an admission that cannot be read is not proof a Play was admitted."
        } elseif ([int64]$Summary.play_admitted -le 0) {
            $failures += "PLAY_NOT_ADMITTED: programmatic_play_admitted=$($Summary.play_admitted) on a play-capable run; nothing was played, so there is no footage to prove."
        }
    }
    $loop = Get-GuiSmokeLoopVerdict -Summary $Summary -WindowSeconds $WindowSeconds -ClipFrames $ClipFrames -ExpectedRunNonce $ExpectedRunNonce -ConformLine $ConformLine
    $failures += @($loop.failures)
    return [pscustomobject]@{ invalid = ($failures.Count -gt 0); failures = $failures; exitCode = 43; summary = $Summary }
}
