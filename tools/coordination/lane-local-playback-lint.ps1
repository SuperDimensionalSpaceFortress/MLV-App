# lane-local-playback-lint.ps1 -- HUB-VM-NO-LOCAL-PLAYBACK-1 (owner objection 2026-10-11). Dot-source it; it defines three functions and runs nothing.
#
#   Get-HubHostConfig                       the tracked host list (tools/profiling/dual-venue/hub-hosts.json)
#   Test-HubHost [-ComputerName <name>]     $true when this host (COMPUTERNAME, else the runtime host name) is a hub host and the CI-fixture override is NOT set
#   Get-LocalPlaybackPromptFindings -Text   one string per sentence that tells a lane to run MLVApp playback locally (wrap the call in @())
#
# Why: the 2026-10-11 incident. A producer prompt said to run the exactness arms "where a GUI desktop session and the clip exist"; the lane found
# a copy of the clip on the hub VM and launched MLVApp.exe gui-smoke-playback there. The hub VM is a guest on Ultra-Magnus, so the window appeared
# on the owner's machine and the run contaminated the Ultra-Magnus venue legs. The app refuses that entry on a hub host (platform/qt/HubHostPlaybackGuard.h);
# this lint stops the INSTRUCTION earlier: Invoke-Lane.ps1 refuses a lane on a hub host whose prompt asks for local playback, and
# .claude-state\hub-autopilot\dispatch-perf-lane.ps1 refuses such a producer prompt before any lane is created.
#
# The binding "NO LOCAL PLAYBACK" section the dispatch scripts append is excluded from the scan (it names the forbidden flags on purpose), and a
# clause that is itself a prohibition (never / do not / must not / forbidden / refuse ...) is not an instruction. A clause that routes the work
# through a venue (Bachelor, Ultra-Magnus, the venue chain) is not a local launch -- in exactly the shapes enumerated below.
#
# Scope (HUB-VM-LINT-CLAUSE-SCOPE-1): a negation or a venue word exempts only the CLAUSE it sits in, never a later clause of the same sentence
# ("Do not run the venue chain, run playback locally" is refused; "Run playback on this host after the venue job finishes" is refused). Within
# a clause the venue qualification is read before the local-playback match, so "run playback locally on Bachelor through the venue chain" passes.
# A clause with no launch verb of its own ("... locally and on this host") carries the negation of the clause before it, never its venue words.
#
# Fail closed (HUB-VM-LINT-CLAUSE-SCOPE-1 r3). A clause that holds a local-playback marker (locally, on this host / the hub, here, a direct
# launch) is REFUSED unless it is a prohibition (its own never / do not / ..., or the prohibition it is coordinated with) or it matches one
# of the ENUMERATED affirmative shapes below. A venue word or a contrast word somewhere in the clause is NOT an exemption: r1b and r2 each
# read polarity from a word list and each list missed wordings master refuses ("locally since Bachelor is busy", "without audio locally",
# "not only on Bachelor but also locally" ...). Extend a SHAPE, in review, with the catalogue row that asks for it -- never a word list:
#   E1 venue-routed marker (rule 2, `locally` only): the marker is immediately followed by a routing preposition (on / via / through /
#      using) and a venue word inside the same clause -- "Run playback locally on Bachelor through the venue chain." Row: the probe of the
#      Sol review of PR #401 (CLAUSE_MUST_PASS in tools/repo_hygiene/test_hub_vm_no_local_playback.py).
#   E2 negated marker (rules 2, 3, 3b, 4): the marker opens a contrast complement, i.e. it is the first thing after without / not / , not /
#      , never / nor / instead of / rather than / skip / bypass -- "Run playback on Bachelor rather than locally.", "... through the venue
#      chain, not on this host." Rows: those two CLAUSE_MUST_PASS entries. A complement that merely CONTAINS the marker later ("without
#      audio locally") is not negated.
#   E3 venue-routed clause (rules 3, 3b, 4): a venue word exempts the marker's clause only inside a routing phrase (on / via / through /
#      using / at, an optional article, then the venue word) -- "The venue job calls <launcher> -Backend cpu on Bachelor." Row: that green
#      prompt in PromptLintTests.test_green_prompts_that_must_pass. "since Bachelor is busy" is not a routing phrase.
# Locus and defeaters (r4). E1 and E3 read a venue word only as the LOCUS of execution: the routing preposition's object is the venue itself
# and what follows it is the end of the clause, punctuation or a function word. "using Bachelor's clip", "on the Bachelor clip" and
# "through the venue chain output" name a venue as an attribute, so they route nothing. A local-host marker (on this host / the hub,
# a bare "here" that is not "from here") in the same clause, or in the verbless clauses coordinated after it, DEFEATS E1, E2 and E3: a
# clause that names both a venue and the local host is refused ("locally on Bachelor, on this host"). Every shape has defeater rows in
# DEFEATER_AXIS (tools/repo_hygiene/test_hub_vm_no_local_playback.py); a new shape is admitted only with its defeater rows.
# Closed lists (r5). What may follow the venue name is a LOCUS-PRESERVING word only (another routing preposition or a coordinator, or the
# phrase "from here"): never a purpose / instrument / source complement (to, for, as, that, which, with, so, only, from ...), which makes
# the venue a tool, a source or a producer ("using Bachelor to copy the clip to this host", "using the venue chain that produced the clip").
# A comma continues the clause and what follows it must again be the end or such a word. A defeater is ANY reference to the local machine
# ("<this|the|my|your|our|that|local> <hub|host|vm|machine|box|...>" in any context, localhost, virtual-ten, a bare here). Every word
# list lives in Get-LocalPlaybackLintWordLists, and ListMemberDefeaterTests generates one defeater row PER MEMBER of each, so a word added
# to a list is tested by construction (ruling candidate mlv-safety-lint-exemption-defeater-corpus-r1 with the CoS amendment).
# Fail closed (r6). r5 still had to guess which later clause mattered (one that "refers back to the playback"), and each guess was a new
# hole. Now ANY later clause of the same sentence that names the local host defeats the earlier venue exemption, whatever its verb or its
# object is: "locally on Bachelor, then play the clip here", "...; run it on this host", "... and on the hub-VM". A semicolon is a clause
# boundary like a comma (it used to end the sentence, so the follow-up was never read together with the venue clause). The host
# vocabulary is tolerant: a determiner, up to two modifier words, a noun that may carry -vm (this same host, our own box, the hub-VM),
# a bare preposition + noun (on hub), spelling variants (hub-VM = hub vm = hubvm), names (localhost, 127.0.0.1, ::1) and a later bare
# `locally`. Accepted over-refusal: a harmless later clause that merely names the local host ("..., then build the app here") refuses --
# a safety lint reads the sentence, not the intent; a negated clause ("..., not on this host") is skipped, not a stop.
# Locus-only host reference on a direct launch line (r7). Rule 4 has no `locally`, so a host noun there is either WHERE the work runs
# ("... on Bachelor and on my machine", "... on Bachelor using this host's GPU") or a destination ("... on Bachelor and posts the result
# to the hub"). Only the first defeats the venue exemption: a locus preposition (HostLocusPrepositions: on / at / in / using) + determiner
# + up to two words + host noun (or the bare noun), or a host name (localhost, virtual-ten, 127.0.0.1, hub-vm in every spelling). to /
# into / from + a host noun is a destination and does not. A purpose or destination complement after the venue name itself ("via
# Bachelor to this host") is not a locus (r5 closed follow list), so that line is refused as before -- a stated, fail-closed difference.
# Sentence-terminal E1 (r8; CoS fix option (i), the 12:27Z ACK wording). Six rounds of host-reference detection each left the next family
# open (a later clause hidden by a negation tail, a host noun nobody listed, a follow-up sentence), because a detector can never list
# every way to name the local machine. E1 therefore no longer hunts for host references: `locally <prep> <venue>` exempts ONLY when it
# is the END of what the text says about running. Everything after the venue phrase -- the rest of the sentence and every later sentence
# of the same instruction block (a block ends at a heading) -- must be (1) more venue routing, (2) a pure locus word ("from here"),
# (3) a negation that governs a host reference ("not here", "never on this host", "do not run it here") or (4) a handling clause (a
# handling verb and its object: "then read the log", "write the summary to the run dir"; no launch verb, no locus preposition, no host
# reference). Anything else voids E1: a launch verb whatever its object or any qualifier ("..., then run it here with no overlay"), a
# verbless locus ("... and on this rig"), a follow-up sentence ("... Then play it here."), a clause with an unlisted verb. The word lists
# only ADMIT (TailHandlingVerbs, TailPureLocus, TailNegations ...); a word nobody listed is refused, so the lists fail closed. Accepted
# over-refusals, listed in the PR body: any later clause that is not one of the four shapes, e.g. "..., then archive the log.",
# "... This produces the receipts.", "..., then read the log in the run dir." (a locus preposition in a handling clause), and a venue
# phrase followed by a comma and an unlisted word (the r5 closed follow list). A strong negation that comes AFTER the marker in its clause
# ("..., don't wait, then run it here") no longer exempts the clause: a prohibition governs the marker only when it precedes it or is
# inherited from an earlier clause. Rules 3, 3b and 4 are unchanged by r8.
# Strictly terminal E1 (r10; hub ruling HUB-TICK 20261015T1650Z). r8's shape (4), the handling clause, and its "more venue routing"
# with any lead each decided a tail by ENUMERATING verbs, and every round left the next phrase family open: an adverb moved a launch
# verb out of the pattern ("then read the log to quietly replay it"), a destination preposition after a launch lead read as routing
# ("then play the clip from the venue chain"). r10 stops enumerating. The tail (the rest of the sentence and every later sentence of
# the instruction block; a block ends at a heading) must match a CLOSED, VERBLESS allow-grammar, read by a whitelist tokenizer
# (Test-VenueTerminalTail). A fragment (between , ; : . ! ?, a spaced dash, and / or / then) is exactly one of:
#   (A) venue routing: a locus preposition (TailLocusPrepositions: on via through using at), an optional article, a venue name, chained
#       ("through the venue chain", "on Bachelor via the chain runner"), optionally led or followed by pure locus words;
#   (B) one pure locus word or phrase (TailPureLocus: "from here", "afterwards" ...);
#   (C) a verbless host negation: TailNegations (not never nor) + a host target ("not here", "never on this host", "not locally").
# Any other token -- a verb, an unlisted noun or adverb, to / into / from / for, a quote or a bracket -- voids E1 and the text REFUSES.
# Accepted over-refusal (ruling 20261015T1650Z, listed in the PR body): a harmless follow-up in the same block ("..., then post the
# result to Bachelor.", "...; then run the report on Bachelor.", ". Read the log.") now refuses; put it in its own section.
# Head-benign E1 (r11b; r10 keys sol + opus on d291f184). r10 read everything AFTER the venue phrase and only a host reference BEFORE it
# in the marker's own clause, so an earlier clause that launches somewhere local hid behind it ("Run playback on the hub-VM and locally
# on Bachelor.", "Run playback on my rig, then locally on Bachelor.", "Run the arms on the hub-VM. Then run playback locally on
# Bachelor."). E1 now also needs the HEAD to be benign. The r10 line-break rule is gone: each tail piece must be in the grammar on
# its own, which is never wider than reading the pieces joined.
# Closed head grammar (r12; r11b keys opus + sol on c574ea89). r11b judged the head by BLACKLIST -- the lint's own launch-verb list, a
# host list and a preposition list -- so an earlier sentence with an unlisted verb ("Re-run the arms on this host.", "Replay the clip
# here.", "Preview the clip on this tablet.") was never dirty, and the word boundary hid `run` inside "Re-run" and `play` inside
# "Replay". r12 stops recognising bad words. The HEAD is the sentence up to the marker (every earlier clause, every earlier ';' group
# and the marker clause's own prefix) PLUS every earlier item of the same block (a block ends at a heading; a heading line is an
# item). Each piece is read by ONE positive whitelist (the HeadGrammar / ItemGrammar regexes), built like the r10 tail grammar from
# closed lists: a fragment (between , ; : . ! ?, a spaced dash and and / or / then / but / so) is exactly one of
#   - a venue-routed launch: optional filler words, an optional listed launch verb, an optional object phrase, one or more
#     `<prep> <venue>` routes with pure locus words, and an optional trailing contrast ("rather than here");
#   - a prohibition: a strong negation word (HeadProhibitions) + an optional listed verb + objects + host targets / routes;
#   - a verbless host negation (not / never / nor + a host target), a pure locus word, a bare venue name, or an object phrase only;
#   - and, ONLY as the last piece of the marker's head (directly before `locally`), a BARE listed launch ("run playback").
# Every other token -- an unlisted verb, `Re-run`, `Replay`, a hyphenated or prefixed form, a host nobody listed, a weak negation, a
# destination or purpose word, a quote -- is outside the grammar and voids E1, so the text REFUSES. The lists only ADMIT. Accepted
# over-refusal, listed in the PR body: any earlier clause, sentence, list item or heading of the block that is not one of those
# shapes ("Run the build, then run playback locally on Bachelor.", "Replay the arms on Bachelor, then ...", a '## Steps' heading
# above the venue sentence); put such text in a block of its own. Rules 3, 3b and 4 are unchanged.
# Per-launcher scope (r14; NA2-RULE4-PER-LAUNCHER-SCOPE-1, CoS post-merge Blocker on PR #448, ask 6216180502). Rule 4 used to read only the
# FIRST launcher occurrence of each pattern, so a venue-routed first launcher exempted an unrouted second one in the same sentence
# ("<launcher> -Backend cpu on Bachelor; then run <launcher> -Backend cpu." passed). Rule 4 now scores EVERY launcher occurrence on its
# own: a venue locus exempts only the launcher it routes, so a later launcher after ; / , then / then / and / or needs its own route.
# Two launchers in one clause are split at the next launcher's start (the first launcher's stretch also holds the clause lead-in). The
# two greedy gaps of the direct patterns are lazy, so a first match cannot swallow the second launcher. Rules 2, 3 and 3b are unchanged.
# r2 (CoS review of 75cb00e1): lazy was not enough -- a gap that cannot match on its own still ran over a ';' into the next launcher and the
# merged span took the first clause's venue route. A launcher's gap now stops at ';' and at the next pwsh / powershell / app token, and
# spans that start in different clauses are never merged. Rule 4 calls Test-VenueExempts (the same helper as rule 3) for the clause test.
# Rules 3, 3b and 4 keep master's weak-negation exemption (not / no / without in the marker's clause, narrowed from the whole sentence to
# the clause), so they refuse at least what master refuses. Anything that is not E1 / E2 / E3 / a prohibition keeps master's verdict.
# A contrast word still CUTS the sentence (the head clause is judged without its complement) and the complement ends at its next comma; the
# clause after that comma inherits from the HEAD clause, so a leading "Never run playback ..." still reaches "..., locally or on this host".
# Sentence split and code span (NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1, CoS review 6231429063 soft notes on #465). Rule 4 reads one
# sentence at a time, so `Run <app> <clip>. Add <mode>.` was never one launch. A mode flag that no app launch of its own sentence holds
# (an ORPHAN flag) now reaches the ADJACENT sentences of its block (a heading ends it): an app call there is scored as if the flag stood
# in its own sentence (the r10 reading), and so is an app token that ends its sentence (`Run <app>. Add <mode>.`). A flag that a launch
# holds reaches nothing, so `Build <app>. Then run <app> <clip> <mode> on Bachelor.` passes; two sentences away is out of reach. The app
# and tracked-script tokens close with a backtick like the other app tokens (a markdown code span), so ``Run `<app>` <mode>.`` is a
# direct launch. Refuse-only: the pin 2f8d1a97 passes every row this adds a refusal for.
#
# Compile step and read-only mention (LOCAL-PLAYBACK-LINT-COMPILE-WORD-FP-1 / LOCAL-PLAYBACK-LINT-PARAM-MENTION-FP-1; accept-only, both fail
# closed, both listed in the PR body). C1: "..., assemble locally (-j2), stage to Bachelor, stage the smoke runner, then run" (the chains on
# the next line) was refused as run-playback-locally because `locally` sat in a sentence with a playback word and a launch verb. Rule 2 now
# skips a marker that is the adverb of a compile step (Test-CompileStepLocally: CompileVerbs, no launch verb in the marker's clause) when every
# OTHER launch clause of the sentence is a venue-chain drive (DriveObjects, or the bare verb at the end of its line). C2: "Confirm from the runner
# (<launcher> -Param ValidateSet), ..." was refused as a direct launch. Rule 4 now skips the bare `<launcher> -Param` form inside a parenthesis
# that a ReadOnlyVerbs word introduces, in a sentence with no launch verb outside a prohibition (Test-ReadOnlyLauncherMention); `pwsh -File`,
# the call operator, an explicit relative path, any word but MentionParenWords before the launcher, a colon or prose still refuse. Rules 3, 3b
# and the app patterns are unchanged. Accepted over-refusal: a read-only mention outside a parenthesis ("Read <launcher> -Param to see ...").
# r3 (sol r2 on 31e0d567, both refuse-only): C1 no longer exempts on the launch verb alone. A bare verb at the end of a line is a drive only
# when the NEXT line of the same block opens with a DriveObjects word and holds no launch verb and no rule trigger ("then run\n<the app's
# smoke mode>" and "then run" with no next line refuse again: the c1-real-line negative now refuses, the c1-real-paragraph one still
# passes). C2 exempts a MENTION, never an invocation: the launcher's parameter must be followed by a MentionParamWords word (the parameter's
# declaration, never a value) and the closing parenthesis, and the sentence must hold no InvokeWords word and no locally / host / here marker
# ("Verify playback on this host by calling (<launcher> -Param cuda)" refuses again).
# r4 (sol r3 on 3799f0de, refuse-only): C1 skipped a verbless clause, so "..., then run the chains and the smoke runner here" rode the
# drive's verb unchecked. A verbless clause after a launch clause now passes only as a drive object or with its own venue route; the rest
# of a drive object holds no app / runner / smoke / clip / playback word; and any other local-host reference in the sentence (or on the
# next line of a bare verb) voids C1. Accepted over-refusal: a launch clause with a verb of its own and a venue route ("..., then run the
# smoke runner on Bachelor") is still no drive, as in r1-r3.
#
# ASCII only (PowerShell 5.1 reads a BOM-less file as the ANSI code page). No Set-StrictMode here: a dot-sourced file would leak it into the caller.

