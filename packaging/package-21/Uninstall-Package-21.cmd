@echo off
rem Package 21 (Upstream Core Restoration): remove this test copy only
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Install-Package-21.ps1" -Uninstall
