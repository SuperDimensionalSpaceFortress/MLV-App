param(
    [Parameter(Mandatory = $true)][int]$ProcessId,
    # label=fraction pairs; fraction 0..1 of the slider's range, e.g. "Saturation=0.65"
    [string[]]$Set = @()
)
if ($env:COMPUTERNAME -notin @('ULTRA-MAGNUS', 'BACHELOR')) { throw "REFUSED: this helper drives MLVApp and runs only on Ultra-Magnus or Bachelor, not $env:COMPUTERNAME" }
# Move labelled sliders in our own launched MLV App window via UI Automation RangeValue.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
$A = [System.Windows.Automation.AutomationElement]
$cond = New-Object System.Windows.Automation.PropertyCondition($A::ProcessIdProperty, $ProcessId)
$w = $A::RootElement.FindFirst([System.Windows.Automation.TreeScope]::Children, $cond)
$all = @($w.FindAll([System.Windows.Automation.TreeScope]::Descendants, [System.Windows.Automation.Condition]::TrueCondition))
$want = @{}
foreach ($s in $Set) { $k, $v = $s.Split('='); $want[$k] = [double]$v }
$pending = $null
foreach ($e in $all) {
    $ct = $e.Current.ControlType.ProgrammaticName; $n = $e.Current.Name
    if ($ct -eq 'ControlType.Text' -and $want.ContainsKey($n)) { $pending = $n; continue }
    if ($ct -eq 'ControlType.Slider' -and $pending) {
        $rv = $e.GetCurrentPattern([System.Windows.Automation.RangeValuePattern]::Pattern)
        $min = $rv.Current.Minimum; $max = $rv.Current.Maximum
        $val = [Math]::Round($min + ($max - $min) * $want[$pending])
        $rv.SetValue($val)
        "{0}: {1} (range {2}..{3})" -f $pending, $val, $min, $max
        $want.Remove($pending); $pending = $null
        Start-Sleep -Milliseconds 400
    }
}
