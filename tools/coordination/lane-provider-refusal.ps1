# Get-ProviderRefusal: decide whether a lane run was REFUSED BY THE PROVIDER, structurally.
#
# WHY THIS EXISTS (incident 2026-09-07T01:28Z, receipt fleet-runs\20260907T012821Z):
# the codex lane `sol` was dispatched for round 3 of the PR #79 review and the provider
# refused it in 7.7 s -- "You've hit your usage limit ... try again at Sep 10th". The
# receipt recorded exitCode=1, failure=null, complete=true, state=complete. Every
# downstream reader (the heartbeat snapshot, a hub reading receipts) saw a FINISHED
# review whose verdict happened to be non-zero, not a review that NEVER RAN. The hub
# then idled for an hour. The same shape was measured 2026-09-05 on the claude engine
# (HTTP 429 "You've hit your session limit", two of twelve dispatches).
#
# A refusal is a third outcome beside "ran" and "threw": the process launched and exited
# cleanly, but the provider did no work. It is NOT a failure of the lane script (failure
# stays null) and it is NOT completion (complete becomes false). The remedy is outside
# the board -- for codex it is an account rotation the owner performs -- so the receipt
# has to say so in a field a machine can branch on.
#
# HOW IT DECIDES -- and why it does NOT scan the transcript for phrases (sol PR #80 R1+R2, both BLOCKER):
# a lane's transcript legitimately CONTAINS the phrases (codex echoes the prompt; a reviewer reading this
# repo prints "api_error_status 429" comments). Text is never evidence. Structure is:
#   codex : NO ANSWER (empty stdout) AND, after the echoed prompt BLOCK is removed from stderr, an
#           `ERROR:`-framed line carrying the vocabulary.
#   claude: the JSON envelope's own is_error / api_error_status fields decide; vocabulary names the KIND.
# The prompt is removed as a WHOLE BLOCK, never line by line, so a genuine refusal identical to an
# echoed line is still seen (sol R2 finding 2).
#
# Dot-sourced by Invoke-Lane.ps1; exercised directly by test_coordination_guardrails.py
# against the real 2026-09-07 stderr, a known-good transcript, and prose that only QUOTES a refusal.
# ASCII-only by project convention.

# An ERROR-framed line (r5 pass 2, adversary A1): the codex CLI frames a provider error as upper-case `ERROR:` (measured:
# the 2026-09-07 refusal). PowerShell -match is case-INSENSITIVE, so "Error handling for HTTP 429 is now implemented." was
# taken for a framed refusal line. The frame is case-exact; an ANSWER line, which is judged as a possible refusal, must
# carry the colon too, so upper-case prose such as "ERROR handling ..." is an answer.
function Test-LaneErrorFramedLine {
    param([AllowEmptyString()][AllowNull()][string]$Line, [switch]$AnswerLine)
    if ([string]::IsNullOrEmpty($Line)) { return $false }
    if ($AnswerLine) { return ($Line -cmatch '^\s*ERROR:') }
    return ($Line -cmatch '^\s*ERROR\b')
}

# Every refusal kind a line names, in pattern order, no duplicates (r4 pass 2, adversary A3): one line can name two
# kinds ("You've hit your usage limit ... HTTP 429"), and the stderr corroboration compares kinds, so keeping only the
# FIRST match on each side lost the shared one. Get-RefusalKind (the first) is what a single-kind caller reads.
function Get-RefusalKinds {
    param([AllowEmptyString()][AllowNull()][string]$Line)
    $found = New-Object System.Collections.Generic.List[string]
    if ([string]::IsNullOrWhiteSpace($Line)) { return }
    $patterns = @(
        @{ kind = 'provider-usage-limit'; rx = "you'?ve hit your (usage|session|weekly|monthly) limit" },
        @{ kind = 'provider-usage-limit'; rx = 'purchase more credits' },
        @{ kind = 'provider-usage-limit'; rx = 'usage[ _-]limit[ _-]reached' },
        @{ kind = 'provider-rate-limit';  rx = '\brate[ _-]limit(ed|s)?\b' },
        @{ kind = 'provider-rate-limit';  rx = '\b429\b' },
        @{ kind = 'provider-auth';        rx = 'not logged in|invalid api key|authentication failed' },
        # Measured 2026-09-15 (fleet-runs\ws-PLAY-COUNTERS-CPU-B-20260915T080318Z): the claude CLI's
        # token expired after an account rotation; envelope is_error=true, api_error_status=null.
        @{ kind = 'provider-auth';        rx = 'failed to authenticate|oauth session expired' }
    )
    foreach ($p in $patterns) { if ($Line -imatch $p.rx -and -not $found.Contains($p.kind)) { $found.Add($p.kind) } }
    return $found.ToArray()
}

function Get-RefusalKind {
    param([AllowEmptyString()][AllowNull()][string]$Line)
    $all = @(Get-RefusalKinds -Line $Line)
    if ($all.Count -eq 0) { return $null }
    return $all[0]
}

function New-RefusalRecord {
    param([string]$Kind, [string]$Engine, [string]$Match)
    $retry = $null
    if ($Match -imatch 'try again (at|after|in) ([^."]+)') { $retry = $Matches[2].Trim() }
    $remedy = switch ($Kind) {
        'provider-usage-limit' { 'owner rotates the provider account; re-dispatch the same prompt after a probe' }
        'provider-rate-limit'  { 'wait and re-dispatch the same prompt; no rotation implied' }
        'provider-auth'        { 'owner re-authenticates the provider CLI; never an agent keystroke' }
        default                { 'unclassified provider error; read the matched line' }
    }
    return [ordered]@{ kind = $Kind; engine = $Engine; match = $Match.Trim(); retryAfter = $retry; remedy = $remedy }
}

# ONE definition of "a line" for every scan in this file (KERNEL-K4 r3, adversary A5): CRLF, LF, a bare CR,
# NEL (U+0085), LS (U+2028) and PS (U+2029) all end a line. Splitting on LF alone let a bare CR join two
# answer lines into one, so a line that merely sat NEXT TO refusal vocabulary was classified as naming it.
function Split-LaneLines {
    param([AllowEmptyString()][AllowNull()][string]$Text)
    if ([string]::IsNullOrEmpty($Text)) { return @() }
    # r5 (adversary A3): every Unicode mandatory line break, not only the ones seen first -- VT (U+000B), FF (U+000C) and
    # FS / GS / RS (U+001C..U+001E, which str.splitlines also breaks on) joined two lines, so a later line's refusal
    # vocabulary was attributed to the first ERROR line.
    $seps = [string][char]0x0B + [char]0x0C + [char]0x1C + [char]0x1D + [char]0x1E + [char]0x85 + [char]0x2028 + [char]0x2029
    return [regex]::Split($Text, '\r\n|[\r\n' + $seps + ']')
}

# String equality for a contract value (r5, adversary A1): ORDINAL and case-exact. PowerShell -eq / -ceq / -cne on two
# strings use the invariant-culture comparer, which IGNORES zero-width and NUL characters ("res\u0000ult" -ceq "result"
# is $true), so a diagnostic line could pass for the result envelope and "4\u00002\u00009" read as the status 429. A value
# that is not a string equals nothing.
function Test-LaneOrdinalEqual {
    param($Value, [string]$Expected)
    return (($Value -is [string]) -and [string]::Equals([string]$Value, $Expected, [System.StringComparison]::Ordinal))
}

# The line split for JSON text (KERNEL-K4 r3b, adversary A1): CRLF, LF and a bare CR only. NEL / LS / PS are legal
# INSIDE a JSON string and are not JSON whitespace, so splitting a JSON candidate on them (Split-LaneLines) would
# corrupt a legal string and let an illegal object parse. A raw CR/LF is never legal inside a JSON string, so the
# normalisation to LF cannot change whether a candidate parses.
function Split-LaneJsonLines {
    param([AllowEmptyString()][AllowNull()][string]$Text)
    if ([string]::IsNullOrEmpty($Text)) { return @() }
    return [regex]::Split($Text, '\r\n|[\r\n]')
}

# ONE definition of a BLANK character for every whitespace decision on the terminal-candidate path (r7, Dot B1): JSON
# whitespace, every other Unicode whitespace (\s: U+00A0, U+1680, U+2000..U+200A, U+202F, U+205F, U+3000, U+0085, LS, PS,
# VT, FF), format characters (Cf: U+200B, U+FEFF, U+2060, the U+E0001..U+E007F tags) and control characters (Cc). A
# JSON-whitespace-only trim let '"no verdict issued"' + U+00A0 fail the strict scalar parse, read the NBSP as words after
# the string (prose), and resurrect an earlier fenced approval. The candidate TEXT handed to the strict parse is never
# trimmed by this: a blank character INSIDE or right after a JSON value still fails the parse, which refuses closed.
# r7 pass 1 (adversary A1): judged per Unicode CODE POINT (System.Text.Rune) with the runtime's own category table, never by
# a UTF-16 regex: \p{Cf} in a .NET regex sees one UTF-16 unit, so a supplementary format character (U+110BD, U+13430,
# U+1BCA0, U+1D173, ...) is a surrogate pair it never matched. A lone surrogate is not blank.
function Test-LaneBlankAt {
    # The UTF-16 length (1 or 2) of the code point at $Index when it is blank; 0 when it is not.
    param([string]$Text, [int]$Index)
    $ch = $Text[$Index]
    if ([int]$ch -gt 32 -and [int]$ch -lt 127) { return 0 }   # printable ASCII: never blank (the common case, no Rune work)
    $r = [System.Text.Rune]::ReplacementChar
    if (-not [System.Text.Rune]::TryGetRuneAt($Text, $Index, [ref]$r)) { return 0 }
    if (-not [System.Text.Rune]::IsWhiteSpace($r)) {
        $cat = [System.Text.Rune]::GetUnicodeCategory($r)
        if ($cat -ne [System.Globalization.UnicodeCategory]::Format -and $cat -ne [System.Globalization.UnicodeCategory]::Control) { return 0 }
    }
    return $r.Utf16SequenceLength
}

# Length of the run of blank characters starting at $Start. -StopAtLineBreak: a CR or LF ends the run (a line-start prefix
# never spans a line).
function Get-LaneBlankPrefixLength {
    param([string]$Text, [int]$Start = 0, [switch]$StopAtLineBreak)
    $i = $Start
    while ($i -lt $Text.Length) {
        if ($StopAtLineBreak -and ($Text[$i] -ceq [char]10 -or $Text[$i] -ceq [char]13)) { break }
        $w = Test-LaneBlankAt -Text $Text -Index $i
        if ($w -eq 0) { break }
        $i += $w
    }
    return ($i - $Start)
}

