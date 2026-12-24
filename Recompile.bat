@echo off
rem Makes ds-recompiled.zip from your own Steam copy. See README.md.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\recompile.ps1" %*
if "%~1"=="" pause
