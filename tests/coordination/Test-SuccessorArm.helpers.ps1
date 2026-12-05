# Test-SuccessorArm.r3.ps1 (copy of Test-SuccessorArm.r2.ps1, everything above the r3 block unchanged) + r3 cases C8-C11 (sol key r2 blocker 2). RED = r2 post libs, GREEN = r3 post libs.
# Test-SuccessorArm.r2.ps1 - LANE-END-SUCCESSOR-WITHIN-ONE-BEAT-1 r2 tests: the r1 v2 suite unchanged + r2 cases C3-C7 (sol key r1 blocker 1). RED = r1 post libs, GREEN = r2 post libs. (r1 header: v2; v1 Test-SuccessorArm.ps1 is superseded, see hook-denies.md item 2).
# Runs the REAL Invoke-Reconcile of a COPY of stuck-reconciler-lib.ps1 (and its libs) over scratch worlds (synthetic run dirs, actions file, queue, ledger) with fake seams for
# processes, PRs, git, card-owner-check, Add-PendingAction (both the successor-arm seam and the restart-continuation seam) and the ledger append. Nothing live is read or written,
# no dispatcher runs, no gh call is made.
#   -LibDir <dir holding the lib copies>: RED = a dir with the PRE-change stuck-reconciler-lib.ps1 (no successor-arm stage), GREEN = the post-change copy + successor-arm-lib.ps1.
#   -GuardScript <copy of dispatch-fix-round.ps1>: its FOREIGN-RUNDIR functions are extracted by AST (never executed) and every generated prompt is checked against them.
#   -AddScriptDir <dir with COPIES of Add-PendingAction.ps1, hub-autopilot.ps1 and their libs>: case E drives the default add path through them over a scratch data dir.
# Cases: A successor (a) | B restart (b, the dead round's own owner signals discounted) | B2 foreign owner signal | B3 running receipt + dead pids + unpushed commits: restart-continuation
#        (the existing owner) arms, successor-arm skips | B4 same with nothing unpushed: restart-continuation refuses, successor-arm arms | C keys (c) | C2 key dir exists |
#        M mechanical-keys decided | I / I2 idempotency (two beats arm one; also with the state wiped) | O OWNED skip | P pending-action skip | K second-death park (+ no second line) |
#        N non-product ignored | L never-launched dir is not dead | T DONE patch (non-PR) ignored | R Report mode | E end-to-end default add path through COPIES
# Exit code = number of failures. Writes its transcript to -OutFile (a NEW file, never overwritten). ASCII only.
param([Parameter(Mandatory)][string]$LibDir, [Parameter(Mandatory)][string]$WorkRoot, [Parameter(Mandatory)][string]$OutFile, [string]$GuardScript = '', [string]$AddScriptDir = '')
$ErrorActionPreference = 'Stop'
$script:Fails = 0; $script:Out = [System.Collections.Generic.List[string]]::new()
function Say([string]$m) { $script:Out.Add($m); Write-Host $m }
function Check([bool]$ok, [string]$what) { if ($ok) { Say "  ok   $what" } else { $script:Fails++; Say "  FAIL $what" } }
if (Test-Path -LiteralPath $OutFile) { throw "OutFile exists (never overwritten): $OutFile" }
$tmp = Join-Path $WorkRoot ('sa2-' + [IO.Path]::GetFileName($LibDir) + '-' + [guid]::NewGuid().ToString('N').Substring(0, 6))
New-Item -ItemType Directory -Path $tmp | Out-Null
. (Join-Path $LibDir 'stuck-reconciler-lib.ps1')
$hasStage = [bool](Get-Command Invoke-SuccessorArms -ErrorAction SilentlyContinue)
Say "LIB $LibDir successor-arm stage loaded=$hasStage"

# --- FOREIGN-RUNDIR guard of the fix-round dispatcher (functions only, by AST; the script is never run) ---
$guardOk = $false
if ($GuardScript) {
    $ast = [System.Management.Automation.Language.Parser]::ParseFile($GuardScript, [ref]$null, [ref]$null)
    foreach ($fn in @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -in 'Get-ForeignRunDirLeaves', 'Find-ForeignRunDirWrite' }, $true))) { . ([scriptblock]::Create($fn.Extent.Text)) }
    $guardOk = [bool](Get-Command Find-ForeignRunDirWrite -ErrorAction SilentlyContinue)
}