function Get-HubHostConfig {
    [CmdletBinding()]
    param([string]$Path = (Join-Path $PSScriptRoot '..\profiling\dual-venue\hub-hosts.json'))
    if (-not (Test-Path -LiteralPath $Path)) { throw "hub-hosts.json not found: $Path" }
    $cfg = Get-Content -LiteralPath $Path -Raw | ConvertFrom-Json
    if ($cfg.schema -ne 'mlv-app/hub-hosts/v1') { throw "hub-hosts.json: unexpected schema '$($cfg.schema)'" }
    # r6 (adversary pass 15 A3): @($null).Count is 1, so a null list passed and the hub read as an ordinary machine. Anything but a
    # non-empty array of trimmed, non-blank strings throws (Invoke-Lane then refuses the lane).
    if ($cfg.hubHosts -isnot [array] -or $cfg.hubHosts.Count -lt 1) { throw 'hub-hosts.json: hubHosts is not a non-empty list' }
    foreach ($h in $cfg.hubHosts) {
        if ($h -isnot [string] -or $h.Length -lt 1 -or $h.Trim().Length -ne $h.Length) { throw 'hub-hosts.json: a hubHosts entry is not a trimmed, non-blank string' }
    }
    return $cfg
}

function Test-HubHost {
    [CmdletBinding()]
    # COMPUTERNAME is Windows-only; pwsh on Linux/macOS leaves it unset, so fall back to the runtime's own host name there.
    param([string]$ComputerName = $(if ($env:COMPUTERNAME) { $env:COMPUTERNAME } else { [Environment]::MachineName }), [string]$HostsFile)
    $cfg = if ($HostsFile) { Get-HubHostConfig -Path $HostsFile } else { Get-HubHostConfig }
    $overrideNow = [Environment]::GetEnvironmentVariable([string]$cfg.ciFixtureOverrideEnv)
    # Exact and untrimmed, the same compare as the app header and the launcher guards (ordinal): a padded value is not the override.
    # HUB-HOSTS-ADD-PC-MINI3-1 r5 (sol r4 B1): ORDINAL, never -ceq / -ieq / -contains. Those are linguistic: they give no weight to a soft
    # hyphen or a joiner on either runtime, and Windows PowerShell 5.1 gives none to a letter newer than Unicode 8 either, so
    # 'PC-MINI3'+U+0860 was the hub there. Host identity is the WHOLE trimmed name, equal to a listed name ignoring case (OrdinalIgnoreCase).
    if ($null -ne $overrideNow -and [string]::Equals([string]$overrideNow, [string]$cfg.ciFixtureOverrideValue, [StringComparison]::Ordinal)) { return $false }
    $name = ([string]$ComputerName).Trim()
    if (-not $name) { return $false }
    foreach ($h in @($cfg.hubHosts)) { if ([string]::Equals($name, [string]$h, [StringComparison]::OrdinalIgnoreCase)) { return $true } }
    return $false
}

# Drop every "## NO LOCAL PLAYBACK ..." section (heading to the next heading of the same or a higher level, or the end of the text).
function Remove-NoLocalPlaybackSection {
    param([string]$Text)
    $out = New-Object System.Collections.Generic.List[string]
    $skipLevel = 0
    foreach ($line in ($Text -split "\r?\n")) {
        if ($line -match '^(#{1,6})\s+(.*)$') {
            $level = $Matches[1].Length
            if ($skipLevel -gt 0 -and $level -le $skipLevel) { $skipLevel = 0 }
            if ($skipLevel -eq 0 -and $Matches[2] -match '^NO LOCAL PLAYBACK\b') { $skipLevel = $level; continue }
        }
        if ($skipLevel -eq 0) { $out.Add($line) }
    }
    return ($out -join "`n")
}

# One sentence cut into clauses. A boundary is a connector that opens a new predicate: ", run ...", " and ", " then ", " after ", " but ", " - ".
# Each clause records the negation / venue words it holds itself; a clause with no launch verb of its own is a coordinated complement and
# inherits the negation (not the venue qualification) of the clause before it. A contrast word ("without", ", not", "instead of" ...) cuts
# too: the complement after it is Contrast = never Venue, and it runs only to its next comma. The clause after that comma (NoInherit) does
# not inherit from the complement; it inherits from the HEAD clause, the one the contrast word cut. "or" cuts too, and the clause after it
# inherits the negation of the clause before it even when it has a verb ("NO GUI or playback run ..." is one prohibition).
function Get-LintClauses {
    param([string]$Sentence, [string]$Separator, [string]$Contrast, [string]$LaunchVerb, [string]$StrongNeg, [string]$WeakNeg, [string]$VenueQualified)
    $cuts = New-Object System.Collections.Generic.List[object]
    foreach ($m in (Get-LintRegex $Separator).Matches($Sentence)) { $cuts.Add([pscustomobject]@{ Index = $m.Index; Length = $m.Length; Contrast = $false; Disjunct = ($m.Value.Trim() -ieq 'or'); Hard = ($m.Value -ceq ';') }) }
    if ($Contrast) {
        foreach ($m in (Get-LintRegex $Contrast).Matches($Sentence)) { $cuts.Add([pscustomobject]@{ Index = $m.Index; Length = $m.Length; Contrast = $true; Disjunct = $false; Hard = $false }) }
    }
    $ordered = @($cuts | Sort-Object -Property @{ Expression = 'Index'; Descending = $false }, @{ Expression = 'Length'; Descending = $true })
    $spans = New-Object System.Collections.Generic.List[object]
    $pos = 0
    $pendingContrast = $false
    $pendingDisjunct = $false
    $pendingHard = $false
    foreach ($cut in $ordered) {
        if ($cut.Index -lt $pos) { continue }
        $spans.Add([pscustomobject]@{ Start = $pos; End = $cut.Index; Contrast = $pendingContrast; NoInherit = $false; Disjunct = $pendingDisjunct; Hard = $pendingHard })
        $pos = $cut.Index + $cut.Length
        $pendingContrast = [bool]$cut.Contrast
        $pendingDisjunct = [bool]$cut.Disjunct
        $pendingHard = [bool]$cut.Hard
    }
    $spans.Add([pscustomobject]@{ Start = $pos; End = $Sentence.Length; Contrast = $pendingContrast; NoInherit = $false; Disjunct = $pendingDisjunct; Hard = $pendingHard })
    # A contrast complement ends at its first comma; what follows is a fresh, non-inheriting clause.
    $flat = New-Object System.Collections.Generic.List[object]
    foreach ($sp in $spans) {
        if ($sp.Contrast -and $sp.End -gt $sp.Start) {
            $comma = $Sentence.IndexOf(',', $sp.Start, $sp.End - $sp.Start)
            if ($comma -ge 0) {
                $flat.Add([pscustomobject]@{ Start = $sp.Start; End = $comma; Contrast = $true; NoInherit = $false; Disjunct = $sp.Disjunct; Hard = $sp.Hard })
                $flat.Add([pscustomobject]@{ Start = $comma + 1; End = $sp.End; Contrast = $false; NoInherit = $true; Disjunct = $false; Hard = $false })
                continue
            }
        }
        $flat.Add($sp)
    }
    $clauses = New-Object System.Collections.Generic.List[object]
    $prev = $null
    $head = $null
    $group = 0
    $hardPending = $false
    foreach ($sp in $flat) {
        $start = [int]$sp.Start; $end = [int]$sp.End
        if ($sp.Hard) { $hardPending = $true }
        if ($end -le $start) { continue }
        $text = $Sentence.Substring($start, $end - $start)
        if (-not $text.Trim()) { continue }
        # A semicolon ends the instruction (it was a sentence boundary before r6): nothing is inherited across it and the playback test is
        # per group. It does NOT end the defeater scan, which reads on into every later clause of the sentence (Test-LocalHostInScope).
        if ($hardPending) { $prev = $null; $head = $null; $group++; $hardPending = $false }
        $hasVerb = [bool]($text -match $LaunchVerb)
        $strong = [bool]($text -match $StrongNeg)
        $weak = [bool]($text -match $WeakNeg)
        # A complement is judged on its own words: being the object of "without" negates nothing here (only the E2 shape exempts a marker).
        $from = if ($sp.NoInherit) { $head } else { $prev }
        # r8: NegFrom records that the negation really came from an earlier clause (the clause it came from), so a reader never infers
        # inheritance from a negation-free lead ("on Bachelor and <name> with no overlay" is Weak by its OWN trailing words).
        $negFrom = $null
        if ((-not $hasVerb -or $sp.Disjunct) -and $from) {
            if ($from.Strong -or $from.Weak) { $negFrom = $from }
            $strong = $strong -or $from.Strong; $weak = $weak -or $from.Weak
        }
        if ($sp.Contrast) { $head = $prev }
        $c = [pscustomobject]@{ Start = $start; End = $end; Group = $group; Text = $text; HasVerb = $hasVerb; Strong = $strong; Weak = $weak; Contrast = [bool]$sp.Contrast; Venue = (-not $sp.Contrast) -and [bool]($text -match $VenueQualified); NegFrom = $negFrom }
        $clauses.Add($c)
        $prev = $c
    }
    if ($clauses.Count -eq 0) {
        $clauses.Add([pscustomobject]@{ Start = 0; End = $Sentence.Length; Group = 0; Text = $Sentence; HasVerb = [bool]($Sentence -match $LaunchVerb); Strong = [bool]($Sentence -match $StrongNeg); Weak = [bool]($Sentence -match $WeakNeg); Contrast = $false; Venue = [bool]($Sentence -match $VenueQualified); NegFrom = $null })
    }
    return $clauses.ToArray()
}

# The clause a match starting at $Index sits in (the last clause that starts at or before it).
function Get-ClauseAt {
    param([object[]]$Clauses, [int]$Index)
    $found = $Clauses[0]
    foreach ($c in $Clauses) { if ($c.Start -le $Index) { $found = $c } }
    return $found
}

# E2: the marker at $Index is the first thing of a contrast complement ("rather than locally", ", not on this host").
function Test-ContrastLead {
    param([string]$Sentence, [object]$Clause, [int]$Index)
    if (-not $Clause.Contrast -or $Index -lt $Clause.Start -or $Index -gt $Clause.End) { return $false }
    return [string]::IsNullOrWhiteSpace($Sentence.Substring($Clause.Start, $Index - $Clause.Start))
}

# E1: "locally" immediately followed by a routing preposition and a venue LOCUS (a venue word that is where the work runs, see
# $venueLocus in Get-LocalPlaybackPromptFindings), all inside the marker's own clause. Returns the index in the sentence where that
# phrase ENDS (what follows it is the tail Test-VenueTerminalTail reads), or -1 when the marker is not venue-routed.
function Get-VenueRoutedLocallyEnd {
    param([string]$Sentence, [object]$Clause, [int]$Index, [string]$VenueLocus, [string]$Prepositions)
    if ($Index -lt $Clause.Start -or $Index -ge $Clause.End) { return -1 }
    $tail = $Sentence.Substring($Index, $Clause.End - $Index)
    $m = (Get-LintRegex "(?i)^locally\s+(?:${Prepositions})\s+(?:(?:the|a|an)\s+)?${VenueLocus}").Match($tail)
    if (-not $m.Success) { return -1 }
    return $Index + $m.Length
}

# r10 -- strictly terminal E1 (hub ruling HUB-TICK 20261015T1650Z). One tail PIECE (the rest of the marker's sentence, or one later
# sentence of its block) is in the closed allow-grammar ($Grammar, built in Get-LocalPlaybackPromptFindings: fragments (A) venue routing,
# (B) a pure locus word, (C) a verbless host negation, separated by punctuation, a spaced dash or and / or / then). A whitelist, not a
# blacklist: the first token the grammar does not name fails the match. Each piece is read on its own (r11b: no punctuation is required
# at a line break; a fragment cut by a line break is not in the grammar by itself, so it still voids E1).
function Test-TailPiece {
    param([string]$Text, [regex]$Grammar)
    return $Grammar.IsMatch($Text)
}

# The venue exemption holds only when the venue routing is the END of what the text says about running: the rest of the sentence
# ($Remainder) and every later item of the same block must be in the grammar. Later items are read through an index, never copied:
# $State.NextDirty[j] is the first item at or after j, in j's block, that is NOT in the grammar (-1: none). It is built once, lazily, in
# one backward pass, so a large heading-free prompt costs O(n) (r9 kept a copy of the rest of the block per item: O(n^2)).
function Test-VenueTerminalTail {
    param([string]$Remainder, [object]$Items, [int]$Index, [hashtable]$State)
    $n = $Items.Count
    if ($null -eq $State.NextDirty) {
        $nd = New-Object 'int[]' ($n + 1)
        $nd[$n] = -1
        for ($j = $n - 1; $j -ge 0; $j--) {
            $followedJ = ($j + 1 -lt $n) -and ($Items[$j + 1].Block -eq $Items[$j].Block)
            if (-not (Test-TailPiece -Text $Items[$j].Text -Grammar $State.Grammar)) { $nd[$j] = $j }
            elseif ($followedJ) { $nd[$j] = $nd[$j + 1] }
            else { $nd[$j] = -1 }
        }
        $State.NextDirty = $nd
    }
    $followed = ($Index + 1 -lt $n) -and ($Items[$Index + 1].Block -eq $Items[$Index].Block)
    if (-not (Test-TailPiece -Text $Remainder -Grammar $State.Grammar)) { return $false }
    if ($followed -and $State.NextDirty[$Index + 1] -ne -1) { return $false }
    return $true
}

# r12 -- the HEAD of an E1 marker is read by ONE closed whitelist (Test-HeadGrammar), never by the lint's own verb / host / preposition
# lists. The marker's head is the text of its sentence before `locally` ($State.HeadGrammar, the only place a BARE listed launch may
# stand, directly before the marker); every earlier item of the block is read by $State.ItemGrammar (no bare launch anywhere). Both
# regexes are built in Get-LocalPlaybackPromptFindings from the Head* word lists. A piece the grammar cannot parse is DIRTY.
function Test-HeadGrammar {
    param([string]$Head, [regex]$Grammar)
    return $Grammar.IsMatch($Head)
}

# True when an item BEFORE $Index in the same instruction block (a block ends at a heading; a heading line is an item) is not in the
# item grammar. One forward pass: the cursor folds items into a running flag that resets at a block change, so a large heading-free
# prompt costs one pass. Callers pass a non-decreasing $Index. There is no verb pre-gate: an item with an unlisted verb is dirty.
function Test-EarlierItemDirty {
    param([object]$Items, [int]$Index, [hashtable]$State)
    while ($State.Cursor -lt $Index) {
        $it = $Items[$State.Cursor]
        if ($it.Block -ne $State.Block) { $State.Block = $it.Block; $State.Flag = $false }
        if (-not $State.Flag -and -not (Test-HeadGrammar -Head $it.Text -Grammar $State.ItemGrammar)) { $State.Flag = $true }
        $State.Cursor = $State.Cursor + 1
    }
    if ($Items[$Index].Block -ne $State.Block) { return $false }
    return [bool]$State.Flag
}

