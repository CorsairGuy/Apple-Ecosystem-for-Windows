# Shows the tray and host windows of the running app.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools/check-windows.ps1
#
# FindWindow misses these windows in some sessions, so the check enumerates the
# windows of the process instead.
$ErrorActionPreference = 'Stop'
Add-Type -Namespace AppleEcosystem -Name Windows -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern bool EnumWindows(EnumProc callback, System.IntPtr lparam);
public delegate bool EnumProc(System.IntPtr window, System.IntPtr lparam);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern uint GetWindowThreadProcessId(System.IntPtr window, out uint pid);
[System.Runtime.InteropServices.DllImport("user32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
public static extern int GetClassName(System.IntPtr window, System.Text.StringBuilder name, int count);
[System.Runtime.InteropServices.DllImport("user32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
public static extern int GetWindowText(System.IntPtr window, System.Text.StringBuilder text, int count);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern bool IsWindowVisible(System.IntPtr window);
'@

$processes = @(Get-Process apple-ecosystem -ErrorAction SilentlyContinue)
if ($processes.Count -eq 0) {
  'process: not running'
  exit 1
}
foreach ($process in $processes) {
  "process: {0} session={1} threads={2} responding={3}" -f $process.Id, $process.SessionId, $process.Threads.Count, $process.Responding
}

$targets = @{}
foreach ($process in $processes) { $targets[[uint32]$process.Id] = $true }
$found = New-Object System.Collections.ArrayList
$callback = [AppleEcosystem.Windows+EnumProc]{
  param($window, $lparam)
  $owner = 0
  [void][AppleEcosystem.Windows]::GetWindowThreadProcessId($window, [ref]$owner)
  if ($targets.ContainsKey($owner)) {
    $class = New-Object System.Text.StringBuilder 256
    $title = New-Object System.Text.StringBuilder 256
    [void][AppleEcosystem.Windows]::GetClassName($window, $class, 256)
    [void][AppleEcosystem.Windows]::GetWindowText($window, $title, 256)
    $visible = [AppleEcosystem.Windows]::IsWindowVisible($window)
    [void]$found.Add(("{0} «{1}» visible={2}" -f $class.ToString(), $title.ToString(), $visible))
  }
  return $true
}
[void][AppleEcosystem.Windows]::EnumWindows($callback, [System.IntPtr]::Zero)
$found | ForEach-Object { "window: $_" }