$script:wn = 0
function Utc([double]$minAgo) { [DateTime]::UtcNow.AddMinutes(-$minAgo).ToString('yyyy-MM-ddTHH:mm:ssZ') }
function Stamp([double]$minAgo) { [DateTime]::UtcNow.AddMinutes(-$minAgo).ToString('yyyyMMddTHHmm') + 'Z' }
function Sha([string]$seed) { ([BitConverter]::ToString([Security.Cryptography.SHA1]::HashData([Text.Encoding]::ASCII.GetBytes($seed))) -replace '-', '').ToLowerInvariant() }
function Add-FixtureRow($C, $row) {
    $list = @(); if (Test-Path -LiteralPath $C.Actions) { $raw = Get-Content -LiteralPath $C.Actions -Raw; if ($raw.Trim()) { $list = @($raw | ConvertFrom-Json -DateKind String) } }
    ConvertTo-Json -InputObject @($list + $row) -Depth 6 | Set-Content -LiteralPath $C.Actions -Encoding utf8NoBOM
}
function New-World([string]$Mode = 'Act') {
    $script:wn++; $w = Join-Path $tmp "w$($script:wn)"
    $hub = Join-Path $w 'hub'; $fr = Join-Path $w 'fleet-runs'
    New-Item -ItemType Directory -Path $hub, $fr -Force | Out-Null
    Set-Content -LiteralPath (Join-Path $w 'ledger.md') -Value '# fixture ledger' -Encoding utf8NoBOM
    $ctx = New-ReconcileContext -Dir $hub -FleetRuns $fr -Ledger (Join-Path $w 'ledger.md') -Mode $Mode -UsageLevel 'ok' -Cap 8
    $ctx.W = $w
    $ctx.Prs = [System.Collections.Generic.List[object]]::new()
    $ctx.ProcList = [System.Collections.Generic.List[object]]::new()
    $ctx.GitFacts = @{}; $ctx.OwnerOut = @{}; $ctx.AddCalls = [System.Collections.Generic.List[object]]::new(); $ctx.ContAddCalls = [System.Collections.Generic.List[object]]::new(); $ctx.LedgerCalls = [System.Collections.Generic.List[string]]::new()
    $ctx.Processes = { param($t) @($ctx.ProcList) }.GetNewClosure()
    $ctx.Tasks = { @() }; $ctx.PinRows = { param($t, $p) @() }
    $ctx.OpenPrs = { param($t, $l) , @($ctx.Prs) }.GetNewClosure()
    $ctx.MergedPrs = { , @([pscustomobject]@{ number = 1; mergedAt = ([DateTime]::UtcNow.AddDays(-1).ToString('yyyy-MM-ddT12:00:00Z')) }) }
    $ctx.MergedBranches = { , @() }; $ctx.PrBodyList = { param($t) , @() }
    $ctx.RunArm = { param($p) 0 }; $ctx.StopTask = { param($n) }
    $ctx.DeepAlert = Join-Path $w 'deep-alert.json'
    $ctx.Git = {
        param([string]$WorkDir, [string[]]$GitArgs, $TimeoutSec)
        $g = $ctx.GitFacts[$WorkDir]
        if (-not $g) { return [pscustomobject]@{ Rc = 128; Out = '' } }
        $a = $GitArgs -join ' '
        if ($a -eq 'rev-parse HEAD') { return [pscustomobject]@{ Rc = 0; Out = $g.Head } }
        if ($a -like 'status*') { return [pscustomobject]@{ Rc = 0; Out = [string]$g.Dirty } }
        if ($a -like 'merge-base --is-ancestor*') { return [pscustomobject]@{ Rc = [int]$g.Anc; Out = '' } }
        if ($a -like 'rev-list --count*') { return [pscustomobject]@{ Rc = 0; Out = [string]$g.Count } }
        if ($a -like 'symbolic-ref*') { return [pscustomobject]@{ Rc = 0; Out = [string]$g.Branch } }
        if ($a -like 'log *') { return [pscustomobject]@{ Rc = 0; Out = $(if ([string]$g.Count -ne '0') { "$($g.Head.Substring(0, 8)) fixture commit" } else { '' }) } }
        [pscustomobject]@{ Rc = 1; Out = '' }
    }.GetNewClosure()
    $ctx.SuccessorOwnerCheck = { param($C, $Card, $Round, $T) if ($ctx.OwnerOut.ContainsKey($Card)) { $ctx.OwnerOut[$Card] } else { [pscustomobject]@{ Code = 0; Text = "FREE $Card (fixture)" } } }.GetNewClosure()
    $ctx.SuccessorAddAction = {
        param($C, $Id, $Run, $ArgsFile, $OutFile, $Slot, $NotBefore, $Trigger, $T)
        $ra = [IO.File]::ReadAllText($ArgsFile)
        $ctx.AddCalls.Add([pscustomobject]@{ Id = $Id; Run = $Run; RunArgs = $ra; Slot = $Slot; NotBefore = $NotBefore; Trigger = $Trigger })
        Add-FixtureRow $C ([pscustomobject]@{ id = $Id; whenPrMerged = 0; whenLaneDone = ''; run = $Run; runArgs = $ra; status = 'pending'; added = [DateTime]::UtcNow.ToString('u'); fired = $null; pid = $null; out = $null; attempts = 0; capacityRearms = 0; whenSlotFree = [bool]$Slot; notBeforeUtc = $NotBefore; note = "trigger=$Trigger" })
        0
    }.GetNewClosure()
    # restart-continuation's own arming seam (never the default child pwsh): it appends the row it would add
    $ctx.AddAction = {
        param($C, [string]$Id, [string]$WhenLaneDone, [string]$Run, [string]$ArgsFile, [string]$OutFile, $TimeoutSec = 25)
        $ra = [IO.File]::ReadAllText($ArgsFile)
        $ctx.ContAddCalls.Add([pscustomobject]@{ Id = $Id; RunArgs = $ra })
        Add-FixtureRow $C ([pscustomobject]@{ id = $Id; whenPrMerged = 0; whenLaneDone = $WhenLaneDone; run = $Run; runArgs = $ra; status = 'pending'; added = [DateTime]::UtcNow.ToString('u'); fired = $null; pid = $null; out = $null; attempts = 0; capacityRearms = 0; note = 'restart-continuation fixture' })
        0
    }.GetNewClosure()
    $ctx.SuccessorLedgerAppend = { param($C, $Text) $ctx.LedgerCalls.Add($Text); Add-Content -LiteralPath $C.Ledger -Value "- [tool stamp $([DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ'))] $Text" -Encoding utf8NoBOM; [pscustomobject]@{ Rc = 0; Out = 'ok' } }.GetNewClosure()
    $ctx.SuccessorMechKeysScript = Join-Path $w 'stub\mechanical-keys.ps1'
    Write-Queue $ctx @()
    Write-Actions $ctx @()
    $ctx
}
function Write-Queue($ctx, $rows) {
    $o = [ordered]@{ schema = 'mlv-app/card-queue/v1'; generated_utc = (Utc 1); ledger = 'x'; unclassified = @(); aliases = [ordered]@{}; rows = @($rows) }
    ConvertTo-Json -InputObject $o -Depth 8 | Set-Content -LiteralPath $ctx.Queue -Encoding utf8NoBOM
}
function QRow([string]$card, [string]$kind = 'product', [string]$state = 'pr-open') { [ordered]@{ card = $card; kind = $kind; priority = 2; state = $state; source_ledger_stamp = (Utc 600); source_ledger_line = 1; order_chain = $null; notes = ''; evidence = ''; manual = $false } }
function Write-Actions($ctx, $rows) { ConvertTo-Json -InputObject @($rows) -Depth 6 | Set-Content -LiteralPath $ctx.Actions -Encoding utf8NoBOM }
function Read-Acts($ctx) { $raw = Get-Content -LiteralPath $ctx.Actions -Raw; if (-not $raw.Trim()) { return @() }; @($raw | ConvertFrom-Json -DateKind String) }
function New-RunDir($ctx, [string]$leaf, [hashtable]$Files, [double]$ageMin) {
    $d = Join-Path $ctx.FleetRuns $leaf; New-Item -ItemType Directory -Path $d -Force | Out-Null
    foreach ($k in $Files.Keys) { Set-Content -LiteralPath (Join-Path $d $k) -Value $Files[$k] -Encoding utf8NoBOM }
    $t = [DateTime]::UtcNow.AddMinutes(-$ageMin)
    foreach ($f in Get-ChildItem -LiteralPath $d -File) { $f.LastWriteTimeUtc = $t }
    [IO.Directory]::SetLastWriteTimeUtc($d, $t)
    $d
}
function New-Wt($ctx, [string]$name, [string]$head, [string]$prHead) {
    $wt = Join-Path $ctx.W "wt-$name"; New-Item -ItemType Directory -Path $wt -Force | Out-Null
    $ctx.GitFacts[$wt] = @{ Head = $head; Dirty = ''; Anc = 0; Count = $(if ($head -eq $prHead) { '0' } else { '2' }); Branch = "product/$name" }
    $wt
}
function Add-Pr($ctx, [int]$n, [string]$card, [string]$head) { $ctx.Prs.Add([pscustomobject]@{ number = $n; head = $head; branch = "product/$card"; title = "$card r1"; checks = 'green'; merge = 'CLEAN'; updated = (Utc 30) }) }
function LaunchRow([string]$id, [string]$card, [string]$dir, [string]$wt, [string]$round, [string]$lane = 'opus') {
    [pscustomobject]@{ id = $id; whenPrMerged = 0; whenLaneDone = ''; run = 'C:\fixture\dispatch-fix-round.ps1'; runArgs = "-Card $card -RunDir `"$dir`" -WorkDir `"$wt`" -Round r$round -Lane $lane -TimeoutSec 7200 -NonBuilding -Why `"fixture`""; status = 'done'; added = (Utc 300); fired = (Utc 290); pid = 1; out = $null; attempts = 1; capacityRearms = 0; note = $null }
}
function Beat($ctx) { $ctx.Now = [DateTime]::UtcNow; Invoke-Reconcile -Ctx $ctx }
function LogText($ctx) { $p = Join-Path $ctx.Dir 'successor-arm.log'; if (Test-Path -LiteralPath $p) { Get-Content -LiteralPath $p -Raw } else { '' } }
function Test-PromptGuard([string]$PromptPath, [string]$Card, [string]$RunDir, [string]$What) {
    if (-not $guardOk) { Check $false "$What : FOREIGN-RUNDIR guard functions not extracted"; return }
    $h = Find-ForeignRunDirWrite -Text ([IO.File]::ReadAllText($PromptPath)) -Card $Card -RunDir $RunDir
    Check ($null -eq $h) "$What : prompt passes dispatch-fix-round's FOREIGN-RUNDIR guard$(if ($h) { " (hit line $($h.Line) rule $($h.Rule) foreign $($h.Foreign))" })"
}

