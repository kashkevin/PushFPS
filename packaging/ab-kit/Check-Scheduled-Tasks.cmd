@echo off
rem PushFPS quarter-hour check: a read-only list of Windows scheduled tasks
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Task-Check.ps1"
