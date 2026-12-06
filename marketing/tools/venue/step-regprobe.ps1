# Read only: last-write time of the MLV App settings key and its subkeys on this venue.
Add-Type @"
using System; using System.Runtime.InteropServices; using Microsoft.Win32.SafeHandles;
public static class RK { [DllImport("advapi32.dll", CharSet=CharSet.Unicode)] public static extern int RegQueryInfoKey(SafeRegistryHandle h, IntPtr c, IntPtr cl, IntPtr r, IntPtr sk, IntPtr msk, IntPtr mc, IntPtr v, IntPtr mvn, IntPtr mvl, IntPtr sd, out long ft); }
"@
function Show-Key($k, $path) {
    $ft = 0L; [void][RK]::RegQueryInfoKey($k.Handle, [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero, [ref]$ft)
    "KEY $path lastWriteUtc=$([DateTime]::FromFileTimeUtc($ft).ToString('o')) values=$($k.ValueCount)"
    foreach ($s in $k.GetSubKeyNames()) { $sk = $k.OpenSubKey($s); Show-Key $sk "$path\$s"; $sk.Close() }
}
$root = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey('Software\magiclantern.MLVApp')
if (-not $root) { 'ABSENT HKCU\Software\magiclantern.MLVApp' } else { Show-Key $root 'HKCU\Software\magiclantern.MLVApp' }
