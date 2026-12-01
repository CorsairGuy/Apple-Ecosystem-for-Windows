@echo off
rem Installs or updates the single copy in %LOCALAPPDATA%\Programs\Apple Ecosystem.
rem Pass -Build to force a rebuild, -NoLaunch to leave the application stopped.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\install.ps1" %*