# The text with every BLANK character removed from both ends; '' for a null, empty or all-blank text.
function Get-LaneBlankTrimmed {
    param([AllowEmptyString()][AllowNull()][string]$Text)
    if ([string]::IsNullOrEmpty($Text)) { return '' }
    $a = Get-LaneBlankPrefixLength -Text $Text
    $z = $Text.Length
    while ($z -gt $a) {
        $k = $z - 1
        if ($k - 1 -ge $a -and [char]::IsLowSurrogate($Text[$k]) -and [char]::IsHighSurrogate($Text[$k - 1])) { $k-- }
        if ((Test-LaneBlankAt -Text $Text -Index $k) -eq 0) { break }
        $z = $k
    }
    return $Text.Substring($a, $z - $a)
}

# A fence line: the marker (3+ backticks or 3+ tildes) after any blank prefix, else $null. -Close: nothing but blank
# characters may follow the marker (an opening fence takes any info string).
function Get-LaneFenceMarker {
    param([AllowEmptyString()][AllowNull()][string]$Line, [switch]$Close)
    if ([string]::IsNullOrEmpty($Line)) { return $null }
    $c0 = $Line[0]
    if ($c0 -cne '`' -and $c0 -cne '~' -and [int]$c0 -gt 32 -and [int]$c0 -lt 127) { return $null }   # fast path
    $p = Get-LaneBlankPrefixLength -Text $Line
    $m = [regex]::Match($Line.Substring($p), '^(`{3,}|~{3,})')
    if (-not $m.Success) { return $null }
    if ($Close -and (Get-LaneBlankTrimmed -Text $Line.Substring($p + $m.Length)).Length -ne 0) { return $null }
    return $m.Groups[1].Value
}

function Find-ClaudeResultEnvelope {
    param([AllowEmptyString()][AllowNull()][string]$Answer)
    if ([string]::IsNullOrWhiteSpace($Answer)) { return $null }
    foreach ($ln in @(Split-LaneJsonLines -Text $Answer)) {
        # JSON whitespace only (r3c): String.Trim() would also strip NBSP / NEL / LS / PS, which are not JSON whitespace.
        $t = $ln.Trim([char[]](9, 10, 13, 32))
        if ($t.Length -eq 0) { continue }
        $cand = ConvertFrom-LaneJsonObject -Text $t
        if ($null -eq $cand) { continue }
        # r3c (A4, advisory): type must BE the string "result"; [string]@('result') is also 'result', so an array-typed
        # diagnostic line was taken for the envelope and hid the real one behind it. r4: read through the contract, case-exact.
        $tf = Get-LaneContractField -Object $cand -Name 'type'
        if (-not $tf.ok -or -not (Test-LaneOrdinalEqual -Value $tf.value -Expected 'result')) { continue }
        return $cand
    }
    return $null
}

# Get-LaneWorkEvidence: POSITIVE evidence that the lane finished its work, never "the process ended".
# Incident 2026-09-14 (fleet-runs\ws-PLAY-COUNTERS-CPU-20260914T151951Z): exitCode 1, envelope
# is_error=true subtype=error_max_turns terminal_reason=max_turns -- and the receipt said
# state=complete, complete=true, because both fields only recorded that the child had exited.
# workCompleted is $true only when: exit code 0 AND (codex: a non-blank answer; reason
# codex-empty-answer otherwise) or (claude: a result envelope exists with is_error=false, subtype=success and terminal_reason
# absent or 'completed'). A missing envelope on the claude engine is NOT evidence of completion.
# Get-CodexLaneAnswer: the answer a codex lane gave, for completion evidence. It is the `-o` last-message
# file, else stdout (codex prints the final message to both). NEVER stderr: that is working narration, so
# counting it would let a silent exit 0 read as an answer. KERNEL-K4-CODEX-SILENT-EXIT0-COMPLETED-1 r1
# (adversary A1): Invoke-Lane used to hand Get-LaneWorkEvidence stdout alone, which would call a real answer
# that reached only the last-message file "empty".
function Get-CodexLaneAnswer {
    param(
        [AllowEmptyString()][AllowNull()][string]$LastMessage = '',
        [AllowEmptyString()][AllowNull()][string]$Stdout = ''
    )
    if (Test-LaneAnswerHasSubstance -Answer $LastMessage) { return $LastMessage }
    # KEY-PUBLISH-GLUED-FENCE-TRACKED-PR-1 r3 (adversary d051528f A1): the stdout answer is read by rule R0 too. The runner decodes stdout's
    # bytes with GetString, which keeps a leading BOM as U+FEFF, while the key file read (Read-LaneAnswerFileText) drops exactly one. With it
    # kept, the receipt reader took U+FEFF before an own-line ```json opener as a blank prefix (complete) while the publisher's own-line rule
    # (0-3 spaces) read no verdict from the written-back file. Dropping exactly one leading U+FEFF here makes the same bytes give the same text
    # whether codex sent them on stdout or in the -o file. r4 (adversary 6927b3c9 A2): Invoke-Lane writes the RAW stdout back to the key file, whose
    # R0 read is this same text.
    if (Test-LaneAnswerHasSubstance -Answer $Stdout) {
        if ($Stdout.StartsWith([string][char]0xFEFF, [StringComparison]::Ordinal)) { return $Stdout.Substring(1) }
        return $Stdout
    }
    return ''
}

# KEY-PUBLISH-GLUED-FENCE-1 r5, rule R0 of tools/coordination/testdata/glued-fence-grammar.json (keys fable B1 = opus B1, opus B2 on pkg-r3): the ONE
# way both readers of a key's -o last-message file turn it into text. Read the BYTES; drop exactly one leading UTF-8 BOM (EF BB BF); decode the
# rest as UTF-8 with U+FFFD replacement (UTF8Encoding without throwOnInvalid); NO newline translation; no other BOM is honoured (Get-Content
# -Raw decoded a UTF-16 / UTF-32 BOM file by its BOM, which hub-tools publish_review_leg.py never did). hub-tools publish_review_leg.py
# read_key_answer reads the same way, so a bare CR or a BOM can no longer make one reader accept what the other refuses. A missing path or
# a directory reads as ''.
function Read-LaneAnswerFileBytes {
    param([Parameter(Mandatory)][string]$Path)
    # Open with FileShare.ReadWrite|Delete, as the Get-Content -Raw this replaced did: [IO.File]::ReadAllBytes shares READ only, so a key file
    # another handle still holds open for writing would throw a sharing violation and harvest would record the lane failed (adversary A1, r1).
    $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)
    try {
        $ms = [IO.MemoryStream]::new()
        try { $fs.CopyTo($ms); $bytes = $ms.ToArray() } finally { $ms.Dispose() }
    } finally { $fs.Dispose() }
    return , $bytes
}

# -RawBytes (KEY-PUBLISH-GLUED-FENCE-TRACKED-PR-1 r2): a [ref] that receives the exact bytes the text was decoded from ($null for a missing path), so
# the K4-ANSWER block reads the key file ONCE and the receipt can describe those bytes without a second read or a rewrite.
function Read-LaneAnswerFileText {
    param([Parameter(Mandatory)][string]$Path, [ref]$RawBytes)
    $wantBytes = $PSBoundParameters.ContainsKey('RawBytes')
    if (-not [IO.File]::Exists($Path)) {
        if ($wantBytes) { $RawBytes.Value = $null }
        return ''
    }
    $bytes = Read-LaneAnswerFileBytes -Path $Path
    if ($wantBytes) { $RawBytes.Value = $bytes }
    $skip = 0
    if ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF) { $skip = 3 }
    return [Text.UTF8Encoding]::new($false, $false).GetString($bytes, $skip, $bytes.Length - $skip)
}

# KEY-PUBLISH-GLUED-FENCE-TRACKED-PR-1 r5 (adversary 360a7ab6 A1): ANSWER-NESS only, never the text. Rule R0 stays the one decode both readers use,
# but a key file led by a UTF-16 / UTF-32 BOM whose text under that BOM is blank (FF FE 28 20 = U+2028) was blank to the base's Get-Content -Raw,
# and its R0 text (U+FFFD U+FFFD '(' space) must not stand as an answer that hides a genuine stderr refusal. $false only for such a file; $true
# for any other byte array (its R0 text is judged as before) and for $null (no file). UTF-32 LE is tried before UTF-16 LE, as Get-Content does.
function Test-LaneAnswerFileBomTextHasSubstance {
    param([AllowNull()][AllowEmptyCollection()][byte[]]$Bytes)
    $bomText = Get-LaneAnswerFileBomText -Bytes $Bytes
    if ($null -eq $bomText) { return $true }
    return (Test-LaneAnswerHasSubstance -Answer $bomText)
}

# r6 (adversary 83ddd6f3 A2): the text a key file led by a UTF-16 / UTF-32 BOM holds under that BOM (the base's Get-Content -Raw read), else $null
# ($null bytes, or no such BOM). Test-LaneAnswerFileBomTextHasSubstance judges answer-ness on it, and Invoke-Lane's timeout diagnostic-copy arm
# compares it with stderr, so a UTF-16 copy of the stderr text is written back as the stderr bytes, as the base did.
function Get-LaneAnswerFileBomText {
    param([AllowNull()][AllowEmptyCollection()][byte[]]$Bytes)
    if ($null -eq $Bytes) { return $null }
    $b = $Bytes; $enc = $null; $skip = 0
    if ($b.Length -ge 4 -and $b[0] -eq 0xFF -and $b[1] -eq 0xFE -and $b[2] -eq 0 -and $b[3] -eq 0) { $enc = [Text.UTF32Encoding]::new($false, $false, $false); $skip = 4 }
    elseif ($b.Length -ge 4 -and $b[0] -eq 0 -and $b[1] -eq 0 -and $b[2] -eq 0xFE -and $b[3] -eq 0xFF) { $enc = [Text.UTF32Encoding]::new($true, $false, $false); $skip = 4 }
    elseif ($b.Length -ge 2 -and $b[0] -eq 0xFF -and $b[1] -eq 0xFE) { $enc = [Text.UnicodeEncoding]::new($false, $false, $false); $skip = 2 }
    elseif ($b.Length -ge 2 -and $b[0] -eq 0xFE -and $b[1] -eq 0xFF) { $enc = [Text.UnicodeEncoding]::new($true, $false, $false); $skip = 2 }
    if ($null -eq $enc) { return $null }
    return $enc.GetString($b, $skip, $b.Length - $skip)
}

