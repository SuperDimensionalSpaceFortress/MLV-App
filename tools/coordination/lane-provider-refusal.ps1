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
#   codex NO-ANSWER kinds (provider-content-filter): all of the above, AND a provider EVENT of this run names the
#           kind -- the terminal task_complete error in the codex session rollout (Get-CodexRolloutProviderEventKind).
#           Text alone never suffices: a tool can print the whole historical refusal tail (r2, adversary A1). Residual:
#           no rollout (moved, unwritten, renamed field) reads NOT refused -- ended-incomplete, never success.
#           BOUND (r3, adversary r2 pass 3 A1, HUB RULING): every filesystem touch of that lookup runs in a CHILD pwsh under a
#           hard deadline (15 s by default; Invoke-LaneBoundedChild kills the child's whole tree on overrun). The reparse walk
#           inside the child is a cheap first filter only: a day folder swapped for a junction after the walk can redirect
#           the child, but it can extend the runner's wall clock by at most the deadline plus a 2 s output grace, and change
#           its answer only to NULL (a timeout, kill, non-zero exit, or stdout that is not exactly a known NO-ANSWER kind
#           reads NOT refused -- ended-incomplete, never refused). Residual: a local writer inside the user's codex home can
#           FORGE a rollout (and so a refusal); that writer can equally forge any file Invoke-Lane reads, so it is outside
#           this classifier's threat model.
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
# NARROWED-1 r6 (sol r5 LR-01): -RequireColon is the writer's own frame, "ERROR:", and nothing weaker. The terminal proof of a
# NO-ANSWER kind (Get-LaneNoAnswerTerminalBlock / Get-LaneNoAnswerTerminalLine) takes it, so "ERROR This content ..." beside a
# canonical footer is not a refused run; the legacy kinds keep the word-boundary frame.
function Test-LaneErrorFramedLine {
    param([AllowEmptyString()][AllowNull()][string]$Line, [switch]$AnswerLine, [switch]$RequireColon)
    if ([string]::IsNullOrEmpty($Line)) { return $false }
    if ($AnswerLine -or $RequireColon) { return ($Line -cmatch '^\s*ERROR:') }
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
        @{ kind = 'provider-auth';        rx = 'failed to authenticate|oauth session expired' },
        # PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1, measured 2026-11-21 (fleet-runs\review-pr880-sol-r1-20261121T0825Z\
        # sol-001.err.txt:4303): the OpenAI content filter refuses a codex run with "ERROR: This content was flagged for
        # possible cybersecurity risk. If this seems wrong, try rephrasing your request. If you're doing authorized ...".
        # The receipt held providerRefusal=null, so the key read as an ordinary incomplete run and held its claim. The
        # pattern is the provider's own two sentences, never a bare word: prose naming "cybersecurity" or "content filter"
        # names no kind (and the caller still requires an ERROR frame and no answer).
        @{ kind = 'provider-content-filter'; rx = 'this content was flagged for possible cybersecurity risk\.\s+if this seems wrong,\s+try rephrasing your request' }
    )
    foreach ($p in $patterns) { if ($Line -imatch $p.rx -and -not $found.Contains($p.kind)) { $found.Add($p.kind) } }
    return $found.ToArray()
}

# Kinds a provider reports ONLY instead of an answer (see Get-ProviderRefusal): an answer line naming one is not refusal text.
$script:LANE_NO_ANSWER_REFUSAL_KINDS = @('provider-content-filter')

function Get-RefusalKind {
    param([AllowEmptyString()][AllowNull()][string]$Line)
    $all = @(Get-RefusalKinds -Line $Line)
    if ($all.Count -eq 0) { return $null }
    return $all[0]
}

