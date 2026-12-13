@echo off
rem Sounds a two-second tone on the configured output and prints the report.
rem Use it when mirroring has no sound: the report names the output device,
rem shows how many frames reached the card and lists every output endpoint.
setlocal
if not defined APPLE_GST_BIN set "APPLE_GST_BIN=C:\msys64\ucrt64\bin"
set "PATH=%APPLE_GST_BIN%;%PATH%"
set "LOGS=%LOCALAPPDATA%\AppleEcosystem\logs"
if exist "%LOGS%\audio-probe.log" del "%LOGS%\audio-probe.log"
"%LOCALAPPDATA%\Programs\Apple Ecosystem\apple-ecosystem.exe" --audio-probe
if exist "%LOGS%\audio-probe.log" (
  type "%LOGS%\audio-probe.log"
) else (
  echo The probe wrote no report. Look at "%LOGS%\airplay.log".
)
pause
