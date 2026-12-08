<#
  PushFPS side-by-side smoothness test (Slipstream A/B kit).

  Compares, on your own PC and capture card:
    - official PushFPS 3.2.0  (the release our fork started from, 18 November 2026)
    - official PushFPS 4.7.1  (the latest official release, 5 December 2026)
    - Package 20              (our current build, already installed in PushFPS-slipstream-exp)
    - Package 21              (Upstream Core Restoration, if installed in PushFPS-slipstream-p21)
  each with frame generation Off, 2X and 3X, all measured the same way by Intel PresentMon 2.6.0
  (the frames Windows actually put on the screen).

  Usage (normally through the .cmd files next to this script):
    AB.ps1 -Setup [-Yes] [-Gpu Auto|NVIDIA|AMD]   download and install official 3.2.0 and 4.7.1 in their own
                                                  folders, and PresentMon into this kit's tools folder
    AB.ps1 -Run                 the test (asks for administrator rights once: PresentMon needs them)
    AB.ps1 -Quick               two minutes of whatever PushFPS is playing right now, nothing closed or changed
    AB.ps1 -Report [-SessionDir <folder>]   the summary table again
    AB.ps1 -Remove              remove the two official copies
    AB.ps1 -SelfTest            checks of this script's own maths (build machine)
    AB.ps1 -Probe               PresentMon with this kit's arguments against official 4.7.1 (build machine)

  Nothing in Package 20's folder is changed except a new subfolder ab-results with the measurements.
  The official versions go to %LOCALAPPDATA%\Programs\PushFPS-ab-3.2.0 and PushFPS-ab-4.7.1, each with its
  own settings and logs. Works with Windows PowerShell 5.1 and PowerShell 7. ASCII only on purpose:
  Windows PowerShell 5.1 reads a script without a byte order mark as ANSI.