function New-RefusalRecord {
    param([string]$Kind, [string]$Engine, [string]$Match)
    $retry = $null
    # r9 (review pass r8b A5): a parked refusal carries no retry interval, whatever the provider's own line says: a reader that
    # acts on retryAfter would send declined content again, against the remedy beside it.
    if ($script:LANE_NO_ANSWER_REFUSAL_KINDS -cnotcontains $Kind -and $Match -imatch 'try again (at|after|in) ([^."]+)') { $retry = $Matches[2].Trim() }
    $remedy = switch ($Kind) {
        'provider-usage-limit' { 'owner rotates the provider account; re-dispatch the same prompt after a probe' }
        'provider-rate-limit'  { 'wait and re-dispatch the same prompt; no rotation implied' }
        'provider-auth'        { 'owner re-authenticates the provider CLI; never an agent keystroke' }
        'provider-content-filter' { 'stop: the provider declined this content; do not retry, reword or send it to another seat or provider; park it until a hub ruling reopens it; no rotation implied' }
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
    if (Test-LaneAnswerHasSubstance -Answer $Stdout) { return $Stdout }
    return ''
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
function Get-LaneAnswerSubstanceLength {
    param([AllowEmptyString()][AllowNull()][string]$Answer, [int]$Cap = 2147483647)
    if ([string]::IsNullOrEmpty($Answer)) { return 0 }
    if ($Cap -lt 1) { $Cap = 1 }
    $rest = [regex]::Replace($Answer, '[\s\p{Cf}]', '')
    if ($rest.Length -eq 0) { return 0 }
    if (-not [regex]::IsMatch($rest, '[\uD800-\uDFFF]')) { return [Math]::Min($rest.Length, $Cap) }
    $n = 0
    foreach ($r in $rest.EnumerateRunes()) {
        $cat = [System.Text.Rune]::GetUnicodeCategory($r)
        if ($cat -eq [System.Globalization.UnicodeCategory]::Format -or [System.Text.Rune]::IsWhiteSpace($r)) { continue }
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
# KEY-PUBLISH-GLUED-FENCE-TRACKED-PR-1 r7 (hub NARROW ruling): this reader is the PR's whole runtime change. Rule R0 of the table (how the key
# FILE is decoded) is NOT applied by Invoke-Lane's harvest, which keeps the base Get-Content -Raw read (a UTF-16 / UTF-32 BOM file is decoded by
# its BOM, adversary 527e0d56 A3); the receipt digest / write-back clause was re-filed as KEY-RECEIPT-DIGEST-AT-WRITE-1.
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

# True when the NO-ANSWER refusal line at $Index is the run's terminal output. Measured on both recorded content-filter
# refusals (review-pr880-sol-r1-20261121T0825Z sol-001.err.txt:4303-4306, review-adversary-APP-PLAY-SCAN-PINNED-CAPTURE-
# GUARD-1-r1-d1708af1 sol-001.err.txt tail; exit 1, timedOut false): after the line come only blank lines, the same
# refusal line again, and the codex footer "tokens used" then the count ("113,715"). The footer is REQUIRED: a run that
# stopped right after printing the line as tool output has none, and a codex build that drops it reads as unrefused
# (ended-incomplete, never success), which fails closed.
function Test-LaneNoAnswerRefusalIsTerminal {
    param([string[]]$Lines, [int]$Index, [string]$Kind)
    $tb = Get-LaneNoAnswerTerminalBlock -Lines $Lines -Kind $Kind
    return ($null -ne $tb -and $Index -ge $tb.start -and $Index -lt $tb.footer)
}

# NARROWED-1 r1 (adversary A7): the run's terminal block, found ONCE by a single backward walk (the per-line forward scan
# was quadratic: 32768 repeated lines cost ~5e8 visits before the child clock even started). Returns {start; footer}: the
# lines start..footer-1 are blank or ERROR-framed lines naming $Kind, line footer is "tokens used", and after it come only
# blanks, the count ("113,715") and blanks to the end. $null when there is no such footer. A line at index i is terminal
# exactly when start <= i < footer (the same answer the forward scan gave).
# NARROWED-1 r5 (adversary pass 9 A3): the count must be a number as codex prints it: plain ASCII digits ("12") or
# digits grouped in threes by commas ("113,715"), with no leading zero. '^[0-9][0-9,]*$' also took "1,,," and "1,2".
$script:LANE_CODEX_TOKEN_COUNT_PATTERN = '\A(?:0|[1-9][0-9]*|[1-9][0-9]{0,2}(?:,[0-9]{3})+)\z'
function Test-LaneCodexTokenCount {
    param([AllowNull()][AllowEmptyString()][string]$Text)
    return ($null -ne $Text -and $Text -cmatch $script:LANE_CODEX_TOKEN_COUNT_PATTERN)
}

function Get-LaneNoAnswerTerminalBlock {
    param([string[]]$Lines, [string]$Kind)
    if ($null -eq $Lines) { return $null }
    # NARROWED-1 r6 (sol r5 P-02): the footer lines are judged on their RAW text, with only ASCII space and tab allowed around
    # them. Get-LaneBlankTrimmed strips every Cf/Cc/Unicode-blank character, so U+0000 + "113,715" + U+200B read as the exact
    # count: normalization ran BEFORE validation. (Blank LINES between the pieces still use the one blank definition.)
    $ws = [char[]](9, 32)
    $j = $Lines.Count - 1
    while ($j -ge 0 -and (Get-LaneBlankTrimmed -Text $Lines[$j]).Length -eq 0) { $j-- }
    if ($j -lt 0 -or -not (Test-LaneCodexTokenCount -Text $Lines[$j].Trim($ws))) { return $null }
    $j--
    while ($j -ge 0 -and (Get-LaneBlankTrimmed -Text $Lines[$j]).Length -eq 0) { $j-- }
    if ($j -lt 0 -or -not [string]::Equals($Lines[$j].Trim($ws), 'tokens used', [System.StringComparison]::Ordinal)) { return $null }
    $s = $j
    while ($s -gt 0) {
        $l = $Lines[$s - 1]
        if ((Get-LaneBlankTrimmed -Text $l).Length -eq 0 -or ((Test-LaneErrorFramedLine -Line $l -RequireColon) -and (@(Get-RefusalKinds -Line $l) -ccontains $Kind))) { $s-- } else { break }
    }
    return [pscustomobject]@{ start = $s; footer = $j }
}

# PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1 r2 (adversary A1, HUB RULING): stderr text can never prove a NO-ANSWER kind -- a
# lane can print a whole historical refusal tail (ERROR lines + footer) as tool output and then exit 1. The proof is the
# codex SESSION ROLLOUT of THIS run: <sessions>\YYYY\MM\DD\rollout-*-<session id>.jsonl, which codex writes as one JSON
# object per line and where tool output is only ever a string INSIDE a response_item. Measured on both recorded refusals
# (~\.codex\sessions\2026\11\21\rollout-2026-11-21T02-57-53-01a1fd53-...jsonl line 109, 2026\11\30\rollout-2026-11-30T09-
# 51-53-01a22d27-...jsonl line 201): the LAST line is {"type":"event_msg","payload":{"type":"task_complete",
# "last_agent_message":null,"error":{"message":"This content was flagged ...","codex_error_info":"cyber_policy"}}}.
# The session id is read from codex's own stderr HEADER only (the block ended by the second "--------" line, before the
# prompt echo and any tool output), so it is THIS run's id; the rollout must name the same id in its session_meta.
# r2 pass 1 (adversary A1): no file mtime is compared (a wall clock stepped back mid-run made a genuine event's mtime older
# than the runner's start). The only clock check is coarse: a session_meta started more than a day before the runner's
# start ($NotBefore) is a historical session, never this run.
# r2 pass 1 (adversary A2): the lookup is bounded. It runs only when it could change the verdict (no answer, and an
# ERROR-framed stderr line names a NO-ANSWER kind); it reads only a LOCAL FIXED-DRIVE sessions root (a UNC or network
# root can block a synchronous directory call without limit); it lists at most the run's day folders (+/- 1 day); and it
# reads at most $LANE_ROLLOUT_READ_CAP bytes from each end of one file (the first line and the last line).
# Sessions root: $env:MLV_CODEX_SESSIONS_DIR (tests), else $env:CODEX_HOME\sessions, else ~\.codex\sessions.
# Named residual: a codex build that stops writing the rollout, moves it, or renames codex_error_info; a sessions root
# that is not on a local fixed drive; a clock stepped back more than a day mid-run -- each reads as NOT refused
# (ended-incomplete, never success) -- fail-safe, never a text fallback.
$script:LANE_CODEX_ERROR_INFO_KINDS = @{ 'cyber_policy' = 'provider-content-filter' }
$script:LANE_ROLLOUT_READ_CAP = 1048576

# The first line and the last non-blank line of a file, reading at most $Cap bytes from each end; $null when the file
# has fewer than two lines or either line does not fit inside its window (a cut line is never parsed).
function Read-LaneFileEndLines {
    param([Parameter(Mandatory)][string]$Path, [int]$Cap = 1048576)
    $fs = [System.IO.FileStream]::new($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read,
        [System.IO.FileShare]::ReadWrite -bor [System.IO.FileShare]::Delete)
    try {
        $len = $fs.Length
        # NARROWED-1 r6 (sol r5 T-03) test seam, in-process only: a scriptblock taking ($Path), run right after the length is
        # sampled (a writer appending between that sample and the tail read). Never read from the environment.
        $grew = $script:LANE_ROLLOUT_AFTER_LENGTH_HOOK
        if ($null -ne $grew) { & $grew $Path }
        $headN = [int][Math]::Min([long]$Cap, $len)
        $head = New-Object byte[] $headN
        $got = 0
        while ($got -lt $headN) { $r = $fs.Read($head, $got, $headN - $got); if ($r -le 0) { break }; $got += $r }
        $nl = [Array]::IndexOf($head, [byte]10, 0, $got)
        if ($nl -lt 0) { return $null }
        # NARROWED-1 r6 (adversary A4): STRICT decoding. The lax decoder turned an invalid byte into U+FFFD, so a line with a raw
        # 0xFF inside a string value was well-formed JSON after the replacement; an invalid sequence now throws, and the lookup's
        # own handler reads it as no evidence.
        $strictUtf8 = [System.Text.UTF8Encoding]::new($false, $true)
        $first = $strictUtf8.GetString($head, 0, $nl).TrimEnd("`r")
        $tailStart = [Math]::Max([long]($nl + 1), $len - $Cap)
        $tailN = [int]($len - $tailStart)
        if ($tailN -le 0) { return $null }
        $tail = New-Object byte[] $tailN
        [void]$fs.Seek($tailStart, [System.IO.SeekOrigin]::Begin)
        $got = 0
        while ($got -lt $tailN) { $r = $fs.Read($tail, $got, $tailN - $got); if ($r -le 0) { break }; $got += $r }
        $lines = @(([System.Text.Encoding]::UTF8.GetString($tail, 0, $got)) -split "`r?`n")
        $i = $lines.Count - 1
        while ($i -ge 0 -and [string]::IsNullOrWhiteSpace($lines[$i])) { $i-- }
        # the last line must start inside the window: at the window's first byte only when that is a line start
        # r2 (adversary pass on c998a5d6 A5): the window's first byte also starts a line when the byte just before it is
        # an LF (a last line exactly the window's size); that one byte is read to tell, so such a line is not "cut"
        # r9 (review pass r8b A1): it is read whichever line is the last one, because it also decides whether the window's first
        # line is a complete line, which is decoded strictly below like every other
        $startsLine = ($tailStart -eq ($nl + 1))
        if (-not $startsLine) {
            [void]$fs.Seek($tailStart - 1, [System.IO.SeekOrigin]::Begin)
            $startsLine = ($fs.ReadByte() -eq 10)
        }
        if ($i -lt 0 -or ($i -eq 0 -and -not $startsLine)) { return $null }
        # every COMPLETE line of the window is validated strictly (a window cut inside a multi-byte character is only cut in its
        # first, partial line, which is skipped here and is never the last line)
        $validFrom = 0
        if (-not $startsLine) {
            $firstLf = [Array]::IndexOf($tail, [byte]10, 0, $got)
            $validFrom = if ($firstLf -lt 0) { $got } else { $firstLf + 1 }
        }
        [void]$strictUtf8.GetString($tail, $validFrom, $got - $validFrom)
        # NARROWED-1 r6 (sol r5 T-03): the "last line" is the last line of the file only if the file did not grow while it
        # was read. A task_complete followed by an appended task_started is a run that is not over, so a file whose length
        # changed since the sample is incomplete evidence: null, never the earlier terminal-looking line.
        if ($fs.Length -ne $len) { return $null }
        return [pscustomobject]@{ first = $first; last = $lines[$i] }
    } finally { $fs.Dispose() }
}

# r2 pass 2 (adversary A2): an identity field is compared ORDINALLY and only as a string. PowerShell's -ceq / -cne are
# culture comparisons, which ignore zero-weight characters: "01a1fd53-<NUL>87c0-..." -ceq "01a1fd53-87c0-..." is true.
function Test-LaneOrdinalEq {
    param($A, $B)
    return ($A -is [string] -and $B -is [string] -and [string]::Equals($A, $B, [System.StringComparison]::Ordinal))
}

# r2 pass 2 (adversary A1): 'ok' only when $Path and every ancestor up to its drive root exist and none is a reparse point
# (symlink, junction, mount), checked TOP-DOWN so no redirect is ever followed: a local-looking C:\codex-sessions that links
# to \\slow-host\share would otherwise reach unbounded network I/O through the lexical drive check. 'missing' when a
# component does not exist (no reparse point met on the way), 'reparse' on a reparse point or any error.
# NARROWED-1 r2 (adversary pass 2 A4): the component is classified by the attribute read ALONE. Directory.Exists and
# File.Exists read false for a folder this user is denied, so a denied day folder read 'missing' and the one visible
# rollout counted as the only one. Only FileNotFound / DirectoryNotFound mean 'missing'; access denied is 'unreadable'
# (every caller fails closed on anything but 'ok' and 'missing'); any other error is still 'reparse'.
function Get-LaneLocalPathState {
    param([Parameter(Mandatory)][string]$Path)
    try {
        $full = [System.IO.Path]::GetFullPath($Path).TrimEnd('\')
        $driveRoot = [System.IO.Path]::GetPathRoot($full)
        $parts = $full.Substring($driveRoot.Length).Split('\', [System.StringSplitOptions]::RemoveEmptyEntries)
        $cur = $driveRoot
        foreach ($part in $parts) {
            $cur = [System.IO.Path]::Combine($cur, $part)
            try {
                $attr = [System.IO.File]::GetAttributes($cur)
            } catch [System.IO.FileNotFoundException], [System.IO.DirectoryNotFoundException] {
                return 'missing'
            } catch [System.UnauthorizedAccessException] {
                return 'unreadable'
            }
            if (($attr -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { return 'reparse' }
        }
        return 'ok'
    } catch { return 'reparse' }
}

function Get-CodexStderrSessionId {
    param([AllowEmptyString()][AllowNull()][string]$Text)
    if ([string]::IsNullOrEmpty($Text)) { return $null }
    # r5 (sol r4 blocker, PRF-01): the id is trusted only when the header block is COMPLETE, i.e. closed by the second rule.
    # A header-shaped fragment (tool text, a truncated stderr) with an id line and no closing rule reads null, as does a
    # block that names two id lines (ambiguous).
    # r5 (adversary A2): the block must also be codex's OWN header by shape, not any "--------" pair printed later as tool
    # output: the first rule opens within the first four lines with no role marker (user / exec / codex ...) before it;
    # every non-blank line inside is a "key: value" line; and the closing rule is followed directly by the "user" marker
    # (the prompt echo). Anything else reads null.
    # NARROWED-1 r1 (ADVERSARY-CF-REFUSAL-TYPED-AS-STDERR-COPY-1, measured 2026-12-13 on fleet-runs\review-adversary-PLAYBACK-
    # BACKEND-WEDGE-CENSUS-MUTATION-1-r2-a2a357ea and review-adversary-VENUE-TEAM-PARTITION-OFF-F4A-CONTRACT-1-r3-a88c17bd
    # sol-001/sol-002.err.txt, codex 0.177.3): codex prints its own approval WARNING block before the banner ("WARNING: This
    # thread is configured to ask a human for approval. ..." then three "- ..." lines), so the first rule sat at line index 5
    # and the four-line bound read null for all four real refusals. Lines of such a block (a "WARNING: " line and the "- "
    # lines right after it, both at column 0) no longer count toward the bound; every other line before the first rule still
    # does (at most 3 of them), the 40-line cap and the role-marker refusal are unchanged, and a blank or any other line ends
    # the block.
    # NARROWED-1 r1 (adversary A3): the header is split on the line ends codex writes (CRLF, LF, CR) only. Split-LaneLines
    # also breaks on U+2028 and friends, which a Windows directory name may contain, so "workdir: C:\a<U+2028>b" became a
    # "b" line, failed the key check and lost a genuine session.
    $lines = @([regex]::Split($Text, "\r\n|\n|\r"))
    $rules = 0; $ids = New-Object System.Collections.Generic.List[string]
    $inWarn = $false; $other = 0
    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($i -ge 40) { return $null }
        $t = $lines[$i].Trim()
        if (Test-LaneOrdinalEq $t '--------') {
            if (++$rules -eq 1) { if ($other -gt 3) { return $null }; continue }
            if ($ids.Count -ne 1 -or ($i + 1) -ge $lines.Count) { return $null }
            if (-not (Test-LaneOrdinalEq $lines[$i + 1].Trim() 'user')) { return $null }
            return $ids[0]
        }
        if ($rules -eq 0) {
            foreach ($role in @('user', 'exec', 'codex', 'tool', 'assistant', 'thinking')) { if (Test-LaneOrdinalEq $t $role) { return $null } }
            if ($lines[$i].StartsWith('WARNING: ', [System.StringComparison]::Ordinal)) { $inWarn = $true; continue }
            if ($inWarn -and $lines[$i].StartsWith('- ', [System.StringComparison]::Ordinal)) { continue }
            $inWarn = $false; $other++
            continue
        }
        if ($t.Length -eq 0) { continue }
        if ($t -cnotmatch '^[A-Za-z][A-Za-z ]*:( |$)') { return $null }
        if ($t -cmatch '^session id: ([0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12})$') { $ids.Add($Matches[1]) }
        # NARROWED-1 r6 (sol r5 SESSION-HEADER-DUPLICATE-KEY-1): codex's header names ONE session id. A second "session id:"
        # field that is not a well-formed id makes the header ambiguous; ignoring it would trust the other one.
        elseif ($t.StartsWith('session id:', [System.StringComparison]::Ordinal)) { return $null }
    }
    return $null
}

$script:LANE_PROVIDER_REFUSAL_SCRIPT = $PSCommandPath
$script:LANE_ROLLOUT_LOOKUP_TIMEOUT_MS = 15000
$script:LANE_ROLLOUT_LOOKUP_OUTPUT_GRACE_MS = 2000

# r3 (adversary r2 pass 3 A1): the deadline of the child rollout lookup. MLV_ROLLOUT_LOOKUP_TIMEOUT_MS can LOWER it (a
# positive integer below the default); any other value, or one above the default, reads the default.
function Get-LaneRolloutLookupTimeoutMs {
    $v = 0
    if ([int]::TryParse([string]$env:MLV_ROLLOUT_LOOKUP_TIMEOUT_MS, [Globalization.NumberStyles]::None,
            [Globalization.CultureInfo]::InvariantCulture, [ref]$v) -and $v -gt 0 -and $v -lt $script:LANE_ROLLOUT_LOOKUP_TIMEOUT_MS) {
        return $v
    }
    return $script:LANE_ROLLOUT_LOOKUP_TIMEOUT_MS
}

# r4 (sol r3b blocker): a bounded child whose termination could not be CONFIRMED (killed AND reaped, tree kill clean)
# is never silently dropped. It is recorded here with its Process handle (so ownership is kept, not Disposed), and a
# warning names it. The verdict stays fail-safe (the lookup reads null), but the failure is explicit and inspectable.
$script:LANE_BOUNDED_CHILD_UNCONFIRMED = New-Object System.Collections.Generic.List[object]
# Test seam, in-process only (never the environment): a scriptblock taking ($process, $tree) that replaces the kill call.
$script:LANE_BOUNDED_CHILD_KILL_HOOK = $null
# Test seam, in-process only: a scriptblock run after the request is written and before the deadline is measured (it
# simulates a parent descheduled between the two). Never read from the environment.
$script:LANE_BOUNDED_CHILD_AFTER_WRITE_HOOK = $null
# NARROWED-1 r1 (sol r5b A1, A2) test seam, in-process only: a scriptblock taking ($realMs, $point) that returns the elapsed
# milliseconds Invoke-LaneBoundedChild uses at $point ('start', 'write', 'stdin', 'exit', 'exited', 'accept', 'finally').
# Never read from the environment.
$script:LANE_BOUNDED_CHILD_CLOCK_HOOK = $null
# NARROWED-1 r3 (pass on e1ec1c42 A5) test seam, in-process only: the child prelude used when a caller passes no
# -TestChildPrelude (the Invoke-Lane wiring harness sets it to slow the lookup). It replaces the child's environment delay
# variable, which every lane inherited. Never read from the environment.
$script:LANE_ROLLOUT_LOOKUP_TEST_PRELUDE = $null
# NARROWED-1 r2 (adversary pass 2 A2) test seam, in-process only: a scriptblock taking ($realMs, $point) that returns the
# elapsed milliseconds of the termination grace at $point ('tree', 'tree-reap', 'single', 'single-wait', 'single-reap').
# Never read from the environment.
$script:LANE_BOUNDED_CHILD_GRACE_CLOCK_HOOK = $null
# NARROWED-1 r5 (hosted CI job 153444396386) test seam, in-process only: a [Threading.ManualResetEventSlim] the queued
# start waits on AFTER its deadline check and BEFORE Process.Start (a Process.Start that blocks). A test holds it to keep a
# start running past the caller's wait without racing the wall clock. Read once, when the start is queued. Never read
# from the environment.
$script:LANE_BOUNDED_CHILD_START_GATE = $null
# NARROWED-1 r2 (adversary pass 2 A2): a call that ends this long past TimeoutMs + the grace is recorded (scheduling
# noise below it is not).
$script:LANE_BOUNDED_CHILD_OVERRUN_SLACK_MS = 250
# NARROWED-1 r6 (sol r5 T-03) test seam, in-process only: see Read-LaneFileEndLines. Never read from the environment.
$script:LANE_ROLLOUT_AFTER_LENGTH_HOOK = $null
$script:LANE_BOUNDED_CHILD_AFTER_ENTRY_HOOK = $null
# NARROWED-1 r6 (sol r5 F-02/DC-06) test seam, in-process only: a non-empty string makes the late-start kill continuation raise
# a Win32Exception with that message in place of Process.Kill (a kill that is denied). Read once, when the start is queued.
$script:LANE_BOUNDED_CHILD_LATE_KILL_FAULT_MESSAGE = ''
# NARROWED-1 r6 (sol r5 TB-01): a wait on the caller's thread is made in slices of at most this many milliseconds, and the
# deadline is read again before every slice (Invoke-LaneSlicedWait).
$script:LANE_BOUNDED_WAIT_SLICE_MS = 250

# NARROWED-1 r6 (sol r5 TB-01, blocker): a wait whose duration was read from the clock BEFORE the call ran its whole duration
# from wherever the caller resumed: a caller descheduled between the read and the call (to t=4000 of a 3000 ms deadline)
# renewed the grant (2500 ms more). The grant is now spent in slices, and the deadline is read AGAIN before each one:
#   -LeftMs   { } what is left of the caller's bound, in whole ms (0 when spent), read from the clock each time it runs
#   -WaitOnce { param($ms) } waits at most $ms and returns $true when what is waited for has happened
# Never waits more than the first grant in total (so a clock that does not move still ends), never longer than one slice after
# the clock says the bound is spent, and always ends with a 0 ms poll (a result that is already there is still seen).
function Invoke-LaneSlicedWait {
    param([Parameter(Mandatory)][scriptblock]$LeftMs, [Parameter(Mandatory)][scriptblock]$WaitOnce)
    $granted = [int](& $LeftMs)
    $spentMs = 0
    $nextLeft = $granted
    while ($true) {
        $remaining = [Math]::Min([int]$nextLeft, $granted - $spentMs)
        if ($remaining -le 0) { return [bool](& $WaitOnce 0) }
        $sliceMs = [Math]::Min($remaining, [int]$script:LANE_BOUNDED_WAIT_SLICE_MS)
        if (& $WaitOnce $sliceMs) { return $true }
        $spentMs += $sliceMs
        $nextLeft = [int](& $LeftMs)
    }
}

# The bounded child's elapsed time, as a double (sub-millisecond), through the clock seam when a test set one.
function Get-LaneBoundedChildElapsedMs {
    param([Parameter(Mandatory)][System.Diagnostics.Stopwatch]$Stopwatch, [Parameter(Mandatory)][string]$Point)
    $real = $Stopwatch.Elapsed.TotalMilliseconds
    $hook = $script:LANE_BOUNDED_CHILD_CLOCK_HOOK
    if ($null -ne $hook) { return [double](& $hook $real $Point) }
    return $real
}

# What is left of the deadline, in whole milliseconds rounded UP; 0 when spent.
# adversary pass 2 A3: rounding DOWN turned 0.65 ms left into WaitForExit(0), which polled before a child that exited
# inside the budget. A late result is still refused by the 'exited' and 'accept' clock checks, so the at-most-1-ms
# over-grant never admits one.
function Get-LaneBoundedChildLeftMs {
    param([Parameter(Mandatory)][System.Diagnostics.Stopwatch]$Stopwatch, [Parameter(Mandatory)][int]$TimeoutMs, [Parameter(Mandatory)][string]$Point)
    $left = [double]$TimeoutMs - (Get-LaneBoundedChildElapsedMs -Stopwatch $Stopwatch -Point $Point)
    if (-not ($left -gt 0)) { return 0 }
    return [int][Math]::Ceiling($left)
}

function Register-LaneUnconfirmedChild {
    param(
        [Parameter(Mandatory)][int]$ProcessId,
        [AllowNull()]$Process,
        [Parameter(Mandatory)][string]$Reason,
        [Parameter(Mandatory)][string]$Detail
    )
    $script:LANE_BOUNDED_CHILD_UNCONFIRMED.Add([pscustomobject]@{
        Pid = $ProcessId; Process = $Process; Reason = $Reason; Detail = $Detail; AtUtc = [datetime]::UtcNow })
    try { Write-Warning ('lane-bounded-child-termination-unconfirmed pid={0} reason={1}: {2}' -f $ProcessId, $Reason, $Detail) } catch { }
}

# NARROWED-1 r2 (adversary pass 2 A2): what is left of a share of the termination grace, in whole milliseconds rounded
# UP (as the deadline is); 0 when spent. Read through the grace clock seam when a test set one.
function Get-LaneGraceLeftMs {
    param([Parameter(Mandatory)][System.Diagnostics.Stopwatch]$Stopwatch, [Parameter(Mandatory)][double]$BudgetMs, [Parameter(Mandatory)][string]$Point,
        # NARROWED-1 r6 (adversary A1): the CALLER's clock and bound. The grace stopwatch starts a moment AFTER the caller read
        # its own clock, so a caller suspended in between leaves a share the caller's bound no longer allows; every read here
        # also takes what is left of the caller's bound, so no slice runs past it.
        [System.Diagnostics.Stopwatch]$Clock = $null, [double]$BoundMs = [double]::NaN)
    $elapsed = $Stopwatch.Elapsed.TotalMilliseconds
    $hook = $script:LANE_BOUNDED_CHILD_GRACE_CLOCK_HOOK
    if ($null -ne $hook) { $elapsed = [double](& $hook $elapsed $Point) }
    $left = $BudgetMs - $elapsed
    if ($null -ne $Clock -and -not [double]::IsNaN($BoundMs)) { $left = [Math]::Min($left, $BoundMs - $Clock.Elapsed.TotalMilliseconds) }
    if (-not ($left -gt 0)) { return 0 }
    return [int][Math]::Ceiling($left)
}

# NARROWED-1 r2 (adversary pass 2 A2): start ONE kill call off the caller's thread, so a kill that blocks cannot hold the
# caller past its grace. The real kill is a compiled delegate run on a pool thread (it needs no runspace); the test seam
# runs in a runspace of its own (a seam that sleeps is then bounded the same way).
# r2 adversary pass 1 A1: a queued kill can BEGIN late (its pool thread unscheduled until after the grace). With
# -Stopwatch/-UntilMs the kill re-reads that clock when it actually begins and does nothing once UntilMs has passed, so
# no kill starts after the grace. The tree kill passes no limit: it is the one cleanup that must always happen.
# r9 (review pass r8b A2): with -Clock/-BoundMs it also re-reads the CALLER's clock, so the worker checks the same cutoff as the
# queueing side (Get-LaneGraceLeftMs): the earlier of the two. The rule is ONE compiled delegate that both workers call.
function Start-LaneBoundedChildKill {
    param([Parameter(Mandatory)]$Process, [Parameter(Mandatory)][bool]$Tree,
        [System.Diagnostics.Stopwatch]$Stopwatch = $null, [double]$UntilMs = [double]::PositiveInfinity,
        [System.Diagnostics.Stopwatch]$Clock = $null, [double]$BoundMs = [double]::NaN)
    $sw = if ($null -ne $Stopwatch) { $Stopwatch } else { [System.Diagnostics.Stopwatch]::StartNew() }
    $x = [System.Linq.Expressions.Expression]
    $rule = $x::LessThan($x::Property($x::Property($x::Constant($sw), 'Elapsed'), 'TotalMilliseconds'), $x::Constant($UntilMs))
    if ($null -ne $Clock -and -not [double]::IsNaN($BoundMs)) {
        $rule = $x::AndAlso($rule, $x::LessThan($x::Property($x::Property($x::Constant($Clock), 'Elapsed'), 'TotalMilliseconds'), $x::Constant($BoundMs)))
    }
    $inTime = $x::Lambda([Func[bool]], $rule).Compile()
    $hook = $script:LANE_BOUNDED_CHILD_KILL_HOOK
    if ($null -ne $hook) {
        $ps = [powershell]::Create()
        $null = $ps.AddScript('param($p, $tree, $inTime, $body) if ($inTime.Invoke()) { & ([scriptblock]::Create($body)) $p $tree }')
        $null = $ps.AddArgument($Process).AddArgument($Tree).AddArgument($inTime).AddArgument([string]$hook)
        return [pscustomobject]@{ Task = $null; Ps = $ps; Async = $ps.BeginInvoke() }
    }
    $call = $x::Call($x::Constant($Process), [System.Diagnostics.Process].GetMethod('Kill', [Type[]]@([bool])), $x::Constant($Tree))
    $gated = $x::IfThen($x::Call($x::Constant($inTime), [Func[bool]].GetMethod('Invoke')), $call)
    $action = $x::Lambda([Action], $gated).Compile()
    return [pscustomobject]@{ Task = [System.Threading.Tasks.Task]::Run($action); Ps = $null; Async = $null }
}

# r2 (adversary pass on c998a5d6 A1, blocker): start the child off the caller's thread (Process.Start can block) as a
# Task[Process] whose worker re-reads $Stopwatch when it BEGINS and launches nothing once $UntilMs has passed (Result
# $null). A compiled delegate: it needs no runspace on the pool thread.
function Start-LaneBoundedChildProcess {
    param([Parameter(Mandatory)][System.Diagnostics.ProcessStartInfo]$StartInfo,
        [Parameter(Mandatory)][System.Diagnostics.Stopwatch]$Stopwatch, [Parameter(Mandatory)][double]$UntilMs)
    $x = [System.Linq.Expressions.Expression]
    $start = $x::Call([System.Diagnostics.Process].GetMethod('Start', [Type[]]@([System.Diagnostics.ProcessStartInfo])), $x::Constant($StartInfo))
    $gate = $script:LANE_BOUNDED_CHILD_START_GATE
    if ($null -ne $gate) {
        $gate = [System.Threading.ManualResetEventSlim]$gate
        $start = $x::Block($x::Call($x::Constant($gate), [System.Threading.ManualResetEventSlim].GetMethod('Wait', [Type]::EmptyTypes)), $start)
    }
    $now =$x::Property($x::Property($x::Constant($Stopwatch), 'Elapsed'), 'TotalMilliseconds')
    $gated = $x::Condition($x::LessThan($now, $x::Constant($UntilMs)), $start, $x::Constant($null, [System.Diagnostics.Process]))
    $task = [System.Threading.Tasks.Task[System.Diagnostics.Process]]::new($x::Lambda([Func[System.Diagnostics.Process]], $gated).Compile())
    $task.Start()
    return $task
}

# Wait at most $WaitMs for a kill started above. Returns $null when the call returned cleanly (InvalidOperationException,
# a child that already exited, is clean), otherwise the error text. A call still running is left to finish on its own
# thread and reads as a failed kill.
# NARROWED-1 r6 (sol r5 TB-01): with -LeftMs (what is left of the caller's share, read from its clock) the wait is made in
# slices that re-read it (Invoke-LaneSlicedWait); a bare -WaitMs is one wait of that length.
function Wait-LaneBoundedChildKill {
    param([Parameter(Mandatory)]$Kill, [int]$WaitMs = 0, [scriptblock]$LeftMs = $null)
    try {
        $killWaitOnce = { param($w) if ($null -ne $Kill.Task) { $Kill.Task.Wait([int]$w) } else { $Kill.Async.AsyncWaitHandle.WaitOne([int]$w) } }
        $done = if ($null -ne $LeftMs) { Invoke-LaneSlicedWait -LeftMs $LeftMs -WaitOnce $killWaitOnce } else { & $killWaitOnce $WaitMs }
        if (-not $done) { return ('the kill call did not return within {0}' -f $(if ($null -ne $LeftMs) { 'its share of the grace' } else { "$WaitMs ms" })) }
        if ($null -ne $Kill.Ps) { try { $null = $Kill.Ps.EndInvoke($Kill.Async) } finally { $Kill.Ps.Dispose() } }
        return $null
    } catch {
        $e = $_.Exception
        while ($null -ne $e.InnerException) { $e = $e.InnerException }
        if ($e.GetType() -eq [System.InvalidOperationException]) { return $null }
        return [string]$e.Message
    }
}

# Kill the child's whole tree, reap it within the grace, and if it is still alive retry on the child alone. Returns $true
# only when the child is gone AND the tree kill raised nothing (an already-exited child, InvalidOperationException, is
# not a failure). Otherwise registers the child as unconfirmed and returns $false: the caller must keep the handle.
function Stop-LaneBoundedChild {
    param(
        [Parameter(Mandatory)]$Process,
        [Parameter(Mandatory)][string]$Context,
        # r2 adversary pass 1 A2: the caller passes what is left of ITS bound (TimeoutMs + grace), so a parent that
        # reaches cleanup late does not open a fresh full grace; never more than the grace
        [double]$GraceMs = [double]::NaN,
        # r2 (adversary pass on c998a5d6 A2): or the caller's CLOCK and bound, read here on entry, so a caller
        # descheduled between computing a duration and this call cannot regrant time it already spent
        [System.Diagnostics.Stopwatch]$Clock = $null,
        [double]$BoundMs = [double]::NaN
    )
    if ($null -ne $Clock -and -not [double]::IsNaN($BoundMs)) {
        $fromClock = $BoundMs - $Clock.Elapsed.TotalMilliseconds
        $GraceMs = if ([double]::IsNaN($GraceMs)) { $fromClock } else { [Math]::Min($GraceMs, $fromClock) }
    }
    # r4 adversary A1: the two reaps SHARE one grace, so the caller's wall clock stays within TimeoutMs + one grace
    # however many kills fail (two full reaps doubled it).
    # NARROWED-1 r1 (adversary A2): the grace is ONE clock for the whole termination path, kill calls included: each reap
    # waits only for what is left (the first for what is left of half the grace), so two slow kills cannot add to it.
    # NARROWED-1 r2 (adversary pass 2 A2): a kill CALL can block (2500 ms in the finding), and it ran on this thread, so
    # it alone carried the termination past the grace. Each kill now runs off this thread (Start-LaneBoundedChildKill)
    # and is waited for only for what is left of its share; every wait re-reads the grace clock just before it; and no
    # second kill starts once the grace is spent. A kill still running when its share ends counts as a failed kill.
    $grace = [double]$script:LANE_ROLLOUT_LOOKUP_OUTPUT_GRACE_MS
    if (-not [double]::IsNaN($GraceMs)) { $grace = [Math]::Max(0.0, [Math]::Min($grace, $GraceMs)) }
    $half = [Math]::Floor($grace / 2)
    # test seam (adversary A1), in-process only: a scriptblock run where a suspended caller would resume, between the share
    # read from the caller's clock and the start of the grace stopwatch. Never read from the environment.
    $entryHook = $script:LANE_BOUNDED_CHILD_AFTER_ENTRY_HOOK
    if ($null -ne $entryHook) { & $entryHook }
    $gsw = [System.Diagnostics.Stopwatch]::StartNew()
    # NARROWED-1 r6 (adversary A1): the caller's clock and bound ride along on every grace read below (see Get-LaneGraceLeftMs)
    $capArgs = @{}
    if ($null -ne $Clock -and -not [double]::IsNaN($BoundMs)) { $capArgs = @{ Clock = $Clock; BoundMs = $BoundMs } }
    $treeError = $null
    $singleError = $null
    try {
        $kill = Start-LaneBoundedChildKill -Process $Process -Tree $true
        $treeError = Wait-LaneBoundedChildKill -Kill $kill -LeftMs { Get-LaneGraceLeftMs -Stopwatch $gsw -BudgetMs $half -Point 'tree' @capArgs }
    } catch { $treeError = [string]$_.Exception.Message }
    $gone = $false
    try { $gone = [bool](Invoke-LaneSlicedWait -LeftMs { Get-LaneGraceLeftMs -Stopwatch $gsw -BudgetMs $half -Point 'tree-reap' @capArgs } -WaitOnce { param($w) $Process.WaitForExit([int]$w) }) } catch { $gone = $false }
    if (-not $gone) {
        if ((Get-LaneGraceLeftMs -Stopwatch $gsw -BudgetMs $grace -Point 'single' @capArgs) -gt 0) {
            try {
                $kill = Start-LaneBoundedChildKill -Process $Process -Tree $false -Stopwatch $gsw -UntilMs $grace @capArgs
                $singleError = Wait-LaneBoundedChildKill -Kill $kill -LeftMs { Get-LaneGraceLeftMs -Stopwatch $gsw -BudgetMs $grace -Point 'single-wait' @capArgs }
            } catch { $singleError = [string]$_.Exception.Message }
            try { $gone = [bool](Invoke-LaneSlicedWait -LeftMs { Get-LaneGraceLeftMs -Stopwatch $gsw -BudgetMs $grace -Point 'single-reap' @capArgs } -WaitOnce { param($w) $Process.WaitForExit([int]$w) }) } catch { $gone = $false }
        } else {
            $singleError = ('the {0} ms grace was spent before a second kill could start' -f $grace)
        }
    }
    if ($gone -and $null -eq $treeError) { return $true }
    $procId = 0
    try { $procId = [int]$Process.Id } catch { }
    if ($gone) {
        Register-LaneUnconfirmedChild -ProcessId $procId -Process $null -Reason 'tree-kill-failed' `
            -Detail ("[{0}] the child exited but the tree kill failed: {1}" -f $Context, $treeError)
    } else {
        $why = if ($singleError) { $singleError } elseif ($treeError) { $treeError } else { 'kill raised nothing and the child did not exit' }
        Register-LaneUnconfirmedChild -ProcessId $procId -Process $Process -Reason 'process-survived-kill' `
            -Detail ("[{0}] the child is still alive after kill and a {1} ms reap: {2}" -f $Context, $grace, $why)
    }
    return $false
}

# r3 (adversary r2 pass 3 A1): run a child process with every stream redirected and a hard deadline. Returns its stdout,
# or $null when it cannot start, overruns $TimeoutMs (its whole tree is killed), exits non-zero, or its stdout does not
# close within the output grace. The caller's wall clock is bounded by $TimeoutMs + the grace, whatever the child touches.
function Invoke-LaneBoundedChild {
    param(
        [Parameter(Mandatory)][string]$Exe,
        [Parameter(Mandatory)][string[]]$ArgumentList,
        [AllowEmptyString()][string]$StdinText = '',
        # r4 adversary A2: a finite positive deadline (Task.Wait(-1) would wait forever on a child that never reads stdin)
        [Parameter(Mandatory)][ValidateRange(1, 600000)][int]$TimeoutMs
    )
    $p = $null
    $keep = $false   # r4: a child whose termination is unconfirmed keeps its Process handle (it is the only owner left)
    # NARROWED-1 r3 (pass on e1ec1c42 A3): the accepted result is handed out only after the finally, and only when the
    # finally recorded no deadline overrun. A `return` inside the try would emit it before the finally could refuse it.
    $result = $null
    $overran = $false
    # r5: the deadline clock starts BEFORE the process does, so start-up time counts against it
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    try {
        $psi = [System.Diagnostics.ProcessStartInfo]::new($Exe)
        foreach ($a in $ArgumentList) { $psi.ArgumentList.Add($a) }
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $psi.RedirectStandardInput = $true
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.StandardErrorEncoding = [System.Text.UTF8Encoding]::new($false)
        # NARROWED-1 r1 (adversary A2): no step starts after the deadline: not the process, and (below) not the write.
        if ((Get-LaneBoundedChildLeftMs -Stopwatch $sw -TimeoutMs $TimeoutMs -Point 'start') -le 0) { return $null }
        # r2 adversary pass 1 A2: Process.Start is itself a synchronous call that can block (3500 ms in the finding). It
        # runs off this thread and is waited for only for what is left of the deadline. A start that returns later is
        # killed by a continuation the moment it does, and that is recorded, so no caller waits on it.
        # r2 (adversary pass on c998a5d6 A1, blocker): the queued start re-reads the deadline when its worker BEGINS and
        # launches nothing past it; a late start that did launch is recorded with its real pid and handle once it returns.
        $startTask = Start-LaneBoundedChildProcess -StartInfo $psi -Stopwatch $sw -UntilMs $TimeoutMs
        # NARROWED-1 r6 (sol r5 TB-01): the wait is spent in slices that re-read the deadline (Invoke-LaneSlicedWait).
        $startArrived = Invoke-LaneSlicedWait -LeftMs { Get-LaneBoundedChildLeftMs -Stopwatch $sw -TimeoutMs $TimeoutMs -Point 'start-wait' } `
            -WaitOnce { param($w) $startTask.Wait([int]$w) }
        if (-not $startArrived) {
            # NARROWED-1 r6 (sol r5 F-02/DC-06): the continuation no longer swallows its outcome. A start that returns a child
            # kills it, and what that kill call did (returned, or the error it raised) goes to a queue the entry reads; a start
            # that faulted, or returned nothing, is recorded too. Nothing here promises the kill worked.
            $lateLog = [System.Collections.Concurrent.ConcurrentQueue[string]]::new()
            $enqueue = [System.Collections.Concurrent.ConcurrentQueue[string]].GetMethod('Enqueue')
            $concat = [string].GetMethod('Concat', [Type[]]@([string], [string]))
            $x = [System.Linq.Expressions.Expression]
            $t = $x::Parameter([System.Threading.Tasks.Task[System.Diagnostics.Process]], 't')
            $ex = $x::Parameter([System.Exception], 'ex')
            $res = $x::Property($t, 'Result')
            $killCall = $x::Call($res, [System.Diagnostics.Process].GetMethod('Kill', [Type[]]@([bool])), $x::Constant($true))
            $faultText = [string]$script:LANE_BOUNDED_CHILD_LATE_KILL_FAULT_MESSAGE
            if ($faultText.Length -gt 0) {
                # ($x::New would read as the constructor call syntax, so the exception object is built here and thrown as a constant)
                $killCall = $x::Throw($x::Constant([System.ComponentModel.Win32Exception]::new($faultText), [System.Exception]))
            }
            $returned = $x::Call($x::Constant($lateLog), $enqueue, $x::Constant('returned'))
            $killLate = $x::TryCatch(
                $x::IfThen($x::NotEqual($res, $x::Constant($null, [System.Diagnostics.Process])), $x::Block($killCall, $returned)),
                $x::Catch([System.InvalidOperationException], $returned),
                $x::Catch($ex, $x::Call($x::Constant($lateLog), $enqueue, $x::Call($concat, $x::Constant('error: '), $x::Property($ex, 'Message')))))
            $null = $startTask.ContinueWith($x::Lambda([Action[System.Threading.Tasks.Task[System.Diagnostics.Process]]], $killLate, $t).Compile())
            Register-LaneUnconfirmedChild -ProcessId 0 -Process $null -Reason 'start-overran' `
                -Detail ('Process.Start did not return within the {0} ms deadline; at this record the child (if one launched) is not identified: its pid, and whether the kill raised, are in startState and lateKill when they are known, and a kill is attempted but never confirmed' -f $TimeoutMs)
            # the entry names the late child once its start returns: Pid and Process read the start task's result
            $entry = $script:LANE_BOUNDED_CHILD_UNCONFIRMED[$script:LANE_BOUNDED_CHILD_UNCONFIRMED.Count - 1]
            $entry | Add-Member -NotePropertyName StartTask -NotePropertyValue $startTask -Force
            $entry | Add-Member -NotePropertyName LateKillLog -NotePropertyValue $lateLog -Force
            $entry | Add-Member -MemberType ScriptProperty -Name Process -Force -Value {
                if ($this.StartTask.IsCompletedSuccessfully) { $this.StartTask.Result } else { $null } }
            $entry | Add-Member -MemberType ScriptProperty -Name Pid -Force -Value {
                $r = if ($this.StartTask.IsCompletedSuccessfully) { $this.StartTask.Result } else { $null }
                if ($null -ne $r) { try { [int]$r.Id } catch { 0 } } else { 0 } }
            # pending (Process.Start has not returned) | resolved (a child, pid known) | no-child (it launched nothing) | faulted
            $entry | Add-Member -MemberType ScriptProperty -Name StartState -Force -Value {
                $st = $this.StartTask
                if (-not $st.IsCompleted) { 'pending' }
                elseif ($st.IsFaulted -or $st.IsCanceled) { 'faulted' }
                elseif ($null -eq $st.Result) { 'no-child' }
                else { 'resolved' } }
            # NARROWED-1 r6 (adversary A6): the receipt reads pid, startState and lateKill from ONE observation of the start task
            # (Pid and StartState above each look again, and a start that resolves between two reads left pid 0 beside
            # startState resolved). pid 0 + pending is "not identified as of that observation".
            $entry | Add-Member -MemberType ScriptProperty -Name Snapshot -Force -Value {
                $st = $this.StartTask
                if (-not $st.IsCompleted) { return [pscustomobject]@{ pid = 0; startState = 'pending'; lateKill = 'pending' } }
                $startFaulted = [bool]($st.IsFaulted -or $st.IsCanceled)
                $startedChild = if (-not $startFaulted) { $st.Result } else { $null }
                $childPid = if ($null -ne $startedChild) { try { [int]$startedChild.Id } catch { 0 } } else { 0 }
                $startState = if ($startFaulted) { 'faulted' } elseif ($null -eq $startedChild) { 'no-child' } else { 'resolved' }
                $killLog = @($this.LateKillLog.ToArray())
                $killState = if ($killLog.Count -gt 0) { [string]$killLog[0] } elseif ($startState -eq 'no-child') { 'none' } else { 'pending' }
                [pscustomobject]@{ pid = $childPid; startState = $startState; lateKill = $killState } }
            # pending (nothing reported yet) | returned (Kill returned without raising: not a confirmation the child is gone) |
            # error: <message> | none (no child to kill)
            $entry | Add-Member -MemberType ScriptProperty -Name LateKill -Force -Value {
                $log = @($this.LateKillLog.ToArray())
                if ($log.Count -gt 0) { [string]$log[0] }
                elseif ($this.StartTask.IsCompletedSuccessfully -and $null -eq $this.StartTask.Result) { 'none' }
                else { 'pending' } }
            return $null
        }
        $p = $startTask.Result
        if ($null -eq $p) { return $null }
        # NARROWED-1 r2 (adversary pass 2 A2): the check above and the start are two steps; a parent descheduled between
        # them starts the child past the deadline. The deadline is read again once the child exists: past it, the child
        # goes straight to cleanup, and nothing is written to it.
        if ((Get-LaneBoundedChildLeftMs -Stopwatch $sw -TimeoutMs $TimeoutMs -Point 'started') -le 0) {
            if (-not (Stop-LaneBoundedChild -Process $p -Context 'started-after-deadline' -Clock $sw -BoundMs ([double]$TimeoutMs + $script:LANE_ROLLOUT_LOOKUP_OUTPUT_GRACE_MS))) { $keep = $true }
            return $null
        }
        # stdout is read as RAW BYTES: a StreamReader would silently drop a leading byte-order mark, so a child printing
        # BOM + kind would read as the bare kind. The bytes are decoded strictly below (an invalid sequence reads $null).
        $outBuf = [System.IO.MemoryStream]::new()
        $out = $p.StandardOutput.BaseStream.CopyToAsync($outBuf)
        # drained so a chatty child never blocks on a full pipe; NARROWED-1 r6 (ROLLOUT-CHILD-STDERR-EOF-1): and its end is
        # checked below, because a descendant can hold stderr open while stdout is already closed
        $errTask = $p.StandardError.ReadToEndAsync()
        # the request goes in asynchronously under the same deadline: a child that never reads stdin cannot block a write
        # strict: a request that cannot be encoded (a lone surrogate) throws here, in the cleanup branch, never a mangled send
        $inBytes = [System.Text.UTF8Encoding]::new($false, $true).GetBytes($StdinText)
        # NARROWED-1 r1 (sol r5b A1): the stdin write gets only what is LEFT of the deadline after start-up, not a fresh
        # $TimeoutMs, so start-up + stdin + exit share one deadline and cleanup starts by $TimeoutMs (+ one reap grace).
        # (adversary A2) and it never STARTS once the deadline is spent: the child goes straight to cleanup.
        $wrote = $false
        if ((Get-LaneBoundedChildLeftMs -Stopwatch $sw -TimeoutMs $TimeoutMs -Point 'write') -gt 0) {
            $in = $p.StandardInput.BaseStream.WriteAsync($inBytes, 0, $inBytes.Length)
            # NARROWED-1 r6 (sol r5 TB-01): spent in slices that re-read the deadline, as every wait below
            $wrote = Invoke-LaneSlicedWait -LeftMs { Get-LaneBoundedChildLeftMs -Stopwatch $sw -TimeoutMs $TimeoutMs -Point 'stdin' } `
                -WaitOnce { param($w) $in.Wait([int]$w) }
            # NARROWED-1 r6 (adversary A2): the check that let the write start and the write itself are two steps; a write that
            # COMPLETED after the deadline is not a request delivered in time. The child is cleaned up at once (it may already
            # hold the request: that cannot be unsent, but nothing it answers is read) instead of being waited for.
            if ($wrote -and (Get-LaneBoundedChildElapsedMs -Stopwatch $sw -Point 'stdin-done') -gt $TimeoutMs) { $wrote = $false }
        }
        if ($wrote) { $p.StandardInput.Close() }
        $hook = $script:LANE_BOUNDED_CHILD_AFTER_WRITE_HOOK
        if ($null -ne $hook) { & $hook }
        # r5 (adversary A1): the deadline is a deadline on the RESULT, not only on the wait. A parent descheduled past it
        # finds the child already exited (WaitForExit(0) is true), so the elapsed time is checked as well: a result that
        # arrives after the deadline reads null, and the (already exited) child is still reaped through the same path.
        # NARROWED-1 r6 (sol r5 TB-01): the exit grant is not computed once and spent whole: a parent descheduled between the
        # grant and the wait (t=500 -> t=4000 of a 3000 ms deadline) ran the stale 2500 ms. Each slice re-reads the deadline.
        $exited = $false
        if ($wrote) {
            $exited = Invoke-LaneSlicedWait -LeftMs { Get-LaneBoundedChildLeftMs -Stopwatch $sw -TimeoutMs $TimeoutMs -Point 'exit' } `
                -WaitOnce { param($w) $p.WaitForExit([int]$w) }
        }
        $exitedMs = Get-LaneBoundedChildElapsedMs -Stopwatch $sw -Point 'exited'
        if (-not $exited -or $exitedMs -gt $TimeoutMs) {
            # r2 adversary pass 1 A2: a stale exit grant spent late must not open a fresh full grace: cleanup gets only
            # what is left of TimeoutMs + grace on this call's clock
            if (-not (Stop-LaneBoundedChild -Process $p -Context 'timeout' -Clock $sw -BoundMs ([double]$TimeoutMs + $script:LANE_ROLLOUT_LOOKUP_OUTPUT_GRACE_MS))) { $keep = $true }
            return $null
        }
        # WaitForExit() without a deadline would also wait for the redirected streams, which a grandchild can hold open.
        # The child itself is gone, so there is no handle to keep; but a descendant still holding stdout means the tree is
        # not provably gone, and that is reported rather than read as an ordinary null.
        # NARROWED-1 r6: BOTH pipes are waited for (a descendant can hold stderr while stdout is closed), in slices that re-read
        # the clock (through the seam, point 'output'), so a pause here cannot renew the grace either.
        # r9 (review pass r8b A3): the grace ends ONCE, a fixed time after the child's exit was seen, and every slice gets what is
        # left of that; measured against TimeoutMs + grace, a caller that came back late was granted another full grace.
        $pipes = [System.Threading.Tasks.Task[]]@($out, $errTask)
        $outEndMs = $exitedMs + $script:LANE_ROLLOUT_LOOKUP_OUTPUT_GRACE_MS
        $outLeftBlock = { [int][Math]::Ceiling([Math]::Max(0.0, $outEndMs - (Get-LaneBoundedChildElapsedMs -Stopwatch $sw -Point 'output'))) }
        $pipesClosed = Invoke-LaneSlicedWait -LeftMs $outLeftBlock -WaitOnce {
            param($w)
            try { [void][System.Threading.Tasks.Task]::WaitAll($pipes, [int]$w) } catch { }
            $out.IsCompleted -and $errTask.IsCompleted }
        if (-not $pipesClosed) {
            $heldPipe = if (-not $out.IsCompleted) { 'stdout' } else { 'stderr' }
            Register-LaneUnconfirmedChild -ProcessId $p.Id -Process $null -Reason 'output-held-open' `
                -Detail ('the child exited but a descendant still holds its {0} open; the tree cannot be proven gone' -f $heldPipe)
            return $null
        }
        # r9 (A3): the clock is read AFTER both pipes were seen closed, so passing here proves they closed inside the grace. A
        # caller that comes back later cannot tell when they closed: that is no evidence, and it is named.
        if ((Get-LaneBoundedChildElapsedMs -Stopwatch $sw -Point 'output-done') -gt $outEndMs) {
            Register-LaneUnconfirmedChild -ProcessId $p.Id -Process $null -Reason 'output-closed-late' `
                -Detail ('the output pipes were seen closed only after the {0} ms output grace; the output is not taken' -f $script:LANE_ROLLOUT_LOOKUP_OUTPUT_GRACE_MS)
            return $null
        }
        # adversary A5: a COMPLETED task is not a clean EOF -- a copy that faulted or was cancelled completed too. Either pipe
        # failing means the output is a prefix: recorded, and read as no answer.
        if (-not ($out.IsCompletedSuccessfully -and $errTask.IsCompletedSuccessfully)) {
            Register-LaneUnconfirmedChild -ProcessId $p.Id -Process $null -Reason 'output-read-failed' `
                -Detail 'a pipe copy of the exited child faulted or was cancelled; its output is not a complete stream'
            return $null
        }
        if ($p.ExitCode -ne 0) { return $null }
        # r5 (adversary A1): the output grace wait above can also carry the call past the deadline
        # NARROWED-1 r1 (sol r5b A2): the result is decoded FIRST and the deadline is checked LAST, on the sub-millisecond
        # clock (integer ElapsedMilliseconds read 3000.750 ms as 3000 and admitted it): output observed after the deadline,
        # or decoded after it, reads null.
        $res = [System.Text.UTF8Encoding]::new($false, $true).GetString($outBuf.ToArray())
        if ((Get-LaneBoundedChildElapsedMs -Stopwatch $sw -Point 'accept') -gt $TimeoutMs) { return $null }
        $result = $res
    } catch {
        if ($null -ne $p) {
            $live = $true
            try { $live = -not $p.HasExited } catch { $live = $true }
            if ($live -and -not (Stop-LaneBoundedChild -Process $p -Context 'exception' -Clock $sw -BoundMs ([double]$TimeoutMs + $script:LANE_ROLLOUT_LOOKUP_OUTPUT_GRACE_MS))) { $keep = $true }
        }
        return $null
    } finally {
        # NARROWED-1 r2 (adversary pass 2 A2): between a grant and its call (WriteAsync, WaitForExit, a kill) the parent
        # can still be descheduled, and no check closes that gap: the result is refused by the clock checks, but the time
        # is spent. A call that ends past TimeoutMs + the grace is recorded, so the receipt names the overrun.
        $spent = Get-LaneBoundedChildElapsedMs -Stopwatch $sw -Point 'finally'
        $bound = [double]$TimeoutMs + $script:LANE_ROLLOUT_LOOKUP_OUTPUT_GRACE_MS
        if ($spent -gt $bound + $script:LANE_BOUNDED_CHILD_OVERRUN_SLACK_MS) {
            $overran = $true
            $overrunPid = 0
            try { if ($null -ne $p) { $overrunPid = [int]$p.Id } } catch { }
            Register-LaneUnconfirmedChild -ProcessId $overrunPid -Process $null -Reason 'deadline-overrun' `
                -Detail ('the bounded call took {0:0} ms against TimeoutMs + grace = {1:0} ms (descheduled between a check and its call)' -f $spent, $bound)
        }
        if ($null -ne $p -and -not $keep) { $p.Dispose() }
    }
    # a diagnosed overrun and a result never travel together: the receipt that names the overrun never books the kind
    if ($overran) { return $null }
    return $result
}

# r2 adversary pass 1 A4: the keys the rollout read takes from a line. A line is refused when any object in it holds two
# keys equal ignoring case (ConvertFrom-Json would keep one silently), or a key that equals one of these ignoring case
# but not ordinally ("CODEX_ERROR_INFO" was read as codex_error_info by the case-insensitive member lookup).
$script:LANE_ROLLOUT_READ_KEYS = @('type', 'payload', 'id', 'timestamp', 'last_agent_message', 'error', 'codex_error_info')
function Test-LaneJsonKeysExact {
    param([AllowEmptyString()][AllowNull()][string]$Line)
    if ([string]::IsNullOrEmpty($Line)) { return $false }
    try {
        $doc = [System.Text.Json.JsonDocument]::Parse($Line)
    } catch { return $false }
    try {
        $todo = [System.Collections.Generic.Stack[System.Text.Json.JsonElement]]::new()
        $todo.Push($doc.RootElement)
        while ($todo.Count -gt 0) {
            $e = $todo.Pop()
            if ($e.ValueKind -eq [System.Text.Json.JsonValueKind]::Object) {
                $seen = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
                foreach ($prop in $e.EnumerateObject()) {
                    if (-not $seen.Add($prop.Name)) { return $false }
                    foreach ($k in $script:LANE_ROLLOUT_READ_KEYS) {
                        if ([string]::Equals($prop.Name, $k, [System.StringComparison]::OrdinalIgnoreCase) -and
                            -not [string]::Equals($prop.Name, $k, [System.StringComparison]::Ordinal)) { return $false }
                    }
                    $todo.Push($prop.Value)
                }
            } elseif ($e.ValueKind -eq [System.Text.Json.JsonValueKind]::Array) {
                foreach ($item in $e.EnumerateArray()) { $todo.Push($item) }
            }
        }
        return $true
    } catch { return $false } finally { $doc.Dispose() }
}

# The filesystem half of the lookup. It runs ONLY inside the bounded child (Get-CodexRolloutProviderEventKind), never in
# the runner: every directory listing, attribute read and file open below can follow a redirect a concurrent writer
# installed after the reparse walk checked the path (r2 pass 3 A1), so none of it may touch the runner's wall clock.
function Find-CodexRolloutProviderEventKind {
    param(
        [Parameter(Mandatory)][string]$SessionId,
        [Parameter(Mandatory)][datetime]$NotBefore,
        [Parameter(Mandatory)][string]$Root
    )
    $sid = $SessionId
    $root = $Root
    $nb = $NotBefore.ToUniversalTime()
    try {
        # A2: a local fixed drive only; a UNC path or a network / removable drive is never touched.
        # NARROWED-1 r1 (adversary A5): any two leading separators, mixed ("/\", "\/") included, are a UNC / device path.
        if ($root -match '^[\\/]{2}' -or -not [System.IO.Path]::IsPathFullyQualified($root)) { return $null }
        if ([System.IO.DriveInfo]::new([System.IO.Path]::GetPathRoot($root)).DriveType -ne [System.IO.DriveType]::Fixed) { return $null }
        # r2 pass 2 A1: no reparse point on the root, its ancestors, a day folder, or the rollout file itself. A cheap first
        # filter only (r3): a swap after it is bounded by the child's deadline, not by this check.
        if ((Get-LaneLocalPathState -Path $root) -cne 'ok') { return $null }
        $files = New-Object System.Collections.Generic.List[System.IO.FileInfo]
        # codex names the day folder by LOCAL date; bound the search to the run's days (+/- 1 for midnight and zone).
        # NARROWED-1 r1 (sol r5b A4): the folder name is the GREGORIAN date in the invariant culture; '{0:yyyy}' -f used the
        # thread culture, so th-TH named 2569\12\04 and missed the real 2026\12\04 rollout.
        $inv = [Globalization.CultureInfo]::InvariantCulture
        # r2 adversary pass 1 A3: the first folder is the local date of the EARLIEST eligible start (the UTC floor below,
        # NotBefore - 1 day), less one more day for a clock or zone step; across a DST change the local date of the floor
        # can be two days before NotBefore's, which the old "NotBefore's local date - 1" never read.
        # r2 (adversary pass on c998a5d6 A3): the last folder is one day past the LATER of the live clock's date and
        # NotBefore's own local date, so a clock stepped back during the run still reads the day the run started in
        $lastDay = (Get-Date).Date
        # NARROWED-1 r6 (adversary A7): a run is hours long, so the live clock may lead NotBefore's local date by two days at
        # most; a wall clock stepped FORWARD (to a year ahead) widened the loop over unrelated calendar days, where one denied
        # folder voided a correct rollout and a large step spent the child's deadline on attributes
        if ($lastDay -gt $nb.ToLocalTime().Date.AddDays(2)) { $lastDay = $nb.ToLocalTime().Date.AddDays(2) }
        if ($nb.ToLocalTime().Date -gt $lastDay) { $lastDay = $nb.ToLocalTime().Date }
        for ($d = $nb.AddDays(-1).ToLocalTime().Date.AddDays(-1); $d -le $lastDay.AddDays(1); $d = $d.AddDays(1)) {
            $dir = [System.IO.Path]::Combine($root, $d.ToString('yyyy', $inv), $d.ToString('MM', $inv), $d.ToString('dd', $inv))
            $state = Get-LaneLocalPathState -Path $dir
            if ($state -ceq 'missing') { continue }
            if ($state -cne 'ok') { return $null }
            foreach ($f in [System.IO.DirectoryInfo]::new($dir).GetFiles("rollout-*-$sid.jsonl")) { $files.Add($f) }
        }
        if ($files.Count -ne 1) { return $null }
        if (($files[0].Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { return $null }
        $ends = Read-LaneFileEndLines -Path $files[0].FullName -Cap $script:LANE_ROLLOUT_READ_CAP
        if ($null -eq $ends) { return $null }
        # r3 (r2 pass 3 A2): ConvertFrom-Json unwraps a one-element array unless -NoEnumerate; each line must be an OBJECT.
        # NARROWED-1 r1 (adversary A4): no -DateKind (PowerShell 7.4 cannot bind it); the timestamp is read below as the
        # DateTime instant ConvertFrom-Json made, or as the writer's string, never through a culture string.
        # r2 adversary pass 1 A4: member reads below are case-insensitive and ConvertFrom-Json keeps only the last of two
        # equal keys, so both lines are first checked to carry every key EXACTLY once, in exactly the writer's spelling
        if (-not (Test-LaneJsonKeysExact -Line $ends.first) -or -not (Test-LaneJsonKeysExact -Line $ends.last)) { return $null }
        $meta = $ends.first | ConvertFrom-Json -NoEnumerate -ErrorAction Stop
        # r3b (adversary r3b A2): every NESTED object read below must be an object too -- member access on an array
        # enumerates, so {"payload":[{"id":..}]} would hand back the element's id as if payload were the object.
        if ($meta -isnot [System.Management.Automation.PSCustomObject]) { return $null }
        if ($meta.payload -isnot [System.Management.Automation.PSCustomObject]) { return $null }
        if (-not (Test-LaneOrdinalEq $meta.type 'session_meta') -or -not (Test-LaneOrdinalEq $meta.payload.id $sid)) { return $null }
        # NARROWED-1 r1 (sol r5b A5): the exact instant, compared in UTC. ConvertFrom-Json turns an ISO 8601 string into a
        # DateTime (Utc for "Z", Local for an offset; both the same instant, milliseconds kept), which is used as it is; the
        # old [string] cast went through the thread culture and lost the milliseconds and the offset. A string that was
        # not converted must be an ISO 8601 round-trip string (fraction optional; Z, an offset, or none = UTC).
        # NARROWED-1 r6 (adversary A3): the timestamp is read as the JSON STRING the line carries, never through ConvertFrom-Json:
        # that cmdlet turns "/Date(1797379200000)/", "2026-12-16T24:00:00Z" and "+0000" offsets into DateTime values that then
        # skipped the exact-shape parse below. Only a JSON string of the accepted ISO 8601 round-trip shape names an instant.
        $tsText = $null
        $metaDoc = [System.Text.Json.JsonDocument]::Parse($ends.first)
        try {
            $pe = [System.Text.Json.JsonElement]::new()
            $te = [System.Text.Json.JsonElement]::new()
            if ($metaDoc.RootElement.TryGetProperty('payload', [ref]$pe) -and $pe.ValueKind -eq [System.Text.Json.JsonValueKind]::Object -and
                $pe.TryGetProperty('timestamp', [ref]$te) -and $te.ValueKind -eq [System.Text.Json.JsonValueKind]::String) { $tsText = $te.GetString() }
        } finally { $metaDoc.Dispose() }
        if ($null -eq $tsText) { return $null }
        $dto = [DateTimeOffset]::MinValue
        if (-not [DateTimeOffset]::TryParseExact($tsText, [string[]]@("yyyy-MM-dd'T'HH:mm:ss.FFFFFFFK", "yyyy-MM-dd'T'HH:mm:ssK"), $inv,
                [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$dto)) { return $null }
        $startedUtc = $dto.UtcDateTime
        if ($startedUtc -lt $nb.AddDays(-1)) { return $null }
        # the run's terminal event: the LAST non-blank line, and it must be a task_complete event with a typed error
        $last = $ends.last | ConvertFrom-Json -NoEnumerate -ErrorAction Stop
        if ($last -isnot [System.Management.Automation.PSCustomObject]) { return $null }
        if ($last.payload -isnot [System.Management.Automation.PSCustomObject]) { return $null }
        if (-not (Test-LaneOrdinalEq $last.type 'event_msg') -or -not (Test-LaneOrdinalEq $last.payload.type 'task_complete')) { return $null }
        # r2 (adversary pass on c998a5d6 A4): the key must be PRESENT and null; a missing member also reads as null
        $lam = $last.payload.PSObject.Properties['last_agent_message']
        if ($null -eq $lam -or $null -ne $lam.Value) { return $null }
        $err = $last.payload.PSObject.Properties['error']
        if ($null -eq $err -or $err.Value -isnot [System.Management.Automation.PSCustomObject]) { return $null }
        $info = $err.Value.PSObject.Properties['codex_error_info']
        if ($null -eq $info -or $info.Value -isnot [string]) { return $null }
        foreach ($k in $script:LANE_CODEX_ERROR_INFO_KINDS.Keys) { if (Test-LaneOrdinalEq $info.Value $k) { return $script:LANE_CODEX_ERROR_INFO_KINDS[$k] } }
        return $null
    } catch { return $null }
}

# The stderr Get-ProviderRefusal scans: the echoed prompt removed as ONE block, never line by line (sol R2 finding 2).
function Remove-LanePromptBlock {
    param([AllowEmptyString()][AllowNull()][string]$Text, [AllowEmptyString()][AllowNull()][string]$Prompt = '')
    if ([string]::IsNullOrEmpty($Text)) { return '' }
    if ([string]::IsNullOrEmpty($Prompt)) { return $Text }
    $needle = $Prompt -replace "`r`n", "`n"
    $hay    = $Text   -replace "`r`n", "`n"
    $i = $hay.IndexOf($needle, [System.StringComparison]::Ordinal)
    if ($i -ge 0) { return $hay.Remove($i, $needle.Length) }
    return $hay
}

# NARROWED-1 r1 (sol r5b A7): the NO-ANSWER kinds stderr could still prove, by the classifier's own text gates: after the
# prompt block is removed, an ERROR-framed line names the kind AND is the run's terminal output. A provider event can
# change the verdict only for these kinds, so the rollout lookup runs only when this is non-empty.
function Get-LaneNoAnswerCandidateKinds {
    param([AllowEmptyString()][AllowNull()][string]$Text, [AllowEmptyString()][AllowNull()][string]$Prompt = '')
    $found = New-Object System.Collections.Generic.List[string]
    if ([string]::IsNullOrWhiteSpace($Text)) { return }
    $lines = @(Split-LaneLines -Text (Remove-LanePromptBlock -Text $Text -Prompt $Prompt))
    # adversary A7: one backward walk per kind (linear), never a forward scan per candidate line
    foreach ($k in $script:LANE_NO_ANSWER_REFUSAL_KINDS) {
        if ($null -ne (Get-LaneNoAnswerTerminalLine -Lines $lines -Kind $k)) { $found.Add($k) }
    }
    return $found.ToArray()
}

# The first ERROR-framed line naming $Kind inside the run's terminal block, or $null (linear).
function Get-LaneNoAnswerTerminalLine {
    param([string[]]$Lines, [string]$Kind)
    $tb = Get-LaneNoAnswerTerminalBlock -Lines $Lines -Kind $Kind
    if ($null -eq $tb) { return $null }
    for ($li = $tb.start; $li -lt $tb.footer; $li++) {
        if ((Test-LaneErrorFramedLine -Line $Lines[$li] -RequireColon) -and (@(Get-RefusalKinds -Line $Lines[$li]) -ccontains $Kind)) { return $Lines[$li] }
    }
    return $null
}

# r3 (adversary r2 pass 3 A1, HUB RULING): the session-rollout lookup. The in-memory filters (an answer, no ERROR line
# naming a NO-ANSWER kind, no session id in codex's own header, a UNC or relative root) run here; everything that
# touches the filesystem runs in a CHILD pwsh under a hard deadline (Find-CodexRolloutProviderEventKind). The child's
# stdout carries only the kind or nothing. An overrun (the tree is killed), a non-zero exit, a start failure, or stdout
# that is not EXACTLY a known NO-ANSWER kind reads $null: fail-safe, the run books ended-incomplete, never refused.
function Get-CodexRolloutProviderEventKind {
    [CmdletBinding()]
    param(
        [AllowEmptyString()][AllowNull()][string]$Text,   # the run's stderr (its header carries the session id)
        [Parameter(Mandatory)][datetime]$NotBefore,       # the runner's own start; a session a day older is not this run
        [AllowEmptyString()][AllowNull()][string]$Answer = '',  # the answer Get-ProviderRefusal judges: one means no lookup
        [AllowEmptyString()][AllowNull()][string]$Prompt = '',  # NARROWED-1 r1 (A7): the prompt Get-ProviderRefusal removes
        [int]$TimeoutMs = 0,                              # 0: the ceiling; > 0 lowers it, never raises it
        [string]$TestChildPrelude = ''                    # test seam only: PowerShell run in the child before the lookup
    )
    # A2: look only when the event could change the verdict -- a NO-ANSWER kind is never read beside an answer, and never
    # without an ERROR-framed stderr line naming it.
    # NARROWED-1 r1 (sol r5b A7): "could change the verdict" is the classifier's OWN test (Get-LaneNoAnswerCandidateKinds,
    # shared with Get-ProviderRefusal): the echoed prompt block is removed first and the line must be the run's terminal
    # output, so a sentence only in the prompt, or followed by more work, never starts the child.
    if (Test-LaneAnswerHasSubstance -Answer $Answer) { return $null }
    if (@(Get-LaneNoAnswerCandidateKinds -Text $Text -Prompt $Prompt).Count -eq 0) { return $null }
    $sid = Get-CodexStderrSessionId -Text $Text
    if ($null -eq $sid) { return $null }
    try {
        # r4 pass 2 A1: the root is built INSIDE the try, by Path.Combine (Join-Path throws a terminating "Cannot find drive"
        # for a root on a vanished drive, which escaped to the runner's outer handler as state=failed).
        $root = if ($env:MLV_CODEX_SESSIONS_DIR) { $env:MLV_CODEX_SESSIONS_DIR }
                elseif ($env:CODEX_HOME) { [System.IO.Path]::Combine($env:CODEX_HOME, 'sessions') }
                else { [System.IO.Path]::Combine([Environment]::GetFolderPath('UserProfile'), '.codex\sessions') }
        # A2: a UNC or relative root never even starts the child (the child re-checks it, and the drive type).
        # NARROWED-1 r1 (adversary A5): any two leading separators, mixed ("/\", "\/") included, never start the child.
        if ($root -match '^[\\/]{2}' -or -not [System.IO.Path]::IsPathFullyQualified($root)) { return $null }
        $helper = $script:LANE_PROVIDER_REFUSAL_SCRIPT
        if ([string]::IsNullOrEmpty($helper)) { return $null }
        # r5 (sol r4 hardening): an explicit -TimeoutMs may only LOWER the environment-selected ceiling, never raise it.
        $ceiling = Get-LaneRolloutLookupTimeoutMs
        $deadline = if ($TimeoutMs -gt 0) { [Math]::Min($TimeoutMs, $ceiling) } else { $ceiling }
        $exe = [Environment]::ProcessPath
        if ([string]::IsNullOrEmpty($exe) -or [System.IO.Path]::GetFileNameWithoutExtension($exe) -notin @('pwsh')) {
            $exe = Join-Path $PSHOME 'pwsh.exe'
        }
        $json = [pscustomobject]@{
            helper = $helper; sid = $sid; root = $root
            notBeforeTicks = $NotBefore.ToUniversalTime().Ticks
            prelude = if ($TestChildPrelude) { $TestChildPrelude } else { [string]$script:LANE_ROLLOUT_LOOKUP_TEST_PRELUDE }
        } | ConvertTo-Json -Compress
        # NARROWED-1 r1 (sol r5b A3): the request crosses stdin as Base64 of its UTF-8 bytes, which is ASCII in every code
        # page: the child's console decoded raw UTF-8 in the input code page (437), so C:\Users\Rene-acute\.codex became
        # mojibake and the real rollout (or the helper) was missed.
        $request = [Convert]::ToBase64String([System.Text.UTF8Encoding]::new($false, $true).GetBytes($json))
        # The child reads its request from stdin, so no path or id is ever re-parsed from a command line. Its stdout is
        # set to UTF-8 without a BOM, and it writes the kind with Write (no newline); nothing else reaches stdout.
        $child = @'
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)
$q = [System.Text.UTF8Encoding]::new($false, $true).GetString([Convert]::FromBase64String([Console]::In.ReadToEnd().Trim())) | ConvertFrom-Json -NoEnumerate
. $q.helper
if ($q.prelude) { . ([scriptblock]::Create([string]$q.prelude)) }
$k = Find-CodexRolloutProviderEventKind -SessionId $q.sid -Root $q.root -NotBefore ([datetime]::new([long]$q.notBeforeTicks, [System.DateTimeKind]::Utc))
if ($k) { [Console]::Out.Write([string]$k) }
exit 0
'@
        $encoded = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($child))
        $out = Invoke-LaneBoundedChild -Exe $exe -TimeoutMs $deadline -StdinText $request -ArgumentList @(
            '-NoLogo', '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-EncodedCommand', $encoded)
        if ($null -eq $out) { return $null }
        foreach ($k in $script:LANE_NO_ANSWER_REFUSAL_KINDS) { if (Test-LaneOrdinalEq $out $k) { return $k } }
        return $null
    } catch { return $null }
}

function Get-ProviderRefusal {
    [CmdletBinding()]
    param(
        [AllowEmptyString()][AllowNull()][string]$Text,          # stderr
        [string]$Engine = 'unknown',
        [AllowEmptyString()][AllowNull()][string]$Prompt = '',   # echoed by codex into stderr; removed as a block
        [AllowEmptyString()][AllowNull()][string]$Answer = '',   # stdout: the answer (codex) / the envelope (claude)
        # The runner killed the child at its timeout: the provider did not end the run, so no NO-ANSWER kind is read.
        [switch]$TimedOut,
        # NARROWED-1 r6 (sol r5 T-03): the runner's drain of the child's pipes did not reach EOF (a descendant still holds one),
        # so $Text is a PREFIX of the run's stderr and $Answer of its stdout. A prefix that happens to carry a header, the
        # refusal line and a footer is not terminal evidence: a NO-ANSWER kind is never read from it.
        [switch]$OutputIncomplete,
        # r2 (adversary A1): the NO-ANSWER kind a provider EVENT proved for this run (Get-CodexRolloutProviderEventKind),
        # never text. A NO-ANSWER kind is read only when this names it; empty means stderr alone, which never suffices.
        [AllowEmptyString()][AllowNull()][string]$ProviderEventKind = ''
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
        # NARROWED-1 r1 (sol r5b A6): a NO-ANSWER kind is a CODEX provider event (the rollout's terminal error); a Claude
        # envelope that quotes the OpenAI filter sentence never takes it, so it keeps its own kind or the 429 fallback below.
        $kind = @(Get-RefusalKinds -Line $msg | Where-Object { $script:LANE_NO_ANSWER_REFUSAL_KINDS -cnotcontains $_ }) | Select-Object -First 1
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
    # PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1 r1 (adversary A1): a NO-ANSWER kind never names an answer line's kind. The
    # content filter refuses the response itself: every measured refusal (fleet-runs\review-pr880-sol-r1-20261121T0825Z,
    # review-adversary-APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-1-r1-d1708af1) has an empty stdout. So an answer that IS the
    # sentence is a lane that answered (it printed a historical stderr line it was asked to print), even when its own
    # stderr carries the same line as tool output; the kind is read from stderr only when there is no answer.
    $answerKinds = $null
    if (Test-LaneAnswerHasSubstance -Answer $Answer) {
        $ansLines = @((Split-LaneLines -Text $Answer) | Where-Object { Test-LaneAnswerHasSubstance -Answer $_ })
        $answerKinds = New-Object System.Collections.Generic.List[string]
        foreach ($al in $ansLines) {
            $aks = @(if (Test-LaneErrorFramedLine -Line $al -AnswerLine) { Get-RefusalKinds -Line $al | Where-Object { $script:LANE_NO_ANSWER_REFUSAL_KINDS -cnotcontains $_ } })
            if ($aks.Count -eq 0) { return $null }
            foreach ($ak in $aks) { if (-not $answerKinds.Contains($ak)) { $answerKinds.Add($ak) } }
        }
        if (Test-LaneAnswerIsRequestedOutput -Answer $Answer -Prompt $Prompt) { return $null }
    }
    if ([string]::IsNullOrWhiteSpace($Text)) { return $null }
    $scan = Remove-LanePromptBlock -Text $Text -Prompt $Prompt
    $scanLines = @(Split-LaneLines -Text $scan)
    # NARROWED-1 r1 (adversary A1): a NO-ANSWER kind a provider EVENT proved (and whose ERROR line is the run's terminal
    # output) outranks every earlier legacy line: a recovered "ERROR: upstream probe returned 429" earlier in the run, or
    # " HTTP 429" on the refusal line itself, must not turn a proven content-filter refusal into a wait-and-retry.
    # r9 (review pass r8b A7): and only for the codex engine: the event is a codex session event, so no other engine can have one.
    if ((Test-LaneOrdinalEq $Engine 'codex') -and -not $TimedOut -and -not $OutputIncomplete -and $null -eq $answerKinds -and $script:LANE_NO_ANSWER_REFUSAL_KINDS -ccontains $ProviderEventKind) {
        $proved = Get-LaneNoAnswerTerminalLine -Lines $scanLines -Kind $ProviderEventKind
        if ($null -ne $proved) { return New-RefusalRecord -Kind $ProviderEventKind -Engine $Engine -Match $proved }
    }
    for ($li = 0; $li -lt $scanLines.Count; $li++) {
        $line = $scanLines[$li]
        if (-not (Test-LaneErrorFramedLine -Line $line)) { continue }
        # every kind the stderr line names counts; the first one the answer also names is the reported kind (r4 pass 2, A3)
        $kind = $null
        foreach ($k in @(Get-RefusalKinds -Line $line)) {
            if ($null -ne $answerKinds -and -not $answerKinds.Contains($k)) { continue }
            # PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1 r1 pass 2 (adversary A1): a NO-ANSWER kind is the provider ENDING the
            # run, so it is read only from a run that ended on its own (not -TimedOut) and only when the line is the
            # run's terminal output (Test-LaneNoAnswerRefusalIsTerminal). The same line printed earlier as tool output
            # (a lane that read a historical stderr) is followed by more work, or by the runner's kill.
            # r2 (adversary A1, HUB RULING): and only when a provider EVENT of this run names the same kind
            # (-ProviderEventKind, from the codex session rollout): a lane that printed the WHOLE historical tail, footer
            # included, and then crashed has terminal-looking text but no such event, so it reads ended-incomplete.
            # NARROWED-1 r1 (adversary A1, A7): every case that may read a NO-ANSWER kind returned above, in linear time.
            if ($script:LANE_NO_ANSWER_REFUSAL_KINDS -ccontains $k) { continue }
            $kind = $k; break
        }
        if ($null -eq $kind) { continue }
        return New-RefusalRecord -Kind $kind -Engine $Engine -Match $line
    }
    return $null
}