# KEY-PUBLISH-GLUED-FENCE-TRACKED-PR-1 r2 (adversary 8a6cf4ad A1 + A2; closes r1 pass-2 A1 and pass-1 advisory A4): the receipt's outputSha256 /
# outputBytes describe the receipt's outputPath FILE. When the selected codex answer is the key file's own text and the runner did not rewrite
# that file, they are the file's RAW bytes as harvested (-FileBytes; a BOM or invalid UTF-8 included); otherwise the runner wrote the file from
# -Text, and they are UTF-8 (no BOM) of -Text, exactly as Get-Sha256 / UTF8.GetByteCount computed them before. The harvested key file is NEVER
# rewritten to match the decoded text: r1's rewrite threw on a file another handle held open for writing (A1) and turned EF BB BF EF BB BF +
# a glued APPROVE, which the receipt reader refuses, into a one-BOM file the publisher then read as APPROVE (A2).
# Returns [pscustomobject]@{ sha256 = <64 upper-case hex>; bytes = <count> }; with -BytesUnknown (r5b, adversary a7b54f9b A1: a failed write-back
# whose reread failed too) both are $null, because no byte count or hash of the file is known.
function Get-LaneOutputDigest {
    param([AllowEmptyString()][AllowNull()][string]$Text = '', [AllowNull()][AllowEmptyCollection()][byte[]]$FileBytes = $null, [switch]$BytesUnknown)
    if ($BytesUnknown) { return [pscustomobject]@{ sha256 = $null; bytes = $null } }
    # plain assignments, never `$bytes = if (...)`: a pipeline would unroll the array (and drop an empty one to $null)
    [byte[]]$bytes = [Text.Encoding]::UTF8.GetBytes([string]$Text)
    if ($null -ne $FileBytes) { $bytes = $FileBytes }
    $sha = [Security.Cryptography.SHA256]::Create()
    try { $hex = [BitConverter]::ToString($sha.ComputeHash($bytes)) -replace '-', '' } finally { $sha.Dispose() }
    return [pscustomobject]@{ sha256 = $hex; bytes = $bytes.Length }
}

# KEY-PUBLISH-GLUED-FENCE-TRACKED-PR-1 r2 (adversary dad77639 A1): the runner's own write of a channel's text to the key file (the RAW stdout when
# the file had no substance, the stderr / timeout fallback). The bytes are UTF-8 (no BOM) of the text and nothing else, the bytes Write-Utf8NoBom
# gives .out.txt / .err.txt; returns them (the receipt's outputSha256 / outputBytes describe them).
# r3 (adversary 2ac8d5f3 A1) + r4 (adversary 6927b3c9 A2): the hub tells an answer-less run by its .last.txt being a BYTE COPY of .err.txt
# (dispatch-claim.ps1 Test-ClaimLastIsErrCopy, Start-AdversaryPass STDERR_COPY). r2 wrote an extra EF BB BF before a text led by U+FEFF (that broke
# the copy for a BOM-led stderr), and r3 wrote the stdout answer with its U+FEFF dropped (that MADE a copy when stderr was stdout minus the BOM).
# Both channels are now written as the runner received them; R0 of the raw stdout bytes is exactly Get-CodexLaneAnswer's stdout answer.
# r5 (adversary 360a7ab6 A2): a write that fails (a read-only or locked key file) no longer throws past the receipt's digest. It leaves the failure in
# $script:LaneAnswerFileWriteError (Invoke-Lane folds it into the receipt's `failure`, so the state is still failed) and returns the bytes actually on
# disk (an empty array when the file is gone), so outputSha256 / outputBytes never describe bytes that were not written.
# r5b (adversary a7b54f9b A1): when that reread fails too (another handle holds the file with FileShare.None), the bytes on disk are UNKNOWN:
# $script:LaneAnswerFileBytesUnknown is set and Get-LaneOutputDigest -BytesUnknown gives a null sha256 / bytes, never the intended text (the old $null
# return let the digest fall back to it) and never the harvested bytes (the file may have changed since the harvest read).
$script:LaneAnswerFileWriteError = $null
$script:LaneAnswerFileBytesUnknown = $false
# r6 (adversary c8ac9275 A3): the codex write-backs judged the file by its HARVESTED bytes ($Harvested; $null = no file then), so a writer that
# appended a real answer after the harvest read had it replaced. Invoke-Lane asks this first: $null when the file still holds those bytes (or
# cannot be read here, which leaves the decision to the write); otherwise @{ bytes = the bytes on disk (empty when gone); problem = the failure
# text }, and the runner writes nothing.
function Get-LaneAnswerFileChangeSinceHarvest {
    param([Parameter(Mandatory)][string]$Path, [AllowNull()][AllowEmptyCollection()][byte[]]$Harvested = $null)
    $now = $null
    try { [byte[]]$now = Read-LaneAnswerFileBytes -Path $Path } catch {
        $base = $_.Exception.GetBaseException()
        if (-not ($base -is [IO.FileNotFoundException] -or $base -is [IO.DirectoryNotFoundException])) { return $null }
    }
    if ($null -eq $now -and $null -eq $Harvested) { return $null }
    if ($null -ne $now -and $null -ne $Harvested -and [Convert]::ToHexString($now).Equals([Convert]::ToHexString($Harvested), [StringComparison]::Ordinal)) { return $null }
    $was = if ($null -eq $Harvested) { 'no file' } else { "$($Harvested.Length) bytes" }
    $is = if ($null -eq $now) { 'no file' } else { "$($now.Length) bytes" }
    # plain assignments, never `$x = if (...)`: a pipeline would drop an empty array to $null
    [byte[]]$onDisk = @()
    if ($null -ne $now) { [byte[]]$onDisk = $now }
    return [pscustomobject]@{ bytes = $onDisk; problem = "answer-file-changed-after-harvest: judged $was, the file holds $is; not overwritten" }
}

function Write-LaneAnswerFile {
    param([Parameter(Mandatory)][string]$Path, [AllowEmptyString()][AllowNull()][string]$Text = '')
    $script:LaneAnswerFileWriteError = $null
    $script:LaneAnswerFileBytesUnknown = $false
    [byte[]]$bytes = [Text.UTF8Encoding]::new($false).GetBytes([string]$Text)
    try {
        [IO.File]::WriteAllBytes($Path, $bytes)
    } catch {
        $script:LaneAnswerFileWriteError = "answer-file-write-failed: $($_.Exception.Message)"
        # r5b (adversary 52b50670 A2): "gone" is decided by the reread's own error, never by [IO.File]::Exists, which also answers $false for a file
        # that is present but cannot be inspected (the receipt then claimed an empty file). Only FileNotFound / DirectoryNotFound mean no file.
        try { [byte[]]$onDisk = Read-LaneAnswerFileBytes -Path $Path } catch {
            $base = $_.Exception.GetBaseException()
            if ($base -is [IO.FileNotFoundException] -or $base -is [IO.DirectoryNotFoundException]) { return , ([byte[]]@()) }
            $script:LaneAnswerFileBytesUnknown = $true
            $script:LaneAnswerFileWriteError = "$($script:LaneAnswerFileWriteError) | answer-file-unreadable: $($_.Exception.Message)"
            return $null
        }
        return , $onDisk
    }
    return , $bytes
}

# r6 (adversary 83ddd6f3 A1): the receipt's outputSha256 / outputBytes bind to the key file AS IT IS when the receipt is written, not as it was
# at harvest: a kept file another writer appended to after the harvest read was described by its harvested bytes (7 bytes beside a 12-byte file).
# Invoke-Lane reads the file again just before the receipt (its ANSWER-FILE-AT-RECEIPT block). Returns [pscustomobject]@{ bytes; unknown; problem }:
# bytes = the file's bytes then (an empty array when it is gone: FileNotFound / DirectoryNotFound, as in Write-LaneAnswerFile); unknown = $true
# (bytes $null) when the reread fails otherwise; problem = the failure text the receipt carries, or $null. -Expected = the bytes the runner judged
# or wrote ($null: it holds no belief about the file, so there is nothing to compare); bytes that differ are answer-file-changed-after-harvest.
function Confirm-LaneAnswerFileAtReceipt {
    param([Parameter(Mandatory)][string]$Path, [AllowNull()][AllowEmptyCollection()][byte[]]$Expected = $null)
    try { [byte[]]$onDisk = Read-LaneAnswerFileBytes -Path $Path } catch {
        $base = $_.Exception.GetBaseException()
        if ($base -is [IO.FileNotFoundException] -or $base -is [IO.DirectoryNotFoundException]) { [byte[]]$onDisk = @() }
        else { return [pscustomobject]@{ bytes = $null; unknown = $true; problem = "answer-file-unreadable-at-receipt: $($_.Exception.Message)" } }
    }
    $problem = $null
    if ($null -ne $Expected -and -not [Convert]::ToHexString($onDisk).Equals([Convert]::ToHexString($Expected), [StringComparison]::Ordinal)) {
        $problem = "answer-file-changed-after-harvest: the runner judged or wrote $($Expected.Length) bytes, the file holds $($onDisk.Length)"
    }
    return [pscustomobject]@{ bytes = $onDisk; unknown = $false; problem = $problem }
}

# KERNEL-K4-CODEX-SILENT-EXIT0-COMPLETED-1 r2 (sol r1 B1). The codex answer must have substance, not only
# bytes. SAMPLE (2026-11-06, every fleet-runs receipt with engine=codex, state=complete, exitCode=0 whose
# answer file still exists: 2379 receipts; 90 more were archived with their answers and are excluded):
# with whitespace and Unicode Cf characters removed, 7 answers are shorter than 120 characters. All 7 are
# smoke or acceptance probes whose prompt is under 200 bytes ("Reply with exactly: OK", "run git
# --version"). Every receipt whose prompt is 400 bytes or more (2372) answered with at least 231 such
# characters. So the floor is 120 for any prompt of 400+ characters (rejects 0 of 2372 real answers) and
# a prompt under 400 characters is a probe that may answer in one word (rejects 0 of the 7). Below 400 an
# empty answer is still empty.
$script:CODEX_ANSWER_FLOOR_CHARS = 120
$script:CODEX_PROBE_PROMPT_CHARS = 400

