@echo off
rem Starts the app with the audio core's own log lines on: the decoder's
rem format and errors, and the playout's timing. Used to find where the
rem phone's sound is lost; the lines are too many for everyday use.
set APPLE_AUDIO_TRACE=1
set PATH=C:\msys64\ucrt64\bin;%PATH%
start "" "%LOCALAPPDATA%\Programs\Apple Ecosystem\apple-ecosystem.exe"
