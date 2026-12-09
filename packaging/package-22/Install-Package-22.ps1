<#
  Package 22 (Held-Frame Smoothing): installs this test build into its OWN folder,
    %LOCALAPPDATA%\Programs\PushFPS-slipstream-p22
  with its own settings and logs. Package 21 (PushFPS-slipstream-p21), Package 20 (PushFPS-slipstream-exp) and
  any other PushFPS are not touched. Package 21's settings are copied once (Package 21 is only read), so the
  capture card and the picture settings do not have to be chosen again.
  It runs the official PushFPS installer that is inside this package (folder app), which downloads Veyra's
  runtime package from Veyra's own GitHub release and checks its SHA-256, as every PushFPS install does.

    Install-Package-22.ps1 [-Yes] [-Gpu Auto|NVIDIA|AMD]
    Install-Package-22.ps1 -Uninstall [-Yes]

  Works with Windows PowerShell 5.1 and PowerShell 7. ASCII only.
#>
[CmdletBinding()]
param(
    [switch]$Yes,
    [switch]$Uninstall,
    [ValidateSet('Auto', 'NVIDIA', 'AMD')]
    [string]$Gpu = 'Auto',
    [string]$ProgramsDir = ''
)
Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$Programs = if ($ProgramsDir) { $ProgramsDir } else { Join-Path $env:LOCALAPPDATA 'Programs' }
$Dir = Join-Path $Programs 'PushFPS-slipstream-p22'
$From = Join-Path $Programs 'PushFPS-slipstream-p21'
$Name = 'PushFPS Package 22'
$OfficialName = 'PushFPS Package 22 (official timing)'
$OfficialCmd = 'Start-Official-Timing.cmd'

function Ask([string]$Question) {
    if ($Yes) { return $true }
    while ($true) {
        $a = Read-Host "  $Question [y/n]"
        if ($a -match '^(y|yes)$') { return $true }
        if ($a -match '^(n|no)$') { return $false }
    }
}
function Get-Places { @(@([Environment]::GetFolderPath('Desktop'), [Environment]::GetFolderPath('Programs')) | Where-Object { $_ }) }
function Get-Links {
    foreach ($p in @(Get-Places)) { Join-Path $p "$Name.lnk"; Join-Path $p "$OfficialName.lnk" }
}
function Get-Running { @(Get-Process -Name 'PushFPS' -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path -ieq (Join-Path $Dir 'PushFPS.exe') }) }