#>
[CmdletBinding()]
param(
    [switch]$Setup,
    [switch]$Run,
    [switch]$Report,
    [switch]$Remove,
    [switch]$SelfTest,
    [switch]$Probe,
    [switch]$Quick,
    [switch]$Yes,
    [ValidateSet('Auto', 'NVIDIA', 'AMD')]
    [string]$Gpu = 'Auto',
    [string]$SessionDir = '',
    [string]$ProgramsDir = ''
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
try { [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12 } catch { }

$KitRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
# The elevated window of -Run gets the folder from the normal one, so both use the same user's folders.
$Programs = if ($ProgramsDir) { $ProgramsDir } else { Join-Path $env:LOCALAPPDATA 'Programs' }
$ExpDir      = Join-Path $Programs 'PushFPS-slipstream-exp'
$ResultsRoot = Join-Path $ExpDir 'ab-results'
$ToolsDir    = Join-Path $KitRoot 'tools'
$DownloadDir = Join-Path $KitRoot 'downloads'
$RecordSeconds = 180
$LeadSeconds   = 20

# Pinned downloads. The PushFPS hashes are the ones in each release's own SHA256SUMS.txt; PresentMon's was
# measured from Intel's GitHub release v2.6.0 (console application) when this kit was made.
$PresentMon = [pscustomobject]@{
    Exe    = (Join-Path $ToolsDir 'PresentMon-2.6.0-x64.exe')
    Url    = 'https://github.com/GameTechDev/PresentMon/releases/download/v2.6.0/PresentMon-2.6.0-x64.exe'
    Sha256 = 'b2a706bc6ad475749e3b7e3409263aa1e6906d45bdcf993f6dbc0f660188f1af'
    SizeMB = 1
}
$Official = @(
    [pscustomobject]@{ Version = '3.2.0'; SizeMB = 94
        Url    = 'https://github.com/DosukaSOL/PushFPS/releases/download/v3.2.0/PushFPS-3.2.0-win64.zip'
        Sha256 = '44e7dd65aba50058a903a4b5b080cee78761c3c067435ba243d7bb6e01426016'
        Dir    = (Join-Path $Programs 'PushFPS-ab-3.2.0'); Extra = @() },
    [pscustomobject]@{ Version = '4.7.1'; SizeMB = 139
        Url    = 'https://github.com/DosukaSOL/PushFPS/releases/download/v4.7.1/PushFPS-4.7.1-win64.zip'
        Sha256 = 'e65b90673b1163461fb0e808577d4aa5880bd829971237c5cb9f783ba68f243a'
        Dir    = (Join-Path $Programs 'PushFPS-ab-4.7.1'); Extra = @('-Native', 'No') }
)

function Get-Builds {
    @(
        [pscustomobject]@{ Key = 'P20';  Name = 'Package 20';     Dir = $ExpDir },
        [pscustomobject]@{ Key = 'P21';  Name = 'Package 21';     Dir = (Join-Path $Programs 'PushFPS-slipstream-p21') },
        [pscustomobject]@{ Key = 'U320'; Name = 'Official 3.2.0'; Dir = $Official[0].Dir },
        [pscustomobject]@{ Key = 'U471'; Name = 'Official 4.7.1'; Dir = $Official[1].Dir }
    ) | ForEach-Object { $_ | Add-Member -NotePropertyName Exe -NotePropertyValue (Join-Path $_.Dir 'PushFPS.exe') -PassThru }
}

# ---------------------------------------------------------------- small helpers
function Say([string]$Text, [string]$Color = 'Gray') { Write-Host $Text -ForegroundColor $Color }
function Step([string]$Text) { Write-Host ''; Write-Host "  $Text" -ForegroundColor Green }
function Warn([string]$Text) { Write-Host "  $Text" -ForegroundColor Yellow }
function Ask-YesNo([string]$Question) {
    if ($Yes) { return $true }
    while ($true) {
        $a = Read-Host "  $Question [y/n]"
        if ($a -match '^(y|yes)$') { return $true }
        if ($a -match '^(n|no)$') { return $false }
    }
}
function Wait-Enter([string]$Text) { [void](Read-Host "  $Text") }
function Beep([int]$Hz = 880, [int]$Ms = 180) { try { [Console]::Beep($Hz, $Ms) } catch { } }
function Get-Sha256([string]$Path) { (Get-FileHash -Path $Path -Algorithm SHA256).Hash.ToLowerInvariant() }

function Save-Verified([string]$Url, [string]$Path, [string]$Sha256) {
    if ((Test-Path $Path) -and (Get-Sha256 $Path) -eq $Sha256) { Say "    already downloaded: $(Split-Path -Leaf $Path)"; return }
    $part = "$Path.part"
    if (Test-Path $part) { Remove-Item -Force $part }
    Say "    downloading $Url"
    Invoke-WebRequest -Uri $Url -OutFile $part -UseBasicParsing
    $got = Get-Sha256 $part
    if ($got -ne $Sha256) {
        Remove-Item -Force $part
        throw "The download of $(Split-Path -Leaf $Path) does not match its published SHA-256 (got $got). Nothing was installed from it."
    }
    if (Test-Path $Path) { Remove-Item -Force $Path }
    Rename-Item -Path $part -NewName (Split-Path -Leaf $Path)
    Say "    SHA-256 checked: $Sha256"
}

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return ([Security.Principal.WindowsPrincipal]$id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

# ---------------------------------------------------------------- statistics (also used by -SelfTest)
function Get-Percentile([double[]]$Sorted, [double]$P) {
    if ($Sorted.Count -eq 0) { return [double]::NaN }
    $i = [int][math]::Ceiling($P / 100.0 * $Sorted.Count) - 1
    if ($i -lt 0) { $i = 0 }
    if ($i -ge $Sorted.Count) { $i = $Sorted.Count - 1 }
    return $Sorted[$i]
}

function Get-Column($Row, [string[]]$Names) {
    foreach ($n in $Names) { if ($Row.PSObject.Properties[$n]) { return $n } }
    return $null
}

function ConvertTo-Ms([string]$Text) {
    $d = 0.0
    if ($Text -and $Text -ne 'NA' -and [double]::TryParse($Text, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$d)) { return $d }
    return [double]::NaN
}

# One run's PresentMon file -> the numbers in the report, for the swap chain that presented the most frames
# (the video, not the menus). PresentMon 2.6.0's default columns: MsBetweenDisplayChange = the time between
# this frame reaching the screen and the frame before it (NA when the frame was never shown), MsUntilDisplayed
# = from the Present call to the screen. With --v2_metrics it writes DisplayedTime instead; both are read.
function Get-RunStats([string]$CsvPath) {
    $rows = @(Import-Csv -Path $CsvPath | Where-Object { $_.Application -like 'PushFPS*' })
    if ($rows.Count -lt 10) { return $null }
    $chain = $rows | Group-Object -Property SwapChainAddress | Sort-Object -Property Count -Descending | Select-Object -First 1
    $rows = @($chain.Group)
    $shownCol = Get-Column $rows[0] @('MsBetweenDisplayChange', 'DisplayedTime')
    $untilCol = Get-Column $rows[0] @('MsUntilDisplayed')
    $modeCol  = Get-Column $rows[0] @('PresentMode')
    if (-not $shownCol) { throw "PresentMon file $CsvPath has neither MsBetweenDisplayChange nor DisplayedTime" }

    $ft = New-Object System.Collections.Generic.List[double]
    $until = New-Object System.Collections.Generic.List[double]
    $notShown = 0; $independent = 0; $composed = 0
    foreach ($r in $rows) {
        $d = ConvertTo-Ms $r.$shownCol
        if (-not [double]::IsNaN($d) -and $d -gt 0) {
            $ft.Add($d)
            if ($untilCol) { $u = ConvertTo-Ms $r.$untilCol; if (-not [double]::IsNaN($u) -and $u -ge 0) { $until.Add($u) } }
        } else { $notShown++ }
        if ($modeCol) {
            $m = [string]$r.$modeCol
            if ($m -like '*Independent Flip*' -or $m -like 'Hardware: Legacy*') { $independent++ }
            elseif ($m -like 'Composed*') { $composed++ }
        }
    }
    if ($ft.Count -lt 10) { return $null }
    $sorted = $ft.ToArray(); [Array]::Sort($sorted)
    $totalMs = 0.0; foreach ($f in $ft) { $totalMs += $f }
    $median = Get-Percentile $sorted 50
    $p99 = Get-Percentile $sorted 99
    $p999 = Get-Percentile $sorted 99.9
    $hitches = 0; $freezes = 0; $even = 0
    foreach ($f in $ft) {
        if ($f -ge 2.0 * $median) { $hitches++ }
        if ($f -ge [math]::Max(4.0 * $median, 100.0)) { $freezes++ }
        if ([math]::Abs($f - $median) -le 0.2 * $median) { $even++ }
    }
    # Frames per wall-clock second, from the times between frames reaching the screen.
    $bins = @{}; $t = 0.0
    foreach ($f in $ft) { $k = [int][math]::Floor($t / 1000.0); if ($bins.ContainsKey($k)) { $bins[$k]++ } else { $bins[$k] = 1 }; $t += $f }
    $fullSeconds = [int][math]::Floor($t / 1000.0)
    $typicalFps = 1000.0 / $median
    $slow = 0; $nearSource = 0
    for ($k = 0; $k -lt $fullSeconds; $k++) {
        $n = 0; if ($bins.ContainsKey($k)) { $n = $bins[$k] }
        if ($n -lt (2.0 / 3.0) * $typicalFps) { $slow++ }
        if ($typicalFps -gt 45 -and $n -le 36) { $nearSource++ }
    }
    $untilSorted = $until.ToArray(); [Array]::Sort($untilSorted)
    $minutes = [math]::Max($totalMs / 60000.0, 0.01)
    $activePct = -1
    if (($independent + $composed) -gt 0) { $activePct = [math]::Round(100.0 * $independent / ($independent + $composed), 0) }
    $toScreen50 = -1; $toScreen95 = -1
    if ($untilSorted.Count -gt 0) { $toScreen50 = [math]::Round((Get-Percentile $untilSorted 50), 1); $toScreen95 = [math]::Round((Get-Percentile $untilSorted 95), 1) }
    [pscustomobject]@{
        Seconds        = [math]::Round($totalMs / 1000.0, 1)
        AvgFps         = [math]::Round($ft.Count / ($totalMs / 1000.0), 1)
        MedianMs       = [math]::Round($median, 2)
        P99Ms          = [math]::Round($p99, 2)
        Low1Fps        = [math]::Round(1000.0 / $p99, 1)
        Low01Fps       = [math]::Round(1000.0 / $p999, 1)
        EvenPct        = [math]::Round(100.0 * $even / $ft.Count, 1)
        HitchesPerMin  = [math]::Round($hitches / $minutes, 1)
        FreezesPerMin  = [math]::Round($freezes / $minutes, 2)
        LongestMs      = [math]::Round($sorted[$sorted.Count - 1], 1)
        SlowSeconds    = $slow
        SourceSeconds  = $nearSource
        NotShownPct    = [math]::Round(100.0 * $notShown / $rows.Count, 2)
        ActivePct      = $activePct
        ToScreenP50Ms  = $toScreen50
        ToScreenP95Ms  = $toScreen95
        Frames         = $ft.Count
    }
}

# The capture freezes his logs showed (two, ~16 s apart, in the first ~35 s after :00, :15, :30, :45): a
# recording window that touches [mark-15 s, mark+50 s] waits until it has passed.
function Get-QuarterHourWait([datetime]$Now, [int]$Lead, [int]$Length) {
    $start = $Now.AddSeconds($Lead)
    for ($guard = 0; $guard -lt 4; $guard++) {
        $end = $start.AddSeconds($Length)
        $first = $start.AddSeconds(-60)
        $mark = New-Object DateTime ($first.Year, $first.Month, $first.Day, $first.Hour, ([int]([math]::Floor($first.Minute / 15.0)) * 15), 0)
        $moved = $false
        while ($mark -le $end.AddSeconds(60)) {
            $badFrom = $mark.AddSeconds(-15); $badTo = $mark.AddSeconds(50)
            if ($start -lt $badTo -and $end -gt $badFrom) { $start = $badTo; $moved = $true; break }
            $mark = $mark.AddMinutes(15)
        }
        if (-not $moved) { break }
    }
    return [int][math]::Ceiling(($start - $Now.AddSeconds($Lead)).TotalSeconds)
}

# ---------------------------------------------------------------- PresentMon
function Start-PresentMon([string]$Csv, [int]$Seconds, [switch]$AllProcesses) {
    $pmArgs = @('--output_file', ('"{0}"' -f $Csv), '--timed', "$Seconds", '--terminate_after_timed',
                '--date_time', '--no_console_stats', '--stop_existing_session', '--session_name', 'PushFPS_AB')
    if (-not $AllProcesses) { $pmArgs = @('--process_name', 'PushFPS.exe') + $pmArgs }
    return (Start-Process -FilePath $PresentMon.Exe -ArgumentList $pmArgs -PassThru -WindowStyle Minimized)
}
function Wait-PresentMon($Process, [int]$Seconds) {
    $start = Get-Date
    while (-not $Process.HasExited) {
        Start-Sleep -Milliseconds 500
        if (((Get-Date) - $start).TotalSeconds -gt $Seconds + 60) { try { $Process.Kill() } catch { }; return -1 }
    }
    return $Process.ExitCode
}

# ---------------------------------------------------------------- PushFPS processes
function Get-PushFps([string]$Exe = '') {
    @(Get-Process -Name 'PushFPS' -ErrorAction SilentlyContinue | Where-Object { -not $Exe -or ($_.Path -and $_.Path -ieq $Exe) })
}
function Close-PushFps([switch]$Ask) {
    $running = @(Get-PushFps)
    if ($running.Count -eq 0) { return }
    if ($Ask) {
        Warn 'PushFPS is open. The test closes it normally (it saves its settings) and opens each version in turn.'
        Wait-Enter 'Press Enter to close PushFPS and start'
    }
    Step 'Closing PushFPS normally, so it saves its settings and logs...'
    foreach ($p in $running) { try { [void]$p.CloseMainWindow() } catch { } }
    for ($i = 0; $i -lt 30 -and @(Get-PushFps).Count -gt 0; $i++) { Start-Sleep -Seconds 1 }
    while (@(Get-PushFps).Count -gt 0) {
        Warn 'PushFPS is still open. Please close it yourself (its window, or the tray icon), then press Enter.'
        Wait-Enter 'Press Enter when PushFPS is closed'
    }
}
function Start-Build($Build) {
    # Through Explorer, so PushFPS runs with your normal rights (this window has administrator rights for PresentMon).
    $launched = Get-Date
    Start-Process -FilePath (Join-Path $env:WINDIR 'explorer.exe') -ArgumentList ('"{0}"' -f $Build.Exe)
    for ($i = 0; $i -lt 90; $i++) {
        if (@(Get-PushFps $Build.Exe).Count -gt 0) { return $launched }
        Start-Sleep -Seconds 1
    }
    Warn "$($Build.Name) did not start by itself. Start it yourself: $($Build.Exe)"
    Wait-Enter 'Press Enter when it is open'
    return $launched
}

# A copy of Package 20's settings files before the test (read only: nothing in its folder is changed).
function Save-SettingsCopy($Build, [string]$Session) {
    $names = @('ui-preferences.v1', 'capture-preferences.v1', 'last-applied.v1', 'ui-session.v1', 'presets.v1',
               'user-presets.v1', 'nr-presets.v1', 'color-looks.v1', 'veyra.ini', 'slipstream.ini')
    $to = Join-Path $Session ("settings-before-{0}" -f $Build.Key)
    $mine = $ResultsRoot + '\'
    foreach ($f in @(Get-ChildItem -Path $Build.Dir -Recurse -File -ErrorAction SilentlyContinue |
                     Where-Object { $names -contains $_.Name -and -not $_.FullName.StartsWith($mine, [StringComparison]::OrdinalIgnoreCase) })) {
        $rel = $f.FullName.Substring($Build.Dir.Length).TrimStart('\')
        $dest = Join-Path $to $rel
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dest) | Out-Null
        Copy-Item -LiteralPath $f.FullName -Destination $dest
    }
}

# What each build runs on, for the report: its version file and the NVIDIA frame generation runtime's file versions
# (official 3.2.0 and Package 20 install Veyra's 2.1.9 runtime package, official 4.7.1 Veyra's 2.2.1), and the
# graphics driver. No personal data: product names and version numbers only.
function Get-SessionFacts($Builds) {
    $lines = New-Object System.Collections.Generic.List[string]
    try {
        foreach ($v in @(Get-CimInstance -ClassName Win32_VideoController -ErrorAction Stop)) { $lines.Add("gpu=$($v.Name) driver=$($v.DriverVersion)") }
    } catch { $lines.Add('gpu=unknown') }
    try { $os = Get-CimInstance -ClassName Win32_OperatingSystem -ErrorAction Stop; $lines.Add("windows=$($os.Version)") } catch { }
    foreach ($b in $Builds) {
        $ver = Join-Path $b.Dir 'PushFPS-VERSION.txt'
        if (Test-Path $ver) { foreach ($l in @(Get-Content $ver -TotalCount 3)) { $lines.Add("$($b.Key) $l") } }
        $exeVer = (Get-Item $b.Exe).VersionInfo
        $lines.Add("$($b.Key) PushFPS.exe file=$($exeVer.FileVersion) product=$($exeVer.ProductVersion)")
        foreach ($dll in @(Get-ChildItem -Path (Join-Path $b.Dir 'runtime') -Recurse -File -Filter '*.dll' -ErrorAction SilentlyContinue |
                           Where-Object { $_.Name -match '^(nvVFX|NVVideoEffects)' })) {
            $lines.Add("$($b.Key) $($dll.FullName.Substring($b.Dir.Length).TrimStart('\')) $($dll.VersionInfo.FileVersion)")
        }
    }
    return $lines
}

# A build's own log files written since it was started, copied beside the measurements (outside its logs folder, so
# PushFPS's log rotation can never overwrite them). Called after every recording and again after the build is closed.
function Save-BuildLogs($Build, [string]$Session, [datetime]$Launched) {
    $logsFrom = Join-Path $Build.Dir 'logs'
    if (-not (Test-Path $logsFrom)) { return }
    $logsTo = Join-Path $Session ("logs-{0}" -f $Build.Key)
    New-Item -ItemType Directory -Force -Path $logsTo | Out-Null
    foreach ($f in @(Get-ChildItem -Path $logsFrom -File -Filter '*.log' | Where-Object { $_.LastWriteTime -ge $Launched.AddMinutes(-1) })) {
        try { Copy-Item -LiteralPath $f.FullName -Destination $logsTo -Force } catch { Warn "Could not copy $($f.Name): $($_.Exception.Message)" }
    }
}

# ---------------------------------------------------------------- the settings checklist
function Show-Checklist($Build, [string]$Source) {
    Step "Set up $($Build.Name) (each version keeps its own settings in its own folder):"
    Say  '    1. Your capture card (Elgato 4K S) as always: 4K, 30 FPS.'
    Say  '    2. HDR (RTX Video HDR) the same as when you play. AI picture enhancement OFF, upscaling and'
    Say  '       sharpening OFF.'
    Say  '    3. Frame generation: NVIDIA VFG at the quality you play with (Low in your latest log), the same in all'
    Say  '       three. Smoothness mode and the automatic / adaptive multiplier OFF.'
    Say  '    4. Smooth frame pacing ON. Lower delay / Predict OFF. NVIDIA low latency OFF.'
    Say  '    5. Everything optional OFF: Remove duplicate frames, Frame Pacing Repair, Live HUD Lock, HUD Guard,'
    Say  '       soft-edged crosshair, Crosshair Hold, Subtitle Hold, Keep the HUD sharp, Turn assist,'
    Say  '       Detail restore, Steadier fine detail, evidence crops. (Each version has only some of these.)'
    Say  '    6. Full screen on your gaming monitor. Do not use the other monitors during a recording.'
    switch ($Build.Key) {
        'P20'  { Say '    Package 20 keeps these test settings afterwards: turn your usual features back on when you play.' 'Cyan'
                 Say '    (A copy of its settings from before the test is saved with the results.)' 'Cyan' }
        'P21'  { Say '    Package 21 is official 4.7.1''s core in our build: set it up exactly like official 4.7.1.' 'Cyan' }
        'U320' { Say '    3.2.0 may offer an update to a newer version: ignore it (do not update this copy).' 'Cyan' }
        'U471' { Say '    4.7.1 has more optional features than 3.2.0; they are off unless you turn them on.' 'Cyan' }
    }
    if ($Source -eq 'clip') { Say '    Have your PS5 gameplay clip ready in the Media Gallery.' 'Cyan' }
}

# ---------------------------------------------------------------- one recording
function Invoke-Recording($Build, [string]$Mode, [string]$Source, [string]$Session) {
    $where = switch ($Mode) { 'Off' { 'Frame generation OFF' } '2X' { 'Frame generation ON, 2X (60 FPS)' } default { 'Frame generation ON, 3X (90 FPS)' } }
    while ($true) {
        Step "$($Build.Name), $Mode : in PushFPS set  $where"
        Wait-Enter 'Then come back here and press Enter'
        $wait = Get-QuarterHourWait (Get-Date) $LeadSeconds $RecordSeconds
        if ($wait -gt 0) {
            Warn "Your PC has a short hiccup every quarter hour (:00 :15 :30 :45). Waiting $wait s so this recording avoids it."
            for ($left = $wait; $left -gt 0; $left -= 10) { Write-Host ("    {0,3} s" -f $left); Start-Sleep -Seconds ([math]::Min(10, $left)) }
        }
        $what = 'click into PushFPS (full screen) and play as you normally do'
        if ($Source -eq 'clip') { $what = 'click into PushFPS (full screen), then at the high beep START THE CLIP on your PS5' }
        Say "    In $LeadSeconds s the recording starts: $what." 'White'
        Say "    It records for $RecordSeconds s; three low beeps mean it is over. Do not click this window or other monitors meanwhile." 'White'
        for ($left = $LeadSeconds; $left -gt 0; $left--) { if ($left -le 3) { Beep 660 120 }; Start-Sleep -Seconds 1 }
        $csv = Join-Path $Session ("{0}-{1}-{2}.csv" -f $Build.Key, $Mode, (Get-Date -Format 'HHmmss'))
        $start = Get-Date
        $pm = Start-PresentMon $csv $RecordSeconds
        Beep 1320 300
        $code = Wait-PresentMon $pm $RecordSeconds
        $end = Get-Date
        Beep 440 250; Start-Sleep -Milliseconds 150; Beep 440 250; Start-Sleep -Milliseconds 150; Beep 440 250
        "{0},{1},{2},{3},{4},{5}" -f $Build.Key, $Mode, $Source, $start.ToString('o'), $end.ToString('o'), (Split-Path -Leaf $csv) |
            Add-Content -Path (Join-Path $Session 'runs.csv')
        $stats = $null
        if (Test-Path $csv) { try { $stats = Get-RunStats $csv } catch { Warn "Could not read the measurement: $($_.Exception.Message)" } }
        if (-not $stats) {
            Warn "PresentMon recorded nothing from PushFPS for this run (exit code $code). Was PushFPS showing the picture?"
        } else {
            Say ("    Measured: {0} FPS on screen, 1% low {1} FPS, hitches {2}/min, longest {3} ms, active window {4} %" -f
                 $stats.AvgFps, $stats.Low1Fps, $stats.HitchesPerMin, $stats.LongestMs, $stats.ActivePct) 'White'
            if ($stats.ActivePct -ge 0 -and $stats.ActivePct -lt 90) { Warn 'PushFPS was not the active full-screen window for part of this run (Windows composed its picture).' }
        }
        $note = Read-Host '  Anything you noticed (for example "two stutters while driving")? Type it, or just press Enter'
        if ($note) { "{0},{1},{2}" -f $Build.Key, $Mode, ($note -replace ',', ';') | Add-Content -Path (Join-Path $Session 'notes.csv') }
        $again = Read-Host '  Press Enter for the next step, or type R and Enter to redo this recording'
        if ($again -notmatch '^[rR]') { return }
    }
}

# ---------------------------------------------------------------- report
function Get-LatestSession {
    if (-not (Test-Path $ResultsRoot)) { return $null }
    $d = Get-ChildItem -Path $ResultsRoot -Directory | Sort-Object -Property Name -Descending | Select-Object -First 1
    if ($d) { return $d.FullName } else { return $null }
}
function Write-Report([string]$Session) {
    $runsFile = Join-Path $Session 'runs.csv'
    if (-not (Test-Path $runsFile)) { throw "No runs in $Session" }
    $names = @{ P20 = 'Package 20'; P21 = 'Package 21'; U320 = 'Official 3.2.0'; U471 = 'Official 4.7.1'; OTHER = 'Another PushFPS' }
    $lines = New-Object System.Collections.Generic.List[string]
    $table = New-Object System.Collections.Generic.List[object]
    foreach ($line in @(Get-Content $runsFile)) {
        $f = $line.Split(',')
        if ($f.Count -lt 6) { continue }
        $csv = Join-Path $Session $f[5]
        if (-not (Test-Path $csv)) { continue }
        $s = $null
        try { $s = Get-RunStats $csv } catch { }
        if (-not $s) { continue }
        $name = $f[0]; if ($names.ContainsKey($f[0])) { $name = $names[$f[0]] }
        $table.Add([pscustomobject]@{ Build = $name; Mode = $f[1]; Source = $f[2]; Start = $f[3]; Stats = $s; File = $f[5] })
    }
    $fmt = '{0,-15} {1,-4} {2,-5} {3,6} {4,6} {5,7} {6,7} {7,7} {8,6} {9,7} {10,8} {11,9} {12,5} {13,6} {14,8} {15,8} {16,8}'
    $lines.Add('PushFPS side-by-side test, measured by Intel PresentMon 2.6.0 (frames as Windows put them on the screen)')
    $lines.Add("Session: $Session")
    $lines.Add('')
    $lines.Add(($fmt -f 'Build', 'Mode', 'Src', 'Secs', 'FPS', 'Med ms', 'P99 ms', '1% low', '0.1%', 'Even %', 'Hitch/m', 'Freeze/m', 'Slow', 'AtSrc', 'Long ms', 'NotShn%', 'Active%'))
    foreach ($r in $table) {
        $s = $r.Stats
        $lines.Add(($fmt -f $r.Build, $r.Mode, $r.Source, $s.Seconds, $s.AvgFps, $s.MedianMs, $s.P99Ms, $s.Low1Fps, $s.Low01Fps, $s.EvenPct,
            $s.HitchesPerMin, $s.FreezesPerMin, $s.SlowSeconds, $s.SourceSeconds, $s.LongestMs, $s.NotShownPct, $s.ActivePct))
    }
    $lines.Add('')
    $lines.Add('FPS = frames shown per second. Med / P99 ms = time between frames on screen, typical and 99th percentile.')
    $lines.Add('1% low / 0.1% = 1000 / the 99th / 99.9th percentile of that time. Even % = frames within 20 % of the typical time.')
    $lines.Add('Hitch = a frame shown at least twice the typical time; Freeze = at least 4x and at least 100 ms (per minute).')
    $lines.Add('Slow = seconds under two thirds of the typical rate. AtSrc = seconds at 36 FPS or less in a 2X / 3X run (back at')
    $lines.Add('the console rate). Long = the longest frame. NotShn% = frames sent but never shown. Active% = share presented as')
    $lines.Add('the active full-screen window (Independent Flip); lower means Windows composed it.')
    $out = Join-Path $Session 'report.txt'
    $lines | Set-Content -Path $out -Encoding UTF8
    @($table | ForEach-Object { $s = $_.Stats; [pscustomobject]@{ Build = $_.Build; Mode = $_.Mode; Source = $_.Source; Start = $_.Start; File = $_.File;
        Seconds = $s.Seconds; AvgFps = $s.AvgFps; MedianMs = $s.MedianMs; P99Ms = $s.P99Ms; Low1Fps = $s.Low1Fps; Low01Fps = $s.Low01Fps;
        EvenPct = $s.EvenPct; HitchesPerMin = $s.HitchesPerMin; FreezesPerMin = $s.FreezesPerMin; SlowSeconds = $s.SlowSeconds;
        SourceSeconds = $s.SourceSeconds; LongestMs = $s.LongestMs; NotShownPct = $s.NotShownPct; ActivePct = $s.ActivePct;
        ToScreenP50Ms = $s.ToScreenP50Ms; ToScreenP95Ms = $s.ToScreenP95Ms; Frames = $s.Frames } }) |
        Export-Csv -Path (Join-Path $Session 'summary.csv') -NoTypeInformation -Encoding UTF8
    $lines | ForEach-Object { Write-Host $_ }
    Say ''
    Say "  Saved: $out" 'Green'
}

# ---------------------------------------------------------------- the commands
function Invoke-Setup {
    Step 'PushFPS side-by-side test: setup'
    if (-not (Test-Path (Join-Path $ExpDir 'PushFPS.exe'))) { Warn "Package 20 was not found in $ExpDir. The test will leave it out." }
    Say '    This downloads, checks against their published SHA-256, and installs:'
    foreach ($o in $Official) { Say ("     - official PushFPS {0} ({1} MB) from github.com/DosukaSOL/PushFPS, into {2}" -f $o.Version, $o.SizeMB, $o.Dir) }
    Say ("     - Intel PresentMon 2.6.0 ({0} MB) from github.com/GameTechDev/PresentMon, into {1}" -f $PresentMon.SizeMB, $ToolsDir)
    Say '    Each official installer also downloads Veyra''s runtime package, as every PushFPS install does.'
    Say '    Nothing else on your PC is changed: no shortcuts, no settings of your Package 20.'
    if (-not (Ask-YesNo 'Download and install them now?')) { Say '  Nothing was done.'; return }
    New-Item -ItemType Directory -Force -Path $ToolsDir, $DownloadDir | Out-Null
    Step 'PresentMon'
    Save-Verified $PresentMon.Url $PresentMon.Exe $PresentMon.Sha256
    foreach ($o in $Official) {
        Step "Official PushFPS $($o.Version)"
        if (Test-Path (Join-Path $o.Dir 'PushFPS.exe')) { Say "    already installed in $($o.Dir)"; continue }
        $zip = Join-Path $DownloadDir ("PushFPS-{0}-win64.zip" -f $o.Version)
        Save-Verified $o.Url $zip $o.Sha256
        $unpacked = Join-Path $DownloadDir ("PushFPS-{0}" -f $o.Version)
        if (Test-Path $unpacked) { Remove-Item -Recurse -Force $unpacked }
        Expand-Archive -Path $zip -DestinationPath $unpacked -Force
        $installer = @(Get-ChildItem -Path $unpacked -Recurse -File -Filter 'Install-PushFPS.ps1' | Select-Object -First 1)
        if ($installer.Count -eq 0) { throw "Install-PushFPS.ps1 is not in $zip" }
        $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $installer[0].FullName, '-InstallDir', $o.Dir, '-Gpu', $Gpu,
                     '-NoShortcuts', '-NoLaunch', '-ExperimentalExtras', 'No') + $o.Extra
        & powershell.exe @argList
        if (-not (Test-Path (Join-Path $o.Dir 'PushFPS.exe'))) { throw "The official $($o.Version) installer did not finish (no PushFPS.exe in $($o.Dir))." }
        Remove-Item -Recurse -Force $unpacked -ErrorAction SilentlyContinue
        Say "    installed: $($o.Dir)"
    }
    Step 'Setup done. Next: 2-Run-Test.cmd'
}

function Invoke-Run {
    if (-not (Test-Admin)) {
        Say '  PresentMon needs administrator rights to see when Windows shows each frame. Asking once...'
        Start-Process -FilePath 'powershell.exe' -Verb RunAs -ArgumentList @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
            ('"{0}"' -f $PSCommandPath), '-Run', '-ProgramsDir', ('"{0}"' -f $Programs))
        return
    }
    Step 'PushFPS side-by-side test'
    if (-not (Test-Path $PresentMon.Exe) -or (Get-Sha256 $PresentMon.Exe) -ne $PresentMon.Sha256) { throw 'PresentMon is missing: run 1-Setup.cmd first.' }
    $builds = @(Get-Builds | Where-Object { Test-Path $_.Exe })
    foreach ($b in @(Get-Builds | Where-Object { -not (Test-Path $_.Exe) })) { Warn "$($b.Name) is not installed ($($b.Exe)); it is left out." }
    if ($builds.Count -eq 0) { throw 'No PushFPS to test.' }
    Say '    Source for every recording:'
    Say '     1  the same gameplay clip played from your PS5''s Media Gallery (recommended: every run sees the same frames)'
    Say '     2  live play (same place and the same kind of movement each time)'
    $src = ''
    while (@('1', '2') -notcontains $src) { $src = Read-Host '  Choose 1 or 2' }
    $source = 'live'; if ($src -eq '1') { $source = 'clip' }
    $session = Join-Path $ResultsRoot (Get-Date -Format 'yyyy-MM-dd_HHmm')
    New-Item -ItemType Directory -Force -Path $session | Out-Null
    @("started=$((Get-Date).ToString('o')) source=$source builds=$(($builds | ForEach-Object { $_.Key }) -join ' ') recordSeconds=$RecordSeconds") +
        @(Get-SessionFacts $builds) | Set-Content -Path (Join-Path $session 'session.txt')
    Say "    Results go to $session" 'Cyan'
    Say ("    {0} versions x Off, 2X, 3X, {1} s each: about {2} minutes with the set-up and waits." -f $builds.Count, $RecordSeconds, [int]($builds.Count * 3 * ($RecordSeconds + 60) / 60 + 10))
    Close-PushFps -Ask
    foreach ($b in $builds) {
        if ($b.Key -eq 'P20') { Save-SettingsCopy $b $session }
        $launched = Start-Build $b
        Show-Checklist $b $source
        Wait-Enter 'Press Enter here when it is set up and the picture plays'
        foreach ($mode in @('Off', '2X', '3X')) { Invoke-Recording $b $mode $source $session; Save-BuildLogs $b $session $launched }
        Close-PushFps
        Save-BuildLogs $b $session $launched
    }
    Step 'All recordings done.'
    Write-Report $session
    Say '  Tell Claude: "the side-by-side test is done". The results are in your PushFPS-slipstream-exp folder.' 'Green'
    Wait-Enter 'Press Enter to close this window'
}

# Two minutes of the PushFPS that is running right now, exactly as it is set up: nothing is closed, started or
# changed. Needs only PresentMon (downloaded and checked here when it is missing).
function Invoke-Quick {
    if (-not (Test-Admin)) {
        Say '  PresentMon needs administrator rights to see when Windows shows each frame. Asking once...'
        Start-Process -FilePath 'powershell.exe' -Verb RunAs -ArgumentList @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
            ('"{0}"' -f $PSCommandPath), '-Quick', '-ProgramsDir', ('"{0}"' -f $Programs))
        return
    }
    Step 'Quick measurement of the PushFPS that is running now (2 minutes)'
    New-Item -ItemType Directory -Force -Path $ToolsDir | Out-Null
    Save-Verified $PresentMon.Url $PresentMon.Exe $PresentMon.Sha256
    $running = @(Get-PushFps)
    if ($running.Count -eq 0) { throw 'PushFPS is not running. Start it, let the game play at 3X, then run this again.' }
    $proc = $running[0]
    $build = $null
    foreach ($b in @(Get-Builds)) { if ($proc.Path -and $proc.Path -ieq $b.Exe) { $build = $b } }
    if (-not $build) { $build = [pscustomobject]@{ Key = 'OTHER'; Name = 'Another PushFPS'; Dir = (Split-Path -Parent $proc.Path); Exe = $proc.Path } }
    New-Item -ItemType Directory -Force -Path $ResultsRoot | Out-Null
    $session = Join-Path $ResultsRoot ('quick-' + (Get-Date -Format 'yyyy-MM-dd_HHmmss'))
    New-Item -ItemType Directory -Force -Path $session | Out-Null
    @("started=$((Get-Date).ToString('o')) source=quick builds=$($build.Key) recordSeconds=120") + @(Get-SessionFacts @($build)) | Set-Content -Path (Join-Path $session 'session.txt')
    Say "    Measuring: $($build.Name)  ($($build.Exe))" 'Cyan'
    $wait = Get-QuarterHourWait (Get-Date) 15 120
    if ($wait -gt 0) {
        Warn "Your PC has a short hiccup every quarter hour (:00 :15 :30 :45). Waiting $wait s so the recording avoids it."
        for ($left = $wait; $left -gt 0; $left -= 10) { Write-Host ("    {0,3} s" -f $left); Start-Sleep -Seconds ([math]::Min(10, $left)) }
    }
    Say '    In 15 s the recording starts. Click into PushFPS now and play as you normally do, for 2 minutes.' 'White'
    Say '    Three low beeps mean it is over. Do not click this window or other monitors meanwhile.' 'White'
    for ($left = 15; $left -gt 0; $left--) { if ($left -le 3) { Beep 660 120 }; Start-Sleep -Seconds 1 }
    $csv = Join-Path $session ("{0}-now-{1}.csv" -f $build.Key, (Get-Date -Format 'HHmmss'))
    $start = Get-Date
    $pm = Start-PresentMon $csv 120
    Beep 1320 300
    $code = Wait-PresentMon $pm 120
    $end = Get-Date
    Beep 440 250; Start-Sleep -Milliseconds 150; Beep 440 250; Start-Sleep -Milliseconds 150; Beep 440 250
    "{0},{1},{2},{3},{4},{5}" -f $build.Key, 'now', 'quick', $start.ToString('o'), $end.ToString('o'), (Split-Path -Leaf $csv) | Add-Content -Path (Join-Path $session 'runs.csv')
    Save-BuildLogs $build $session $start.AddMinutes(-30)
    if (-not (Test-Path $csv)) { throw "PresentMon recorded nothing from PushFPS (exit code $code). Was the picture playing?" }
    Write-Report $session
    $note = Read-Host '  What did it look like during these 2 minutes (smooth, stutter, ...)? Type it, or just press Enter'
    if ($note) { "{0},{1},{2}" -f $build.Key, 'now', ($note -replace ',', ';') | Add-Content -Path (Join-Path $session 'notes.csv') }
    Say '  Tell Claude: "the quick measurement is done".' 'Green'
    Wait-Enter 'Press Enter to close this window'
}