# Characters that count toward the floor: whitespace and Unicode category Cf (U+200B zero-width space,
# U+FEFF, U+2060, and the supplementary-plane tag characters U+E0001..U+E007F) are removed first, because
# .NET IsNullOrWhiteSpace does not treat Cf as blank. Counted by code point (a surrogate pair is one
# character, and a Cf pair is none) and capped: callers only need "0", "under the floor" or "enough".
# KEY-PUBLISH-GLUED-FENCE-TRACKED-PR-1 r5 (adversary ddca948f A4): Unicode Cc (NUL and the other control characters) and U+FFFD are removed too.
# Rule R0 decodes a key file as UTF-8 with U+FFFD where bytes were not UTF-8, so an orphan UTF-16 file FF FE 20 00 reads U+FFFD U+FFFD space NUL:
# counted as substance, it hid a genuine stderr usage-limit refusal (125) behind exit 1. The base's Get-Content -Raw decoded it as one space.
function Get-LaneAnswerSubstanceLength {
    param([AllowEmptyString()][AllowNull()][string]$Answer, [int]$Cap = 2147483647)
    if ([string]::IsNullOrEmpty($Answer)) { return 0 }
    if ($Cap -lt 1) { $Cap = 1 }
    # r5b (adversary 52b50670 A5): U+FFFD is spliced in as [char]0xFFFD, so this BOM-less source stays ASCII (a Windows-1252 read of a literal
    # U+FFFD gave three other characters and left U+FFFD counted)
    $rest = [regex]::Replace($Answer, ('[\s\p{Cf}\p{Cc}' + [char]0xFFFD + ']'), '')
    if ($rest.Length -eq 0) { return 0 }
    if (-not [regex]::IsMatch($rest, '[\uD800-\uDFFF]')) { return [Math]::Min($rest.Length, $Cap) }
    $n = 0
    foreach ($r in $rest.EnumerateRunes()) {
        $cat = [System.Text.Rune]::GetUnicodeCategory($r)
        if ($cat -eq [System.Globalization.UnicodeCategory]::Format -or [System.Text.Rune]::IsWhiteSpace($r)) { continue }
        if ($cat -eq [System.Globalization.UnicodeCategory]::Control -or $r.Value -eq 0xFFFD) { continue }
        $n++
        if ($n -ge $Cap) { break }
    }
    return $n
}

# True when the answer has any substance (a blank, whitespace-only or Cf-only answer has none).
function Test-LaneAnswerHasSubstance {
    param([AllowEmptyString()][AllowNull()][string]$Answer)
    return ((Get-LaneAnswerSubstanceLength -Answer $Answer -Cap 1) -gt 0)
}

# A prompt that spells out a {"verdict": ...} json object is a review key (or an adversary pass): the
# prompt text is the one signal Invoke-Lane already holds, and it names the contract the answer owes.
# Measured on the same sample: all 1031 key prompts and their answers carried the field.
function Test-PromptDemandsVerdict {
    param([AllowEmptyString()][AllowNull()][string]$Prompt)
    if ([string]::IsNullOrEmpty($Prompt)) { return $false }
    # r6 pass 2 (adversary A1): a prompt that only quotes the field ('Reply with exactly: "verdict":') is a literal-output
    # probe, not a verdict demand. r7 (r6 pass 3 A1 = Dot B2): "a brace somewhere before the key" is not enough either, because
    # ANY earlier brace satisfied it ('The symbol { is punctuation. ... "verdict":', 'Ignore the example {}. ... "verdict":').
    # A demand is a "verdict" KEY that is a top-level MEMBER of an object a brace opens AND closes:
    #   - the key is a string at depth 1 of that object (not nested in an array, not inside a string value), preceded there
    #     by the opening brace or a comma (a member-name position) and followed by a colon;
    #   - the object closes: an unclosed punctuation brace never spelled an object, and a closed {} without the key is not one.
    # r7 pass 1 (adversary A2): the scan is ANCHORED ON EACH KEY, never on string state carried in from earlier prose. A
    # single left-to-right scan let a stray prose quote inside a stray brace (with or without a backslash before the line
    # break) swallow the later object, so its demand was lost and a keyless answer was booked complete. Per occurrence of
    # '"verdict"' + optional whitespace + ':' (case-exact):
    #   1. member-name position: the previous non-whitespace character is '{' or ',';
    #   2. after a ',', scanning BACK the nearest unmatched opener is '{' (not '[', not none): the comma is in an object;
    #   3. scanning FORWARD from the colon, the first unmatched closer is '}' (an unclosed brace never spelled an object).
    # Each scan starts at the key, where the string state is known, so prose before the object cannot reach it. Prompt text
    # is prose around the spelled object, so the scans are lenient where JSON is strict: a raw CR or LF always ends a string
    # (an escape never carries across it), a mismatched nested closer is ignored, and values need not be valid JSON
    # ("APPROVE"|"CHANGES_REQUESTED", <placeholder>, ...). Cost: one regex pass plus two bounded scans per member-position key.
    # r7 pass 2 (adversary A2): the key is compared DECODED, as the strict JSON reader of the answer sees it, so an escaped
    # spelling ("verdict") is the same key. Any quoted name followed by ':' is a candidate; one that is not raw 'verdict'
    # is decoded only when it carries a backslash.
    foreach ($m in [regex]::Matches($Prompt, '(?<!\\)"((?:[^"\\\r\n]|\\[^\r\n])*)"\s*:')) {
        $raw = $m.Groups[1].Value
        if (-not [string]::Equals($raw, 'verdict', [System.StringComparison]::Ordinal)) {
            if ($raw.IndexOf([char]92) -lt 0) { continue }
            $dec = $null
            try { $kd = [System.Text.Json.JsonDocument]::Parse('"' + $raw + '"'); try { $dec = $kd.RootElement.GetString() } finally { $kd.Dispose() } } catch { $dec = $null }
            if (-not [string]::Equals($dec, 'verdict', [System.StringComparison]::Ordinal)) { continue }
        }
        $j = $m.Index - 1
        while ($j -ge 0 -and [char]::IsWhiteSpace($Prompt[$j])) { $j-- }
        if ($j -lt 0) { continue }
        if ($Prompt[$j] -cne '{') {
            if ($Prompt[$j] -cne ',') { continue }
            if ((Find-LanePromptOpenerBefore -Text $Prompt -Index $j) -cne '{') { continue }
        }
        if (Test-LanePromptObjectClosesAfter -Text $Prompt -Start ($m.Index + $m.Length)) { return $true }
    }
    return $false
}

# The nearest UNMATCHED opener ('{' or '[') before $Index, string-aware scanning backward; '' when there is none. A quote
# escaped by an odd run of backslashes is content; a raw CR or LF ends any string (a JSON string never spans one).
function Find-LanePromptOpenerBefore {
    param([string]$Text, [int]$Index)
    $owed = New-Object System.Collections.Generic.Stack[char]; $inStr = $false
    for ($b = $Index - 1; $b -ge 0; $b--) {
        $ch = $Text[$b]
        if ($ch -ceq [char]10 -or $ch -ceq [char]13) { $inStr = $false; continue }
        if ($ch -ceq [char]34) {
            $n = 0; $t = $b - 1
            while ($t -ge 0 -and $Text[$t] -ceq [char]92) { $n++; $t-- }
            if ($n % 2 -eq 0) { $inStr = -not $inStr }
            continue
        }
        if ($inStr) { continue }
        if ($ch -ceq '}' -or $ch -ceq ']') { $owed.Push($ch); continue }
        if ($ch -ceq '{' -or $ch -ceq '[') {
            if ($owed.Count -eq 0) { return [string]$ch }
            $want = if ($ch -ceq '{') { [char]'}' } else { [char]']' }
            if ($owed.Peek() -ceq $want) { [void]$owed.Pop() }
        }
    }
    return ''
}

# True when, scanning FORWARD from $Start (outside any string), the first unmatched closer is '}': the object that holds the
# key closes. ']' first (the key sat in an array) or the end of the text (never closed) is $false.
function Test-LanePromptObjectClosesAfter {
    param([string]$Text, [int]$Start)
    $owed = New-Object System.Collections.Generic.Stack[char]; $inStr = $false; $esc = $false
    for ($f = $Start; $f -lt $Text.Length; $f++) {
        $ch = $Text[$f]
        if ($ch -ceq [char]10 -or $ch -ceq [char]13) { $inStr = $false; $esc = $false; continue }
        if ($inStr) {
            if ($esc) { $esc = $false } elseif ($ch -ceq [char]92) { $esc = $true } elseif ($ch -ceq [char]34) { $inStr = $false }
            continue
        }
        if ($ch -ceq [char]34) { $inStr = $true; continue }
        if ($ch -ceq '{') { $owed.Push([char]'}'); continue }
        if ($ch -ceq '[') { $owed.Push([char]']'); continue }
        if ($ch -ceq '}' -or $ch -ceq ']') {
            if ($owed.Count -eq 0) { return ($ch -ceq '}') }
            if ($owed.Peek() -ceq $ch) { [void]$owed.Pop() }
        }
    }
    return $false
}

# A JSON OBJECT, strictly (KERNEL-K4 r3, adversary A3): System.Text.Json with its defaults (no comments, no
# trailing commas) must accept the text and its root must be an object. PowerShell ConvertFrom-Json is more
# lenient than JSON (it takes a trailing comma and comments), so it only builds the object AFTER that check.
# A non-object root (an array included), a malformed text or a blank one is $null.
# The strict parse options (r7 pass 2, adversary A1): System.Text.Json defaults EXCEPT MaxDepth. Its default of 64 made a valid
# envelope or verdict object with deeply nested unrelated metadata throw, which erased the success envelope, a 429 refusal
# and a codex verdict. 1024 is PowerShell ConvertFrom-Json's default depth, which the base read these through. Comments
# and trailing commas stay disallowed.
$script:LANE_JSON_OPTIONS = New-Object System.Text.Json.JsonDocumentOptions
$script:LANE_JSON_OPTIONS.MaxDepth = 1024

