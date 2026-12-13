# Installs Apple Ecosystem into one per-user folder and keeps that folder
# current: the release build is refreshed, the running copy is stopped, the
# files are replaced and the tray application is started again. The logon
# shortcut points at that same folder, so old copies cannot come back.
#
#   install.cmd              build if stale, install, restart
#   install.cmd -Build       always rebuild first
#   install.cmd -NoLaunch    install without starting the application

param(
    [switch]$Build,
    [switch]$NoLaunch,
    [string]$InstallDir = (Join-Path $env:LOCALAPPDATA 'Programs\Apple Ecosystem')
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$exeName = 'apple-ecosystem.exe'
# The shared GNU target directory beside the checkout; set CARGO_TARGET_DIR to
# build somewhere else.
$target = if ($env:CARGO_TARGET_DIR) {
    $env:CARGO_TARGET_DIR
} else {
    [System.IO.Path]::GetFullPath((Join-Path $root '..\agent-gnu-app-target'))
}
$release = Join-Path $target 'release'
$built = Join-Path $release $exeName

function Invoke-Build {
    $msys = 'C:\msys64\ucrt64'
    $env:PATH = "$msys\bin;$env:PATH;C:\msys64\usr\bin"
    $env:PKG_CONFIG_PATH = "$msys\lib\pkgconfig"
    $env:LIBCLANG_PATH = "$msys\bin"
    $env:CARGO_TARGET_DIR = $target
    Push-Location $root
    try {
        & rustup run stable-x86_64-pc-windows-gnu cargo build --release -p apple-ecosystem
        if ($LASTEXITCODE -ne 0) { throw "cargo build failed with $LASTEXITCODE" }
        & 'C:\msys64\usr\bin\bash.exe' airplay/native/build.sh
        if ($LASTEXITCODE -ne 0) { throw "AirPlay helper build failed with $LASTEXITCODE" }
    } finally {
        Pop-Location
    }
}

function Test-Stale {
    if (-not (Test-Path $built)) { return $true }
    $mine = (Get-Item $built).LastWriteTimeUtc
    $sources = Get-ChildItem -Path (Join-Path $root 'app\src'), (Join-Path $root 'wallpaper\src'),
        (Join-Path $root 'airplay\src'), (Join-Path $root 'app\Cargo.toml'),
        (Join-Path $root 'Cargo.toml'), (Join-Path $root 'Cargo.lock') -Recurse -File -ErrorAction SilentlyContinue
    return ($sources | Where-Object { $_.LastWriteTimeUtc -gt $mine } | Select-Object -First 1) -ne $null
}

function Get-RunningCopy {
    Get-CimInstance Win32_Process -Filter "Name = '$exeName'" -ErrorAction SilentlyContinue |
        Where-Object { $_.ExecutablePath -and (Split-Path -Parent $_.ExecutablePath) -eq $InstallDir }
}

function Stop-RunningCopy {
    $running = @(Get-RunningCopy)
    if ($running.Count -eq 0) { return }
    # The tray window closes gracefully through its Exit command (5).
    Add-Type -Namespace AppleEcosystem -Name Window -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("user32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
public static extern System.IntPtr FindWindow(string className, string windowName);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern System.IntPtr SendMessage(System.IntPtr window, uint message, System.IntPtr wparam, System.IntPtr lparam);
'@
    $class = 'WallpaperTray'
    foreach ($process in $running) {
        $window = [AppleEcosystem.Window]::FindWindow($class, $null)
        if ($window -ne [System.IntPtr]::Zero) {
            [void][AppleEcosystem.Window]::SendMessage($window, 0x0111, [System.IntPtr]5, [System.IntPtr]::Zero)
        }
    }
    $deadline = (Get-Date).AddSeconds(12)
    while ((Get-Date) -lt $deadline -and (Get-RunningCopy)) { Start-Sleep -Milliseconds 250 }
    foreach ($process in @(Get-RunningCopy)) {
        Stop-Process -Id $process.ProcessId -Force -ErrorAction SilentlyContinue
    }
}

$helpers = Join-Path $root 'airplay\bin'
$helperFiles = 'dexp-gst-player.exe', 'video-viewer.exe', 'photo-viewer.exe', 'rust_glass_layer.dll'

function Test-Helpers {
    foreach ($file in $helperFiles) {
        if (-not (Test-Path -LiteralPath (Join-Path $helpers $file) -PathType Leaf)) {
            return $false
        }
    }
    return $true
}

function Copy-Helpers {
    $destination = Join-Path $InstallDir 'airplay'
    New-Item -ItemType Directory -Force -Path $destination | Out-Null
    foreach ($file in $helperFiles) {
        Copy-WithRetry (Join-Path $helpers $file) (Join-Path $destination $file)
    }
}

function Write-Launcher {
    $launcher = Join-Path $InstallDir 'Start Apple Ecosystem.cmd'
    $text = @'
@echo off
rem Apple Ecosystem: AirPlay receiver and wallpaper host.
rem GStreamer (gstreamer-1.0.dll and its plugins) is loaded from MSYS2; the host
rem needs it in PATH, not only the AirPlay player. Override APPLE_GST_BIN when
rem GStreamer lives elsewhere.
setlocal
if not defined APPLE_GST_BIN set "APPLE_GST_BIN=C:\msys64\ucrt64\bin"
set "PATH=%APPLE_GST_BIN%;%PATH%"
start "" "%~dp0apple-ecosystem.exe"
'@
    Set-Content -Path $launcher -Value $text -Encoding ASCII

    # The logon shortcut starts this script through wscript, so no console
    # window flashes at sign-in.
    $hidden = Join-Path $InstallDir 'Start Apple Ecosystem.vbs'
    $script = @'
' Apple Ecosystem: starts the tray application without a console window.
Set shell = CreateObject("WScript.Shell")
Set environment = shell.Environment("PROCESS")
' GStreamer (gstreamer-1.0.dll and its plugins) is loaded from MSYS2. Override
' APPLE_GST_BIN when GStreamer lives elsewhere.
If environment("APPLE_GST_BIN") = "" Then environment("APPLE_GST_BIN") = "C:\msys64\ucrt64\bin"
environment("PATH") = environment("APPLE_GST_BIN") & ";" & environment("PATH")
home = CreateObject("Scripting.FileSystemObject").GetParentFolderName(WScript.ScriptFullName)
shell.Run """" & home & "\apple-ecosystem.exe""", 0, False
'@
    Set-Content -Path $hidden -Value $script -Encoding Unicode
    return $hidden
}

function Write-Shortcut([string]$script) {
    $startup = [Environment]::GetFolderPath('Startup')
    $link = Join-Path $startup 'Apple Ecosystem.lnk'
    $shell = New-Object -ComObject WScript.Shell
    $shortcut = $shell.CreateShortcut($link)
    $shortcut.TargetPath = (Join-Path $env:WINDIR 'System32\wscript.exe')
    $shortcut.Arguments = '"' + $script + '"'
    $shortcut.WorkingDirectory = $InstallDir
    $shortcut.Description = 'Apple Ecosystem: AirPlay receiver and wallpaper'
    $shortcut.Save()
    return $link
}

if ($Build -or (Test-Stale) -or -not (Test-Helpers)) { Invoke-Build }
if (-not (Test-Helpers)) { throw "AirPlay helpers are missing in $helpers" }
if (-not (Test-Path $built)) { throw "The release binary is missing: $built" }

# Windows keeps a just-stopped executable mapped for a moment; retry the
# replacement instead of failing the whole install on that race.
function Copy-WithRetry([string]$source, [string]$destination) {
    for ($attempt = 0; $attempt -lt 12; $attempt++) {
        try {
            Copy-Item -Force $source $destination -ErrorAction Stop
            return
        } catch [System.IO.IOException] {
            if ($attempt -eq 11) { throw }
            Start-Sleep -Milliseconds 400
        }
    }
}

Write-Host "Installing into $InstallDir"
Stop-RunningCopy
New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
Copy-WithRetry $built (Join-Path $InstallDir $exeName)
Copy-Helpers
$version = (& git -C $root rev-parse --short HEAD).Trim()
Set-Content -Path (Join-Path $InstallDir 'version.txt') `
    -Value "$version $(Get-Date -Format 'yyyy-MM-dd HH:mm')" -Encoding ASCII
$hidden = Write-Launcher
$link = Write-Shortcut $hidden
Write-Host "Installed version $version; logon shortcut $link"

if (-not $NoLaunch) {
    # Through the logon script: it puts GStreamer on PATH first, exactly as a
    # sign-in start does.
    Start-Process -FilePath (Join-Path $env:WINDIR 'System32\wscript.exe') -ArgumentList ('"' + $hidden + '"')
    Write-Host 'Started the tray application'
}