# fixture builders for the three branches
function Build-A($ctx, [string]$card = 'TEST-SUCC-CARD-A-1', [int]$pr = 901) {
    $prHead = Sha "$card-pr"; $local = Sha "$card-local"
    Add-Pr $ctx $pr $card $prHead
    $wt = New-Wt $ctx $card $local $prHead
    $leaf = "lane-$card-r1b-$(Stamp 60)"
    $dir = New-RunDir $ctx $leaf @{ 'summary.md' = "PARTIAL ADVERSARY_OPEN A1,A2 successor=$card-r2`nOPEN A1 x`nOPEN A2 y"; 'prompt.md' = '# r1b prompt'; 'opus-001.receipt.json' = '{"state":"complete","complete":true}'; 'dispatch-proof.txt' = "PROVEN $(Utc 55)"; 'audit.md' = 'audit' } 10
    Write-Actions $ctx (@(Read-Acts $ctx) + (LaunchRow "a-$card-r1b" $card $dir $wt '1b'))
    @{ Card = $card; Pr = $pr; PrHead = $prHead; Local = $local; Wt = $wt; Leaf = $leaf; Dir = $dir }
}
function Build-B($ctx, [string]$card = 'TEST-DEAD-CARD-B-1', [int]$pr = 902, [string]$round = '3', [string]$receipt = '{"state":"failed","endedUtc":"2026-12-02T18:00:00Z"}', [switch]$SameHead) {
    $prHead = Sha "$card-pr"; $local = if ($SameHead) { $prHead } else { Sha "$card-local" }
    Add-Pr $ctx $pr $card $prHead
    $wt = New-Wt $ctx $card $local $prHead
    $leaf = "lane-$card-r$round-$(Stamp 90)"
    $files = @{ 'summary.md' = 'PARTIAL in-progress (lane started; this line is replaced at the end)'; 'prompt.md' = '# r3 prompt'; 'dispatch-proof.txt' = "PROVEN $(Utc 88)"; 'red.txt' = 'red' }
    if ($receipt) { $files['sonnet-001.receipt.json'] = $receipt }
    $dir = New-RunDir $ctx $leaf $files 20
    Write-Actions $ctx (@(Read-Acts $ctx) + (LaunchRow "b-$card-r$round" $card $dir $wt $round 'sonnet'))
    @{ Card = $card; Pr = $pr; PrHead = $prHead; Local = $local; Wt = $wt; Leaf = $leaf; Dir = $dir }
}
function Build-C($ctx, [string]$card = 'TEST-KEYS-CARD-C-1', [int]$pr = 903) {
    $head = Sha "$card-head"
    Add-Pr $ctx $pr $card $head
    New-Item -ItemType Directory -Path (Join-Path $ctx.W 'stub') -Force | Out-Null
    Set-Content -LiteralPath $ctx.SuccessorMechKeysScript -Value '# stub (never run by the tests)' -Encoding ascii
    $leaf = "lane-$card-r2-$(Stamp 40)"
    $dir = New-RunDir $ctx $leaf @{ 'summary.md' = "DONE $($head.Substring(0, 8)) PR $pr (fixture)"; 'prompt.md' = '# r2'; 'opus-001.receipt.json' = '{"state":"complete","complete":true}' } 15
    @{ Card = $card; Pr = $pr; Head = $head; Leaf = $leaf; Dir = $dir }
}

# ================= A: (a) successor =================
Say 'CASE A (a) PARTIAL successor=<CARD>-r2 on an open product PR -> one -WhenSlotFree dispatch-fix-round row on the same worktree'
$ctx = New-World; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
$res = Beat $ctx
$acts = @(Read-Acts $ctx | Where-Object { $_.id -like "pr$($a.Pr)-r2-continuation-autopilot-*" })
Check ($acts.Count -eq 1) "A: exactly one successor row armed (got $($acts.Count))"
if ($acts.Count -eq 1) {
    $r = $acts[0]
    Check ($r.id -eq "pr$($a.Pr)-r2-continuation-autopilot-$($a.Local.Substring(0, 8))") "A: id keys card+round+head ($($r.id))"
    Check ([bool]$r.whenSlotFree) 'A: armed -WhenSlotFree (the producer cap still governs)'
    Check ($r.note -eq 'trigger=not-dot') 'A: -Trigger not-dot passed'
    Check ([IO.Path]::GetFileName([string]$r.run) -eq 'dispatch-fix-round.ps1') "A: runs dispatch-fix-round.ps1 ($($r.run))"
    Check ((Get-ActionArg ([string]$r.runArgs) 'WorkDir') -eq $a.Wt -and ([string]$r.runArgs) -match '-Round r2 ' -and ([string]$r.runArgs) -match '-Lane opus' -and ([string]$r.runArgs) -match '-NonBuilding') "A: same worktree, round r2, lane opus, NonBuilding kept"
    $nd = Get-ActionArg ([string]$r.runArgs) 'RunDir'
    Check ([IO.Path]::GetFileName($nd) -like "lane-$($a.Card)-r2-*" -and (Test-Path -LiteralPath (Join-Path $nd 'prompt.md'))) "A: new run dir $([IO.Path]::GetFileName($nd)) holds prompt.md"
    if (Test-Path -LiteralPath (Join-Path $nd 'prompt.md')) {
        $pt = [IO.File]::ReadAllText((Join-Path $nd 'prompt.md'))
        Check ($pt.Contains("Previous round (PREV, read-only): $($a.Dir)") -and $pt.Contains($a.Local) -and $pt.Contains("successor=$($a.Card)-r3")) 'A: prompt names PREV read-only, the local head and the next successor'
        Check (-not ([regex]::IsMatch($pt, '[^\x09\x0A\x0D\x20-\x7E]'))) 'A: prompt is ASCII'
        Test-PromptGuard (Join-Path $nd 'prompt.md') $a.Card $nd 'A'
        $mk = [IO.File]::ReadAllText((Join-Path $nd 'successor-arm.json')) | ConvertFrom-Json
        Check ($mk.state -eq 'armed' -and $mk.kind -eq 'successor') 'A: marker successor-arm.json state=armed kind=successor'
    }
    Check ((LogText $ctx) -match "SUCCESSOR-ARM armed kind=successor card=$($a.Card) leaf=$($a.Leaf) id=$([regex]::Escape($r.id))") 'A: beat log line "armed" names card, leaf and id'
    Check (@($res.rows | Where-Object { $_.class -eq 'successor-arm' -and [string]$_.action -like 'repaired: armed by autopilot*' }).Count -eq 1) 'A: published STUCK row reads "repaired: armed by autopilot"'
}