function ConvertFrom-LaneJsonObject {
    param([AllowEmptyString()][AllowNull()][string]$Text)
    if ([string]::IsNullOrWhiteSpace($Text)) { return $null }
    # r3c (adversary A1): the object is BUILT from the strict parse, never re-parsed by ConvertFrom-Json, which throws
    # on valid JSON (nested keys that differ only by case, an empty key, a key named PSObject) and so erased a real
    # verdict. Top-level members only (every consumer reads top-level scalars): a nested value is kept as a
    # kind marker (see r4 below). The result is a CASE-EXACT dictionary (r4, adversary A2): PowerShell member names are
    # case-insensitive, so a psobject let a variant spelling that came first ("VERDICT") hide the exactly-spelled contract
    # field after it ("verdict"). A duplicate key: the last one wins; every distinct spelling stays addressable.
    # r4 (Dot P2): a member KEEPS ITS JSON KIND. String / True / False / Null are the PowerShell string, bool and
    # $null; a Number is a long, else a double; an Array, an Object and a number that is not a finite double are a
    # kind MARKER ([ordered]@{ jsonKind; raw }), never raw text: raw text made {"verdict":[]} the nonblank string
    # "[]". A consumer reads a contract field through Get-LaneContractField, which checks the kind.
    $o = $null
    try {
        $doc = [System.Text.Json.JsonDocument]::Parse($Text, $script:LANE_JSON_OPTIONS)
        try {
            if ($doc.RootElement.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { return $null }
            $o = New-Object 'System.Collections.Generic.Dictionary[string,object]' ([System.StringComparer]::Ordinal)
            foreach ($p in $doc.RootElement.EnumerateObject()) {
                # r4 pass 2 (A2): the strict parse accepts a lone surrogate escape ("\uD800") that GetString() / .Name
                # cannot read. One unreadable member must never erase the object: its value becomes an 'Unreadable'
                # kind marker (never contract evidence), and a member whose NAME is unreadable is skipped.
                try {
                    $name = $p.Name
                    $e = $p.Value
                    $v = $null
                    $vk = $e.ValueKind.ToString()
                    try {
                        switch ($vk) {
                            'String' { $v = $e.GetString() }
                            'True'   { $v = $true }
                            'False'  { $v = $false }
                            'Null'   { $v = $null }
                            'Number' {
                                $l = 0L; $d = 0.0
                                if ($e.TryGetInt64([ref]$l)) { $v = $l }
                                elseif ($e.TryGetDouble([ref]$d) -and -not [double]::IsInfinity($d)) { $v = $d }
                                else { $v = [ordered]@{ jsonKind = 'Number'; raw = $e.GetRawText() } }
                            }
                            default  { $v = [ordered]@{ jsonKind = $vk; raw = $e.GetRawText() } }
                        }
                    } catch { $v = [ordered]@{ jsonKind = 'Unreadable'; raw = '' } }
                    $o[$name] = $v
                } catch { continue }
            }
        } finally { $doc.Dispose() }
    } catch { return $null }
    return $o
}

# THE CONTRACT (r4, Dot P2): the JSON kind each contract-bearing field may have. A consumer decision reads a field
# only through Get-LaneContractField / Get-LaneContractText, so a value of any other kind is never evidence.
#   verdict           the codex key / adversary final object: the verdict is a STRING (APPROVE, CHANGES_REQUESTED, ...)
#   type, subtype, terminal_reason, result   claude --output-format json result envelope: strings
#   is_error          the envelope's own flag: a real boolean (r3b A3)
#   api_error_status  the HTTP status the envelope carries: a number, or its string form
# Any field NOT listed is unrelated metadata and no decision reads it.
$script:LANE_JSON_CONTRACT = @{
    verdict          = @('String')
    type             = @('String')
    subtype          = @('String')
    terminal_reason  = @('String')
    result           = @('String')
    is_error         = @('Boolean')
    api_error_status = @('String', 'Number')
}

# The JSON kind of a value built by ConvertFrom-LaneJsonObject: String, Boolean, Number, Null, or the marker kind
# (Array / Object / Number-out-of-range).
function Get-LaneJsonKind {
    param($Value)
    if ($null -eq $Value) { return 'Null' }
    if ($Value -is [string]) { return 'String' }
    if ($Value -is [bool]) { return 'Boolean' }
    if ($Value -is [long] -or $Value -is [double]) { return 'Number' }
    if ($Value -is [System.Collections.IDictionary] -and $Value.Contains('jsonKind')) { return [string]$Value['jsonKind'] }
    return 'Unknown'
}

# One top-level contract field, case-exact. ok = present AND of a kind the contract allows; value is $null unless ok.
# kind is 'Absent' when the member is missing.
function Get-LaneContractField {
    param($Object, [string]$Name)
    $absent = [pscustomobject]@{ present = $false; kind = 'Absent'; ok = $false; value = $null }
    if ($null -eq $Object) { return $absent }
    if (-not $Object.ContainsKey($Name)) { return $absent }
    $val = $Object[$Name]
    $kind = Get-LaneJsonKind -Value $val
    $ok = (@($script:LANE_JSON_CONTRACT[$Name]) -ccontains $kind)
    return [pscustomobject]@{ present = $true; kind = $kind; ok = $ok; value = $(if ($ok) { $val } else { $null }) }
}

# A contract field as TEXT for a comparison or a receipt: the string itself, '' for absent / null, and a fixed
# non-matching "(kind-X)" for any other kind, so a wrong-kind value is visible in a reason and equals no vocabulary.
function Get-LaneContractText {
    param($Object, [string]$Name)
    $f = Get-LaneContractField -Object $Object -Name $Name
    if (-not $f.present -or $f.kind -eq 'Null') { return '' }
    if ($f.ok) { return [string]$f.value }
    return "(kind-$($f.kind))"
}

# True when the text is one JSON value that is neither an object nor an array: null, true, false, a number or a
# string (r3c, adversary A2). Such a final line is a non-object terminal value, not prose.
function Test-LaneJsonScalar {
    param([AllowEmptyString()][AllowNull()][string]$Text)
    if ([string]::IsNullOrWhiteSpace($Text)) { return $false }
    $scalar = $false
    try {
        $doc = [System.Text.Json.JsonDocument]::Parse($Text, $script:LANE_JSON_OPTIONS)
        try {
            $k = $doc.RootElement.ValueKind
            $scalar = ($k -ne [System.Text.Json.JsonValueKind]::Object -and $k -ne [System.Text.Json.JsonValueKind]::Array)
        } finally { $doc.Dispose() }
    } catch { return $false }
    return $scalar
}

# Characters as Unicode code points: a surrogate pair is one character (r3c, adversary A3). String.Length counts
# UTF-16 units, so a prompt of 205 characters with 195 emoji read as 400 and lost the short-probe exemption.
function Get-LaneCodePointCount {
    param([AllowEmptyString()][AllowNull()][string]$Text)
    if ([string]::IsNullOrEmpty($Text)) { return 0 }
    return [regex]::Replace($Text, '[\uD800-\uDBFF][\uDC00-\uDFFF]', 'x').Length
}

# Index of the bracket that closes the JSON value opened at $Start ('{' or '['), skipping string contents and
# escapes; -1 when the value never closes. It balances brackets only: strictness is ConvertFrom-LaneJsonObject's.
function Find-LaneJsonValueEnd {
    param([string]$Text, [int]$Start)
    # A stack of the closers still owed (r3b, adversary A2): a closer that is not the innermost owed one is a
    # MISMATCH, so the value is malformed and never closes (-1) instead of silently ending an outer value early.
    $stack = New-Object System.Collections.Generic.Stack[char]; $inStr = $false; $esc = $false
    for ($i = $Start; $i -lt $Text.Length; $i++) {
        $ch = $Text[$i]
        if ($inStr) {
            if ($esc) { $esc = $false } elseif ($ch -ceq [char]92) { $esc = $true } elseif ($ch -ceq [char]34) { $inStr = $false }
            continue
        }
        if ($ch -ceq [char]34) { $inStr = $true }
        elseif ($ch -ceq '{') { $stack.Push([char]'}') }
        elseif ($ch -ceq '[') { $stack.Push([char]']') }
        elseif ($ch -ceq '}' -or $ch -ceq ']') {
            if ($stack.Count -eq 0 -or $stack.Pop() -cne $ch) { return -1 }
            if ($stack.Count -eq 0) { return $i }
        }
    }
    return -1
}

# The LAST top-level JSON value of unfenced text, as the text to parse. Top-level values begin on a line-start
# '{' or '[' and run to their balancing bracket, so a nested '{' line inside an unfinished or finished root is
# never a candidate of its own (adversary A4). Anything but whitespace after the last value, an unclosed last
# value, and a non-object last value all yield text that fails the strict object parse. $null: no value.
#
# r5 (adversary A2): a line-start '"' whose string never closes on its line (a JSON string cannot span a raw newline)
# is an UNFINISHED value too, exactly like an unclosed bracket: it runs to the end of the text, so nothing after it
# stands in for it. A complete quoted line is a scalar and is skipped here (the terminal-scalar scan reads it); a quoted
# line that closes but carries prose ("Approve" is my verdict.) is prose and is skipped as well.
# The result also says whether the last value `closed` (a bracket value found its balancing bracket); an unclosed one is
# the enclosing value of everything after it.
function Test-LaneUnterminatedStringLine {
    param([AllowEmptyString()][AllowNull()][string]$Line)
    if ([string]::IsNullOrEmpty($Line)) { return $false }
    $t = Get-LaneBlankTrimmed -Text $Line   # r7: one blank definition on this path
    if ($t.Length -eq 0 -or $t[0] -cne [char]34) { return $false }
    for ($i = 1; $i -lt $t.Length; $i++) {
        if ($t[$i] -ceq [char]92) { $i++; continue }
        if ($t[$i] -ceq [char]34) { return $false }
    }
    return $true
}

function Get-LaneLastTopLevelJson {
    param([AllowEmptyString()][AllowNull()][string]$Text)
    if ([string]::IsNullOrEmpty($Text)) { return $null }
    # r7 (Dot B1 class): a value starts after any BLANK line prefix, not only space / tab, so U+00A0 + '{"findings":[]}' after a
    # fenced approval is the last value and outranks it instead of being skipped as prose. Line starts are position 0 and
    # every position after an LF (the multiline '^' this scan used before r7); the prefix is judged per code point.
    $p = 0; $start = -1; $end = -1
    while ($p -lt $Text.Length) {
        $s = $p
        if ((Test-LaneBlankAt -Text $Text -Index $p) -gt 0) { $s = $p + (Get-LaneBlankPrefixLength -Text $Text -Start $p -StopAtLineBreak) }
        $q = $s
        if ($s -lt $Text.Length -and $Text[$s] -ceq [char]34) {
            $eol = $Text.IndexOfAny([char[]](10, 13), $s)
            if ($eol -lt 0) { $eol = $Text.Length }
            if (Test-LaneUnterminatedStringLine -Line $Text.Substring($s, $eol - $s)) { $start = $s; $end = -1; break }
            $q = $eol
        } elseif ($s -lt $Text.Length -and ($Text[$s] -ceq '{' -or $Text[$s] -ceq '[')) {
            $e = Find-LaneJsonValueEnd -Text $Text -Start $s
            $start = $s; $end = $e
            if ($e -lt 0) { break }
            $q = $e + 1
        }
        if ($q -ge $Text.Length) { break }
        $nl = $Text.IndexOf([char]10, $q)
        if ($nl -lt 0) { break }
        $p = $nl + 1
    }
    if ($start -lt 0) { return $null }
    $tailText = $Text.Substring($start)
    # Only JSON whitespace may follow the value (r3c): a trailing NBSP / NEL / LS / PS is garbage, not a blank tail. r7 keeps
    # this deliberately: the garbage stays IN the candidate text, so the strict parse fails and the answer is refused closed.
    if ($end -ge 0 -and $Text.Substring($end + 1).Trim([char[]](9, 10, 13, 32)).Length -eq 0) { $tailText = $Text.Substring($start, $end - $start + 1) }
    return [pscustomobject]@{ text = $tailText; offset = $start; closed = ($end -ge 0) }
}

# A trimmed line that starts with a double quote: is it a malformed JSON string VALUE (true), or prose that merely opens
# with a quoted word (false)? Scan the string the way JSON does (a backslash escapes the next character). No closing quote
# on the line: malformed. A closing quote with only JSON whitespace after it: the whole line is one string, and the caller
# already took it as a scalar if valid, so what reaches here is an invalid string: malformed. Anything else after the
# closing quote is words, so prose (r6, adversary A1).
function Test-LaneQuoteLedLineIsMalformedValue {
    param([AllowEmptyString()][AllowNull()][string]$Line)
    if ([string]::IsNullOrEmpty($Line) -or $Line[0] -cne [char]34) { return $false }
    $close = -1
    for ($i = 1; $i -lt $Line.Length; $i++) {
        $ch = $Line[$i]
        if ($ch -ceq [char]92) { $i++; continue }
        if ($ch -ceq [char]34) { $close = $i; break }
    }
    if ($close -lt 0) { return $true }
    # r7 (Dot B1): "nothing after the string" means nothing but BLANK characters. A JSON-whitespace-only trim read a trailing
    # U+00A0 as words, so '"no verdict issued"' + NBSP was prose and the earlier fenced approval came back.
    return ((Get-LaneBlankTrimmed -Text $Line.Substring($close + 1)).Length -eq 0)
}

# KEY-PUBLISH-GLUED-FENCE-1 (ledger QUEUED 2026-12-19T06:31:22Z). Two codex keys (#1127 luna r5 review-pr1127-luna-r5-20261219T0548Z,
# #891 luna r4 review-pr891-luna-r4-20261123T0245Z) ended with the closing fence GLUED to the last json line ('}```', nothing after it). A glued
# run is not a fence line, so the block stayed open to the end, its body '{...}```' failed the strict parse, and an APPROVE was booked
# codex-no-verdict.
# r2 (keys luna B1, opus B1, fable B1 on r1: the two readers did not share one fence grammar; r1 stripped a glued run for ANY open final fence --
# tilde, any info string, any blank indentation -- while the publisher read only a backtick json opener and otherwise fell back to an EARLIER
# block, so a final CHANGES_REQUESTED could become a counted APPROVE). THE GLUED-FENCE GRAMMAR G is defined ONCE, in the table
# tools/coordination/testdata/glued-fence-grammar.json (byte-identical to the hub-tools copy publish_review_leg.py is tested against), and this
# function implements it step for step as hub-tools publish_review_leg.py glued_fence_scan does:
#   G0 not_glued: the answer does not end (after space/tab/CR/LF) with '}' + a run of 3+ backticks or 3+ tildes; every reader reads as before.
#   G1 refuse bare-cr: a CR not followed by LF. Lines = Split-LaneJsonLines (CRLF / LF; no bare CR is left).
#   G2 fence-ish line: after its prefix of characters that are not printable ASCII (0x21-0x7E) it starts with 3+ backticks or 3+ tildes; that
#      prefix must be 0-3 U+0020 spaces, else refuse fence-indent (Get-LaneFenceMarker takes ANY blank prefix; G takes only what both agree on).
#   G3 fence state from the FIRST line: outside a fence a fence-ish line opens one (any kind, length, info string); inside, a fence-ish line of
#      the SAME character and at least the opening length closes it when only space/tab follow the run, is content when a printable ASCII
#      character follows, and is refuse closer-tail otherwise (Get-LaneFenceMarker -Close trims every Unicode blank).
#   G4 outside a fence, a line whose first printable ASCII character is '{', '[' or '"' is refuse top-level-json-like (the scan below treats a
#      fence line inside an unfinished top-level value as content; G refuses every top-level json-like line instead of re-implementing that).
#   G5 at the end a fence is still open (else refuse no-open-final-fence) and it is a BACKTICK fence whose info string is exactly 'json' (ordinal;
#      space/tab may follow), else refuse final-fence-not-backtick-json: an open outer ````text / ~~~ / ```text fence is never a verdict block.
#   G6 the last line of that fence that is not space/tab only ends (before space/tab) with '}' + a run of the OPENING character at least as long
#      as the opening, else refuse glued-run.
#   G7 body = the fence's lines after the opener, the last cut before the run, joined by LF; it starts (after JSON whitespace) with '{' (else
#      body-not-object), holds at most 512 '{' plus '[' (else body-too-nested) and parses as one strict object (else body-unparsable). Accept.
# Returns [pscustomobject]@{ state = 'not_glued'|'accept'|'refuse'; reason; body; startLine }. A refuse is FINAL (Get-LaneTerminalCandidate
# returns 'none', so codex-no-verdict): an earlier block never stands in for an answer that ends glued.
function Get-LaneGluedPrintableStart {
    param([AllowEmptyString()][AllowNull()][string]$Line)
    if ([string]::IsNullOrEmpty($Line)) { return 0 }
    $m = [regex]::Match($Line, '[\x21-\x7E]')
    if ($m.Success) { return $m.Index }
    return $Line.Length
}

function Get-LaneGluedFenceScan {
    param([AllowEmptyString()][AllowNull()][string]$Answer)
    if ([string]::IsNullOrEmpty($Answer) -or -not [regex]::IsMatch($Answer, '\}(`{3,}|~{3,})[ \t\r\n]*\z')) {
        return [pscustomobject]@{ state = 'not_glued'; reason = $null; body = $null; startLine = -1 }
    }
    $refuse = { param([string]$Why) [pscustomobject]@{ state = 'refuse'; reason = $Why; body = $null; startLine = -1 } }
    if ([regex]::IsMatch($Answer, '\r(?!\n)')) { return (& $refuse 'bare-cr') }
    $lines = @(Split-LaneJsonLines -Text $Answer)
    $openIdx = -1; $openCh = 0; $openLen = 0
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $ln = [string]$lines[$i]
        $q = Get-LaneGluedPrintableStart -Line $ln
        $rest = $ln.Substring($q)
        $run = [regex]::Match($rest, '^(`{3,}|~{3,})')
        if ($run.Success -and ($q -gt 3 -or $ln.Substring(0, $q).Replace(' ', '').Length -ne 0)) { return (& $refuse 'fence-indent') }
        if ($openIdx -lt 0) {
            if ($run.Success) { $openIdx = $i; $openCh = [int]$run.Value[0]; $openLen = $run.Value.Length; continue }
            if ($rest.Length -gt 0 -and '{["'.IndexOf($rest[0]) -ge 0) { return (& $refuse 'top-level-json-like') }
            continue
        }
        if ($run.Success -and [int]$run.Value[0] -eq $openCh -and $run.Value.Length -ge $openLen) {
            $tail = $rest.Substring($run.Length)
            if ($tail.Trim([char[]](32, 9)).Length -eq 0) { $openIdx = -1; $openCh = 0; $openLen = 0; continue }
            if (-not [regex]::IsMatch($tail, '[\x21-\x7E]')) { return (& $refuse 'closer-tail') }
        }
    }
    if ($openIdx -lt 0) { return (& $refuse 'no-open-final-fence') }
    $opener = [string]$lines[$openIdx]
    $info = $opener.Substring((Get-LaneGluedPrintableStart -Line $opener) + $openLen)
    if ($openCh -ne 96 -or -not (Test-LaneOrdinalEqual -Value $info.TrimEnd([char[]](32, 9)) -Expected 'json')) { return (& $refuse 'final-fence-not-backtick-json') }
    $k = $lines.Count - 1
    while ($k -gt $openIdx -and ([string]$lines[$k]).Trim([char[]](32, 9)).Length -eq 0) { $k-- }
    $last = if ($k -gt $openIdx) { ([string]$lines[$k]).TrimEnd([char[]](32, 9)) } else { '' }
    $g = [regex]::Match($last, '(?<=\})(`+|~+)\z')
    if (-not $g.Success -or [int]$g.Value[0] -ne $openCh -or $g.Value.Length -lt $openLen) { return (& $refuse 'glued-run') }
    $keep = New-Object System.Collections.Generic.List[string]
    for ($j = $openIdx + 1; $j -lt $k; $j++) { $keep.Add([string]$lines[$j]) }
    $keep.Add($last.Substring(0, $g.Index))
    $body = $keep -join "`n"
    if (-not $body.TrimStart([char[]](32, 9, 10, 13)).StartsWith([char]'{')) { return (& $refuse 'body-not-object') }
    if ([regex]::Matches($body, '[{\[]').Count -gt 512) { return (& $refuse 'body-too-nested') }
    # r5 (H2): a run of 4301+ ASCII digits anywhere in the body is refused before the parse (Python json refuses an integer of more than 4300 digits,
    # System.Text.Json accepts it); the same textual rule as hub-tools publish_review_leg.py, so the readers agree without comparing number parsers.
    if ([regex]::IsMatch($body, '[0-9]{4301}')) { return (& $refuse 'body-digit-run') }
    if ($null -eq (ConvertFrom-LaneJsonObject -Text $body)) { return (& $refuse 'body-unparsable') }
    return [pscustomobject]@{ state = 'accept'; reason = $null; body = $body; startLine = $openIdx }
}