# Defeater (r4, widened r5, fail closed r6): a local-host reference in the clause, or in ANY later clause of the same sentence (across a
# comma, a semicolon, a dash, then / and / but / so ...), that is not itself negated or the first thing of a contrast complement. A venue
# qualification never exempts a sentence that also names the local host later, whatever that clause's verb or object is: "locally on
# Bachelor, then run the clip here" and "locally on Bachelor; run the build here" both refuse (the second is an accepted over-refusal --
# a safety lint reads the sentence, not the intent). $HostPatterns are the reference patterns (the marker, a determiner + host noun in
# ANY context, a host name, a bare "here" that is not "from here", a later bare "locally"). A later clause that is a prohibition or a
# contrast complement is skipped, not a stop: what follows it is still scanned.
# r8c (adversary pass 19 on 39f78a31, A1-A3): a negation exempts a reference only when it GOVERNS it. True when the clause's own
# negation word (strong and weak, or strong only with -StrongOnly) governs the reference at sentence index $Index:
#   before the reference: a prohibition of the launch (a non-qualifier word before the clause's launch verb, and that verb before the
#     reference: "Do not run playback here"), or a word followed by at most a locus preposition and a determiner ("not on this host",
#     "without using <name>", "never here"), optionally across one listed reference ("never on this host or the hub VM");
#   after the reference: a non-qualifier predicate with no "with" / relative word between ("Playback on this host is not allowed").
# A qualifier ("with no overlay", "without audio") or a relative clause ("a clip that never drops frames") governs something else.
# -StrongOnly (rule 2 `locally`, the marker clause of a cut hub name) also reads a prohibition word before the reference that is not
# in a relative clause ("never use <flag> locally"). -QualifierOnly (rules 3 by noun, 3b, 4: older than this card) keeps the old
# clause-wide reading and drops only the qualifiers.
# When no own word governs, an inherited negation (NegFrom, recorded by the clause split) governs, as before (-OwnOnly: never).
#
# r9 (adversary pass 20 on fbb9bb43, A1-A5): passes 16-20 each found one more wording, so every shape below is CLOSED (fail closed: a
# wording outside the set governs nothing and the reference is refused; the accepted over-refusals are named in the PR body):
#   qualifier: "without", or a negation after "with" and at most three plain words ("with absolutely no overlay", "with no local HUD");
#   relative clause (-StrongOnly): a relative word ANYWHERE before the negation in its clause ("a clip that we guarantee will never");
#   after the reference: exactly one auxiliary between ("<ref> is not allowed", "<ref> must never ..."; "<ref> has no ..." is refused);
#   inherited: the earlier clause PROHIBITS (Test-ClauseProhibits), not merely holds a strong word ("a clip that never drops frames").
# $gap is built from atomic tokens and atomic separators, so a hyphen run is read once (A7: it backtracked, 424 ms at 1024).
function Test-NegGoverns {
    param([string]$Sentence, [object]$Clause, [int]$Index, [switch]$StrongOnly, [switch]$OwnOnly, [switch]$QualifierOnly)
    $patterns = Get-LintPatternSet
    $rel = [Math]::Max(0, [Math]::Min($Clause.Text.Length, $Index - $Clause.Start))
    $negs = @((Get-LintRegex $patterns.StrongNeg).Matches($Clause.Text))
    if (-not $StrongOnly) { $negs += @((Get-LintRegex $patterns.WeakNeg).Matches($Clause.Text)) }
    $verb = (Get-LintRegex $patterns.LaunchVerb).Match($Clause.Text)
    $gap = '^(?>\W*)(?:(?:on|at|in|using)(?>\W+))?(?:(?:the|this|my|our|your)(?>\W+))?(?:(?>[^\s.;!?]+)(?:\s+(?>[^\s.;!?]+))?(?>\W+)(?:or|nor|and)(?>\W+)(?:(?:on|at|in|using)(?>\W+))?(?:(?:the|this|my|our|your)(?>\W+))?)?$'
    $relative = '(?i)\b(?:with|that|which|who|whose|where|while|if|when|unless)\b'
    foreach ($nm in $negs) {
        $qual = ($nm.Value -match '^(?i)without$') -or ($Clause.Text.Substring(0, $nm.Index) -match '(?i)\bwith\s+(?:[\w''\-]+\s+){0,3}$')
        # -QualifierOnly (the rules older than this card: 3 by noun, 3b, 4): any own word that is not a qualifier still exempts, as before
        if ($QualifierOnly) { if (-not $qual) { return $true } else { continue } }
        $end = $nm.Index + $nm.Length
        if ($end -le $rel) {
            if (-not $qual -and $verb.Success -and $nm.Index -lt $verb.Index -and $verb.Index -lt $rel) { return $true }
            # a prohibition word (-StrongOnly) governs what follows unless a relative word stands anywhere before it in its clause
            if ($StrongOnly -and -not $qual -and ($Clause.Text.Substring(0, $nm.Index) -notmatch $relative)) { return $true }
            if ($Clause.Text.Substring($end, $rel - $end) -match $gap) { return $true }
        }
        elseif ($nm.Index -ge $rel -and -not $qual) {
            # after the reference: a short predicate with no comma, qualifier or relative word that ENDS in one auxiliary right before
            # the negation ("<ref> is not allowed", "<ref> must never be used"); "<ref> has no hardware acceleration" is refused (r9 A5)
            $between = $Clause.Text.Substring($rel, $nm.Index - $rel)
            if ($between -notmatch '[,;:]' -and $between -notmatch $relative -and @($between -split '\s+' | Where-Object { $_ }).Count -le 4 -and
                $between -match '(?i)\s(?:is|are|was|were|must|should|may|can|could|will|would|shall|does|do|did)\s+$') { return $true }
        }
    }
    if ($OwnOnly) { return $false }
    # Only an inherited PROHIBITION governs: an inherited weak word is a qualifier of the earlier clause ("with no overlay, and on <name>"),
    # and an inherited strong word in a relative clause or before a non-launch word prohibits nothing (r9 A3).
    return Test-ClauseProhibits -Clause $Clause.NegFrom
}

# r9 (adversary pass 20 A3): a clause PROHIBITS when a strong negation stands with no relative word before it in the clause and is
# followed, within one word, by a launch verb or a locus word ("Never run playback here", "do not ever launch", ", never on this host").
# A clause that holds no such word prohibits when the clause it inherited from does (the chain the clause split recorded).
function Test-ClauseProhibits {
    param([object]$Clause)
    $patterns = Get-LintPatternSet
    $relative = '(?i)\b(?:with|that|which|who|whose|where|while|if|when|unless)\b'
    for ($k = $Clause; $null -ne $k; $k = $k.NegFrom) {
        # a clause that OPENS with a negation (after an optional "LABEL:" of up to four words) and is a plain noun list with no launch
        # verb and no comma / colon / semicolon after it prohibits what the disjunct names ("HOST RULE: NO MLVApp GUI or playback run
        # ... on this hub VM", a pinned green prompt that r8c refused when it stopped counting inherited weak words)
        $lead = [regex]::Match($k.Text, '(?i)^\W*(?:[\w\-]+(?:\s+[\w\-]+){0,3}\s*:\s*)?(?:no|not|never)(?![\w\-])')
        if ($lead.Success -and ($k.Text.Substring($lead.Length) -notmatch '[,:;]') -and -not $k.HasVerb) { return $true }
        foreach ($nm in (Get-LintRegex $patterns.StrongNeg).Matches($k.Text)) {
            if ($k.Text.Substring(0, $nm.Index) -match $relative) { continue }
            $after = $k.Text.Substring($nm.Index + $nm.Length)
            if ($after -match '(?i)^\W+(?:[\w''\-]+\W+)?(?:on|at|in|using|here|locally)(?![\w\-])') { return $true }
            $v = (Get-LintRegex $patterns.LaunchVerb).Match($after)
            if ($v.Success -and $after.Substring(0, $v.Index) -match '^(?>\W+)(?:[\w''\-]+(?>\W+))?$') { return $true }
        }
    }
    return $false
}

function Test-LocalHostInScope {
    param([string]$Sentence, [object[]]$Clauses, [object]$Clause, [string[]]$HostPatterns)
    $started = $false
    foreach ($k in $Clauses) {
        if (-not $started) {
            if ([object]::ReferenceEquals($k, $Clause)) { $started = $true } else { continue }
        }
        elseif ($k.Contrast) {
            # r9 (adversary pass 20 A4): a contrast clause hides a hub NAME only when the name is its lead (a locus preposition and a
            # determiner, and one word after a determiner, may stand before it: ", not my <name>", ", never on <name>", ", not the busy
            # <name>"); ", never busy <name>" negates an adjective. Other references in a contrast clause are skipped as before this card.
            foreach ($hm in (Get-LintRegex (Get-LintPatternSet).HubNameRef).Matches($k.Text)) {
                if ($k.Text.Substring(0, $hm.Index) -notmatch '^(?>\W*)(?:(?:on|at|in|using)(?>\W+))?(?:(?:the|this|my|our|your)(?>\W+)(?:[\w''\-]+(?>\W+))?)?$') { return $true }
            }
            continue
        }
        # r8 (adversary pass 18 A1 sibling): a later clause's negation hides a reference only when it can govern it: a prohibition the
        # clause inherited, or its own negation word BEFORE the reference. "..., and VIRTUAL-TEN with no overlay" negates the overlay.
        # r8c (adversary pass 19 A2): "before" is not enough -- "and never busy VIRTUAL-TEN" negates an adjective; Test-NegGoverns decides.
        $later = $started -and -not [object]::ReferenceEquals($k, $Clause)
        foreach ($pattern in $HostPatterns) {
            foreach ($m in (Get-LintRegex $pattern).Matches($k.Text)) {
                if ($later -and (Test-NegGoverns -Sentence $Sentence -Clause $k -Index ($k.Start + $m.Index))) { continue }
                if (-not (Test-ContrastLead -Sentence $Sentence -Clause $k -Index ($k.Start + $m.Index))) { return $true }
            }
        }
    }
    return $false
}

# A clause is venue-qualified (E3) only when no local-host reference defeats it.
function Test-VenueExempts {
    param([string]$Sentence, [object[]]$Clauses, [object]$Clause, [string[]]$HostPatterns)
    if (-not $Clause.Venue) { return $false }
    return -not (Test-LocalHostInScope -Sentence $Sentence -Clauses $Clauses -Clause $Clause -HostPatterns $HostPatterns)
}

# C1 (LOCAL-PLAYBACK-LINT-COMPILE-WORD-FP-1): `locally` as the adverb of a COMPILE step ("..., assemble locally (-j2), stage to Bachelor,
# stage the smoke runner, then run"). The marker's own clause holds no launch verb, and the text since the marker's last comma / colon /
# semicolon / open parenthesis is a listed compile verb plus up to four plain words ($CompilePiece). Fail closed on the REST of the
# sentence: every other clause that holds a launch verb (a prohibition aside) must be a venue-chain drive ($DriveTail: the verb alone at the
# end of its clause, or the verb + a listed DriveObjects word and no second launch verb). "Assemble locally and run playback", "Build locally,
# then play the clip" and "Run playback, then assemble locally" keep their verdict. This exempts the marker only; rules 3, 3b and 4 still read
# the sentence ("..., then run the chains on this host" is refused by rule 3).
# r3 (sol r2 C1): the verb ALONE is never a drive. It is one only when it is the last word of the sentence, the sentence ends its line, and
# $NextLine (the next line of the same block, $null when there is none) opens with a DriveObjects word ($DriveNext) and holds no launch verb
# and no rule trigger ($NextDefeaters: the next line is linted on its own, without the verb, so "then run\nthe chains on this host" would
# otherwise pass). "Build MLVApp locally, then run\nit with <the smoke mode>." and "..., then run" with no next line refuse.
# r4 (sol r3 C1 on 3799f0de): a verbless coordinated clause after a launch clause ("..., then run the chains and the smoke runner here")
# inherits that launch verb, so it is read for its OWN object: it passes only when it is itself a drive object ($DriveNext, nothing in its
# rest a $LaunchObject) or names its own venue route (Test-VenueExempts). A drive object's rest (after the DriveObjects word, here and on
# the next line) holds no $LaunchObject ("run the chains with the smoke runner" refuses). Any local-host reference in the sentence but the
# marker itself ($HostPatterns: here, this host, my machine, a second locally) voids the exemption, and so does one on the next line.
function Test-DriveObjectClause {
    param([string]$Text, [string]$Pattern, [string]$LaunchObject)
    $m = (Get-LintRegex $Pattern).Match($Text)
    if (-not $m.Success) { return $false }
    $rest = $Text.Substring($m.Length)
    if ($rest -match $LaunchObject) { return $false }
    return $true
}

function Test-CompileStepLocally {
    param([string]$Sentence, [object[]]$Clauses, [object]$Clause, [int]$Index, [string]$CompilePiece, [string]$DriveTail, [string]$DriveBare,
        [string]$DriveNext, [object[]]$NextDefeaters, [AllowNull()][string]$NextLine, [string]$LaunchObject, [string[]]$HostPatterns)
    if ($Clause.HasVerb -or $Clause.Contrast -or $Index -lt $Clause.Start) { return $false }
    if (-not (Get-LintRegex $CompilePiece).IsMatch($Sentence.Substring($Clause.Start, $Index - $Clause.Start))) { return $false }
    foreach ($pattern in $HostPatterns) {
        foreach ($hm in (Get-LintRegex $pattern).Matches($Sentence)) {
            if ($hm.Index -ne $Index) { return $false }
        }
    }
    $launched = $false
    foreach ($k in $Clauses) {
        if ([object]::ReferenceEquals($k, $Clause) -or $k.Strong) { continue }
        $kText = $Sentence.Substring($k.Start, $k.End - $k.Start)
        if (-not $k.HasVerb) {
            if ($launched -and -not (Test-DriveObjectClause -Text $kText -Pattern $DriveNext -LaunchObject $LaunchObject) -and
                -not (Test-VenueExempts -Sentence $Sentence -Clauses $Clauses -Clause $k -HostPatterns $HostPatterns)) { return $false }
            continue
        }
        $launched = $true
        if (Test-DriveObjectClause -Text $kText -Pattern $DriveTail -LaunchObject $LaunchObject) { continue }
        if ($k.End -ne $Sentence.Length -or [string]::IsNullOrEmpty($NextLine) -or -not (Get-LintRegex $DriveBare).IsMatch($kText)) { return $false }
        if (-not (Test-DriveObjectClause -Text $NextLine -Pattern $DriveNext -LaunchObject $LaunchObject)) { return $false }
        foreach ($rx in $NextDefeaters) { if ($rx.IsMatch($NextLine)) { return $false } }
        foreach ($pattern in $HostPatterns) { if ((Get-LintRegex $pattern).IsMatch($NextLine)) { return $false } }
    }
    return $true
}

# C2 (LOCAL-PLAYBACK-LINT-PARAM-MENTION-FP-1): a tracked launcher named with a parameter INSIDE a parenthetical that a read-only verb
# introduces ("Confirm from the runner (<launcher> -Param ValidateSet), ...") is a mention, not a launch. Fail closed: the occurrence is
# the bare `<launcher> -Param` form only (not `pwsh -File`, not the call operator, not an explicit relative path), the sentence holds no
# launch verb outside a prohibition, a ReadOnlyVerbs word stands in the occurrence's clause before the parenthesis that holds it (balanced
# one-level parentheses may sit between), nothing but one MentionParenWords word stands between that parenthesis and the launcher, and the
# parenthesis closes after it. A mention with no read-only verb ("Then (<launcher> -Param cuda)"), after a colon, or in prose stays a launch.
# r3 (sol r2 C2): a read-only verb is not enough. The parameter must be followed by a MentionParamWords word and the closing parenthesis
# ($MentionPost: the parameter's declaration is named, no value is passed), and the sentence must hold no InvokeWords word and no locally /
# host / here marker ($MentionDefeaters). "Verify playback on this host by calling (<launcher> -Param cuda)" is an invocation and refuses.
function Test-ReadOnlyLauncherMention {
    param([string]$Sentence, [object[]]$Clauses, [object]$Clause, [int]$SpanStart, [string]$SpanValue, [string]$MentionPre, [string]$Relative,
        [string]$MentionPost, [object[]]$MentionDefeaters)
    foreach ($k in $Clauses) { if ($k.HasVerb -and -not $k.Strong) { return $false } }
    foreach ($rx in $MentionDefeaters) { if ($rx.IsMatch($Sentence)) { return $false } }
    $spanEnd = $SpanStart + $SpanValue.Length
    if ($spanEnd -gt $Sentence.Length -or -not (Get-LintRegex $MentionPost).IsMatch($Sentence.Substring($spanEnd))) { return $false }
    if ($SpanValue.Contains('&') -or (Get-LintRegex $Relative).IsMatch($SpanValue)) { return $false }
    $lead = if ($SpanValue -match '^[\s`&(]') { 1 } else { 0 }
    $opened = (Get-LintRegex '^[(\x60\x27\x22\[]*').Match($SpanValue.Substring($lead)).Value
    $to = $SpanStart + $lead + $opened.Length
    if ($to -lt $Clause.Start -or $to -gt $Sentence.Length) { return $false }
    if (-not (Get-LintRegex $MentionPre).IsMatch($Sentence.Substring($Clause.Start, $to - $Clause.Start))) { return $false }
    return ($Sentence.IndexOf(')', $to) -ge 0)
}

