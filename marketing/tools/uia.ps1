param(
    [Parameter(Mandatory = $true)][int]$ProcessId,
    # Path of names to walk, e.g. "View","Waveform Monitor". Menus are expanded, leaves invoked/toggled.
    [string[]]$Path = @(),
    [switch]$List
)
if ($env:COMPUTERNAME -notin @('ULTRA-MAGNUS', 'BACHELOR')) { throw "REFUSED: this helper drives MLVApp and runs only on Ultra-Magnus or Bachelor, not $env:COMPUTERNAME" }
# Drive our own launched window through UI Automation (no synthetic input).
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
$A = [System.Windows.Automation.AutomationElement]
$root = $A::RootElement
$cond = New-Object System.Windows.Automation.PropertyCondition($A::ProcessIdProperty, $ProcessId)
$wins = $root.FindAll([System.Windows.Automation.TreeScope]::Children, $cond)
function Find-Named($name) {
    foreach ($w in @($root.FindAll([System.Windows.Automation.TreeScope]::Children, $cond))) {
        $nc = New-Object System.Windows.Automation.PropertyCondition($A::NameProperty, $name)
        $e = $w.FindFirst([System.Windows.Automation.TreeScope]::Descendants, $nc)
        if ($e) { return $e }
    }
    return $null
}
if ($List) {
    foreach ($w in $wins) {
        $all = $w.FindAll([System.Windows.Automation.TreeScope]::Descendants, [System.Windows.Automation.Condition]::TrueCondition)
        foreach ($e in $all) { "{0} | {1}" -f $e.Current.ControlType.ProgrammaticName, $e.Current.Name }
    }
    return
}
foreach ($name in $Path) {
    $e = Find-Named $name
    if (-not $e) { throw "not found: $name" }
    $done = $false
    foreach ($pat in $e.GetSupportedPatterns()) {
        $o = $e.GetCurrentPattern($pat)
        switch ($pat.ProgrammaticName) {
            'ExpandCollapsePatternIdentifiers.Pattern' { $o.Expand(); $done = $true }
            'InvokePatternIdentifiers.Pattern' { if (-not $done) { $o.Invoke(); $done = $true } }
            'TogglePatternIdentifiers.Pattern' { if (-not $done) { $o.Toggle(); $done = $true } }
            'SelectionItemPatternIdentifiers.Pattern' { if (-not $done) { $o.Select(); $done = $true } }
        }
        if ($done) { break }
    }
    "{0}: {1}" -f $name, $(if ($done) { 'ok' } else { 'no pattern' })
    Start-Sleep -Milliseconds 700
}