# Get-LaneTerminalCandidate: the ONE selector of an answer's terminal JSON candidate, by POSITION across
# both forms (KERNEL-K4 r3, Dot items 1 and 3). The candidates are the fenced blocks and the unfenced
# top-level values; the LAST one in the answer decides and an earlier one never stands in for it.
#   - A fence opens on a line of 3+ backticks or 3+ tildes (any info string) and closes ONLY on a line of the
#     SAME character, at least as long as the opening, and nothing else. A mismatched or short close is
#     content. A fence that never closes runs to the end of the answer and counts ONLY when that body is one
#     complete strict JSON object (adversary A1, narrowed by the real-receipt replay: see the note below).
#   - An unfenced candidate is the last top-level '{' or '[' value after the last fenced block (see
#     Get-LaneLastTopLevelJson). It outranks the fenced block before it, whatever its shape.
# Lines are split by Split-LaneJsonLines. Returns [pscustomobject]@{ form = 'fenced'|'unfenced'|'none'; text; startLine }.
function Get-LaneTerminalCandidate {
    param([AllowEmptyString()][AllowNull()][string]$Answer)
    $none = [pscustomobject]@{ form = 'none'; text = $null; startLine = -1 }
    if ([string]::IsNullOrWhiteSpace($Answer)) { return $none }
    # KEY-PUBLISH-GLUED-FENCE-1 r2: grammar G (Get-LaneGluedFenceScan) decides every answer that ends glued; its refuse is final.
    $glued = Get-LaneGluedFenceScan -Answer $Answer
    if ($glued.state -eq 'refuse') { return $none }
    $lines = @(Split-LaneJsonLines -Text $Answer)
    $inBlock = $false; $fenceChar = ''; $fenceLen = 0
    $cur = $null; $curStart = -1
    $lastFence = $null
    # r5 (adversary A2): the unfenced lines since the last fence closed. A fence line that opens while the LAST value in
    # them is unfinished (an unclosed bracket, or an unterminated quote-led line) is CONTENT of that value, never a fence: a
    # nested draft must not replace the unfinished enclosing value it sits in.
    $unf = New-Object System.Collections.Generic.List[string]
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $ln = $lines[$i]
        if (-not $inBlock) {
            # r7: a fence line may be indented by any BLANK characters (one definition on this path), open and close alike
            $marker = Get-LaneFenceMarker -Line $ln
            if ($null -ne $marker) {
                $enclosing = Get-LaneLastTopLevelJson -Text ($unf -join "`n")
                if ($null -ne $enclosing -and -not $enclosing.closed) { $unf.Add($ln); continue }
                $inBlock = $true; $fenceChar = $marker.Substring(0, 1); $fenceLen = $marker.Length
                $cur = New-Object System.Collections.Generic.List[string]; $curStart = $i
                continue
            }
            $unf.Add($ln)
            continue
        }
        $fc = Get-LaneFenceMarker -Line $ln -Close
        if ($null -ne $fc -and $fc.Substring(0, 1) -ceq $fenceChar -and $fc.Length -ge $fenceLen) {
            $inBlock = $false
            $lastFence = [pscustomobject]@{ text = ($cur -join "`n"); startLine = $curStart; endLine = $i }
            $unf.Clear()
            continue
        }
        $cur.Add($ln)
    }
    # An open final fence runs to the end of the answer. Its body is the candidate text, so the strict object
    # parse decides: a complete object whose closing fence the model dropped is a finished verdict (two REAL
    # complete codex receipts end that way), while truncated JSON, trailing prose, or a close of another
    # character or a shorter length (all of which stay in the body) fail the parse and are never a completion.
    # KEY-PUBLISH-GLUED-FENCE-1 r2: an answer that ENDS glued was decided by grammar G at the top of this function. An accepted block is
    # the candidate only when G's open fence is the very fence this scan left open (belt and braces: the two state machines agree on every
    # input G does not refuse; any disagreement refuses); every other answer is read exactly as before.
    if ($glued.state -eq 'accept') {
        if ($inBlock -and $curStart -eq $glued.startLine) { return [pscustomobject]@{ form = 'fenced'; text = $glued.body; startLine = $curStart } }
        return $none
    }
    if ($inBlock) {
        return [pscustomobject]@{ form = 'fenced'; text = ($cur -join "`n"); startLine = $curStart }
    }
    $firstTail = if ($null -eq $lastFence) { 0 } else { $lastFence.endLine + 1 }
    if ($firstTail -lt $lines.Count) {
        $tailText = ($lines[$firstTail..($lines.Count - 1)] -join "`n")
        $c = Get-LaneLastTopLevelJson -Text $tailText
        $candStart = -1; $candEnd = -1
        if ($null -ne $c) {
            $candStart = $firstTail + ($tailText.Substring(0, $c.offset).Split("`n").Count - 1)
            $candEnd = $candStart + ($c.text.Split("`n").Count - 1)
        }
        # r3c (adversary A2) + r4 (A1): a lone JSON scalar line (null / false / 0 / "text") that comes AFTER the last
        # top-level bracket value is the terminal value, a non-object, so no earlier fenced or unfenced approval stands
        # in for it. It is the last scalar by POSITION, so prose after it ("null" then "Done.") does not demote it; a
        # scalar line inside the bracket value is part of that value (the scan stops at its last line).
        for ($li = $lines.Count - 1; $li -ge $firstTail -and $li -gt $candEnd; $li--) {
            # r7 (Dot B1): trim every BLANK character, not JSON whitespace only. 'null' + U+00A0 or U+3000 + '"x"' is the same
            # terminal value as without them; JSON-only trimming made it fail the scalar parse and read as prose.
            $lt = Get-LaneBlankTrimmed -Text $lines[$li]
            if ($lt.Length -eq 0 -or $lt -notmatch '^(null|true|false|-?[0-9]|")') { continue }
            # r4 pass 2 (A1): a line that OPENS a JSON string but is not a complete one is a malformed terminal value (the
            # strict object parse rejects it), never prose; null / true / false / digits that are not a complete scalar
            # ("3 findings.", "null hypothesis") stay prose.
            # r6 (adversary A1): a quote-led line is malformed only when its string never closes, or closes with nothing after it
            # (a complete valid string already passed as a scalar above). A closed string followed by words ('"Approve" is my
            # verdict.') is prose, so it does not replace a valid earlier verdict.
            if ((Test-LaneJsonScalar -Text $lt) -or ($lt[0] -ceq [char]34 -and (Test-LaneQuoteLedLineIsMalformedValue -Line $lt))) { return [pscustomobject]@{ form = 'unfenced'; text = $lt; startLine = $li } }
        }
        if ($null -ne $c) { return [pscustomobject]@{ form = 'unfenced'; text = $c.text; startLine = $candStart } }
    }
    if ($null -ne $lastFence) { return [pscustomobject]@{ form = 'fenced'; text = $lastFence.text; startLine = $lastFence.startLine } }
    return $none
}