# ================= B: (b) restart of a dead round =================
Say 'CASE B (b) dead round (start-line summary, receipt failed, no process) -> one restart round r3b; its own owner signals are discounted'
$ctx = New-World; $b = Build-B $ctx; Write-Queue $ctx @((QRow $b.Card))
$ctx.OwnerOut[$b.Card] = [pscustomobject]@{ Code = 10; Text = "  run-dir $($b.Leaf) written 18:00Z`nOWNED $($b.Card) (1 signal(s) within 6 h)" }
$res = Beat $ctx
$acts = @(Read-Acts $ctx | Where-Object { $_.id -like "pr$($b.Pr)-r3b-restart-autopilot-*" })
Check ($acts.Count -eq 1) "B: exactly one restart row armed (got $($acts.Count))"
Check ($ctx.ContAddCalls.Count -eq 0) 'B: restart-continuation did not arm (receipt-terminal is outside its scope)'
if ($acts.Count -eq 1) {
    $r = $acts[0]
    Check ([bool]$r.whenSlotFree -and ([string]$r.runArgs) -match '-Round r3b ' -and ([string]$r.runArgs) -match '-Lane sonnet') 'B: -WhenSlotFree, round r3b, lane sonnet'
    $nd = Get-ActionArg ([string]$r.runArgs) 'RunDir'
    Check ([IO.Path]::GetFileName($nd) -like "lane-$($b.Card)-r3b-*") 'B: new run dir has the next letter suffix'
    if (Test-Path -LiteralPath (Join-Path $nd 'prompt.md')) {
        $pt = [IO.File]::ReadAllText((Join-Path $nd 'prompt.md'))
        Check ($pt.Contains("Original round run dir (OLD, read-only): $($b.Dir)") -and $pt -match 'state=failed') 'B: prompt binds OLD read-only and names the death'
        Test-PromptGuard (Join-Path $nd 'prompt.md') $b.Card $nd 'B'
        $mk = [IO.File]::ReadAllText((Join-Path $nd 'successor-arm.json')) | ConvertFrom-Json
        Check ($mk.kind -eq 'restart') 'B: marker kind=restart (a second death parks)'
    } else { Check $false 'B: prompt.md written' }
}
Say 'CASE B2 (b) with a FOREIGN owner signal -> nothing armed'
$ctx = New-World; $b = Build-B $ctx; Write-Queue $ctx @((QRow $b.Card))
$ctx.OwnerOut[$b.Card] = [pscustomobject]@{ Code = 10; Text = "  run-dir $($b.Leaf) written 18:00Z`n  run-dir lane-$($b.Card)-r4-20261202T1800Z written 18:00Z`nOWNED $($b.Card) (2 signal(s) within 6 h)" }
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like '*-restart-autopilot-*' }).Count -eq 0) 'B2: a signal for another run dir keeps it OWNED: nothing armed'
Say 'CASE B3 (b) running receipt, every pid dead, unpushed commits -> restart-continuation (the existing owner) arms first, successor-arm skips'
$ctx = New-World; $b = Build-B $ctx -receipt '{"state":"running","runnerPid":999999,"runnerCreatedUtc":"2026-12-02T10:00:00Z"}'; Write-Queue $ctx @((QRow $b.Card))
[void](Beat $ctx)
Check ($ctx.ContAddCalls.Count -eq 1) "B3: restart-continuation armed its continuation (calls $($ctx.ContAddCalls.Count))"
Check ($ctx.AddCalls.Count -eq 0) 'B3: successor-arm armed nothing'
if ($hasStage) {
    # the continuation's new run dir (never launched) is now the card's newest round, so successor-arm sees no ended round at all: quiet, no log line, no second row
    # (same beat: the run index predates the continuation's dir, so successor-arm still visits the dead round and finds r3b already written: skipped-successor-exists, nothing armed)
    $b3log = LogText $ctx
    Check ((-not ($b3log -match [regex]::Escape($b.Card))) -or ($b3log -match "SUCCESSOR-ARM skipped-(successor-exists|pending-action) kind=restart card=$([regex]::Escape($b.Card))" -and $b3log -notmatch 'SUCCESSOR-ARM armed')) 'B3: successor-arm only skips (successor exists / pending action) or stays quiet; it never arms a second r3b'
    Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($b.Pr)-r3b-*" }).Count -eq 1) 'B3: exactly one r3b row on the board (the continuation)'
}
Say 'CASE B4 (b) running receipt, every pid dead, NOTHING unpushed -> restart-continuation refuses, successor-arm arms the restart'
$ctx = New-World; $b = Build-B $ctx -SameHead -receipt '{"state":"running","runnerPid":999999,"runnerCreatedUtc":"2026-12-02T10:00:00Z"}'; Write-Queue $ctx @((QRow $b.Card))
[void](Beat $ctx)
Check ($ctx.ContAddCalls.Count -eq 0) 'B4: restart-continuation armed nothing (nothing-unpushed)'
Check (@(Read-Acts $ctx | Where-Object { $_.id -eq "pr$($b.Pr)-r3b-restart-autopilot-$($b.Local.Substring(0, 8))" }).Count -eq 1) 'B4: successor-arm armed the restart row'

# ================= C: (c) keys =================
Say 'CASE C (c) DONE <sha> PR <n> on the PR head, no key dir, no mechanical-keys decision after 10 min -> one mechanical-keys -Standalone row'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
$res = Beat $ctx
$acts = @(Read-Acts $ctx | Where-Object { $_.id -eq "pr$($c.Pr)-keys-$($c.Head.Substring(0, 8))-autopilot" })
Check ($acts.Count -eq 1) "C: exactly one key row armed (got $($acts.Count))"
if ($acts.Count -eq 1) {
    $r = $acts[0]
    Check ([IO.Path]::GetFileName([string]$r.run) -eq 'mechanical-keys.ps1' -and ([string]$r.runArgs).Trim() -eq "-OnlyPr $($c.Pr) -OnlySha $($c.Head) -Standalone") "C: runs mechanical-keys.ps1 -OnlyPr $($c.Pr) -OnlySha <head> -Standalone"
    Check (-not [bool]$r.whenSlotFree -and [string]$r.notBeforeUtc) 'C: immediate row (NotBeforeUtc), not slot-gated'
}
Say 'CASE C2 (c) a key round dir younger than the summary exists -> nothing armed'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
New-Item -ItemType Directory -Path (Join-Path $ctx.FleetRuns "review-pr$($c.Pr)-keys-r2-$(Stamp 5)") -Force | Out-Null
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($c.Pr)-keys-*" }).Count -eq 0) 'C2: key dir exists: nothing armed'

# ================= M: mechanical-keys already decided =================
Say 'CASE M (c) mechanical-keys decided "CI not green" -> skipped (it owns the head)'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
ConvertTo-Json -InputObject @{ decisions = @{ $c.Leaf = "SKIPPED pr=$($c.Pr) card=$($c.Card) r2 sha=$($c.Head.Substring(0,8)) reason=CI not green yet" } } -Depth 4 | Set-Content -LiteralPath (Join-Path $ctx.Dir 'mechanical-keys-state.json') -Encoding utf8NoBOM
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($c.Pr)-keys-*" }).Count -eq 0) 'M: nothing armed'
Check ((LogText $ctx) -match 'skipped-mechkeys-owns') 'M: logged skipped-mechkeys-owns'

# ================= I: idempotency =================
Say 'CASE I idempotency: two beats on the same facts arm ONE row; with the reconciler state wiped between beats, still one'
$ctx = New-World; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
$r1 = Beat $ctx; $r2 = Beat $ctx
Check (@(Read-Acts $ctx | Where-Object { $_.id -like '*-continuation-autopilot-*' }).Count -eq 1) "I: two beats -> one row (got $(@(Read-Acts $ctx | Where-Object { $_.id -like '*-continuation-autopilot-*' }).Count))"
Check ($ctx.AddCalls.Count -eq 1) "I: Add-PendingAction called once (got $($ctx.AddCalls.Count))"
Remove-Item -LiteralPath $ctx.State -Force -ErrorAction SilentlyContinue
$r3 = Beat $ctx
Check (@(Read-Acts $ctx | Where-Object { $_.id -like '*-continuation-autopilot-*' }).Count -eq 1 -and $ctx.AddCalls.Count -eq 1) 'I: state wiped -> still one row (the run dir + action id are durable)'
Check (@([regex]::Matches((LogText $ctx), 'SUCCESSOR-ARM armed')).Count -eq 1) 'I: exactly one "armed" log line'
Say 'CASE I2 idempotency on (c): two beats -> one key row'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
[void](Beat $ctx); [void](Beat $ctx)
Check ($ctx.AddCalls.Count -eq 1 -and @(Read-Acts $ctx | Where-Object { $_.id -like "pr$($c.Pr)-keys-*" }).Count -eq 1) "I2: one key row after two beats (calls $($ctx.AddCalls.Count))"

# ================= O: OWNED skip =================
Say 'CASE O card-owner-check says OWNED -> skipped and logged'
$ctx = New-World; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
$ctx.OwnerOut[$a.Card] = [pscustomobject]@{ Code = 10; Text = "  ledger declare 2026-12-02T19:00:00Z`nOWNED $($a.Card) (1 signal(s) within 6 h)" }
[void](Beat $ctx)
Check ($ctx.AddCalls.Count -eq 0) 'O: nothing armed'
Check ((LogText $ctx) -match "SUCCESSOR-ARM skipped-owned kind=successor card=$($a.Card)") 'O: logged skipped-owned'