try {
    if ($Uninstall) {
        Write-Host ''
        Write-Host "  Remove Package 22 ($Dir) with its settings and logs, and its shortcuts?"
        Write-Host '  Nothing else is removed: Package 21, Package 20 and any other PushFPS stay as they are.'
        if (-not (Ask 'Remove it?')) { Write-Host '  Nothing was removed.'; return }
        if (@(Get-Running).Count -gt 0) { throw 'Package 22 is running: close it first.' }
        if (Test-Path $Dir) { Remove-Item -Recurse -Force $Dir }
        foreach ($l in @(Get-Links)) { if (Test-Path $l) { Remove-Item -Force $l } }
        Write-Host '  Removed.' -ForegroundColor Green
    } else {
        $installer = Join-Path $Root 'app\Install-PushFPS.ps1'
        if (-not (Test-Path $installer)) { throw "The folder app with Install-PushFPS.ps1 is missing next to this file. Unzip the whole package first." }
        Write-Host ''
        Write-Host '  Package 22: Held-Frame Smoothing' -ForegroundColor Green
        Write-Host "  Installs into its own folder: $Dir"
        Write-Host '  Package 21, Package 20 and any other PushFPS are not touched.'
        Write-Host '  The installer downloads Veyra''s runtime package (about 800 MB) from Veyra''s GitHub release.'
        if (-not (Ask 'Install Package 22 now?')) { Write-Host '  Nothing was installed.'; return }
        if (@(Get-Running).Count -gt 0) { throw 'Package 22 is running: close it first.' }
        & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $installer -InstallDir $Dir -Gpu $Gpu -NoShortcuts -NoLaunch -ExperimentalExtras No -Native No
        $exe = Join-Path $Dir 'PushFPS.exe'
        if (-not (Test-Path $exe)) { throw "The installer did not finish (no PushFPS.exe in $Dir)." }
        # Package 21's settings, once: only when this copy has none of its own. Package 21 is only read.
        # The graphics driver profiles are left out: they are kept per program path.
        $copied = 'no (Package 21 has none, or this copy already has its own)'
        $source = Join-Path $From 'runtime_local\user-data-2.0.0'
        $target = Join-Path $Dir 'runtime_local\user-data-2.0.0'
        $hasOwn = (Test-Path $target) -and (@(Get-ChildItem -LiteralPath $target -Force -Recurse -File).Count -gt 0)
        if ((Test-Path $source) -and -not $hasOwn) {
            New-Item -ItemType Directory -Force $target | Out-Null
            foreach ($item in @(Get-ChildItem -LiteralPath $source -Force | Where-Object { $_.Name -ne 'driver-profiles' })) {
                Copy-Item -LiteralPath $item.FullName -Destination $target -Recurse -Force
            }
            $copied = 'yes, from Package 21'
        }
        # The in-app updater must not replace this test copy with an official release: the first line of the
        # installer's record names a version no release has (the same way the earlier test copies are kept).
        $record = Join-Path $Dir 'PushFPS-VERSION.txt'
        $old = @()
        if (Test-Path $record) { $old = @(Get-Content $record | Where-Object { $_ -notmatch '^PushFPS 999\.0\.0$' -and $_ -notmatch '^Package 22 test copy:' }) }
        @('PushFPS 999.0.0', 'Package 22 test copy: the first line is not a version. It keeps the in-app updater of this copy from offering or installing an official release. The real version is in the lines below and in Package-22-INSTALL.txt.') + $old |
            Set-Content -Path $record -Encoding ASCII
        $build = Join-Path $Root 'BUILD.txt'
        $lines = @('Package 22 (Held-Frame Smoothing) test copy. Remove it with Uninstall-Package-22.cmd.', 'label: 22', "installed: $((Get-Date).ToUniversalTime().ToString('s'))Z", "settings copied: $copied")
        if (Test-Path $build) { $lines += @(Get-Content $build) }
        $lines | Set-Content -Path (Join-Path $Dir 'Package-22-INSTALL.txt') -Encoding ASCII
        # The same program with the official 4.7.1 timing, for comparing: one setting for that start only.
        $cmd = Join-Path $Dir $OfficialCmd
        @('@echo off', 'rem Package 22 with the official PushFPS 4.7.1 timing for held pictures (for comparing).', 'set VEYRA_TEST_SLIPSTREAM_HITCH_OFF=1', 'start "" "%~dp0PushFPS.exe"') | Set-Content -Path $cmd -Encoding ASCII
        $shell = New-Object -ComObject WScript.Shell
        foreach ($p in @(Get-Places)) {
            $s = $shell.CreateShortcut((Join-Path $p "$Name.lnk")); $s.TargetPath = $exe; $s.WorkingDirectory = $Dir; $s.Description = 'PushFPS Package 22 (test build)'; $s.Save()
            $s = $shell.CreateShortcut((Join-Path $p "$OfficialName.lnk")); $s.TargetPath = $cmd; $s.WorkingDirectory = $Dir; $s.IconLocation = "$exe,0"; $s.WindowStyle = 7; $s.Description = 'PushFPS Package 22 with the official timing (for comparing)'; $s.Save()
        }
        Write-Host ''
        Write-Host "  Installed. Settings copied from Package 21: $copied."
        Write-Host "  Start it with the shortcut ""$Name"" (desktop and Start menu)." -ForegroundColor Green
        Write-Host '  Next: START-HERE.txt.'
    }
    if (-not $Yes) { [void](Read-Host '  Press Enter to close this window') }
} catch {
    Write-Host ''
    Write-Host "  Stopped: $($_.Exception.Message)" -ForegroundColor Red
    if (-not $Yes) { [void](Read-Host '  Press Enter to close this window') }
    exit 1
}