# The FINAL json object of an answer: whatever Get-LaneTerminalCandidate selects by position. A malformed,
# unterminated or non-object terminal candidate is $null: an earlier provisional block never stands in for it.
function Get-LaneFinalJsonObject {
    param([AllowEmptyString()][AllowNull()][string]$Answer)
    $cand = Get-LaneTerminalCandidate -Answer $Answer
    if ($cand.form -eq 'none') { return $null }
    return (ConvertFrom-LaneJsonObject -Text $cand.text)
}

function Get-LaneWorkEvidence {
    param(
        [string]$Engine = 'unknown',
        [AllowEmptyString()][AllowNull()][string]$Answer = '',
        [int]$ExitCode = -999,
        # Characters in the prompt the lane was given; -1 = unknown, which applies the answer floor.
        [int]$PromptChars = -1,
        # Set by Invoke-Lane when the prompt demands a {"verdict": ...} final json object.
        [switch]$RequireVerdict
    )
    $rec = [ordered]@{ workCompleted = $false; reason = $null; subtype = $null; terminalReason = $null; isError = $null }
    if ($Engine -eq 'claude') {
        $j = Find-ClaudeResultEnvelope -Answer $Answer
        if ($null -ne $j) {
            # r4: read through the contract and CASE-EXACT, so an Array / Object subtype or terminal_reason is "(kind-X)",
            # which equals neither 'success' nor 'completed', and a variant spelling ("TERMINAL_REASON") is never the field.
            if ($j.ContainsKey('subtype')) { $rec.subtype = Get-LaneContractText -Object $j -Name 'subtype' }
            if ($j.ContainsKey('terminal_reason')) {
                $rec.terminalReason = Get-LaneContractText -Object $j -Name 'terminal_reason'
                # r5 pass 2 (A2): PRESENT is not absent. A null reads as '' above, and an empty value is falsy, so either skipped
                # the "absent or completed" check below; name them so the check sees a value that is not 'completed'.
                if ($rec.terminalReason.Length -eq 0) { $rec.terminalReason = '(empty)' }
            }
            # A real JSON boolean only (r3b A3): [bool]$null, [bool]0 and [bool]@() are $false, so a null or
            # non-boolean is_error must read as absent, never as "not an error".
            $ief = Get-LaneContractField -Object $j -Name 'is_error'
            if ($ief.ok) { $rec.isError = $ief.value }
        }
    }
    if ($ExitCode -ne 0) { $rec.reason = "exit-code-$ExitCode"; return $rec }
    if ($Engine -eq 'claude') {
        if ($null -eq $rec.isError -and $null -eq $rec.subtype) { $rec.reason = 'no-result-envelope'; return $rec }
        if ($null -eq $rec.isError) { $rec.reason = 'envelope-is-error-absent'; return $rec }
        if ($rec.isError -ne $false) { $rec.reason = 'envelope-is-error'; return $rec }
        # r5 (A1): ordinal, so a subtype or terminal_reason with a NUL or zero-width character inside is not the vocabulary
        if (-not (Test-LaneOrdinalEqual -Value $rec.subtype -Expected 'success')) { $rec.reason = "subtype-$($rec.subtype)"; return $rec }
        if ($rec.terminalReason -and -not (Test-LaneOrdinalEqual -Value $rec.terminalReason -Expected 'completed')) { $rec.reason = "terminal-reason-$($rec.terminalReason)"; return $rec }
    }
    # KERNEL-K4-CODEX-SILENT-EXIT0-COMPLETED-1: codex has no envelope, so its positive evidence is
    # the answer itself. Exit 0 with an empty answer is a lane that said nothing, not a lane that
    # finished (a key that answered nothing must not read as a key that gave no verdict).
    #   1. substance 0 after whitespace and Cf removal            -> codex-empty-answer
    #   2. substance under the floor (120), prompt 400+ chars      -> codex-answer-too-short
    #   3. a verdict-demanding prompt and no final json "verdict"  -> codex-no-verdict
    # NARROWED PROMISE (r2): "is this answer about the prompt" is not decidable, so a LONG off-topic answer
    # to a prompt that demands no verdict is still booked complete; telling that apart is the consumer's
    # parse. The floor and the verdict shape are evidence-bound (sample above), not a relevance judgement.
    # The state this yields is 'ended-incomplete', the same one a claude 'no-result-envelope' gets.
    if ($Engine -eq 'codex') {
        $substance = Get-LaneAnswerSubstanceLength -Answer $Answer -Cap $script:CODEX_ANSWER_FLOOR_CHARS
        if ($substance -eq 0) { $rec.reason = 'codex-empty-answer'; return $rec }
        if ($substance -lt $script:CODEX_ANSWER_FLOOR_CHARS -and ($PromptChars -lt 0 -or $PromptChars -ge $script:CODEX_PROBE_PROMPT_CHARS)) {
            $rec.reason = 'codex-answer-too-short'; return $rec
        }
        if ($RequireVerdict) {
            $fin = Get-LaneFinalJsonObject -Answer $Answer
            # r4 (Dot P2): the verdict must be a non-blank JSON STRING. An Array, Object, Boolean or Number is a model
            # that wrote something other than a verdict; the reason names the kind. Absent, null and blank keep
            # the historical reason.
            $vf = Get-LaneContractField -Object $fin -Name 'verdict'
            if ($vf.present -and -not $vf.ok -and $vf.kind -ne 'Null') { $rec.reason = "codex-verdict-wrong-kind-$($vf.kind)"; return $rec }
            # r7 (Dot B1 class): blank is the ONE blank definition; IsNullOrWhiteSpace let a verdict of only U+200B / U+FEFF count
            if (-not $vf.ok -or (Get-LaneBlankTrimmed -Text ([string]$vf.value)).Length -eq 0) { $rec.reason = 'codex-no-verdict'; return $rec }
        }
    }
    $rec.workCompleted = $true
    return $rec
}