# ================= P: pending-action skip =================
Say 'CASE P a pending action already names the card -> skipped and logged'
$ctx = New-World; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
$pend = [pscustomobject]@{ id = 'hub-r2-by-hand'; whenPrMerged = 0; whenLaneDone = ''; run = 'C:\fixture\dispatch-fix-round.ps1'; runArgs = "-Card $($a.Card) -RunDir `"C:\fixture\lane-$($a.Card)-r2-x`" -WorkDir `"$($a.Wt)`" -Round r2"; status = 'pending'; added = (Utc 2); fired = $null; pid = $null; out = $null; attempts = 0; capacityRearms = 0; whenSlotFree = $true; note = $null }
Write-Actions $ctx (@(Read-Acts $ctx) + $pend)
[void](Beat $ctx)
Check ($ctx.AddCalls.Count -eq 0) 'P: nothing armed'
Check ((LogText $ctx) -match 'skipped-pending-action.*hub-r2-by-hand') 'P: logged skipped-pending-action naming the holder'

# ================= K: second death parks =================
Say 'CASE K the autopilot restart r3b dies too -> PARKED ledger line, nothing armed; a second beat writes no second line'
$ctx = New-World; $b = Build-B $ctx -round '3b'; Write-Queue $ctx @((QRow $b.Card))
Set-Content -LiteralPath (Join-Path $b.Dir 'successor-arm.json') -Value (ConvertTo-Json -Compress -InputObject @{ schema = 'mlv-app/successor-arm/v1'; kind = 'restart'; old = (Join-Path $ctx.FleetRuns "lane-$($b.Card)-r3-20261202T1500Z"); state = 'armed' }) -Encoding utf8NoBOM
(Get-Item -LiteralPath (Join-Path $b.Dir 'successor-arm.json')).LastWriteTimeUtc = [DateTime]::UtcNow.AddMinutes(-20)
[void](Beat $ctx); [void](Beat $ctx)
Check ($ctx.AddCalls.Count -eq 0) 'K: nothing armed'
$lg = Get-Content -LiteralPath $ctx.Ledger -Raw
Check (@([regex]::Matches($lg, 'PARKED \(autopilot LANE-END-SUCCESSOR-WITHIN-ONE-BEAT-1\): TEST-DEAD-CARD-B-1 r3: second death')).Count -eq 1) 'K: exactly one PARKED ledger line for the card and base round'
Check ((LogText $ctx) -match 'SUCCESSOR-ARM parked kind=restart') 'K: logged parked'

# ================= N: non-product ignored =================
Say 'CASE N a hub-tooling card with no PR and a successor-naming PARTIAL -> ignored (no row, no log line)'
$ctx = New-World
$card = 'TEST-HUBTOOL-CARD-D-1'
$wt = New-Wt $ctx $card (Sha 'd') (Sha 'd')
$dir = New-RunDir $ctx "lane-$card-r1-$(Stamp 60)" @{ 'summary.md' = "PARTIAL fast-suites-pending successor=$card-r2"; 'prompt.md' = '# p'; 'opus-001.receipt.json' = '{"state":"complete"}' } 10
Write-Actions $ctx @((LaunchRow 'd1' $card $dir $wt '1'))
Write-Queue $ctx @((QRow $card 'hub-tooling' 'running'))
[void](Beat $ctx)
Check ($ctx.AddCalls.Count -eq 0) 'N: nothing armed'
Check (-not ((LogText $ctx) -match $card)) 'N: no beat-log line for the card'

# ================= L: a never-launched successor dir is not dead =================
Say 'CASE L the newest dir is a staged successor (prompt.md only, no proof) 3 h old -> not dead, nothing armed'
$ctx = New-World
$card = 'TEST-STAGED-CARD-E-1'; $prh = Sha 'e-pr'
Add-Pr $ctx 905 $card $prh
$wt = New-Wt $ctx $card $prh $prh
[void](New-RunDir $ctx "lane-$card-r1-$(Stamp 400)" @{ 'summary.md' = "PARTIAL x successor=$card-r2"; 'prompt.md' = '# p' } 300)
[void](New-RunDir $ctx "lane-$card-r2-$(Stamp 200)" @{ 'prompt.md' = '# r2 staged' } 180)
Write-Queue $ctx @((QRow $card))
[void](Beat $ctx)
Check ($ctx.AddCalls.Count -eq 0) 'L: nothing armed for a never-launched dir'

# ================= T: non-PR patch lane =================
Say 'CASE T DONE patch <sha> (a non-PR patch lane) -> never keyed by this stage'
$ctx = New-World
$card = 'TEST-PATCH-CARD-F-1'
[void](New-RunDir $ctx "lane-$card-r1-$(Stamp 60)" @{ 'summary.md' = "DONE patch $((Sha 'f') + (Sha 'g').Substring(0, 24)) files=2"; 'prompt.md' = '# p'; 'opus-001.receipt.json' = '{"state":"complete"}' } 20)
Write-Queue $ctx @((QRow $card 'product' 'running'))
[void](Beat $ctx)
Check ($ctx.AddCalls.Count -eq 0) 'T: nothing armed'

# ================= R: Report mode =================
Say 'CASE R Report mode -> would-arm logged, nothing armed, no run dir written'
$ctx = New-World 'Report'; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
[void](Beat $ctx)
Check ($ctx.AddCalls.Count -eq 0 -and @(Get-ChildItem -LiteralPath $ctx.FleetRuns -Directory -Filter "lane-$($a.Card)-r2-*").Count -eq 0) 'R: nothing armed, no r2 dir'
Check ((LogText $ctx) -match 'SUCCESSOR-ARM would-arm kind=successor') 'R: logged would-arm'

# ================= E: end-to-end default add path through COPIES =================
if ($AddScriptDir) {
    Say 'CASE E (c) through the DEFAULT add path: a COPY of Add-PendingAction.ps1 calling a COPY of hub-autopilot.ps1 -Add over the scratch data dir'
    $ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
    $ctx.Remove('SuccessorAddAction')
    $ctx.SuccessorAddActionScript = Join-Path $AddScriptDir 'Add-PendingAction.ps1'
    [void](Beat $ctx)
    $acts = @(Read-Acts $ctx | Where-Object { $_.id -eq "pr$($c.Pr)-keys-$($c.Head.Substring(0, 8))-autopilot" })
    Check ($acts.Count -eq 1 -and [string]$acts[0].status -eq 'pending' -and ([string]$acts[0].runArgs).Trim() -eq "-OnlyPr $($c.Pr) -OnlySha $($c.Head) -Standalone" -and [string]$acts[0].notBeforeUtc) "E: real Add-PendingAction binding wrote the pending row with notBeforeUtc (rows $($acts.Count))"
    foreach ($o in @(Get-ChildItem -LiteralPath $ctx.Dir -Filter 'successor-arm-*.add.out.txt' -ErrorAction SilentlyContinue)) { Say ('    add output: ' + ((Get-Content -LiteralPath $o.FullName -Raw) -replace '\s+', ' ').Trim()) }
    # static binding check of the switches the (a)/(b) path passes (-WhenSlotFree, -Trigger not-dot): the COPY of Add-PendingAction.ps1 must declare them
    $pa = [System.Management.Automation.Language.Parser]::ParseFile((Join-Path $AddScriptDir 'Add-PendingAction.ps1'), [ref]$null, [ref]$null)
    $pn = @($pa.ParamBlock.Parameters | ForEach-Object { $_.Name.VariablePath.UserPath })
    $trig = @($pa.ParamBlock.Parameters | Where-Object { $_.Name.VariablePath.UserPath -eq 'Trigger' })[0]
    Check (($pn -contains 'WhenSlotFree') -and ($pn -contains 'NotBeforeUtc') -and $trig -and $trig.Extent.Text -match "'not-dot'") 'E: Add-PendingAction.ps1 declares -WhenSlotFree, -NotBeforeUtc and -Trigger with not-dot'
}

# ================= D: the DEFAULT in-process add (no seam, no script) =================
Say 'CASE D (a) through the DEFAULT in-process add (Add-PendingActionLocked on the fixture actions file; a fixture path gets its own mutex) -> the -Add row shape + a bracketed ADD log line'
$ctx = New-World; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
$ctx.Remove('SuccessorAddAction')
New-Item -ItemType Directory -Path (Join-Path $ctx.W 'stub') -Force | Out-Null
$ctx.SuccessorFixRoundScript = Join-Path $ctx.W 'stub\dispatch-fix-round.ps1'
Set-Content -LiteralPath $ctx.SuccessorFixRoundScript -Value '# stub (never run by the tests)' -Encoding ascii
[void](Beat $ctx)
$acts = @(Read-Acts $ctx | Where-Object { $_.id -like "pr$($a.Pr)-r2-continuation-autopilot-*" })
Check ($acts.Count -eq 1 -and [string]$acts[0].status -eq 'pending' -and [bool]$acts[0].whenSlotFree -and [int]$acts[0].attempts -eq 0 -and [string]$acts[0].whenLaneDone -eq '' -and ([string]$acts[0].runArgs) -match '-Round r2 ') "D: one pending -WhenSlotFree row in the hub-autopilot -Add shape (rows $($acts.Count))"
$alog = if (Test-Path -LiteralPath $ctx.Log) { Get-Content -LiteralPath $ctx.Log -Raw } else { '' }
Check ($alog -match "ADD pr$($a.Pr)-r2-continuation-autopilot-\w+ \[prMerged=0 laneDone= slotFree=1\] -> ") 'D: bracketed ADD line in autopilot.log (the form lost-action never re-adds)'
if ($hasStage) { Check (@(Read-Acts $ctx | Where-Object { $_.id -like '*-autopilot-*' }).Count -eq 1) 'D: a second look finds exactly one autopilot row' }

# ================= S: the live budget shape (about 35 s of the 55 s spent before the stage) =================
Say 'CASE S only ~21 s of reconciler budget left when the beat starts (live 19:32Z shape) -> the successor is still armed this beat'
$ctx = New-World; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
$ctx.Remove('SuccessorAddAction')
New-Item -ItemType Directory -Path (Join-Path $ctx.W 'stub') -Force | Out-Null
$ctx.SuccessorFixRoundScript = Join-Path $ctx.W 'stub\dispatch-fix-round.ps1'
Set-Content -LiteralPath $ctx.SuccessorFixRoundScript -Value '# stub (never run by the tests)' -Encoding ascii
# The live shape is ~20 s left WHEN THE STAGE IS REACHED (earlier stages spent ~35 s), not at beat start: a whole beat started with 21 s skips the process list (its open-PR floor
# is 15 s) and therefore, correctly, the stage. So the stage itself is driven here with the deadline 20 s away, exactly as Invoke-Reconcile calls it.
if ($hasStage) {
    $ctx.Now = [DateTime]::UtcNow
    $ctx.DeadlineUtc = [DateTime]::UtcNow.AddSeconds(20)
    $saS = Invoke-SuccessorArms -Ctx $ctx -RunIdx (Get-LaneRunIndex $ctx) -ProcLines @() -OpenPrs ([object[]]@($ctx.Prs)) -Queue (Read-CardQueue $ctx.Queue) -State @{} -Stuck ([System.Collections.Generic.List[object]]::new()) -Procs @() -LedgerLines @()
    Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($a.Pr)-r2-continuation-autopilot-*" }).Count -eq 1 -and [int]$saS.Armed -eq 1) 'S: armed within the ~20 s that is left at the stage'
    Check (-not (@($saS.Lines) -match 'budget spent before')) 'S: no budget-spent line from the stage'
} else { Check $false 'S: the successor-arm stage is not loaded (RED)' }

# ================= r2: (c) a key round counts only when it reviews THIS head (sol key r1 blocker 1) =================
function KeyDirFiles([string]$card, [int]$pr, [string]$sha, [string]$lane = 'sol') { @{ "key-prompt-$lane.md" = "# FORMAL KEY r1 (counts toward the merge bar): $card, PR #$pr, subject $sha. VERIFIER role."; 'reviewed-tree.txt' = "commit=$sha`nreviewed_tree_oid=$(Sha "$sha-tree")" } }
Say 'CASE C3 (sol r1 blocker 1 input) DONE <a> on PR head <a>; a NEWER review dir (keys dir + sol seat dir) reviews head <b> -> keys armed for <a>'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
$bHead = Sha "$($c.Card)-other-head"
[void](New-RunDir $ctx "review-pr$($c.Pr)-keys-r1-$(Stamp 5)" (KeyDirFiles $c.Card $c.Pr $bHead) 5)
[void](New-RunDir $ctx "review-pr$($c.Pr)-sol-r1-$(Stamp 5)" @{ 'sol-001.prompt.txt' = "# FORMAL KEY r1 (counts toward the merge bar): $($c.Card), PR #$($c.Pr), subject $bHead. VERIFIER role."; 'sol-001.receipt.json' = '{"state":"complete"}' } 5)
[void](Beat $ctx)
$acts = @(Read-Acts $ctx | Where-Object { $_.id -eq "pr$($c.Pr)-keys-$($c.Head.Substring(0, 8))-autopilot" })
Check ($acts.Count -eq 1 -and ([string]$acts[0].runArgs).Trim() -eq "-OnlyPr $($c.Pr) -OnlySha $($c.Head) -Standalone") "C3: a review dir for another head does not suppress: one key row for head <a> (got $($acts.Count))"
Check (-not ((LogText $ctx) -match 'skipped-key-dir-exists')) 'C3: no skipped-key-dir-exists line'

Say 'CASE C3b DONE <a>; a review dir for head <b> whose name carries a MALFORMED stamp (20261399T9999Z) -> keys armed for <a>, the stage does not throw'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
[void](New-RunDir $ctx "review-pr$($c.Pr)-keys-r1-20261399T9999Z" (KeyDirFiles $c.Card $c.Pr (Sha 'malformed-other')) 5)
$res = Beat $ctx
Check (@(Read-Acts $ctx | Where-Object { $_.id -eq "pr$($c.Pr)-keys-$($c.Head.Substring(0, 8))-autopilot" }).Count -eq 1) 'C3b: one key row for head <a>'
Check (-not (@($res.rows | Where-Object { [string]$_.action -match 'owed:.*successor-arm' -or [string]$_.detail -match 'successor-arm.*(threw|error)' }).Count)) 'C3b: no stage-failure owed row'

Say 'CASE C4 DONE <a>; a review dir that reviews head <a> but is OLDER than the DONE summary (summary re-touched after keys were dispatched) -> nothing armed'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
[void](New-RunDir $ctx "review-pr$($c.Pr)-keys-r2-$(Stamp 120)" (KeyDirFiles $c.Card $c.Pr $c.Head) 120)
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($c.Pr)-keys-*" }).Count -eq 0) 'C4: the head already has a key round: nothing armed'
Check ((LogText $ctx) -match "skipped-key-dir-exists kind=keys card=$($c.Card).*reviews this head $($c.Head.Substring(0, 8))") 'C4: logged skipped-key-dir-exists naming this head'

Say 'CASE C5 DONE <a>; a key3 seat dir OLDER than the summary whose prompt line 1 has no sha but names "subject <a>" further down -> nothing armed'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
[void](New-RunDir $ctx "review-pr$($c.Pr)-opus-key3-r2-$(Stamp 60)" @{ 'opus-001.prompt.txt' = "KEY3 BRIEF (fixture). You are the THIRD key.`n`n# FORMAL KEY r2: $($c.Card), PR #$($c.Pr), subject $($c.Head). VERIFIER role." } 60)
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($c.Pr)-keys-*" }).Count -eq 0) 'C5: the key3 brief reviews this head: nothing armed'

Say 'CASE C6 (guard, not RED) a subject-less review dir YOUNGER than the summary (mechanical-keys still building it) -> nothing armed this beat'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
[void](New-RunDir $ctx "review-pr$($c.Pr)-keys-r2-$(Stamp 3)" @{ 'mechkeys-inflight.txt' = "utc=$(Utc 3) pid=4242" } 3)
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($c.Pr)-keys-*" }).Count -eq 0) 'C6: unknown subject, younger than the summary: nothing armed'
Say 'CASE C7 (guard, not RED) a subject-less review dir OLDER than the summary -> keys armed'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
[void](New-RunDir $ctx "review-pr$($c.Pr)-keys-r1-$(Stamp 300)" @{ 'note.txt' = 'no subject' } 300)
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -eq "pr$($c.Pr)-keys-$($c.Head.Substring(0, 8))-autopilot" }).Count -eq 1) 'C7: an old subject-less dir does not suppress: one key row'