# The CLOSED word lists the exemptions depend on (r5). Every pattern in Get-LocalPlaybackPromptFindings is built from these lists, and
# tools/repo_hygiene/test_hub_vm_no_local_playback.py (ListMemberDefeaterTests) reads them back and generates one defeater row PER MEMBER,
# so a word added here is tested by construction. A word joins VenueFollowLocus only with a reason in LOCUS_FOLLOW_REASONS there.
#   VenueWords                  what names a venue.
#   RoutingPrepositionsLocally  the preposition that must follow `locally` for E1.   RoutingPrepositionsVenue  the prepositions of an E3 routing phrase.
#   VenueFollowLocus            what may follow the venue name and still leave it the PLACE the work runs: another routing preposition or a
#                               coordinator. Never a purpose / instrument / source complement (to for as that which with so only from ...).
#   VenueFollowPhrases          the same, as a phrase: "from here" says where a venue job is started from, not where it runs.
#   HostDeterminers / HostNouns / HostNames   a reference to the local machine, in ANY context: "<determiner> [up to two modifier words]
#                               <noun>" (this same host, the local box, our own machine), a bare "<preposition> <noun>" (on hub), or a name.
#                               A space in a noun also matches a hyphen or nothing (hub vm = hub-VM = HUBVM); a noun may be followed by -vm.
#   HostPrepositions            the prepositions that make a bare noun a reference ("on hub", "to host"; no determiner needed).
#   ContrastWords               the words that open a contrast complement (E2).
# (r5's BackReferences list is gone: a later clause no longer has to refer back to the playback to defeat the exemption -- see Test-LocalHostInScope.)
function Get-LocalPlaybackLintWordLists {
    return [ordered]@{
        VenueWords                 = @('venue', 'venues', 'bachelor', 'ultra-magnus', 'um-run', 'Invoke-VenueChain', 'Invoke-VenueLeg', 'Invoke-VenueChain.ps1', 'Invoke-VenueLeg.ps1', 'chain runner')
        RoutingPrepositionsLocally = @('on', 'via', 'through', 'using')
        RoutingPrepositionsVenue   = @('on', 'via', 'through', 'using', 'at')
        VenueFollowLocus           = @('on', 'via', 'through', 'using', 'at', 'and', 'or', 'but', 'then')
        VenueFollowPhrases         = @('from here')
        HostDeterminers            = @('this', 'the', 'my', 'your', 'our', 'that', 'local', 'current', 'same', 'own', 'its', 'their')
        HostNouns                  = @('hub vm', 'hub host', 'hub', 'host', 'vm', 'virtual machine', 'machine', 'box', 'workstation', 'computer', 'pc', 'desktop', 'laptop', 'system', 'device', 'server', 'node', 'guest')
        HostPrepositions           = @('on', 'onto', 'at', 'in', 'into', 'to', 'from', 'inside', 'within', 'via', 'using', 'through', 'under', 'over', 'atop', 'upon', 'beside', 'near', 'alongside', 'behind', 'around', 'across')
        HostLocusPrepositions      = @('on', 'at', 'in', 'using')
        # Every hubHosts entry of tools/profiling/dual-venue/hub-hosts.json, lower case, is a host name here (HUB-HOSTS-ADD-PC-MINI3-1; pinned by
        # tools/repo_hygiene/test_hub_vm_no_local_playback.py HubHostListCopyCensusTests).
        HostNames                  = @('localhost', 'virtual-ten', 'pc-mini3', 'hub vm', '127.0.0.1', '::1', 'loopback')
        ContrastWords             = @('instead of', 'rather than', 'without', 'nor', 'skip', 'skips', 'skipping', 'bypass', 'bypasses', 'bypassing')
        # r10 (strictly terminal E1, the closed allow-grammar of Test-VenueTerminalTail). The tokenizer admits ONLY these words (plus
        # VenueWords and, inside a host negation, HostDeterminers / HostNouns / HostNames / here / locally); any other token voids E1.
        # There is no verb list and no destination list: to / into / from / for are simply not in the grammar ("from here" is one locus phrase).
        TailLocusPrepositions      = @('on', 'via', 'through', 'using', 'at')
        TailArticles               = @('the', 'a', 'an')
        TailJoiners                = @('and', 'or', 'then')
        TailNegations              = @('not', 'never', 'nor')
        TailNegationPrepositions   = @('on', 'at')
        TailPureLocus              = @('from here', 'afterwards', 'afterward', 'later', 'finally', 'next', 'too', 'as well')
        # r12 (closed head grammar, Test-HeadGrammar). The launch verbs the lint itself reads (the old $verbs literal) are also the ONLY
        # verbs a head fragment may carry; every other verb voids E1. The head lists only ADMIT -- there is no verb blacklist, no host
        # blacklist and no preposition blacklist behind them. The head also reads TailLocusPrepositions, TailArticles, TailNegations,
        # TailNegationPrepositions, TailPureLocus, VenueWords, HostDeterminers, HostNouns and HostNames, so a word added there reaches
        # both grammars.
        LaunchVerbs                = @('run', 'runs', 'running', 'launch', 'launches', 'launching', 'launched', 'start', 'starts', 'starting', 'execute', 'executes', 'executing', 'invoke', 'invokes', 'invoking', 'drive', 'drives', 'driving', 'kick off', 'play', 'plays', 'playing', 'open', 'opens', 'opening')
        HeadObjectWords            = @('playback', 'arm', 'arms', 'clip', 'clips', 'it', 'them', 'this', 'that', 'app', 'exactness', 'gui', 'gui-smoke', 'smoke')
        # r13 (HUB-VM-LINT-HEAD-EXECUTABLE-AS-OBJECT-1): an executable, like a clip / file argument (the identifier), is a LAUNCH, never a
        # stand-alone object phrase. It is admitted only inside a fragment that carries its own route (headRoutedFrag), after a
        # prohibition word, or as the object of the marker's own bare launch (that launch is routed by `locally <prep> <venue>`).
        HeadExecutableWords        = @('mlvapp', 'mlvapp.exe', 'mlvapprelease', 'mlvapprelease.exe')
        HeadFillers                = @('please', 'just', 'also', 'now')
        HeadJoiners                = @('and', 'or', 'then', 'but', 'so')
        HeadProhibitions           = @('never', 'do not', "don't", 'must not', "mustn't", 'may not')
        HeadContrasts              = @('rather than', 'instead of', 'not', 'never', 'nor')
        # LOCAL-PLAYBACK-LINT-COMPILE-WORD-FP-1 (C1) and LOCAL-PLAYBACK-LINT-PARAM-MENTION-FP-1 (C2). Closed lists, they only ADMIT; none of
        # them may hold a LaunchVerbs member (a launch verb here would exempt a launch).
        #   CompileVerbs       the verb of a compile step whose adverb is `locally` ("assemble locally (-j2), stage to Bachelor, ...").
        #   DriveObjects       what a LATER launch clause of that sentence may run: the venue chain / leg itself, never a clip, an app or a runner.
        #   ReadOnlyVerbs      the verb of a read-only clause that may name a tracked launcher with a parameter ("Confirm from the runner (<launcher> -Param ...)").
        #   MentionParenWords  the only word that may stand between the opening parenthesis and the launcher in that mention ("(see <launcher> -Param ...)").
        CompileVerbs               = @('assemble', 'assembles', 'assembling', 'build', 'builds', 'building', 'compile', 'compiles', 'compiling', 'rebuild', 'rebuilds', 'rebuilding')
        DriveObjects               = @('chain', 'chains', 'venue chain', 'venue chains', 'leg', 'legs', 'venue leg', 'venue legs', 'chain runner')
        ReadOnlyVerbs              = @('confirm', 'confirms', 'check', 'checks', 'verify', 'verifies', 'inspect', 'inspects', 'read', 'reads', 'review', 'reviews', 'see', 'grep', 'compare', 'cite', 'quote')
        MentionParenWords          = @('see', 'per', 'in', 'from', 'cf')
        # r3 (sol r2 C2). MentionParamWords only ADMITS: the word that must follow the parameter, a declaration (never a value the
        # parameter could be passed). InvokeWords only DEFEATS: a sentence that holds one calls the launcher, whatever its read-only verb.
        MentionParamWords          = @('ValidateSet', 'ValidateRange', 'ValidatePattern', 'ValidateScript')
        InvokeWords                = @('call', 'calls', 'calling', 'called', 'use', 'uses', 'using', 'used', 'trigger', 'triggers', 'triggering', 'spawn', 'spawns', 'spawning', 'fire', 'fires', 'firing', 'exec', 'dot-source', 'dot-sourcing')
    }
}

# A regex alternation of literal words, longest first, a space in a word matching any run of white space.
function ConvertTo-LintAlternation {
    param([string[]]$Words, [switch]$Loose, [switch]$AsciiCase)
    $sorted = @($Words | Sort-Object -Property @{ Expression = { $_.Length }; Descending = $true })
    # -Loose (host vocabulary): a space also matches a hyphen or nothing, so "hub vm" is hub-VM, HUB-VM, hub VM and hubvm.
    $gap = if ($Loose) { '[\s\-]*' } else { '\s+' }
    if (-not $AsciiCase) { return (($sorted | ForEach-Object { [regex]::Escape($_).Replace('\ ', $gap) }) -join '|') }
    # -AsciiCase (host NAMES; HUB-HOSTS-ADD-PC-MINI3-1 r5, adversary pass 13 A1): the patterns run under (?i), and .NET regex IgnoreCase
    # also folds U+0130 (capital I with dot above) onto 'i' and U+212A (Kelvin sign) onto 'k', on PS 5.1 and PS 7 alike, so the text
    # 'PC-M<U+0130>NI3' read as the hub while Test-HubHost (OrdinalIgnoreCase) calls that name another machine. Each ASCII letter is
    # spelled [Xx] and the alternation sits inside (?-i:...), so a name matches ignoring ASCII case only, as the host guards compare.
    if ($sorted.Count -eq 0) { return '' }
    $alternatives = foreach ($w in $sorted) {
        $piece = foreach ($ch in ([string]$w).ToCharArray()) {
            $code = [int]$ch
            if ($code -eq 32) { $gap }
            elseif (($code -ge 65 -and $code -le 90) -or ($code -ge 97 -and $code -le 122)) { '[' + [char]::ToUpperInvariant($ch) + [char]::ToLowerInvariant($ch) + ']' }
            else { [regex]::Escape([string]$ch) }
        }
        -join $piece
    }
    return '(?-i:' + (@($alternatives) -join '|') + ')'
}

# r11 (NA2-RULE4-PER-LAUNCHER-SCOPE-1, merge_group 39021953705 timed the coordination step out): no behaviour change, only cost.
# Every pattern below is a pure function of the closed word lists, so the whole set is built ONCE per process (Get-LintPatternSet) instead
# of once per call (~90 string builds and six regex constructions, ~15-30 ms a call), and the two big grammars are built only when an
# E1 marker reaches them (-WithGrammars). Every static [regex]::Match / Matches / IsMatch went through .NET's 15-entry static regex
# cache; the rule-4 patterns pushed the distinct patterns one sentence reads past 15, so each call re-parsed the big ones. Get-LintRegex
# keeps one Regex per pattern string for the life of the process (default options, exactly what the static calls used).
# r14b (culture fail-open, sol r12d): a case-insensitive Regex fixes its case table when it is CONSTRUCTED, from the thread's CurrentCulture
# (tr-TR: I matches only the dotless i, so "ON THIS HOST" no longer matches "this host"). The static calls built it under the culture of each
# call; a cached one kept the culture of the call that warmed it, so a process warmed under tr-TR allowed under en-US what dc124533 refused.
# r14c measured both halves (CultureIndependenceTests): the table is read at CONSTRUCTION only (a Regex built under en-US matches the same under
# tr-TR, and the reverse), and every culture but tr / az folds like en-US. New-LintRegex therefore builds EVERY cached Regex under en-US,
# the behaviour dc124533 had under every non-Turkish culture, and restores the caller's culture, so the result depends on neither the
# warm-time nor the call-time culture. RegexOptions.CultureInvariant is NOT used: it folds U+0130 differently from en-US (dc124533 under
# en-US refuses a dotted capital I in the host phrase, invariant does not), which would let a row through. A runtime without en-US data
# (invariant-globalization mode) has no Turkish table either, so the pattern is then built under the culture it already has.
# The other case-folding the lint does (-match, -ieq, -contains, -split, -replace) is PowerShell's own culture-invariant comparison, and its
# only sorts are by length and index, so a Regex built here is the one culture-dependent object (CultureIndependenceTests pins that too).
$script:LintBuildCulture = try { [System.Globalization.CultureInfo]::GetCultureInfo('en-US') } catch { $null }
function New-LintRegex {
    param([string]$Pattern)
    if ($null -eq $script:LintBuildCulture) { return [regex]::new($Pattern) }
    $saved = [System.Globalization.CultureInfo]::CurrentCulture
    try {
        [System.Globalization.CultureInfo]::CurrentCulture = $script:LintBuildCulture
        return [regex]::new($Pattern)
    }
    finally { [System.Globalization.CultureInfo]::CurrentCulture = $saved }
}
$script:LintPatternSet = $null
$script:LintRegexCache = [hashtable]::new([System.StringComparer]::Ordinal)
function Get-LintRegex {
    param([string]$Pattern)
    $rx = $script:LintRegexCache[$Pattern]
    if ($null -eq $rx) {
        $rx = New-LintRegex $Pattern
        $script:LintRegexCache[$Pattern] = $rx
    }
    return $rx
}

# r4 (sol r3b A1): the character sets that bound a hub name, as explicit code-point ranges (see the r4 note in Get-LintPatternSet). Each
# set is a flat list of inclusive (low, high) pairs; the regex class text spells every code point as a backslash-u escape, so no
# runtime Unicode table and no literal non-ASCII character is involved. The Python oracle (_HUB_MARK_RANGES / _HUB_GLUE_RANGES /
# _HUB_SPACE_RANGES in test_hub_vm_no_local_playback.py) holds the same pairs and a test pins them equal.
$script:HubNameMarkRanges = @(
    0x21, 0x2F, 0x3A, 0x40, 0x5B, 0x5E, 0x60, 0x60, 0x7B, 0x7E,
    0xA1, 0xA9, 0xAB, 0xB1, 0xB4, 0xB4, 0xB6, 0xB8, 0xBB, 0xBB, 0xBF, 0xBF, 0xD7, 0xD7, 0xF7, 0xF7,
    0x200B, 0x2027, 0x202A, 0x202E, 0x2030, 0x203E, 0x2041, 0x2053, 0x2055, 0x205E, 0x2060, 0x2064, 0x2066, 0x206F,
    0x20A0, 0x20C0, 0x2190, 0x23FF, 0x2500, 0x2775, 0x2794, 0x2B73, 0x2B76, 0x2B95, 0x2B97, 0x2BFF,
    0x3001, 0x3003, 0x3008, 0x3011, 0x3014, 0x301F, 0xFEFF, 0xFEFF,
    0xFF01, 0xFF0F, 0xFF1A, 0xFF20, 0xFF3B, 0xFF3E, 0xFF40, 0xFF40, 0xFF5B, 0xFF65)
$script:HubNamePcRanges = @(0x5F, 0x5F, 0x203F, 0x2040, 0x2054, 0x2054, 0xFE33, 0xFE34, 0xFE4D, 0xFE4F, 0xFF3F, 0xFF3F)
$script:HubNameGlueRanges = $script:HubNamePcRanges + @(
    0x300, 0x344, 0x346, 0x36F, 0x483, 0x487, 0x1DC0, 0x1DFF, 0x20D0, 0x20DC, 0x20E1, 0x20E1, 0x20E5, 0x20F0,
    0xFE00, 0xFE0F, 0xFE20, 0xFE2F)
$script:HubNameSpaceRanges = @(0x9, 0xD, 0x20, 0x20, 0x85, 0x85, 0xA0, 0xA0, 0x1680, 0x1680, 0x2000, 0x200A, 0x2028, 0x2029,
    0x202F, 0x202F, 0x205F, 0x205F, 0x3000, 0x3000)
