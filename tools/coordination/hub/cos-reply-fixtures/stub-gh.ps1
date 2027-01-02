# Stand-in for gh in the reply-helper tests: it posts nothing. One line per call goes to $env:STUB_GH_LOG; the text of --body-file is copied to $env:STUB_GH_BODY when that is set.
[IO.File]::AppendAllText($env:STUB_GH_LOG, (($args -join ' ') + "`n"))
$i = [Array]::IndexOf([object[]]$args, '--body-file')
if ($env:STUB_GH_BODY -and $i -ge 0) { [IO.File]::Copy([string]$args[$i + 1], $env:STUB_GH_BODY, $true) }
Write-Output 'https://github.com/o/r/pull/1#issuecomment-1'
exit 0