# ================= r3: an abandoned subject-less review dir stops suppressing (sol key r2 blocker 2) =================
function Set-SummaryAge($c, [double]$minAgo) { (Get-Item -LiteralPath (Join-Path $c.Dir 'summary.md')).LastWriteTimeUtc = [DateTime]::UtcNow.AddMinutes(-$minAgo) }
function Marker([double]$minAgo, [int]$ownerPid) { "utc=$(Utc $minAgo)`npid=$ownerPid" }
function OwnerProc([int]$ownerPid, [double]$startedMinAgo) { [pscustomobject]@{ ProcessId = $ownerPid; CommandLine = 'pwsh.exe -NoProfile -File C:\fixture\queue-drain.ps1'; CreationDate = [DateTime]::Now.AddMinutes(-$startedMinAgo) } }
$keyId = { param($c) "pr$($c.Pr)-keys-$($c.Head.Substring(0, 8))-autopilot" }

Say 'CASE C8 (sol r2 blocker 2 input) DONE <a> on PR head <a>, summary 45 min old; an abandoned review dir 40 min old (younger than the summary) holding only mechkeys-inflight.txt with a DEAD pid -> two beats past the 20 min grace: keys armed once'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card)); Set-SummaryAge $c 45
[void](New-RunDir $ctx "review-pr$($c.Pr)-keys-r2-$(Stamp 40)" @{ 'mechkeys-inflight.txt' = (Marker 40 4244) } 40)
[void](Beat $ctx); [void](Beat $ctx)
$acts = @(Read-Acts $ctx | Where-Object { $_.id -eq (& $keyId $c) })
Check ($acts.Count -eq 1 -and ([string]$acts[0].runArgs).Trim() -eq "-OnlyPr $($c.Pr) -OnlySha $($c.Head) -Standalone") "C8: the abandoned subject-less dir no longer suppresses: one key row after two beats (got $($acts.Count))"
Check (-not ((LogText $ctx) -match 'skipped-key-dir-exists')) 'C8: no skipped-key-dir-exists line'
Check (-not ((LogText $ctx) -match 'skipped-too-old')) 'C8: not dropped as skipped-too-old'

