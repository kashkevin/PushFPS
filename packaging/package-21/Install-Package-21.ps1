<#
  Package 21 (Upstream Core Restoration): installs this test build into its OWN folder,
    %LOCALAPPDATA%\Programs\PushFPS-slipstream-p21
  with its own settings and logs. Package 20 (PushFPS-slipstream-exp) and any other PushFPS are not touched.
  It runs the official PushFPS installer that is inside this package (folder app), which downloads Veyra's
  runtime package from Veyra's own GitHub release and checks its SHA-256, as every PushFPS install does.

    Install-Package-21.ps1 [-Yes] [-Gpu Auto|NVIDIA|AMD]
    Install-Package-21.ps1 -Uninstall [-Yes]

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
$Dir = Join-Path $Programs 'PushFPS-slipstream-p21'
$Name = 'PushFPS Package 21'

function Ask([string]$Question) {
    if ($Yes) { return $true }
    while ($true) {
        $a = Read-Host "  $Question [y/n]"
        if ($a -match '^(y|yes)$') { return $true }
        if ($a -match '^(n|no)$') { return $false }
    }
}
function Get-Links {
    $places = @([Environment]::GetFolderPath('Desktop'), [Environment]::GetFolderPath('Programs'))
    foreach ($p in $places) { if ($p) { Join-Path $p "$Name.lnk" } }
}
function Get-Running { @(Get-Process -Name 'PushFPS' -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path -ieq (Join-Path $Dir 'PushFPS.exe') }) }

try {
    if ($Uninstall) {
        Write-Host ''
        Write-Host "  Remove Package 21 ($Dir) with its settings and logs, and its shortcuts?"
        Write-Host '  Nothing else is removed: Package 20 and any other PushFPS stay as they are.'
        if (-not (Ask 'Remove it?')) { Write-Host '  Nothing was removed.'; return }
        if (@(Get-Running).Count -gt 0) { throw 'Package 21 is running: close it first.' }
        if (Test-Path $Dir) { Remove-Item -Recurse -Force $Dir }
        foreach ($l in @(Get-Links)) { if (Test-Path $l) { Remove-Item -Force $l } }
        Write-Host '  Removed.' -ForegroundColor Green
    } else {
        $installer = Join-Path $Root 'app\Install-PushFPS.ps1'
        if (-not (Test-Path $installer)) { throw "The folder app with Install-PushFPS.ps1 is missing next to this file. Unzip the whole package first." }
        Write-Host ''
        Write-Host '  Package 21: Upstream Core Restoration' -ForegroundColor Green
        Write-Host "  Installs into its own folder: $Dir"
        Write-Host '  Package 20 and any other PushFPS are not touched. No settings are copied: it starts with its own.'
        Write-Host '  The installer downloads Veyra''s runtime package (about 800 MB) from Veyra''s GitHub release.'
        if (-not (Ask 'Install Package 21 now?')) { Write-Host '  Nothing was installed.'; return }
        if (@(Get-Running).Count -gt 0) { throw 'Package 21 is running: close it first.' }
        & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $installer -InstallDir $Dir -Gpu $Gpu -NoShortcuts -NoLaunch -ExperimentalExtras No -Native No
        $exe = Join-Path $Dir 'PushFPS.exe'
        if (-not (Test-Path $exe)) { throw "The installer did not finish (no PushFPS.exe in $Dir)." }
        # The in-app updater must not replace this test copy with an official release: the first line of the
        # installer's record names a version no release has (the same way Package 20's copy is kept).
        $record = Join-Path $Dir 'PushFPS-VERSION.txt'
        $old = @()
        if (Test-Path $record) { $old = @(Get-Content $record | Where-Object { $_ -notmatch '^PushFPS 999\.0\.0$' -and $_ -notmatch '^Package 21 test copy:' }) }
        @('PushFPS 999.0.0', 'Package 21 test copy: the first line is not a version. It keeps the in-app updater of this copy from offering or installing an official release. The real version is in the lines below and in Settings > About.') + $old |
            Set-Content -Path $record -Encoding ASCII
        $build = Join-Path $Root 'BUILD.txt'
        $lines = @('Package 21 (Upstream Core Restoration) test copy. Remove it with Uninstall-Package-21.cmd.', 'label: 21', "installed: $((Get-Date).ToUniversalTime().ToString('s'))Z")
        if (Test-Path $build) { $lines += @(Get-Content $build) }
        $lines | Set-Content -Path (Join-Path $Dir 'Package-21-INSTALL.txt') -Encoding ASCII
        $shell = New-Object -ComObject WScript.Shell
        foreach ($l in @(Get-Links)) {
            $s = $shell.CreateShortcut($l); $s.TargetPath = $exe; $s.WorkingDirectory = $Dir; $s.Description = 'PushFPS Package 21 (test build)'; $s.Save()
        }
        Write-Host ''
        Write-Host "  Installed. Start it with the shortcut ""$Name"" (desktop and Start menu)." -ForegroundColor Green
        Write-Host '  Next: START-HERE.txt, section "How to test".'
    }
    if (-not $Yes) { [void](Read-Host '  Press Enter to close this window') }
} catch {
    Write-Host ''
    Write-Host "  Stopped: $($_.Exception.Message)" -ForegroundColor Red
    if (-not $Yes) { [void](Read-Host '  Press Enter to close this window') }
    exit 1
}