function Invoke-Remove {
    Step 'Remove the official copies installed by this kit'
    foreach ($o in $Official) {
        if (-not (Test-Path $o.Dir)) { continue }
        if (-not (Ask-YesNo "Remove $($o.Dir)?")) { continue }
        if (@(Get-PushFps (Join-Path $o.Dir 'PushFPS.exe')).Count -gt 0) { Warn 'It is running: close it first.'; continue }
        Remove-Item -Recurse -Force $o.Dir
        Say "    removed $($o.Dir)"
    }
}

# Build machine only: PresentMon with this kit's exact arguments while official 4.7.1 starts, then the CSV's columns.
function Invoke-Probe {
    $exe = Join-Path $Official[1].Dir 'PushFPS.exe'
    if (-not (Test-Path $exe)) { throw "official 4.7.1 is not installed in $($Official[1].Dir)" }
    if (-not (Test-Path $PresentMon.Exe)) { throw 'PresentMon is missing' }
    if (-not (Test-Admin)) { throw 'the probe needs administrator rights (PresentMon)' }
    $csv = Join-Path ([IO.Path]::GetTempPath()) 'ab-probe.csv'
    if (Test-Path $csv) { Remove-Item -Force $csv }
    $pm = Start-PresentMon $csv 30
    Start-Sleep -Seconds 3
    $app = Start-Process -FilePath $exe -PassThru
    $code = Wait-PresentMon $pm 30
    Write-Host "PresentMon exit code (PushFPS.exe only): $code"
    $app.Refresh()
    Write-Host "PushFPS: exited=$($app.HasExited) window='$(if (-not $app.HasExited) { $app.MainWindowTitle })'"
    try { [void]$app.CloseMainWindow() } catch { }
    if (-not $app.WaitForExit(30000)) { try { $app.Kill() } catch { } }
    if ($code -ne 0) { throw "PresentMon failed (exit code $code)" }
    if (-not (Test-Path $csv)) {
        Write-Host 'PushFPS presented no frames on this machine (no display); checking the file format with every process instead.'
        $pm = Start-PresentMon $csv 15 -AllProcesses
        $code = Wait-PresentMon $pm 15
        Write-Host "PresentMon exit code (all processes): $code"
        if ($code -ne 0) { throw "PresentMon failed (exit code $code)" }
        if (-not (Test-Path $csv)) { Write-Host 'No process presented a frame on this machine: the arguments were accepted; the file format is unchecked.'; Write-Host 'PROBE OK (arguments only)'; return }
    }
    $header = (Get-Content -Path $csv -TotalCount 1)
    Write-Host "Header: $header"
    $cols = @($header.Split(',') | ForEach-Object { $_.Trim([char]0xFEFF, ' ') })
    foreach ($need in 'Application', 'SwapChainAddress', 'PresentMode', 'MsBetweenDisplayChange', 'MsUntilDisplayed') {
        if ($cols -notcontains $need) { throw "the PresentMon file has no $need column" }
    }
    $rows = @(Import-Csv -Path $csv)
    Write-Host "Rows: $($rows.Count)"
    $rows | Select-Object -First 5 | Format-Table -AutoSize Application, SwapChainAddress, PresentMode, MsBetweenPresents, MsBetweenDisplayChange, MsUntilDisplayed | Out-String | Write-Host
    $s = Get-RunStats $csv
    if ($s) { $s | Format-List | Out-String | Write-Host } else { Write-Host 'Fewer than 10 frames on screen: no statistics (expected on a machine without a display).' }
    Write-Host 'PROBE OK'
}