Say 'CASE C8b the same abandoned dir 23 h after DONE (summary 23.5 h old, dir 23 h old, dead pid) -> keys armed, not left to age into skipped-too-old'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card)); Set-SummaryAge $c 1410
[void](New-RunDir $ctx "review-pr$($c.Pr)-keys-r2-$(Stamp 1380)" @{ 'mechkeys-inflight.txt' = (Marker 1380 4245) } 1380)
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -eq (& $keyId $c) }).Count -eq 1) 'C8b: one key row before the 24 h cut-off'

Say 'CASE C9 (guard, not RED) a subject-less dir 5 min old whose mechkeys-inflight pid is LIVE (inside the grace) -> nothing armed'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
[void](New-RunDir $ctx "review-pr$($c.Pr)-keys-r2-$(Stamp 5)" @{ 'mechkeys-inflight.txt' = (Marker 5 4343) } 5)
$ctx.ProcList.Add((OwnerProc 4343 6))
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($c.Pr)-keys-*" }).Count -eq 0) 'C9: live owner inside the grace: nothing armed'
Check ((LogText $ctx) -match 'skipped-key-dir-exists.*names no subject yet') 'C9: logged skipped-key-dir-exists (subject-less dir)'

Say 'CASE C10 (guard, not RED) a subject-less dir 40 min old (past the grace, younger than the 45 min summary) whose pid is LIVE -> nothing armed (a live owner holds it)'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card)); Set-SummaryAge $c 45
[void](New-RunDir $ctx "review-pr$($c.Pr)-keys-r2-$(Stamp 40)" @{ 'mechkeys-inflight.txt' = (Marker 40 4344) } 40)
$ctx.ProcList.Add((OwnerProc 4344 41))
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($c.Pr)-keys-*" }).Count -eq 0) 'C10: live owner past the grace: nothing armed'
if ($hasStage -and (Get-Command Get-SaKeyDirOwnerPid -ErrorAction SilentlyContinue)) { Check ((LogText $ctx) -match 'held by live owner pid 4344') 'C10: the skip names the live owner pid' } else { Say '  info C10: owner-pid wording is r3-only (not asserted on this lib)' }

Say 'CASE C11 the marker pid is in the process list but that process started AFTER the marker (pid reused) -> not an owner: keys armed'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card)); Set-SummaryAge $c 45
[void](New-RunDir $ctx "review-pr$($c.Pr)-keys-r2-$(Stamp 40)" @{ 'mechkeys-inflight.txt' = (Marker 40 4345) } 40)
$ctx.ProcList.Add((OwnerProc 4345 10))
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -eq (& $keyId $c) }).Count -eq 1) 'C11: a reused pid is not a live owner: one key row'