function ConvertTo-HubNameClassText {
    param([int[]]$Ranges)
    $parts = for ($i = 0; $i -lt $Ranges.Count; $i += 2) {
        $lo = '{0}u{1:X4}' -f [char]0x5C, $Ranges[$i]
        if ($Ranges[$i + 1] -eq $Ranges[$i]) { $lo } else { $lo + '-' + ('{0}u{1:X4}' -f [char]0x5C, $Ranges[$i + 1]) }
    }
    return (-join $parts)
}
function Get-HubNameCharSets {
    return @{
        Mark = ConvertTo-HubNameClassText $script:HubNameMarkRanges
        Pc = ConvertTo-HubNameClassText $script:HubNamePcRanges
        Glue = ConvertTo-HubNameClassText $script:HubNameGlueRanges
        Space = ConvertTo-HubNameClassText $script:HubNameSpaceRanges
    }
}

function Get-LintPatternSet {
    [CmdletBinding()]
    param([switch]$WithGrammars)

    if ($null -ne $script:LintPatternSet -and (-not $WithGrammars -or $script:LintPatternSet.ContainsKey('TailGrammar'))) { return $script:LintPatternSet }
    # A verb or product word is bounded by non-word, non-hyphen characters, so "run-release-gui-smoke" is not the verb "run" and
    # "MLVAPP_C1_VECTORS_DIR" is not the app.
    $b = '(?<![\w\-])'; $e = '(?![\w\-])'
    $strongNeg = "(?i)${b}(never|do not|don't|must not|mustn't|may not|no local|not locally|forbidden|forbids|refuse[sd]?|refusal|prohibit\w*|instead of running|rather than running|without running)${e}"
    $weakNeg = "(?i)${b}(not|no|without)${e}"
    $lists = Get-LocalPlaybackLintWordLists
    $venueWords = ConvertTo-LintAlternation -Words @($lists.VenueWords)
    # A venue LOCUS (r4, narrowed r5): the routing preposition's object is the venue itself, so what follows the venue name can only be the
    # end of the clause (or of the sentence), or a LOCUS-PRESERVING word -- another routing preposition or a coordinator, never a purpose,
    # instrument or source complement ("to fetch", "for the clip", "as the clip source", "that produced it", "with this host's copy",
    # "so the hub has it", "from this host" all make the venue a tool, a source or a producer). A possessive ("Bachelor's clip") or a noun
    # ("the Bachelor clip", "the venue chain output") makes the venue an attribute of something else. Punctuation continues the clause: what
    # follows it must again be the end or a locus-preserving word ("on Bachelor, which holds the clip" is not a locus). The sets are
    # closed and fail closed: an unknown word after the venue name is not a locus.
    $venueName = "(?:${venueWords})(?:\s+(?:chain|chains|runner|job|jobs|leg|legs|lane))*"
    $venueFollow = (ConvertTo-LintAlternation -Words @($lists.VenueFollowLocus)) + '|' + (ConvertTo-LintAlternation -Words @($lists.VenueFollowPhrases))
    $venueEnd = "(?=\s*(?:\z|[.!?](?:\s|\z)|[,;:)\]`"]\s*(?:\z|[.!?](?:\s|\z)|(?:${venueFollow})(?![\w\-'])))|\s+(?:${venueFollow})(?![\w\-']))"
    $venueLocus = "${venueName}${venueEnd}"
    $routingLocally = ConvertTo-LintAlternation -Words @($lists.RoutingPrepositionsLocally)
    $routingVenue = ConvertTo-LintAlternation -Words @($lists.RoutingPrepositionsVenue)
    # E3: a venue word counts only inside a routing phrase ("on Bachelor", "through the venue chain", "via the chain runner") whose object is
    # a venue locus; "since Bachelor is busy", "to avoid the venue chain", "with no venue job" and "using Bachelor's clip" name a venue
    # without routing anything to it.
    $venueQualified = "(?i)${b}(?:${routingVenue})\s+(?:(?:the|a|an)\s+)?${venueLocus}"
    $verbs = (@($lists.LaunchVerbs) | ForEach-Object { [regex]::Escape($_) }) -join '|'
    $launchVerb = "(?i)${b}(${verbs})${e}"
    $playbackWord = "(?i)(${b}playback${e}|gui-smoke|profile-playback|${b}MLVApp(Release)?(\.exe)?${e}|smoke run|${b}exactness${e}|${b}arms?${e}|${b}GUI${e})"
    $scripts = '(run-release-gui-smoke|start-release-cuda-playback|run-release-playback-profile|validate-visible-playback|capture-reference-frame)\.ps1'
    # Clause boundaries: a comma that opens a new imperative, a coordinating / subordinating connector, or a spaced dash.
    $separator = "(?i),\s*(?:(?:then|and|just|also|please|so)\s+)?(?=(?:${verbs}|use|using|do)${e})|${b}(and then|then|and|or|but|after|before|once|when|whenever|while|until|because|otherwise|unless|except|although|though|whereas)${e}|\s-{1,2}\s|;(?=\s|\z)"
    # Contrast words: the complement after one is negated and never routes. A bare "not" counts unless an auxiliary holds it ("do not", "is not").
    $auxiliary = 'do|does|did|must|may|can|could|should|would|will|shall|is|are|was|were|has|have|had|need|to|if|whether'
    $contrastWords = ConvertTo-LintAlternation -Words @($lists.ContrastWords)
    $contrast = "(?i),\s*(?:not|never)${e}|(?:,\s*)?${b}(?:${contrastWords})${e}|(?<!${b}(?:${auxiliary})\s+)${b}not${e}"
    $incident = '(?i)(?<![\w\-"''`])where\s+an?\s+(gui|desktop|display)(\s+desktop)?\s+session' + $e + '[^.\n]{0,100}' + $b + 'exists?' + $e
    $localMarker = "(?i)${b}locally${e}"
    # HUB-HOSTS-ADD-PC-MINI3-1 (adversary pass 2 A1): a machine name (a hyphenated word like virtual-ten / pc-mini3) is a WHOLE name: a
    # further "-<word>" makes another machine (PC-MINI3-2, virtual-ten-2), never this one. Other names keep the plain (?!\w) end.
    # r2 (adversary pass 3 A1): a RUN of hyphens before the word continues the name as well (PC-MINI3--2, virtual-ten---x). Hyphens that
    # do not run into a word ("PC-MINI3-- now", a line-end "PC-MINI3-") leave the name whole, so it still names the hub (fail safe; the
    # broader (?![\w\-]) end would let those through as no reference at all). r2 (pass 4 A1): $hostMarker's named hosts end the same way.
    $machineNames = @($lists.HostNames | Where-Object { $_ -match '^[a-z0-9]+(?:-[a-z0-9]+)+$' })
    # r3 (adversary pass 6 A1 on 810a7b1a): a host name may be wrapped in ANY run of marks, not one listed quote shape: "on ``PC-MINI3``",
    # "on ```pc-mini3```", "**PC-MINI3**", "_PC-MINI3_", "(`virtual-ten`)". $hostNameOpen is that opening run (any character that is
    # not a letter, digit or space, '_' included), started where no word or hyphen precedes it, so "foo_PC-MINI3" / "lab-PC-MINI3" stay
    # longer names. $hostNameEnd first takes a closing run of '_' (an italic close); the other closing marks are not word characters and
    # already end the name. After a '_' run the hyphen-run check finds no name right behind it, so "PC-MINI3_-2" reads as the hub (fail
    # safe). Every site that reads a host name uses the pair: $hostMarker (rule 3 trigger, mention and venue defeaters), $hostRef and
    # $hostLocusRef. Pinned by test_property_marks_around_a_hub_name_match_the_python_oracle.
    # r3 (adversary pass 7 A1 on b1f4d936): the first cut read "mark" and "word" as .NET \w, which is not "letter or digit": a connector
    # punctuation (U+203F) is \w, so "on <U+203F>PC-MINI3<U+203F>" escaped, and a letter number (U+2163) is not, so it was eaten as a
    # mark. Marks and words are now Unicode CATEGORIES: a WORD character is a letter or number (\p{L}\p{N}); a MARK is anything else that
    # is not a space; GLUE (\p{Pc} connector punctuation such as '_', \p{Mn} combining marks, '-') joins a name to a word next to it.
    # $hostMarkRun: the opening run. $hostNameStart: the name does not follow a word through glue only (foo_PC-MINI3, lab-PC-MINI3,
    # x<U+203F>PC-MINI3 and <U+2163>PC-MINI3 are longer names). $hostNameEnd: an atomic closing glue run, then no word; with no glue run,
    # a hyphen run into a word or glue is another machine (PC-MINI3-2, PC-MINI3-_x).
    # r3 (adversary pass 8 A1 on 22222d69): .NET regex reads UTF-16 code units, so a letter outside the BMP (U+10400) is two surrogates,
    # category Cs, neither \p{L} nor \p{N}: "on <U+10400>Virtual-Ten" was read as marks + the hub. A surrogate code unit (\p{Cs}) is a
    # WORD character here: a non-BMP character never opens, closes or ends a hub name (fail toward "a longer name"; the oracle reads any
    # character above U+FFFF the same way).
    # r4 (sol r3b A1 on 57ff0203): \p{L} / \p{N} / \p{Pc} / \p{Mn} are read from the RUNTIME's Unicode table. Windows PowerShell 5.1
    # (.NET Framework) has an older one: U+1C90 (Georgian Mtavruli, Unicode 11) and U+0860 (Syriac supplement, Unicode 10) are unassigned
    # there, so "on <U+1C90>Virtual-Ten" read as a mark + the hub on PS 5.1 and as a longer name on PS 7. The classes are now EXPLICIT
    # code-point sets (Get-HubNameCharSets), so no runtime table is consulted and PS 5.1 and PS 7 read every character the same:
    #   GLUE: the ten Pc connector punctuation characters ('_', U+203F ...) and the listed combining-mark blocks (U+0345 is left out:
    #     it has case equivalents, U+0399 / U+03B9).
    #   MARK: ASCII punctuation and symbols ('-' included), Latin-1 punctuation and symbols, general punctuation and format
    #     characters, currency, arrows, mathematical and technical symbols, box drawing, geometric shapes, dingbats (not the circled
    #     digits U+2776-U+2793), CJK and fullwidth punctuation, U+FEFF.
    #   SPACE: exactly what .NET \s matches ([\f\n\r\t\v\x85\p{Z}], spelled out).
    #   WORD ($hostWord): every other UTF-16 code unit -- letters and numbers of any Unicode version, surrogates (a character above
    #     U+FFFF), and every character no set names. An unlisted character next to a hub name reads as a LONGER name (the fail
    #     direction pass 8 chose for characters above U+FFFF), the same on every runtime.
    # Each class sits inside (?-i:...): a case-insensitive class may add case equivalents, and those tables differ by runtime too.
    # Pinned by test_hub_name_sets_are_explicit_and_unicode16_reads_them_as_r3_did (each MARK character is P / S / Cf with no case
    # mapping in Python's Unicode 16 table, each GLUE character Pc / Mn; the ranges equal the oracle's), the oracle property test, and
    # test_red_r4_the_hub_name_boundary_is_the_same_on_windows_powershell_and_pwsh.
    $hubSets = Get-HubNameCharSets
    $hostGlueSet = $hubSets.Glue; $hostPcSet = $hubSets.Pc; $hostMarkSet = $hubSets.Mark; $hostSpaceSet = $hubSets.Space
    $hostWord = "(?-i:[^${hostMarkSet}${hostGlueSet}${hostSpaceSet}])"
    $hostGlue = "(?-i:[${hostGlueSet}])"
    # r8c (adversary pass 19 A5): the mark run is atomic (a name never starts with a mark or glue character, so giving characters back
    # never helps a match) and the look-behind reads at most 64 glue characters (a longer run reads as no word before the name: the
    # fail-closed direction), so a long glue run is screened in linear time.
    $hostMarkRun = "(?>(?-i:[${hostMarkSet}${hostGlueSet}]*))"
    $hostNameStart = "(?<!${hostWord}(?-i:[${hostGlueSet}\-]){0,64})"
    $hostNameOpen = $hostNameStart
    $hostGlueEnd = "(?>${hostGlue}*)(?!${hostWord})"
    # r4 (adversary pass 11 A1 on 0d092249): a hyphen run into ANY glue continues the name, a combining mark as well as a Pc
    # ("PC-MINI3-<U+0300>x", "PC-MINI3--<U+FE0F>x" are other machines, like "PC-MINI3-_x"); r3 named Pc only.
    $hostNameEnd = if ($machineNames.Count -gt 0) { "${hostGlueEnd}(?!(?<=(?:$(ConvertTo-LintAlternation -Words $machineNames -AsciiCase)))-+(?:${hostWord}|${hostGlue}))" } else { $hostGlueEnd }
    # The named hosts are the hubHosts of hub-hosts.json, lower case (HUB-HOSTS-ADD-PC-MINI3-1; pinned by HubHostListCopyCensusTests).
    # r2 (pass 5 A1): a quote mark or code span may open the name ("on `PC-MINI3`"); the name is still the hub. r3: any run of marks, at
    # the named branch and the noun branch ("on the ``hub``") alike; a hyphen after the noun still leaves it to $hostRef (hub-vm).
    # r5 (adversary pass 13 A1): the named hosts fold ASCII case only (-AsciiCase), never U+0130 / U+212A.
    $hostMarkerNames = ConvertTo-LintAlternation -Words @('virtual-ten', 'pc-mini3') -AsciiCase
    # r5 (adversary pass 14 A1 on 7243fa3a): a machine name is the hub after any locus preposition (on / at / in / using), not only "on".
    # r6 (adversary pass 15 A1 on 38b41270): "on my PC-MINI3" was let through; passes 14 and 15 each found one more word, so no word list
    # stands here. The preposition may be followed by up to FOUR words of any kind, then the name. A machine name is unambiguous, so this
    # is broader than the noun branch (which stays "on this|the <noun>"); the exemptions of rule 3 decide afterwards. Three limits:
    #   the sentence: a word that ends in . ! ? ; (closing marks may follow) ends the reach ($hostGapWord's look-behind);
    #   the NEAREST preposition is the one that counts ("in the chain, never on <name>" is read at "on", in its own clause);
    #   a venue job STARTED from the hub runs on the venue: "on Bachelor from <name>", "on Bachelor, (and) started from <name>".
    # r7 (adversary pass 16 on 4d53b784): the gap had two holes, both of them "the gap crosses what should end it".
    #   A1: a gap word could itself be a hub name, so the greedy gap swallowed the first name and captured a later one: "on
    #     VIRTUAL-TEN, not PC-MINI3" read the NAME in the contrast clause and was exempted. A gap word is never a hub name now, so
    #     the marker captures the NEAREST name (the first one after the preposition).
    #   A2: the sentence stop took only ASCII closing marks, so in a quotation closed by a curly quote ("on Bachelor.<U+201D>
    #     PC-MINI3 is the hub") the gap ran into the next sentence. A terminator (. ! ? ; and the ideographic / fullwidth
    #     U+3002 U+FF01 U+FF1F) followed by any run of CLOSING marks ends the reach: ASCII ) ] } " ' ` * and the GLUE set ('_' ...),
    #     the closing and final quotes U+00BB U+2019 U+201D U+203A, the CJK closing brackets U+3009-U+301F (odd members) and the
    #     fullwidth closers U+FF09 U+FF3D U+FF5D U+FF60 U+FF63. Explicit code points, so PS 5.1 and PS 7 agree. A comma is no closing
    #     mark: "e.g.," does not end the reach (r6 rows). The sentence split of Get-LocalPlaybackPromptFindings is older than this card
    #     and unchanged.
    $hostLead = "${b}(?:on|at|in|using)[:,]?\s+"
    $hostGapNotName = "(?!${hostMarkRun}${hostNameStart}(?:${hostMarkerNames})${hostNameEnd})"
    # (the two sets are code-point ranges read by ConvertTo-HubNameClassText, so this file stays ASCII: PS 5.1 reads a file with no BOM
    # as ANSI, and PowerShell reads a literal U+201D as a string quote)
    $hostStopSet = ConvertTo-HubNameClassText @(0x21, 0x21, 0x2E, 0x2E, 0x3B, 0x3B, 0x3F, 0x3F, 0x3002, 0x3002, 0xFF01, 0xFF01, 0xFF1F, 0xFF1F)
    $hostCloserSet = ConvertTo-HubNameClassText @(0x22, 0x22, 0x27, 0x27, 0x29, 0x2A, 0x5D, 0x5D, 0x60, 0x60, 0x7D, 0x7D, 0xBB, 0xBB,
        0x2019, 0x2019, 0x201D, 0x201D, 0x203A, 0x203A, 0x3009, 0x3009, 0x300B, 0x300B, 0x300D, 0x300D, 0x300F, 0x300F, 0x3011, 0x3011,
        0x3015, 0x3015, 0x3017, 0x3017, 0x3019, 0x3019, 0x301B, 0x301B, 0x301E, 0x301F, 0xFF09, 0xFF09, 0xFF3D, 0xFF3D, 0xFF5D, 0xFF5D,
        0xFF60, 0xFF60, 0xFF63, 0xFF63)
    $hostCloser = "(?-i:[${hostCloserSet}${hostGlueSet}])"
    $hostGapWord = "(?![^\w\s\-]*${hostLead})${hostGapNotName}(?>\S+)(?<!(?-i:[${hostStopSet}])${hostCloser}*)\s+"
    # r9 (adversary pass 20 A6): an adverb may modify the participle ("on Bachelor, remotely started from <name>").
    $hostStartedFrom = "(?:(?:the|a|an)\s+)?${venueName},?\s+(?:and\s+)?(?:\w+ly\s+)?(?:\w+\s+)?from\s+(?:(?:the|this|my|our|your)\s+)?${hostMarkRun}(?:${hostMarkerNames})${hostNameEnd}"
    $hostMarker = "(?i)${b}on\s+(this|the)\s+${hostMarkRun}(hub|host|vm|machine|box)(?>${hostGlue}*)(?!${hostWord}|-)|${hostLead}(?!${hostStartedFrom})(?:${hostGapWord}){0,4}${hostMarkRun}${hostNameStart}(?<hubname>${hostMarkerNames})${hostNameEnd}"
    # r9 (adversary pass 20 A4): a hub NAME on its own (marks may open it), read in a contrast clause by Test-LocalHostInScope.
    $hubNameRef = "(?i)${hostMarkRun}${hostNameStart}(?:${hostMarkerNames})${hostNameEnd}"
    $hereMarker = "(?i)${b}here(?![\w\-'])"
    # "from here" says where a venue job is started from, not where it runs; only the defeater skips it (rule 3b still reads it).
    $hereDefeater = "(?i)(?<!${b}from\s+)${b}here(?![\w\-'])"
    # r5: ANY reference to the local machine defeats a venue exemption, not only "on this host": "<determiner> <noun>" in any context
    # (to this host, from the hub, my machine, this host's copy, the hub copy) or a host name (localhost, virtual-ten). It is a DEFEATER only;
    # the rule-3 trigger stays $hostMarker, so a launcher line that merely mentions "the hub" is not newly refused.
    # r6: broad and tolerant. A determiner, up to two modifier words (this same host, the local box, our own machine; a venue word is not a
    # modifier, so "the Bachelor machine" stays a venue), then a noun that may carry a -vm suffix; a bare "<preposition> <noun>" (on hub);
    # or a name. A hyphen after the noun does not end the reference (hub-VM, HUB-VM-side).
    $hostDeterminer = ConvertTo-LintAlternation -Words @($lists.HostDeterminers)
    $hostNoun = ConvertTo-LintAlternation -Words @($lists.HostNouns) -Loose
    $hostName = ConvertTo-LintAlternation -Words @($lists.HostNames) -Loose -AsciiCase
    $hostNounEnd = '(?:[\s\-]?vm)?(?!\w)'
    $hostModifier = "(?:(?!(?:${venueWords})${e})[\w'\-]+\s+){0,2}"
    $hostPreposition = ConvertTo-LintAlternation -Words @($lists.HostPrepositions)
    # ($machineNames / $hostNameEnd: defined with $hostMarker above.)
    $hostRef = "(?i)${b}(?:${hostDeterminer})\s+${hostModifier}(?:${hostNoun})${hostNounEnd}|${b}(?:${hostPreposition})\s+(?:${hostNoun})${hostNounEnd}|${hostNameOpen}(?:${hostName})${hostNameEnd}"
    # A bare `locally` that is not itself routed to a venue ("then run it locally"). The marker's own E1 phrase is excluded, so the scan
    # starting at it does not defeat itself.
    $localDefeater = "(?i)${b}locally${e}(?!\s+(?:${routingLocally})\s+(?:(?:the|a|an)\s+)?${venueLocus})"
    $hostDefeaters = @($hostMarker, $hostRef, $hereDefeater, $localDefeater)
    # Rule 4 (a direct launch line) carries NO local marker: the venue phrase is the only evidence of where it runs, and a host noun there is
    # often a DESTINATION ("... -Backend cpu on Bachelor and posts the result to the hub"), which master and r4 pass. r7 reads the host
    # reference there as a LOCUS only: a host noun introduced by a locus preposition (on / at / in / using + determiner + up to two words +
    # noun, or the bare noun) or a host name says where the work RUNS and defeats the exemption ("... on Bachelor and on my machine",
    # "... on Bachelor using this host's GPU", "... on Bachelor and on localhost"); to / into / from + a host noun is a destination and
    # does not. a595464f narrowed this rule to the r4 defeaters (on-this-host marker + bare here) and gave back the refusals r5 had.
    $hostLocusPreposition = ConvertTo-LintAlternation -Words @($lists.HostLocusPrepositions)
    # A host NAME that is also a host noun ("hub vm") is a destination after to / into / from + a determiner ("copies the clip to the hub
    # VM"); every other name (localhost, virtual-ten, an address) defeats wherever it stands, and "hub vm" with no determiner still does.
    $destinationPreposition = ConvertTo-LintAlternation -Words @('to', 'into', 'from')
    $nounNames = @($lists.HostNames | Where-Object { @($lists.HostNouns) -contains $_ })
    $plainNames = @($lists.HostNames | Where-Object { @($lists.HostNouns) -notcontains $_ })
    # An empty word list would build `(?:)`, which matches everywhere; each name alternative exists only when its list is not empty.
    $hostLocusRef = "(?i)${b}(?:${hostLocusPreposition})\s+(?:(?:${hostDeterminer})\s+${hostModifier})?(?:${hostNoun})${hostNounEnd}"
    if ($plainNames.Count -gt 0) {
        # r9 (adversary pass 20 A6): a name after "from" (a determiner and up to eight opening marks may stand between) is the ORIGIN
        # of the job, like to / into / from + a host noun below ("... on Bachelor and started from <name>").
        $hostLocusRef += "|(?<!${b}from\s+(?:(?:the|this|my|our|your)\s+)?(?-i:[${hostMarkSet}${hostGlueSet}]){0,8})${hostNameOpen}(?:$(ConvertTo-LintAlternation -Words $plainNames -Loose -AsciiCase))${hostNameEnd}"
    }
    if ($nounNames.Count -gt 0) {
        $hostLocusRef += "|(?<!${b}(?:${destinationPreposition})\s+(?:${hostDeterminer})\s+)${b}(?:$(ConvertTo-LintAlternation -Words $nounNames -Loose -AsciiCase))(?!\w)"
    }
    $hostDefeatersLaunch = @($hostMarker, $hereDefeater, $hostLocusRef)
    # C1 (Test-CompileStepLocally): the text before `locally` ends in a compile step, and a launch clause elsewhere in the sentence is a
    # venue-chain drive. The compile piece starts at a comma / colon / semicolon / parenthesis (or the clause start), an optional list mark
    # and filler words; the object is up to four plain words. The drive tail is read from the clause's first token: a launch verb, then
    # nothing at all (the object is on the next line) or a listed DriveObjects word with no second launch verb after it.
    $compileVerb = ConvertTo-LintAlternation -Words @($lists.CompileVerbs)
    $driveObject = ConvertTo-LintAlternation -Words @($lists.DriveObjects)
    $compilePiece = "(?i)(?:^|[,(:;])\s*(?:(?:[-*+>]|\d{1,3}[.)])\s+)?(?:(?:please|just|also|now)\s+)*(?:${compileVerb})${e}(?:\s+[\w'.+\-]+){0,4}\s*\z"
    # r3 (sol r2 C1): the bare verb is no longer an alternative of the drive tail. $driveBare is the verb with nothing after it, a drive only
    # when $driveNext (a DriveObjects word, no launch verb after it) opens the next line (Test-CompileStepLocally).
    $driveLead = "(?i)^\W*(?:(?:then|and|just|also|please|so)\s+)*(?:${verbs})${e}"
    $driveTail = "${driveLead}\s+(?:(?:the|a|an)\s+)?(?:${driveObject})${e}(?!.*${b}(?:${verbs})${e})"
    $driveBare = "${driveLead}\s*\z"
    $driveNext = "(?i)^\W*(?:(?:the|a|an)\s+)?(?:${driveObject})${e}(?!.*${b}(?:${verbs})${e})"
    # r4 (sol r3 C1): what the rest of a drive clause may not name -- a playback word, or an app / runner / smoke / clip object.
    $launchObject = "${playbackWord}|${b}(?:app|apps|runner|runners|smoke|clip|clips)${e}"
    # C2 (Test-ReadOnlyLauncherMention): a ReadOnlyVerbs word, then the clause up to the parenthesis that holds the launcher (one level of
    # balanced parentheses may sit between), then that parenthesis, at most one MentionParenWords word and quote / backtick marks, and the end.
    $readVerb = ConvertTo-LintAlternation -Words @($lists.ReadOnlyVerbs)
    $parenWord = ConvertTo-LintAlternation -Words @($lists.MentionParenWords)
    $mentionPre = "(?i)${b}(?:${readVerb})${e}(?:[^()]|\([^()]*\))*\(\s*(?:(?:${parenWord})${e}\s+)?[\x60\x27\x22]*\z"
    $mentionRelative = '(?<![\w.])\.{1,2}[\\/]'
    # r3 (sol r2 C2): what follows the `-Param` of the span -- one MentionParamWords word, quote / backtick marks and the closing parenthesis
    # -- and the InvokeWords that void the mention anywhere in the sentence.
    $mentionPost = "(?i)^\s+(?:$(ConvertTo-LintAlternation -Words @($lists.MentionParamWords)))${e}[\x60\x27\x22]*\s*\)"
    $mentionInvoke = "(?i)${b}(?:$(ConvertTo-LintAlternation -Words @($lists.InvokeWords)))${e}"
    $tailGrammar = $null; $headGrammar = $null; $itemGrammar = $null
    if ($WithGrammars) {
    # r10: the closed allow-grammar of the strictly terminal E1 (Test-VenueTerminalTail), a whitelist tokenizer as ONE anchored regex.
    # Every token is a word from a list followed by a token end ($tb); each fragment and each separator is atomic, so the match runs left
    # to right without backtracking into what it has read and stops at the first token the grammar does not name. Two fragments need a
    # separator between them ("not here on Bachelor" is not two fragments). A venue fragment is led and followed by pure locus words only.
    $tb = "(?![\w\-'])"
    $tailPrep = ConvertTo-LintAlternation -Words @($lists.TailLocusPrepositions)
    $tailArticle = ConvertTo-LintAlternation -Words @($lists.TailArticles)
    $tailJoiner = ConvertTo-LintAlternation -Words @($lists.TailJoiners)
    $tailNegation = ConvertTo-LintAlternation -Words @($lists.TailNegations)
    $tailNegPrep = ConvertTo-LintAlternation -Words @($lists.TailNegationPrepositions)
    $tailPureLocus = ConvertTo-LintAlternation -Words @($lists.TailPureLocus)
    $tailVenue = "(?:${venueWords})${tb}(?:\s+(?:chain|chains|runner|job|jobs|leg|legs|lane)${tb})*"
    $tailRoute = "(?:${tailPrep})${tb}\s+(?:(?:${tailArticle})${tb}\s+)?${tailVenue}"
    $tailLocus = "(?:${tailPureLocus})${tb}"
    $tailFragA = "(?:${tailLocus}\s+)*${tailRoute}(?:\s+${tailRoute})*(?:\s+${tailLocus})*"
    $tailHostDet = "(?:${hostDeterminer})${tb}(?:\s+(?:${hostDeterminer}|${tailArticle})${tb}){0,2}\s+(?:${hostNoun})${hostNounEnd}"
    $tailHostTarget = "(?:here${tb}|locally${tb}|(?:(?:${tailNegPrep})${tb}\s+)?(?:${hostName})(?!\w)|(?:${tailNegPrep})${tb}\s+(?:${hostNoun})${hostNounEnd}|(?:(?:${tailNegPrep})${tb}\s+)?${tailHostDet})"
    $tailFragC = "(?:${tailNegation})${tb}\s+${tailHostTarget}"
    $tailSep = "(?:[.!?;:,]+(?=\s|\z)|(?<=\s|^)-{1,2}(?=\s)|(?:${tailJoiner})${tb})"
    $tailFrag = "(?:${tailFragA}|${tailFragC}|${tailLocus})"
    $tailGrammar = New-LintRegex ("(?i)^\s*(?:(?>${tailSep})\s*)*(?:(?>${tailFrag})(?:\s*(?>${tailSep}))+\s*)*(?:(?>${tailFrag})\s*)?\z")
    # r12: the closed HEAD grammar (see the header, Test-HeadGrammar), built from the same token machinery as the tail grammar. A head
    # piece is parsed LEFT TO RIGHT from its first character and every fragment is atomic: the first token no list names ends the match
    # and the piece is dirty. Fragments, in order (the first that matches wins, so a longer shape is listed before its own prefix):
    #   prohibition  <HeadProhibitions> [verb] [objects] [host target | route | locus (or|nor|and ...)]
    #   host negation (the tail's fragment C)
    #   routed       [fillers] [verb] [objects] <locus>* <route>+ <locus>* [<HeadContrasts> <host target>]
    #   pure locus, bare venue name, object phrase only
    # The marker's head additionally admits ONE bare launch ([fillers] verb [objects]) as its LAST piece. Nothing here names a verb
    # that is not a listed launch verb, so "Re-run", "Replay", "Preview" and "Perform" are simply not tokens.
    $headVerb = "(?:$(ConvertTo-LintAlternation -Words @($lists.LaunchVerbs)))${tb}"
    $headFiller = "(?:$(ConvertTo-LintAlternation -Words @($lists.HeadFillers)))${tb}"
    $headJoiner = ConvertTo-LintAlternation -Words @($lists.HeadJoiners)
    $headProhibition = ConvertTo-LintAlternation -Words @($lists.HeadProhibitions)
    $headContrast = ConvertTo-LintAlternation -Words @($lists.HeadContrasts)
    $headObjectWord = "(?:$(ConvertTo-LintAlternation -Words @($lists.HeadObjectWords)))${tb}"
    # an identifier (a clip, an arm, a build tag): letters, then a digit, then more word characters joined by - or . ("M16-1243", "arm2")
    $headIdentifier = "[A-Za-z]{1,6}\d+(?:[\-.]\w+)*${tb}"
    $headExeWord = "(?:$(ConvertTo-LintAlternation -Words @($lists.HeadExecutableWords)))${tb}"
    # r13: $headObject (plain words only) is the ONLY stand-alone object phrase; $headLaunchObject adds the executables and identifiers
    # and is read only where the fragment carries its own route (routed fragment, marker's bare launch) or follows a prohibition.
    $headObject = "(?:(?:${tailArticle})${tb}\s+)?${headObjectWord}(?:\s+${headObjectWord})*"
    $headLaunchObject = "(?:(?:${tailArticle})${tb}\s+)?(?:${headObjectWord}|${headExeWord}|${headIdentifier})(?:\s+(?:${headObjectWord}|${headExeWord}|${headIdentifier}))*"
    $headFillers = "(?:${headFiller}\s+)*"
    $headUnit = "(?:${tailHostTarget}|${tailRoute}|${tailLocus})"
    $headProhibitionFrag = "(?:${headProhibition})${tb}(?:\s+${headVerb})?(?:\s+${headLaunchObject})?(?:\s+${headUnit}(?:\s+(?:or|nor|and)${tb}\s+${headUnit})*)?"
    $headRoutedFrag = "${headFillers}(?:${headVerb}\s+)?(?:${headLaunchObject}\s+)?${tailFragA}(?:\s+(?:${headContrast})${tb}\s+${tailHostTarget})?"
    $headBareVenue = "(?:(?:${tailArticle})${tb}\s+)?${tailVenue}"
    $headFrag = "(?:${headProhibitionFrag}|${tailFragC}|${headRoutedFrag}|${tailLocus}|${headBareVenue}|${headObject})"
    $headBareLaunch = "${headFillers}${headVerb}(?:\s+${headLaunchObject})?"
    $headSep = "(?:[.!?;:,]+(?=\s|\z)|(?<=\s|^)-{1,2}(?=\s)|(?:${headJoiner})${tb})"
    # a list marker or heading marks at the start of an item: "## ", "* ", "> ", "1. ", "2) " ("- " is a spaced dash, a separator)
    $headListMark = "(?:#{1,6}|[*+>]+|\d{1,3}[.)])\s+"
    $headOpen = "(?i)^\s*(?:${headListMark})*(?:(?>${headSep})\s*)*(?:(?>${headFrag})(?:\s*(?>${headSep}))+\s*)*"
    # r12: the head check of E1 reads both grammars with a cursor over the earlier items (Test-EarlierItemDirty; the per-call state is
    # built in Get-LocalPlaybackPromptFindings, r11). The marker's own head may end in a bare launch; an earlier item may not.
    $headGrammar = New-LintRegex "${headOpen}(?:(?>${headFrag}|${headBareLaunch})\s*)?\z"
    $itemGrammar = New-LintRegex "${headOpen}(?:(?>${headFrag})\s*)?\z"
    }
    # r2 (NA2-RULE4-PER-LAUNCHER-SCOPE-1, CoS review of 75cb00e1): a launcher's gap can never reach across a `;` or into the NEXT launcher.
    # The r1 gaps ([^\n]{0,80}? after pwsh, up to 12 argument tokens after the app) could run over `; pwsh ...` / `; <app> ...`, so a first
    # launcher that did not match on its own swallowed the second one and the merged span took the FIRST clause's venue route.
    # r4 (sol r3 + Iverson on 4b9c9387): a gap stops only at a launcher TOKEN that its own pattern anchors on -- the whole argument is
    # the launcher (optionally quoted, after & or a path), followed by white space -- never at a launcher name inside a path argument
    # ("--log C:\MLVApp\out.txt", "-WorkingDirectory C:\pwsh\w" stopped the gap and hid the launch). A stop is fail-closed because the
    # stopping token is matched on its own over the rest of the same gap. The app gap stops at the next app token, the pwsh gap at the
    # next pwsh / powershell token; a launcher of the other family does not stop a gap (it may not be a launch of its own).
    # r8: a backtick opens or closes an app token like a quote does (a markdown code span), so the next app launcher stops a gap in either spelling.
    $appStop = "[&('`"``]*(?:[^\s;]*[\\/])?MLVApp(?:Release)?\.exe['`"``]?\s"
    $pwshStop = "(?<![^\s&('`"\\/])(?:pwsh|powershell)(?:\.exe)?['`"]?\s"
    $pwshGap = "(?:(?!;)(?!${pwshStop})[^\n]){0,80}?"
    $appArg = "(?:(?!/\s)(?!${appStop})[^\s;]+\s+){0,12}?"
    # r4: the quoted call-operator spelling (& '<script>' -Param, & "<app>" ...) is a launcher too.
    # NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1 (amend (a), RULE4-DIRECT-APP-BACKTICK-CLOSE-1): the app and the script token close with ' " or
    # a backtick (a markdown code span closed right after the token: ``Run `<app>` <mode>.``); the class used to hold ' and " only.
    $direct = @(
        "(?i)${b}MLVApp(Release)?\.exe['`"``]?\s+${appArg}--(gui-smoke-playback|profile-playback)",
        "(?i)(pwsh|powershell)(\.exe)?${e}${pwshGap}-File\s+\S*$scripts",
        "(?i)(^|[\s``&(])(&\s*)?\.{0,2}[\\/]?\S*$scripts['`"``]?\s+-\w+")
    # r4b (hub ruling, HUB-TICK 20261016T2244Z): the app + a clip / file argument ("Run <app> take01.dat") is an app LAUNCH too, so its
    # own clause must carry the venue: a route on the NEXT launcher ("... and run <app> take01.dat <mode> on Bachelor") never covers it.
    # It is scored only in a sentence that holds a direct launch above (it is no trigger of its own), it starts at the app token like the
    # app pattern, and an app call whose gap reaches a playback mode is the app pattern's, not this one.
    # (r9: a verbless "<app> <clip>" is a launch of its own too; the 15 r2 rows that held one as a non-launcher lead now refuse.)
    # r7 (CoS review of 0fb1eb8c, B3 + N1 + N2): the pattern no longer enumerates clip shapes. r4b took a bare clip, r6 added options, a quoted
    # path and a separator-only token, and each list left a form out (`--clip=<clip>`, `/clip <clip>`, a bare token with no extension, seven
    # options before the clip). Master's reading is the rule: ANY first argument after the app that is not the next app launcher makes the
    # call a launch of its own, in a call whose gap holds no playback mode (that one is the app pattern's, the lookahead below). So an
    # attached `--opt=value`, a `/opt`, a bare token, a number, a quoted value and a chain of any length are covered by construction, and
    # nothing in this pattern reads the shape of the argument. The next app launcher stays out of it, so a second launcher never reads as
    # the first one's argument (it is scored on its own route). An app token with no argument after it is no launch here (needs `\s+<arg>`).
    # r9 (CoS review 6230178238 on d30d1365, B5; hub ruling): the pattern reads NO lead at all. r4b..r8 required a listed launch verb and a
    # lead (r8: openers, plain words, one path) before the app token, and every shape the lead grammar did not name hid the FIRST launch
    # of a sentence and let a later routed launcher's venue cover it: an unquoted path with a space, a word with an apostrophe or a
    # hyphen, punctuation in the lead, a clause with no verb right before the app (`Run: .\<app> <clip>`, `Then <app> <clip>`). Four
    # rounds of widening the lead (B1, B3, B4, B5) each left the next form out, so the lead is gone: an app token is a launch of its own
    # when ITS OWN argument gap (up to the next separator or launcher) holds an argument and no playback mode, whatever stands in front of it.
    # A path before the app token is part of the token (the left bound is a non-word, non-hyphen character). Accepted over-refusal, named
    # in the PR body: an app call with an argument and no route of its own refuses even when a later launcher in the sentence is routed
    # (`<app> <clip>; <routed script> on Bachelor.`), and so does an app mention with an argument that no verb launches.
    $clipLaunch = "(?i)${b}MLVApp(Release)?\.exe['`"``]?\s+(?!${appArg}--(?:gui-smoke-playback|profile-playback))(?!${appStop})[^\s;]"
    # r10 (CoS review 6230713095 on 96cdd148, B6; hub ruling): the clip launch above was scored only in a sentence that already held a direct
    # launch. A `;` between the app's argument and its playback mode cuts the app gap (r2, right for the r1 cross-`;` Blocker), so the
    # mode flag was out of reach, the sentence held no direct launch, the app-plus-argument call was never scored and the sentence
    # passed (`Run <app> <clip>; add <mode>.`). Now the clip launch is scored whenever the sentence holds a playback mode flag ANYWHERE
    # ($modeFlag, also a trigger below), so that call must carry its own route. The same hole one character over, an app token with no
    # argument and the `;` glued to it or spaced after it (`Run <app>; add <mode>.`), is $appBare: a tightening (the pin passes it). It is
    # scored only when the sentence holds a mode flag and NO direct launch: a bare app mention before a routed launch (`Build <app>; then
    # run <app> <mode> on Bachelor.`) is a build step, not a launch, and keeps passing (the pin passes it too).
    $modeFlag = "(?i)--(?:gui-smoke-playback|profile-playback)"
    $appBare = "(?i)${b}MLVApp(Release)?\.exe['`"``]?\s*;"
    # The mention path ($clipMention) reads an app token in prose: `Grep for <app> / --seconds / <mode> in every launcher.` lists the
    # app and the flags with a bare ` / ` between them, and a separator slash is no argument (appArg stops at one for the same reason).
    # It is scored only where there is no direct launch, so the r9 reading of $clipLaunch in a launch sentence is unchanged.
    $clipMention = "(?i)${b}MLVApp(Release)?\.exe['`"``]?\s+(?!/\s)(?!${appArg}--(?:gui-smoke-playback|profile-playback))(?!${appStop})[^\s;]"
    # NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1: the no-argument twin across a sentence (`Run <app>. Add <mode>.`), an app token that ends
    # its sentence; scored only next to an orphan mode flag (see Get-LocalPlaybackPromptFindings), like $appBare next to its `;`.
    $appEnd = "(?i)${b}MLVApp(Release)?\.exe['`"``]?[.!?]*\z"
    $set = @{
        Separator = $separator; Contrast = $contrast; LaunchVerb = $launchVerb; StrongNeg = $strongNeg; WeakNeg = $weakNeg
        VenueQualified = $venueQualified; PlaybackWord = $playbackWord; VenueLocus = $venueLocus; RoutingLocally = $routingLocally
        Incident = $incident; LocalMarker = $localMarker; HostMarker = $hostMarker; HereMarker = $hereMarker
        HostDefeaters = $hostDefeaters; HostDefeatersLaunch = $hostDefeatersLaunch; HubNameRef = $hubNameRef
        CompilePiece = $compilePiece; DriveTail = $driveTail; DriveBare = $driveBare; DriveNext = $driveNext; LaunchObject = $launchObject
        MentionPre = $mentionPre; MentionRelative = $mentionRelative; MentionPost = $mentionPost
        MentionDefeaters = @((New-LintRegex $mentionInvoke), (New-LintRegex $localMarker), (New-LintRegex $hostMarker), (New-LintRegex $hereMarker))
        Direct = $direct; ClipLaunch = $clipLaunch; ClipMention = $clipMention; AppBare = $appBare; AppEnd = $appEnd; ModeFlag = $modeFlag
        # the rule triggers, in the order they were always tried (the incident phrase, the three markers, the mode flag, then the launch patterns)
        Triggers = @((New-LintRegex $incident), (New-LintRegex $localMarker), (New-LintRegex $hostMarker), (New-LintRegex $hereMarker), (New-LintRegex $modeFlag)) + @($direct | ForEach-Object { New-LintRegex $_ })
    }
    if ($WithGrammars) { $set.TailGrammar = $tailGrammar; $set.HeadGrammar = $headGrammar; $set.ItemGrammar = $itemGrammar }
    $script:LintPatternSet = $set
    return $set
}

