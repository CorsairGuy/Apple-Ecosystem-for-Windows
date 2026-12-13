param([string]$Dir = (Join-Path $env:LOCALAPPDATA 'Programs\Apple Ecosystem'))
$ErrorActionPreference = 'Continue'
Add-Type -Namespace AppleEcosystem -Name Window -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("user32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
public static extern System.IntPtr FindWindow(string className, string windowName);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern System.IntPtr SendMessage(System.IntPtr window, uint message, System.IntPtr wparam, System.IntPtr lparam);
'@
$window = [AppleEcosystem.Window]::FindWindow('WallpaperTray', $null)
Write-Host "tray window: $window"
if ($window -ne [System.IntPtr]::Zero) {
  [void][AppleEcosystem.Window]::SendMessage($window, 0x0111, [System.IntPtr]5, [System.IntPtr]::Zero)
}
$deadline = (Get-Date).AddSeconds(12)
while ((Get-Date) -lt $deadline -and (Get-Process apple-ecosystem -ErrorAction SilentlyContinue)) {
  Start-Sleep -Milliseconds 250
}
foreach ($p in @(Get-Process apple-ecosystem -ErrorAction SilentlyContinue)) {
  Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
}
Start-Sleep -Milliseconds 800
Write-Host ("still running: " + @(Get-Process apple-ecosystem -ErrorAction SilentlyContinue).Count)