# ================= SUCCESSOR-ARM-IGNORES-LANE-HELPERS-1 r2: a helper naming a FINISHED round's run dir no longer holds its successor =================
# Live input (ledger 2026-12-05T00:58Z): PLAYBACK-AV-SYNC-CONTINUOUS-1 r1 wrote a final PARTIAL successor=...-r2 at 00:28:36Z; a detached build-guard rebuild kept the r1 run dir on its
# command line until 00:47:51Z and r2 waited ~20 min with no log line. RED = the pre-change libs (libs-base), GREEN = the patched libs (libs-post).
function HelperProc([int]$ProcId, [string]$kind, [string]$dir) {
    $cl = switch ($kind) {
        'fast-suites' { "`"C:\Program Files\PowerShell\7\pwsh.exe`" -NoProfile -File `"C:\!Layi Wkspc\MLV-App\.claude-state\fleet-runs\hub-tools\Start-FastSuitesDetached.ps1`" -Worker -RunDir `"$dir`" -WorkDir `"C:\mlvtmp\wt-x`" -Base fork/master" }
        'build-guard' { "`"C:\Program Files\PowerShell\7\pwsh.exe`" -NoProfile -File `"C:\!Layi Wkspc\MLV-App\tools\coordination\build-guard.ps1`" -Command `"mingw32-make -j4`" -LogPath `"$dir\build-g1.log`"" }
        'heavy-slot' { "`"C:\Program Files\PowerShell\7\pwsh.exe`" -NoProfile -File `"C:\!Layi Wkspc\MLV-App\.claude-state\hub-autopilot\heavy-slot-wait.ps1`" -RunDir `"$dir`"" }
        'dispatch-lane' { "`"C:\Program Files\PowerShell\7\pwsh.exe`" -NoProfile -NonInteractive -File `"C:\!Layi Wkspc\MLV-App\.claude-state\fleet-runs\hub-tools\dispatch-lane.ps1`" -Lane opus -PromptFile `"$dir\prompt.md`" -WorkDir `"C:\mlvtmp\wt-x`"" }
        'claude-exe' { "`"C:\Users\fixture\.local\bin\claude.exe`" -p --model opus --settings `"$dir\opus-001.settings.json`"" }
        'claude-cmd' { "C:\Windows\system32\cmd.exe /c `"C:\Users\fixture\AppData\Roaming\npm\claude.cmd`" -p --model opus --settings `"$dir\opus-001.settings.json`"" }
        default { throw "unknown fixture kind $kind" }
    }
    [pscustomobject]@{ ProcessId = $ProcId; CommandLine = $cl; CreationDate = [DateTime]::Now.AddMinutes(-30) }
}
function HoldLines($ctx, [string]$leaf) { @(([string](LogText $ctx)) -split "`n" | Where-Object { $_ -match "SUCCESSOR-ARM skipped-live-process .*leaf=$([regex]::Escape($leaf))" }) }

Say 'CASE H1 (card input) final PARTIAL successor=<CARD>-r2, the only live processes naming the run dir are helpers (fast-suites -Worker, build-guard) -> successor armed; its prompt header names each helper kind + pid'
$ctx = New-World; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
$ctx.ProcList.Add((HelperProc 5101 'fast-suites' $a.Dir)); $ctx.ProcList.Add((HelperProc 5102 'build-guard' $a.Dir))
[void](Beat $ctx)
$acts = @(Read-Acts $ctx | Where-Object { $_.id -like "pr$($a.Pr)-r2-continuation-autopilot-*" })
Check ($acts.Count -eq 1) "H1: a helper does not hold a finished round: one successor row armed (got $($acts.Count))"
if ($acts.Count -eq 1) {
    $nd = Get-ActionArg ([string]$acts[0].runArgs) 'RunDir'
    $pt = if (Test-Path -LiteralPath (Join-Path $nd 'prompt.md')) { [IO.File]::ReadAllText((Join-Path $nd 'prompt.md')) } else { '' }
    Check ($pt.Contains('Helper still running from r1b: fast-suites pid 5101') -and $pt.Contains('Helper still running from r1b: build-guard pid 5102')) 'H1: prompt header names "Helper still running from r1b: <kind> pid <n>" for both helpers'
    Check (-not ([regex]::IsMatch($pt, '[^\x09\x0A\x0D\x20-\x7E]'))) 'H1: prompt is ASCII'
    if ($pt) { Test-PromptGuard (Join-Path $nd 'prompt.md') $a.Card $nd 'H1' }
    Check ((LogText $ctx) -match "SUCCESSOR-ARM armed kind=successor card=$($a.Card) leaf=$($a.Leaf).*helper\(s\) still running from r1b.*fast-suites pid 5101") 'H1: the armed log line names the helpers'
}
Say 'CASE H1b the same with a heavy-slot waiter as the only helper -> armed'
$ctx = New-World; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
$ctx.ProcList.Add((HelperProc 5111 'heavy-slot' $a.Dir))
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($a.Pr)-r2-continuation-autopilot-*" }).Count -eq 1) 'H1b: heavy-slot waiter does not hold: one successor row'

Say 'CASE H2 (keep) start-line summary of a DEAD round (receipt failed) with only a helper naming the run dir -> held (nothing armed) and logged skipped-live-process with kind + pid'
$ctx = New-World; $b = Build-B $ctx; Write-Queue $ctx @((QRow $b.Card))
$ctx.ProcList.Add((HelperProc 5201 'build-guard' $b.Dir))
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like '*-restart-autopilot-*' }).Count -eq 0) 'H2: start line + any naming process holds: nothing armed'
Check (@(HoldLines $ctx $b.Leaf | Where-Object { $_ -match 'kind=restart' -and $_ -match 'build-guard pid 5201' }).Count -eq 1) 'H2: one skipped-live-process log line naming build-guard pid 5201'

Say 'CASE H3 (keep) final PARTIAL successor=<CARD>-r2 while the LANE still runs (dispatch-lane.ps1 + its claude.exe child) next to a helper -> held and logged'
$ctx = New-World; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
$ctx.ProcList.Add((HelperProc 5301 'dispatch-lane' $a.Dir)); $ctx.ProcList.Add((HelperProc 5302 'claude-exe' $a.Dir)); $ctx.ProcList.Add((HelperProc 5303 'fast-suites' $a.Dir))
[void](Beat $ctx)
Check ($ctx.AddCalls.Count -eq 0) 'H3: a live lane process holds a final round: nothing armed'
$h3 = @(HoldLines $ctx $a.Leaf)
Check ($h3.Count -eq 1 -and $h3[0] -match 'dispatch-lane\.ps1 pid 5301' -and $h3[0] -match 'claude pid 5302' -and $h3[0] -notmatch 'fast-suites') "H3: one skipped-live-process line naming the lane holders only ($($h3 -join ' | '))"
Say 'CASE H3b final PARTIAL with only the cmd.exe claude.cmd shim of the lane alive -> held'
$ctx = New-World; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
$ctx.ProcList.Add((HelperProc 5311 'claude-cmd' $a.Dir))
[void](Beat $ctx)
Check ($ctx.AddCalls.Count -eq 0 -and @(HoldLines $ctx $a.Leaf).Count -eq 1) 'H3b: claude.cmd shim holds: nothing armed, one hold line'

Say 'CASE H4 DONE <sha> PR <n> on the PR head with only a helper (fast-suites -Worker) naming the run dir -> keys armed'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
$ctx.ProcList.Add((HelperProc 5401 'fast-suites' $c.Dir))
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -eq "pr$($c.Pr)-keys-$($c.Head.Substring(0, 8))-autopilot" }).Count -eq 1) 'H4: a helper does not hold a DONE round: one key row'
Say 'CASE H4b DONE with the lane (dispatch-lane.ps1) still alive -> held, no key row'
$ctx = New-World; $c = Build-C $ctx; Write-Queue $ctx @((QRow $c.Card))
$ctx.ProcList.Add((HelperProc 5411 'dispatch-lane' $c.Dir))
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($c.Pr)-keys-*" }).Count -eq 0 -and @(HoldLines $ctx $c.Leaf | Where-Object { $_ -match 'kind=keys' }).Count -eq 1) 'H4b: live lane holds DONE: nothing armed, one hold line'

Say 'CASE H5 the skip is logged ONCE per leaf: three beats on the H3 facts (the holder pids change between beats) -> one skipped-live-process line'
$ctx = New-World; $a = Build-A $ctx; Write-Queue $ctx @((QRow $a.Card))
$ctx.ProcList.Add((HelperProc 5501 'dispatch-lane' $a.Dir))
[void](Beat $ctx); [void](Beat $ctx)
$ctx.ProcList.Clear(); $ctx.ProcList.Add((HelperProc 5502 'dispatch-lane' $a.Dir))
[void](Beat $ctx)
Check (@(HoldLines $ctx $a.Leaf).Count -eq 1) "H5: one hold line after three beats (got $(@(HoldLines $ctx $a.Leaf).Count))"
Check ($ctx.AddCalls.Count -eq 0) 'H5: nothing armed while the lane runs'
$ctx.ProcList.Clear(); $ctx.ProcList.Add((HelperProc 5503 'build-guard' $a.Dir))
[void](Beat $ctx)
Check (@(Read-Acts $ctx | Where-Object { $_.id -like "pr$($a.Pr)-r2-continuation-autopilot-*" }).Count -eq 1) 'H5: once only a helper is left, the next beat arms the successor'

Say 'CASE H6 a NON-product card (hub-tooling) whose final round is held by its lane -> no log line (non-product cards stay silent)'
$ctx = New-World
$card = 'TEST-HUBTOOL-CARD-H-1'
$wt = New-Wt $ctx $card (Sha 'h') (Sha 'h')
$dir = New-RunDir $ctx "lane-$card-r1-$(Stamp 60)" @{ 'summary.md' = "PARTIAL x successor=$card-r2"; 'prompt.md' = '# p'; 'opus-001.receipt.json' = '{"state":"complete"}' } 10
Write-Actions $ctx @((LaunchRow 'h1' $card $dir $wt '1'))
Write-Queue $ctx @((QRow $card 'hub-tooling' 'running'))
$ctx.ProcList.Add((HelperProc 5601 'dispatch-lane' $dir))
[void](Beat $ctx)
Check (-not ((LogText $ctx) -match $card)) 'H6: no beat-log line for a non-product card'

Say "RESULT lib=$([IO.Path]::GetFileName($LibDir)) stage=$hasStage fails=$($script:Fails)"
[IO.File]::WriteAllText($OutFile, (($script:Out -join "`n") + "`n"), [Text.UTF8Encoding]::new($false))
exit $script:Fails
