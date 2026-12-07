<#
  PushFPS quarter-hour check: a READ-ONLY list of Windows scheduled tasks.

  The logs show two short freezes of the whole PC in the first ~35 s after :00, :15, :30 and :45. This script
  only reads: the scheduled tasks (name, what they start, when they repeat, when they last ran) and, if Windows
  keeps it, the Task Scheduler's own history of the last 24 hours. It changes nothing: no task is disabled,
  enabled, run or edited, and the history log is not switched on if it is off.

  Output: <PushFPS-slipstream-exp>\ab-results\scheduled-tasks\  report.txt, tasks.csv, history.csv
  Nothing is uploaded. Works with Windows PowerShell 5.1 and PowerShell 7. ASCII only.
#>
[CmdletBinding()]
param(
    [string]$OutDir = '',
    [switch]$NoElevate,
    [switch]$Yes
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

if (-not $OutDir) { $OutDir = Join-Path $env:LOCALAPPDATA 'Programs\PushFPS-slipstream-exp\ab-results\scheduled-tasks' }

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return ([Security.Principal.WindowsPrincipal]$id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
function Get-SecondsAfterQuarter([datetime]$Time) { return (($Time.Minute % 15) * 60 + $Time.Second) }
function ConvertTo-Seconds([string]$Iso) {
    if (-not $Iso) { return 0 }
    try { return [int][System.Xml.XmlConvert]::ToTimeSpan($Iso).TotalSeconds } catch { return 0 }
}
function Get-Prop($Object, [string]$Name) {
    if ($null -eq $Object) { return $null }
    $p = $Object.PSObject.Properties[$Name]
    if ($p) { return $p.Value } else { return $null }
}

try {
    if (-not (Test-Admin) -and -not $NoElevate) {
        Write-Host '  Windows shows some scheduled tasks only to an administrator. Asking once (read-only either way)...'
        try {
            Start-Process -FilePath 'powershell.exe' -Verb RunAs -ArgumentList @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
                ('"{0}"' -f $PSCommandPath), '-NoElevate', '-OutDir', ('"{0}"' -f $OutDir))
            return
        } catch { Write-Host '  Not allowed: listing what a normal user can see.' -ForegroundColor Yellow }
    }
    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
    $me = [Environment]::UserName
    $now = Get-Date
    Write-Host '  Reading the scheduled tasks (read-only)...'
    $rows = New-Object System.Collections.Generic.List[object]
    foreach ($t in @(Get-ScheduledTask)) {
        $info = $null
        try { $info = Get-ScheduledTaskInfo -InputObject $t -ErrorAction Stop } catch { }
        $actions = @(foreach ($a in @($t.Actions)) {
            if ($null -eq $a) { continue }
            $exe = Get-Prop $a 'Execute'
            if ($exe) { ("{0} {1}" -f $exe, (Get-Prop $a 'Arguments')).Trim() }
            else { "handler:" + (Get-Prop $a 'ClassId') }
        }) -join ' | '
        $trig = New-Object System.Collections.Generic.List[string]
        $minRepeat = 0; $quarter = $false
        foreach ($g in @($t.Triggers)) {
            if ($null -eq $g) { continue }
            $kind = $g.CimClass.CimClassName -replace '^MSFT_Task', '' -replace 'Trigger$', ''
            $start = [string](Get-Prop $g 'StartBoundary')
            $rep = Get-Prop $g 'Repetition'
            $interval = [string](Get-Prop $rep 'Interval')
            $sec = ConvertTo-Seconds $interval
            $enabled = Get-Prop $g 'Enabled'
            $text = $kind
            if ($start) { $text += " start=$start" }
            if ($interval) { $text += " every=$interval" }
            if ($enabled -eq $false) { $text += ' (off)' }
            $trig.Add($text)
            if ($sec -gt 0 -and $enabled -ne $false) {
                if ($minRepeat -eq 0 -or $sec -lt $minRepeat) { $minRepeat = $sec }
                # A repetition that lands on every quarter hour: 15 minutes or a whole divisor of it.
                if (900 % $sec -eq 0) { $quarter = $true }
            }
        }
        $last = Get-Prop $info 'LastRunTime'; $next = Get-Prop $info 'NextRunTime'
        $lastAfter = -1; $lastText = ''; $nextText = ''; $lastAgeHours = -1
        if ($last -and $last.Year -gt 2000) { $lastAfter = Get-SecondsAfterQuarter $last; $lastText = $last.ToString('yyyy-MM-dd HH:mm:ss'); $lastAgeHours = [int]($now - $last).TotalHours }
        if ($next -and $next.Year -gt 2000) { $nextText = $next.ToString('yyyy-MM-dd HH:mm:ss') }
        $who = [string](Get-Prop $t.Principal 'UserId')
        if (-not $who) { $who = [string](Get-Prop $t.Principal 'GroupId') }
        if ($who -and $who -match [regex]::Escape($me)) { $who = 'you' }
        $rows.Add([pscustomobject]@{
            Task = ($t.TaskPath + $t.TaskName); State = [string]$t.State; RunsAs = $who
            RepeatsEverySeconds = $minRepeat; OnEveryQuarterHour = $quarter
            LastRun = $lastText; LastRunSecondsAfterQuarter = $lastAfter; LastRunHoursAgo = $lastAgeHours; NextRun = $nextText
            LastResult = (Get-Prop $info 'LastTaskResult'); Triggers = ($trig -join ' ; '); Starts = $actions
        })
    }
    $rows | Sort-Object Task | Export-Csv -Path (Join-Path $OutDir 'tasks.csv') -NoTypeInformation -Encoding UTF8

    # The Task Scheduler's own history, only if Windows already keeps it.
    $history = New-Object System.Collections.Generic.List[object]
    $historyState = 'not available'
    try {
        $log = Get-WinEvent -ListLog 'Microsoft-Windows-TaskScheduler/Operational' -ErrorAction Stop
        if (-not $log.IsEnabled) { $historyState = 'off (Windows default); left off' }
        else {
            $historyState = 'on'
            $events = @(Get-WinEvent -FilterHashtable @{ LogName = 'Microsoft-Windows-TaskScheduler/Operational'; Id = 100, 129, 200; StartTime = $now.AddHours(-24) } -ErrorAction SilentlyContinue)
            foreach ($e in $events) {
                $name = ''
                if ($e.Properties.Count -gt 0) { $name = [string]$e.Properties[0].Value }
                $what = ''
                if ($e.Id -eq 129 -and $e.Properties.Count -gt 1) { $what = [string]$e.Properties[1].Value }
                if ($e.Id -eq 200 -and $e.Properties.Count -gt 1) { $what = [string]$e.Properties[1].Value }
                $tc = $e.TimeCreated
                $history.Add([pscustomobject]@{ Time = $tc.ToString('yyyy-MM-dd HH:mm:ss.fff'); SecondsAfterQuarter = (Get-SecondsAfterQuarter $tc)
                    Quarter = ("{0} {1:00}:{2:00}" -f $tc.ToString('yyyy-MM-dd'), $tc.Hour, ([int][math]::Floor($tc.Minute / 15.0) * 15))
                    Event = $e.Id; Task = $name; Detail = $what })
            }
        }
    } catch { $historyState = "not readable: $($_.Exception.Message)" }
    if ($history.Count -gt 0) { $history | Export-Csv -Path (Join-Path $OutDir 'history.csv') -NoTypeInformation -Encoding UTF8 }

    $lines = New-Object System.Collections.Generic.List[string]
    $lines.Add("PushFPS quarter-hour check, read-only. Made $($now.ToString('yyyy-MM-dd HH:mm:ss')) administrator=$(Test-Admin)")
    $lines.Add("Scheduled tasks seen: $($rows.Count). Task Scheduler history: $historyState.")
    $lines.Add('')
    $lines.Add('A. Tasks that repeat on every quarter hour (every 15 minutes or a whole divisor of it), not disabled:')
    $a = @($rows | Where-Object { $_.OnEveryQuarterHour -and $_.State -ne 'Disabled' } | Sort-Object RepeatsEverySeconds, Task)
    if ($a.Count -eq 0) { $lines.Add('   none') }
    foreach ($r in $a) {
        $lines.Add("   [$($r.State)] $($r.Task)   every $($r.RepeatsEverySeconds) s   last run $($r.LastRun) (+$($r.LastRunSecondsAfterQuarter) s after a quarter)   runs as $($r.RunsAs)")
        $lines.Add("        starts: $($r.Starts)")
        $lines.Add("        when:   $($r.Triggers)")
    }
    $lines.Add('')
    $lines.Add('B. Other tasks that ran in the last 48 hours and began within 40 s after a quarter hour (one run can be chance):')
    $b = @($rows | Where-Object { -not $_.OnEveryQuarterHour -and $_.LastRunSecondsAfterQuarter -ge 0 -and $_.LastRunSecondsAfterQuarter -le 40 -and
                                  $_.LastRunHoursAgo -ge 0 -and $_.LastRunHoursAgo -le 48 } | Sort-Object LastRun -Descending)
    if ($b.Count -eq 0) { $lines.Add('   none') }
    foreach ($r in $b) {
        $lines.Add("   [$($r.State)] $($r.Task)   last run $($r.LastRun) (+$($r.LastRunSecondsAfterQuarter) s)   repeats every $($r.RepeatsEverySeconds) s   runs as $($r.RunsAs)")
        $lines.Add("        starts: $($r.Starts)")
    }
    $lines.Add('')
    $lines.Add('C. Task Scheduler history of the last 24 hours: starts per task, and how many began within 40 s after a quarter hour')
    if ($history.Count -eq 0) { $lines.Add("   no history ($historyState)") }
    else {
        $starts = @($history | Where-Object { $_.Event -eq 100 })
        foreach ($g in @($starts | Group-Object Task | Sort-Object Count -Descending | Select-Object -First 40)) {
            $near = @($g.Group | Where-Object { $_.SecondsAfterQuarter -le 40 }).Count
            $quarters = @($g.Group | Where-Object { $_.SecondsAfterQuarter -le 40 } | ForEach-Object { $_.Quarter } | Sort-Object -Unique).Count
            $lines.Add(("   {0,5} starts, {1,5} within 40 s after a quarter ({2} different quarter hours)   {3}" -f $g.Count, $near, $quarters, $g.Name))
        }
    }
    $lines.Add('')
    $lines.Add('Nothing was changed on this PC. tasks.csv holds every task; history.csv the history (if any).')
    $lines | Set-Content -Path (Join-Path $OutDir 'report.txt') -Encoding UTF8
    $lines | ForEach-Object { Write-Host $_ }
    Write-Host ''
    Write-Host "  Saved in $OutDir" -ForegroundColor Green
    Write-Host '  Tell Claude: "the task check is done".' -ForegroundColor Green
    if (-not $Yes) { [void](Read-Host '  Press Enter to close this window') }
} catch {
    Write-Host ''
    Write-Host "  Stopped: $($_.Exception.Message)" -ForegroundColor Red
    Write-Host "  ($($_.InvocationInfo.PositionMessage))" -ForegroundColor DarkGray
    if (-not $Yes) { [void](Read-Host '  Press Enter to close this window') }
    exit 1
}