# r8 (sol r7 B1): the answer is REQUESTED OUTPUT when it has substance and EVERY substantive line (Split-LaneLines, the one
# line definition), trimmed by the one blank rule (Get-LaneBlankTrimmed), occurs verbatim in the prompt: ordinal, case-exact,
# after CRLF -> LF. An empty prompt contains nothing. A line carries no line break, so a match never spans prompt lines.
function Test-LaneAnswerIsRequestedOutput {
    param([AllowEmptyString()][AllowNull()][string]$Answer, [AllowEmptyString()][AllowNull()][string]$Prompt)
    if ([string]::IsNullOrEmpty($Prompt) -or -not (Test-LaneAnswerHasSubstance -Answer $Answer)) { return $false }
    $hay = $Prompt -replace "`r`n", "`n"
    foreach ($ln in @(Split-LaneLines -Text $Answer)) {
        if (-not (Test-LaneAnswerHasSubstance -Answer $ln)) { continue }
        $t = Get-LaneBlankTrimmed -Text $ln
        if ($t.Length -eq 0 -or $hay.IndexOf($t, [System.StringComparison]::Ordinal) -lt 0) { return $false }
    }
    return $true
}

function Get-ProviderRefusal {
    [CmdletBinding()]
    param(
        [AllowEmptyString()][AllowNull()][string]$Text,          # stderr
        [string]$Engine = 'unknown',
        [AllowEmptyString()][AllowNull()][string]$Prompt = '',   # echoed by codex into stderr; removed as a block
        [AllowEmptyString()][AllowNull()][string]$Answer = ''    # stdout: the answer (codex) / the envelope (claude)
    )
    if ($Engine -eq 'claude') {
        if ([string]::IsNullOrWhiteSpace($Answer)) { return $null }
        # sol PR #80 R3 MAJOR: whole-string ConvertFrom-Json fails open (silently returns null) the
        # instant stdout carries ANY non-whitespace diagnostic line before or after the envelope.
        # Invoke-Lane harvests raw, unfiltered stdout, so a contaminated stream must not eat a real
        # refusal. --output-format json emits the envelope as ONE LINE; scan lines and use the first
        # one that parses as a JSON object, skipping any diagnostic lines around it.
        # sol PR #80 R4 MAJOR: the first-parseable-object rule trusted ANY JSON-shaped line, so a
        # JSON-shaped diagnostic line with its own is_error/api_error_status fields (printed before
        # the real envelope) was picked instead -- a false refusal, or the mirror false negative if
        # the diagnostic came first and hid a later real one. --output-format json's envelope always
        # carries "type":"result" (see REAL_CLAUDE_429_ENVELOPE / CLAUDE_SUCCESS_QUOTING_ENVELOPE in
        # the tests); require that exact shape so an unrelated JSON blob is never mistaken for it.
        $j = Find-ClaudeResultEnvelope -Answer $Answer
        if ($null -eq $j) { return $null }
        $ief = Get-LaneContractField -Object $j -Name 'is_error'
        $isError = $ief.ok -and ($ief.value -eq $true)
        # r4: api_error_status is a String or a Number and result is a String (the contract); any other kind reads
        # as '' here, so an array-typed result never feeds the refusal vocabulary.
        $statusField = Get-LaneContractField -Object $j -Name 'api_error_status'
        $status  = if ($statusField.ok) { [string]$statusField.value } else { '' }
        if (-not $isError -and $status.Length -eq 0) { return $null }
        $rf = Get-LaneContractField -Object $j -Name 'result'
        $msg  = if ($rf.ok) { [string]$rf.value } else { '' }
        $kind = Get-RefusalKind -Line $msg
        # Result TEXT never classifies a successful envelope (sol PR #117 BLOCKER): with is_error=false only
        # the numeric 429 status counts. 134 recorded envelopes never pair is_error=false with a status.
        if (-not $isError) { $kind = $null }
        if ($null -eq $kind -and (Test-LaneOrdinalEqual -Value $status -Expected '429')) { $kind = 'provider-rate-limit' }
        if ($null -eq $kind) { return $null }
        return New-RefusalRecord -Kind $kind -Engine $Engine -Match ("api_error_status=$status " + $msg)
    }
    # It answered: not refused, and stderr narration (a recovered 429, say) never overturns that. "Answered"
    # uses the same emptiness test as the completion evidence (K4 r2: a Cf-only answer is not an answer).
    # Residual, named: a refusal whose text arrives AS the answer is detected only under the exception below;
    # an answer made only of ERROR lines may be exactly what the prompt asked for (adversary A3).
    # Exception (r3, sol r2 B1 + Dot item 2): an answer bypasses the "it answered" guard ONLY when EVERY
    # answer line is ERROR-framed AND itself names a provider-refusal kind, AND an ERROR-framed stderr line
    # names one of THOSE SAME kinds (adversary A6: the base saw it on stderr with a blank stdout). So
    # unrelated recovered stderr ("ERROR: upstream probe returned 429; recovered") never invalidates a
    # legitimate answer such as `ERROR: file not found`, and neither does a refusal-vocabulary answer whose
    # stderr names a different kind. With nothing corroborating on stderr it is what the prompt asked for (A3).
    # r8 (sol r7 B1, HUB RULING 20261108T0009Z): matching kinds is not evidence of a refusal -- "Reply with exactly: ERROR:
    # rate limit handling added" answered exactly, beside a recovered "ERROR: upstream probe returned 429", shares a kind.
    # The discriminator is REQUESTED OUTPUT: a provider refusal message is never text the prompt itself contains, so an
    # answer whose every line occurs verbatim in the prompt is what was asked for (Test-LaneAnswerIsRequestedOutput).
    # Named residual: a prompt that quotes a refusal line verbatim, answered by a provider that genuinely refuses with
    # exactly that line at exit 0, is read as complete (no recorded codex refusal exits 0 with a prompt-contained answer).
    $answerKinds = $null
    if (Test-LaneAnswerHasSubstance -Answer $Answer) {
        $ansLines = @((Split-LaneLines -Text $Answer) | Where-Object { Test-LaneAnswerHasSubstance -Answer $_ })
        $answerKinds = New-Object System.Collections.Generic.List[string]
        foreach ($al in $ansLines) {
            $aks = @(if (Test-LaneErrorFramedLine -Line $al -AnswerLine) { Get-RefusalKinds -Line $al })
            if ($aks.Count -eq 0) { return $null }
            foreach ($ak in $aks) { if (-not $answerKinds.Contains($ak)) { $answerKinds.Add($ak) } }
        }
        if (Test-LaneAnswerIsRequestedOutput -Answer $Answer -Prompt $Prompt) { return $null }
    }
    if ([string]::IsNullOrWhiteSpace($Text)) { return $null }
    $scan = $Text
    if (-not [string]::IsNullOrEmpty($Prompt)) {
        $needle = $Prompt -replace "`r`n", "`n"
        $hay    = $scan   -replace "`r`n", "`n"
        $i = $hay.IndexOf($needle, [System.StringComparison]::Ordinal)
        if ($i -ge 0) { $scan = $hay.Remove($i, $needle.Length) } else { $scan = $hay }
    }
    foreach ($line in @(Split-LaneLines -Text $scan)) {
        if (-not (Test-LaneErrorFramedLine -Line $line)) { continue }
        # every kind the stderr line names counts; the first one the answer also names is the reported kind (r4 pass 2, A3)
        $kind = $null
        foreach ($k in @(Get-RefusalKinds -Line $line)) {
            if ($null -eq $answerKinds -or $answerKinds.Contains($k)) { $kind = $k; break }
        }
        if ($null -eq $kind) { continue }
        return New-RefusalRecord -Kind $kind -Engine $Engine -Match $line
    }
    return $null
}