function Invoke-SelfTest {
    $script:SelfTestFailures = 0
    function Check([bool]$Ok, [string]$What) { if ($Ok) { Write-Host "PASS $What" } else { Write-Host "FAIL $What"; $script:SelfTestFailures++ } }
    $inv = [Globalization.CultureInfo]::InvariantCulture
    # PresentMon 2.6.0's default header with --date_time (CsvOutput.cpp WriteCsvHeader<FrameMetrics>, display tracked).
    $head = 'Application,ProcessID,SwapChainAddress,PresentRuntime,SyncInterval,PresentFlags,AllowsTearing,PresentMode,TimeInDateTime,' +
            'MsBetweenSimulationStart,MsBetweenPresents,MsBetweenDisplayChange,MsInPresentAPI,MsRenderPresentLatency,MsUntilDisplayed,' +
            'CPUStartDateTime,MsBetweenAppStart,MsCPUBusy,MsCPUWait,MsGPULatency,MsGPUTime,MsGPUBusy,MsGPUWait,MsAnimationError,AnimationTime,MsFlipDelay'
    function Row([string]$Chain, [string]$Mode, [string]$Shown, [string]$Until) {
        "PushFPS.exe,42,$Chain,DXGI,1,0,0,$Mode,2026-12-7 12:00:00.000000000,NA,11.11,$Shown,0.1,1.0,$Until,2026-12-7 12:00:00.000000000,11.11,1,10,0,1,1,0,NA,0,0"
    }
    $tmp = Join-Path ([IO.Path]::GetTempPath()) ("ab-selftest-" + [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $tmp | Out-Null
    # 60 s of 3X: 11.111 ms frames, every 300th held 44.4 ms, every 500th never shown, plus a menu swap chain.
    $csv = Join-Path $tmp 'P20-3X-000000.csv'
    $sb = New-Object System.Text.StringBuilder
    [void]$sb.AppendLine($head)
    $total = 0.0; $i = 0
    while ($total -lt 60000.0) {
        $i++
        if ($i % 500 -eq 0) { [void]$sb.AppendLine((Row '0x0000A' 'Hardware: Independent Flip' 'NA' 'NA')); continue }
        $d = 11.111; if ($i % 300 -eq 0) { $d = 44.444 }
        $total += $d
        [void]$sb.AppendLine((Row '0x0000A' 'Hardware: Independent Flip' $d.ToString($inv) '8.5'))
        if ($i % 30 -eq 0) { [void]$sb.AppendLine((Row '0x0000B' 'Composed: Flip' '333.3' '20.0')) }
    }
    [IO.File]::WriteAllText($csv, $sb.ToString())
    $s = Get-RunStats $csv
    Check ($null -ne $s) 'stats computed'
    Check ([math]::Abs($s.MedianMs - 11.11) -lt 0.02) "median 11.11 ms (got $($s.MedianMs))"
    Check ([math]::Abs($s.AvgFps - 89.3) -lt 0.3) "average 89.3 FPS with one frame in 300 held 4x (got $($s.AvgFps))"
    Check ([math]::Abs($s.HitchesPerMin - 14.0) -lt 1.0) "14 hitches per minute (got $($s.HitchesPerMin))"
    Check ($s.FreezesPerMin -eq 0) "no freezes (got $($s.FreezesPerMin))"
    Check ($s.NotShownPct -gt 0.1 -and $s.NotShownPct -lt 0.3) "not shown about 0.19 % (got $($s.NotShownPct))"
    Check ($s.ActivePct -eq 100) "menu swap chain left out, all independent flip (got $($s.ActivePct))"
    Check ($s.ToScreenP95Ms -eq 8.5) "present to screen 8.5 ms (got $($s.ToScreenP95Ms))"
    Check ([math]::Abs($s.Low1Fps - 90.0) -lt 0.2) "1% low 90 FPS: the long frames are 0.27 % (got $($s.Low1Fps))"
    Check ([math]::Abs($s.Low01Fps - 22.5) -lt 0.2) "0.1% low = 1000 / 44.4 ms (got $($s.Low01Fps))"
    Check ($s.EvenPct -gt 99.5) "even share 99.7 % (got $($s.EvenPct))"
    Check ($s.SlowSeconds -eq 0 -and $s.SourceSeconds -eq 0) "no slow seconds (got $($s.SlowSeconds) / $($s.SourceSeconds))"
    Check ($s.Frames -eq 5359) "5359 frames on screen (got $($s.Frames))"
    # One 400 ms freeze and two seconds at 30 FPS (frames 33.3 ms apart), so one whole second falls inside.
    $csv2 = Join-Path $tmp 'U320-3X-000000.csv'
    $sb2 = New-Object System.Text.StringBuilder
    [void]$sb2.AppendLine($head)
    for ($k = 0; $k -lt 2700; $k++) {
        $d = 11.111
        if ($k -eq 1000) { $d = 400.0 }
        if ($k -ge 2000 -and $k -lt 2060) { $d = 33.333 }
        [void]$sb2.AppendLine((Row '0x0000C' 'Composed: Flip' $d.ToString($inv) '20.0'))
    }
    [IO.File]::WriteAllText($csv2, $sb2.ToString())
    $s2 = Get-RunStats $csv2
    Check ($s2.FreezesPerMin -gt 1.5 -and $s2.LongestMs -eq 400) "a 400 ms freeze is counted (got $($s2.FreezesPerMin)/min, longest $($s2.LongestMs))"
    Check ($s2.SlowSeconds -eq 3 -and $s2.SourceSeconds -eq 1) "3 slow seconds, 1 at the source rate (got $($s2.SlowSeconds) / $($s2.SourceSeconds))"
    Check ($s2.ActivePct -eq 0) "composed run: active 0 % (got $($s2.ActivePct))"
    # Quarter hours.
    $w = Get-QuarterHourWait (Get-Date '2026-12-07 10:13:30') 20 180
    Check ($w -eq 120) "a recording 10:13:50-10:16:50 waits until 10:15:50 (got $w s)"
    $w = Get-QuarterHourWait (Get-Date '2026-12-07 10:16:00') 20 180
    Check ($w -eq 0) "a recording 10:16:20-10:19:20 does not wait (got $w s)"
    $w = Get-QuarterHourWait (Get-Date '2026-12-07 10:11:20') 20 180
    Check ($w -eq 0) "a recording 10:11:40-10:14:40 ends before 10:14:45 (got $w s)"
    $w = Get-QuarterHourWait (Get-Date '2026-12-07 23:57:00') 20 180
    Check ($w -eq 210) "across midnight: waits until 00:00:50 (got $w s)"
    # Report from a session folder.
    $sess = Join-Path $tmp 'session'
    New-Item -ItemType Directory -Force -Path $sess | Out-Null
    Copy-Item $csv (Join-Path $sess 'P20-3X-000000.csv')
    Copy-Item $csv2 (Join-Path $sess 'U320-3X-000000.csv')
    @('P20,3X,clip,2026-12-07T12:00:00,2026-12-07T12:03:00,P20-3X-000000.csv',
      'U320,3X,clip,2026-12-07T12:10:00,2026-12-07T12:13:00,U320-3X-000000.csv') | Set-Content (Join-Path $sess 'runs.csv')
    Write-Report $sess
    Check (Test-Path (Join-Path $sess 'report.txt')) 'report.txt written'
    $sum = @(Import-Csv (Join-Path $sess 'summary.csv'))
    Check ($sum.Count -eq 2) "summary.csv has both runs (got $($sum.Count))"
    Check ($sum[1].Build -eq 'Official 3.2.0') "build names in the summary (got $($sum[1].Build))"
    Remove-Item -Recurse -Force $tmp
    if ($script:SelfTestFailures -gt 0) { Write-Host "SELFTEST FAILED: $($script:SelfTestFailures)"; exit 1 }
    Write-Host 'SELFTEST OK'
}

try {
    if ($SelfTest) { Invoke-SelfTest }
    elseif ($Probe) { Invoke-Probe }
    elseif ($Setup) { Invoke-Setup; if (-not $Yes) { Wait-Enter 'Press Enter to close this window' } }
    elseif ($Run) { Invoke-Run }
    elseif ($Quick) { Invoke-Quick }
    elseif ($Report) {
        if (-not $SessionDir) { $SessionDir = Get-LatestSession }
        if (-not $SessionDir) { throw "No test results in $ResultsRoot yet." }
        Write-Report $SessionDir
        Wait-Enter 'Press Enter to close this window'
    }
    elseif ($Remove) { Invoke-Remove; Wait-Enter 'Press Enter to close this window' }
    else { Get-Help $PSCommandPath }
} catch {
    Write-Host ''
    Write-Host "  Stopped: $($_.Exception.Message)" -ForegroundColor Red
    Write-Host "  ($($_.InvocationInfo.PositionMessage))" -ForegroundColor DarkGray
    if (-not $Yes -and -not $SelfTest -and -not $Probe) { [void](Read-Host '  Press Enter to close this window') }
    exit 1
}