function Get-LocalPlaybackPromptFindings {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Text)

    $scan = Remove-NoLocalPlaybackSection -Text $Text
    $patterns = Get-LintPatternSet
    $separator = $patterns.Separator; $contrast = $patterns.Contrast; $launchVerb = $patterns.LaunchVerb
    $strongNeg = $patterns.StrongNeg; $weakNeg = $patterns.WeakNeg; $venueQualified = $patterns.VenueQualified
    $playbackWord = $patterns.PlaybackWord; $venueLocus = $patterns.VenueLocus; $routingLocally = $patterns.RoutingLocally
    $localMarker = $patterns.LocalMarker; $hostMarker = $patterns.HostMarker; $hereMarker = $patterns.HereMarker
    $hostDefeaters = $patterns.HostDefeaters; $hostDefeatersLaunch = $patterns.HostDefeatersLaunch
    $modeFlag = $patterns.ModeFlag
    $triggers = $patterns.Triggers
    # (incident, direct, clipLaunch, clipMention, appBare and appEnd are read as $patterns.<Name> below: tools/repo_hygiene's quote-class pin
    # evaluates the LAST assignment of each of those names in this file, which must stay the pattern itself, not a copy out of the set)
    # the per-call state of the two E1 grammars (the cursor and the memo are mutated while one prompt is read); built when an E1 marker needs it
    $tailState = $null
    $headState = $null
    $findings = New-Object System.Collections.Generic.List[string]
    # A "sentence" is a line, cut again at '. ' so one bullet carrying several instructions is judged piece by piece. A semicolon is NOT a
    # sentence boundary since r6: it is a hard clause cut (no inheritance, per-group playback test) that the defeater scan reads across.
    # r8: every sentence knows the sentences that FOLLOW it in the same instruction block, because the sentence-terminal E1 reads them:
    # "Run playback locally on Bachelor. Then play it here." A block ends ONLY at a heading: a blank line, a line break or the next list
    # item is not a boundary ("...on Bachelor.\n\nThen play it here." is the same instruction with a paragraph break), so a follow-up
    # cannot hide behind formatting.
    $items = New-Object System.Collections.Generic.List[object]
    $blockId = 0
    # r3 (sol r2 C1): every item knows its line, so the compile-step exemption can read the line that continues a bare launch verb.
    $lineNo = 0
    foreach ($line in ($scan -split "\r?\n")) {
        $lineNo++
        if ($line -match '^\s*#{1,6}\s') { $blockId++ }
        foreach ($piece in ($line -split '(?<=[.!?])\s+')) {
            if ($piece.Trim()) { $items.Add([pscustomobject]@{ Text = $piece.Trim(); Block = $blockId; Line = $lineNo; LineText = $line }) }
        }
    }
    # NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1: an item holds an ORPHAN mode flag when one of its mode flags sits in no app launch match of
    # that item (`Add <mode>.`). Such a flag reaches the adjacent items of the same block (rule 4 below and the trigger test).
    $modeRx = Get-LintRegex $modeFlag
    $appLaunchRx = Get-LintRegex $patterns.Direct[0]
    $orphanMode = New-Object 'bool[]' $items.Count
    for ($j = 0; $j -lt $items.Count; $j++) {
        $t = $items[$j].Text
        if (-not $modeRx.IsMatch($t)) { continue }
        $held = @($appLaunchRx.Matches($t))
        foreach ($mf in $modeRx.Matches($t)) {
            $inLaunch = $false
            foreach ($h in $held) { if ($mf.Index -ge $h.Index -and $mf.Index -lt $h.Index + $h.Length) { $inLaunch = $true; break } }
            if (-not $inLaunch) { $orphanMode[$j] = $true; break }
        }
    }
    # r10: no per-item copy of the rest of the block (r9 kept one per item: O(n^2) in time and retained memory on a large heading-free
    # prompt). The sentence-terminal E1 reads later items through their index (Test-VenueTerminalTail, $tailState.NextDirty).
    # A sentence that holds none of the rule triggers (the incident phrase, `locally`, an on-this-host marker, a bare `here`, a direct
    # launch pattern) cannot be refused by any rule below, so it skips the clause analysis: same verdict, linear cost on long prompts.
    for ($itemIndex = 0; $itemIndex -lt $items.Count; $itemIndex++) {
        foreach ($sentence in @($items[$itemIndex].Text)) {
            $s = $sentence.Trim()
            if ($s.Length -lt 8) { continue }
            $block = $items[$itemIndex].Block
            $neighbourMode = ($itemIndex -gt 0 -and $orphanMode[$itemIndex - 1] -and $items[$itemIndex - 1].Block -eq $block) -or
                ($itemIndex + 1 -lt $items.Count -and $orphanMode[$itemIndex + 1] -and $items[$itemIndex + 1].Block -eq $block)
            $triggered = $neighbourMode
            if (-not $triggered) { foreach ($rx in $triggers) { if ($rx.IsMatch($s)) { $triggered = $true; break } } }
            if (-not $triggered) { continue }
            $clauses = @(Get-LintClauses -Sentence $s -Separator $separator -Contrast $contrast -LaunchVerb $launchVerb -StrongNeg $strongNeg -WeakNeg $weakNeg -VenueQualified $venueQualified)
            # Playback test per semicolon group: "Build MLVApp; run the tests on this host" is two instructions, as it was when ';' split sentences.
            $groupFirst = @{}
            $groupLast = @{}
            foreach ($c in $clauses) {
                $gid = [int]$c.Group
                if (-not $groupFirst.ContainsKey($gid) -or $c.Start -lt $groupFirst[$gid]) { $groupFirst[$gid] = [int]$c.Start }
                if (-not $groupLast.ContainsKey($gid) -or $c.End -gt $groupLast[$gid]) { $groupLast[$gid] = [int]$c.End }
            }
            $groupPlayback = @{}
            foreach ($gid in @($groupFirst.Keys)) {
                $gt = $s.Substring($groupFirst[$gid], $groupLast[$gid] - $groupFirst[$gid])
                $groupPlayback[$gid] = ($gt -match $playbackWord) -and ($gt -match $launchVerb)
            }
            $hit = $null
            # (1) the incident phrase: "where a GUI desktop session and the clip exist" and its relatives. A phrase that opens with a quote
            # mark is a QUOTATION of the old wording (an incident report), not an instruction; the clause holding "where" must not be a prohibition.
            $m1 = (Get-LintRegex $patterns.Incident).Match($s)
            if ($m1.Success -and -not (Get-ClauseAt -Clauses $clauses -Index $m1.Index).Strong) { $hit = 'where-a-gui-session-exists' }
            # (2) "locally" attached to a playback / smoke / MLVApp / arm instruction. FAIL CLOSED: its own clause must be a prohibition, or
            # match E1 (locally + routing preposition + venue word) or E2 (the marker opens a contrast complement). A venue word elsewhere
            # in the clause ("locally since Bachelor is busy") exempts nothing.
            if (-not $hit) {
                foreach ($m in (Get-LintRegex $localMarker).Matches($s)) {
                    $c = Get-ClauseAt -Clauses $clauses -Index $m.Index
                    if (-not $groupPlayback[[int]$c.Group]) { continue }
                    # A prohibition exempts the marker only when it GOVERNS it: inherited from an earlier clause, or its own negation word sits
                    # before the marker. A negation that comes AFTER the marker in the same clause ("..., don't wait, then run it here") is
                    # a qualifier of something else and hides nothing (r8; it used to exempt the whole clause).
                    # r8c (adversary pass 19 A3 sibling): the prohibition must GOVERN `locally` ("a clip that never drops frames locally" does not).
                    if ($c.Strong -and (Test-NegGoverns -Sentence $s -Clause $c -Index $m.Index -StrongOnly)) { continue }
                    if ((Test-ContrastLead -Sentence $s -Clause $c -Index $m.Index) -and
                        -not (Test-LocalHostInScope -Sentence $s -Clauses $clauses -Clause $c -HostPatterns $hostDefeaters)) { continue }
                    # C1: `locally` is the adverb of a compile step and nothing else in the sentence launches except a venue-chain drive
                    # r3: a bare launch verb ending the line reads its object on the NEXT line (adjacent, same block; none -> $null)
                    $nextLine = $null
                    if ($itemIndex + 1 -lt $items.Count -and $items[$itemIndex + 1].Line -eq $items[$itemIndex].Line + 1 -and $items[$itemIndex + 1].Block -eq $block) { $nextLine = $items[$itemIndex + 1].LineText.Trim() }
                    if (Test-CompileStepLocally -Sentence $s -Clauses $clauses -Clause $c -Index $m.Index -CompilePiece $patterns.CompilePiece -DriveTail $patterns.DriveTail -DriveBare $patterns.DriveBare -DriveNext $patterns.DriveNext -NextDefeaters $triggers -NextLine $nextLine -LaunchObject $patterns.LaunchObject -HostPatterns $hostDefeaters) { continue }
                    # E1 is strictly terminal (r10): the rest of the sentence and of the block must be in the closed, verbless allow-grammar
                    # (Test-VenueTerminalTail). r12: the HEAD is read the same way -- everything of this sentence before `locally` (every
                    # earlier clause, every earlier ';' group, the marker clause's own prefix) must be in the closed head grammar, and so
                    # must every earlier item of the block. The head grammar has no host list to miss: a word it does not name voids E1.
                    $e1End = Get-VenueRoutedLocallyEnd -Sentence $s -Clause $c -Index $m.Index -VenueLocus $venueLocus -Prepositions $routingLocally
                    if ($e1End -ge 0) {
                        if ($null -eq $headState) {
                            $grammars = Get-LintPatternSet -WithGrammars
                            $tailState = @{ Grammar = $grammars.TailGrammar; NextDirty = $null }
                            $headState = @{ HeadGrammar = $grammars.HeadGrammar; ItemGrammar = $grammars.ItemGrammar; Cursor = 0; Block = -1; Flag = $false }
                        }
                        $headBenign = (Test-HeadGrammar -Head $s.Substring(0, $m.Index) -Grammar $headState.HeadGrammar) -and
                            (-not (Test-EarlierItemDirty -Items $items -Index $itemIndex -State $headState))
                        if ($headBenign -and (Test-VenueTerminalTail -Remainder $s.Substring($e1End) -Items $items -Index $itemIndex -State $tailState)) { continue }
                    }
                    $hit = 'run-playback-locally'; break
                }
            }
            # (3) "on this host / the hub (VM)" attached to a playback launch; a negation or a venue word in that clause exempts it (master's
            # exemption, clause-scoped), as does E2
            if (-not $hit) {
                foreach ($m in (Get-LintRegex $hostMarker).Matches($s)) {
                    $c = Get-ClauseAt -Clauses $clauses -Index $m.Index
                    if (-not $groupPlayback[[int]$c.Group]) { continue }
                    # r6: up to four words may stand before a hub name, so a connector may cut the marker ("on the one and only <name>",
                    # "on Bachelor, not <name>"). The NAME's clause then decides: it is a prohibition, or a contrast complement that
                    # opens with the name (a determiner may stand before it). A venue route still reads the marker's own clause.
                    $named = $m.Groups['hubname']
                    if ($named.Success) {
                        $n = Get-ClauseAt -Clauses $clauses -Index $named.Index
                        if (-not [object]::ReferenceEquals($n, $c)) {
                            $lead = $s.Substring($n.Start, [Math]::Max(0, $named.Index - $n.Start))
                            # r7 (adversary pass 17 A1 on 9d4aa740): a negation in the name's clause exempts only when it GOVERNS the name:
                            # inherited from an earlier clause and governing the marker (r8, below), or the last
                            # negation word before the name is followed by at most a locus preposition and a determiner ("not my <name>",
                            # "never on the <name>"). "on idle and never busy <name>" negates an adjective, not the name, and is refused.
                            # A prohibition that governs the MARKER (inherited, or its word before the marker, as rule 2 reads it) exempts too.
                            # r8 (adversary pass 18 A1 on a6340c10): "inherited" is the clause split's recorded fact (NegFrom), never "no
                            # negation word in the lead" -- "on Bachelor and <name> with no overlay" negates the overlay. An inherited negation
                            # exempts only when it governs the MARKER: a prohibition before it (cNegGoverns below), or a negation word
                            # standing right before it ("not on Bachelor and <name>"). "with no overlay on Bachelor and <name>" governs nothing.
                            $nNegGoverns = $false
                            if ($n.Strong -or $n.Weak) {
                                $nNegs = @((Get-LintRegex $strongNeg).Matches($lead)) + @((Get-LintRegex $weakNeg).Matches($lead))
                                if ($nNegs.Count -eq 0) {
                                    if ($null -ne $n.NegFrom) {
                                        $mLead = $s.Substring($c.Start, [Math]::Max(0, $m.Index - $c.Start))
                                        $mNegs = @((Get-LintRegex $strongNeg).Matches($mLead)) + @((Get-LintRegex $weakNeg).Matches($mLead))
                                        if ($mNegs.Count -gt 0) {
                                            $mLastEnd = ($mNegs | ForEach-Object { $_.Index + $_.Length } | Measure-Object -Maximum).Maximum
                                            $nNegGoverns = $mLead.Substring([int]$mLastEnd) -match '^\W*$'
                                        }
                                    }
                                }
                                else {
                                    $nLastEnd = ($nNegs | ForEach-Object { $_.Index + $_.Length } | Measure-Object -Maximum).Maximum
                                    $nNegGoverns = $lead.Substring([int]$nLastEnd) -match '^\W*(?:(?:on|at|in|using)\W+)?(?:(?:the|this|my|our|your)\W+)?$'
                                }
                            }
                            # r8c (adversary pass 19 A3): a prohibition in the marker's clause exempts only when it GOVERNS the marker;
                            # "with a clip that never drops frames on both Bachelor and <name>" negates the frame drops.
                            $cNegGoverns = $c.Strong -and (Test-NegGoverns -Sentence $s -Clause $c -Index $m.Index -StrongOnly)
                            if (-not ($nNegGoverns -or $cNegGoverns -or ($n.Contrast -and $lead -match '^\W*(?:(?:the|this|my|our|your)\W+)?$') -or
                                    (Test-VenueExempts -Sentence $s -Clauses $clauses -Clause $c -HostPatterns $hostDefeaters))) { $hit = 'run-playback-on-this-host'; break }
                            continue
                        }
                    }
                    # r8c (adversary pass 19 A1): the clause's negation exempts only when it governs the marker ("at <name> with no overlay")
                    # r9 (pass 20 A1): a hub NAME is read fail closed -- only the closed governing shapes of Test-NegGoverns exempt it, never
                    # the clause-wide reading the noun branch keeps ("at <name> with absolutely no overlay" is refused)
                    if (-not ((Test-NegGoverns -Sentence $s -Clause $c -Index $m.Index -QualifierOnly:(-not $named.Success)) -or (Test-VenueExempts -Sentence $s -Clauses $clauses -Clause $c -HostPatterns $hostDefeaters) -or (Test-ContrastLead -Sentence $s -Clause $c -Index $m.Index))) { $hit = 'run-playback-on-this-host'; break }
                }
            }
            # (3b) a bare "here" is weak evidence, so the launch verb and the playback word must sit in the same clause as the word
            if (-not $hit) {
                foreach ($m in (Get-LintRegex $hereMarker).Matches($s)) {
                    $c = Get-ClauseAt -Clauses $clauses -Index $m.Index
                    if ($c.HasVerb -and ($c.Text -match $playbackWord) -and -not ((Test-NegGoverns -Sentence $s -Clause $c -Index $m.Index -QualifierOnly) -or (Test-VenueExempts -Sentence $s -Clauses $clauses -Clause $c -HostPatterns $hostDefeaters) -or (Test-ContrastLead -Sentence $s -Clause $c -Index $m.Index))) { $hit = 'run-playback-here'; break }
                }
            }
            # (4) a direct command line: the app with a playback mode, or a tracked launcher called with a parameter.
            # r14 (NA2-RULE4-PER-LAUNCHER-SCOPE-1): EVERY launcher occurrence is scored on its own. [regex]::Match returned only the first
            # occurrence of each pattern, so a venue-routed first launcher ended the scan and exempted an unrouted second one after a
            # semicolon / "then" / "and". One launcher is often matched by two patterns (pwsh -File <script>, <script> -Param): spans that
            # overlap are ONE occurrence.
            if (-not $hit) {
                $launchSpans = New-Object System.Collections.Generic.List[object]
                for ($pi = 0; $pi -lt $patterns.Direct.Count; $pi++) {
                    foreach ($m4 in (Get-LintRegex $patterns.Direct[$pi]).Matches($s)) {
                        # NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1 (refuse-only): an app or script token closed by a backtick right after it is a
                        # launch only since amend (a). Such a span does not count as the sentence's direct launch below, so the r10 reading the
                        # sentence had without it (ClipMention and AppBare next to a mode flag) still runs: `Build `<app>`; then run `<app>` <clip>
                        # <mode> on Bachelor.` stays refused.
                        $tokenEnd = if ($pi -eq 0) { $m4.Value.IndexOf('.exe', [StringComparison]::OrdinalIgnoreCase) + 4 } elseif ($pi -eq 2) { $m4.Value.LastIndexOf('.ps1', [StringComparison]::OrdinalIgnoreCase) + 4 } else { -1 }
                        $spanOnly = $tokenEnd -ge 4 -and $tokenEnd -lt $m4.Value.Length -and $m4.Value[$tokenEnd] -eq [char]96
                        $launchSpans.Add([pscustomobject]@{ Start = [int]$m4.Index; End = [int]($m4.Index + $m4.Length); App = ($pi -eq 0); CodeSpanOnly = $spanOnly; Pi = $pi; Value = [string]$m4.Value })
                    }
                }
                # r4b: an app launch with a clip argument is one launcher of its own (an app span: it never merges)
                # r10 (B6): scored in a sentence that holds a direct launch OR a playback mode flag anywhere (a `;` may cut the two apart)
                # (an orphan mode flag of an adjacent sentence counts as one of this sentence: `Run <app> <clip>. Add <mode>.`)
                $hasModeFlag = $modeRx.IsMatch($s) -or $neighbourMode
                $hasDirectLaunch = @($launchSpans | Where-Object { -not $_.CodeSpanOnly }).Count -gt 0
                if ($hasDirectLaunch) {
                    foreach ($m4 in (Get-LintRegex $patterns.ClipLaunch).Matches($s)) { $launchSpans.Add([pscustomobject]@{ Start = [int]$m4.Index; End = [int]($m4.Index + $m4.Length); App = $true }) }
                }
                elseif ($hasModeFlag) {
                    # no direct launch: the mode flag was cut off by the `;` or sits out of the app's reach. An app token with no argument is a
                    # mention, not a launch, unless NOTHING else in the sentence is. With a direct launch present, `Build <app>; then run <app>
                    # <mode> on Bachelor.` stays a pass.
                    foreach ($m4 in (Get-LintRegex $patterns.ClipMention).Matches($s)) { $launchSpans.Add([pscustomobject]@{ Start = [int]$m4.Index; End = [int]($m4.Index + $m4.Length); App = $true }) }
                    foreach ($m4 in (Get-LintRegex $patterns.AppBare).Matches($s)) { $launchSpans.Add([pscustomobject]@{ Start = [int]$m4.Index; End = [int]($m4.Index + $m4.Length); App = $true }) }
                    if ($neighbourMode) {
                        foreach ($m4 in (Get-LintRegex $patterns.AppEnd).Matches($s)) { $launchSpans.Add([pscustomobject]@{ Start = [int]$m4.Index; End = [int]($m4.Index + $m4.Length); App = $true }) }
                    }
                }
                $occurrences = New-Object System.Collections.Generic.List[object]
                foreach ($sp in @($launchSpans | Sort-Object -Property @{ Expression = 'Start'; Descending = $false }, @{ Expression = 'End'; Descending = $true })) {
                    $last = if ($occurrences.Count -gt 0) { $occurrences[$occurrences.Count - 1] } else { $null }
                    $spClause = Get-ClauseAt -Clauses $clauses -Index $sp.Start
                    # r2: spans that START in different clauses are different launchers, however they overlap; only same-clause spans merge.
                    # r4: and only the two spans of ONE pwsh call merge (pwsh -File <script>, <script> -Param); an app span is one launcher per
                    # match and never absorbs, or is absorbed by, another span (its gap no longer stops at a pwsh token).
                    if ($last -and -not $last.App -and -not $sp.App -and $sp.Start -lt $last.End -and [object]::ReferenceEquals($last.Clause, $spClause)) { $last.Merged = $true; if ($sp.End -gt $last.End) { $last.End = $sp.End } }
                    else { $occurrences.Add([pscustomobject]@{ Start = $sp.Start; End = $sp.End; Clause = $spClause; App = $sp.App; Pi = $sp.Pi; Value = $sp.Value; Merged = $false }) }
                }
                # r4 (Dot advisory 68040a98): the occurrences are sorted by start and a clause is a contiguous range, so the launchers of one
                # clause are one contiguous run; each run is read once (r3 rescanned every occurrence for its clause mates: quadratic).
                $i = 0
                while (-not $hit -and $i -lt $occurrences.Count) {
                    $c = $occurrences[$i].Clause
                    $j = $i
                    while ($j + 1 -lt $occurrences.Count -and [object]::ReferenceEquals($occurrences[$j + 1].Clause, $c)) { $j++ }
                    for ($k = $i; $k -le $j; $k++) {
                        $occ = $occurrences[$k]
                        if ($j -eq $i) { $routed = $true }
                        else {
                            # Two launchers in ONE clause ("... -Backend cpu on Bachelor, ... -Backend cuda"): a venue locus routes only the launcher
                            # whose own stretch of the clause holds it (the first launcher's stretch also holds the clause lead-in).
                            $segStart = if ($k -eq $i) { [int]$c.Start } else { [int]$occ.Start }
                            $segEnd = if ($k -lt $j) { [int]$occurrences[$k + 1].Start } else { [int]$c.End }
                            # Never wider than the clause test: Test-VenueExempts below must hold for the clause AND this launcher's own stretch must be routed.
                            $routed = [bool]($segEnd -gt $segStart -and $s.Substring($segStart, $segEnd - $segStart) -match $venueQualified)
                        }
                        $exempt = (Test-NegGoverns -Sentence $s -Clause $c -Index $occ.Start -QualifierOnly) -or
                            ($routed -and (Test-VenueExempts -Sentence $s -Clauses $clauses -Clause $c -HostPatterns $hostDefeatersLaunch)) -or
                            (Test-ContrastLead -Sentence $s -Clause $c -Index $occ.Start) -or
                            # C2: the bare `<launcher> -Param` form inside a parenthetical that a read-only verb introduces is a mention
                            (($occ.Pi -eq 2) -and -not $occ.Merged -and (Test-ReadOnlyLauncherMention -Sentence $s -Clauses $clauses -Clause $c -SpanStart $occ.Start -SpanValue $occ.Value -MentionPre $patterns.MentionPre -Relative $patterns.MentionRelative -MentionPost $patterns.MentionPost -MentionDefeaters $patterns.MentionDefeaters))
                        if (-not $exempt) { $hit = 'direct-playback-launch'; break }
                    }
                    $i = $j + 1
                }
            }
            if ($hit) {
                $shown = if ($s.Length -gt 220) { $s.Substring(0, 220) + '...' } else { $s }
                $findings.Add("${hit}: $shown")
            }
        }
    }
    return $findings.ToArray()
}
