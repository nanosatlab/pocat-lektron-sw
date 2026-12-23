<#
.SYNOPSIS
Captures the output of the on-target test campaign from a serial port (or replays a saved log) and reports PASS or FAIL.

.DESCRIPTION
Opens the serial port (the Nucleo ST-LINK virtual COM port, 115200 8N1), prints every line it
receives, saves it to a log file and follows the TT: protocol described in
include/target_test/target_test.h (TS-11 of test/README.md).

Rules:
  * Lines before the first TT:BEGIN are ignored. A TT:CASE or TT:END seen before it (the board's
    repeated TT:SUMMARY of an old run, for example) gives a warning and is never evaluated.
  * The first TT:BEGIN after a TT:REBOOT is a planned reboot (the board prints a TT:INFO line
    between them). A TT:BEGIN without it, with the same run id, is an unplanned reset: it is counted
    and the capture goes on. A TT:BEGIN with a new run id starts a new run (the board was reset by
    hand or powered again): results are cleared.
  * TT:FATAL stack_overflow is recorded and the capture goes on (the watchdog resets the board and
    the next boot reports the case as FAIL). Any other TT:FATAL ends the capture with code 2.
  * TT:END decides the result. TT:SUMMARY lines are ignored.
  * The campaign can take several minutes: the idle timeout counts from the last line received.

Exit codes:
  0  TT:END result=PASS after a TT:BEGIN, with no unplanned resets
  1  TT:END result=FAIL, or PASS with unplanned resets (the failing TT:CASE lines are printed again)
  2  incomplete: idle or total timeout, a non-recoverable TT:FATAL, or the replay file ended without TT:END
  3  the serial port could not be opened (or the replay file does not exist)

The CSV (-Csv) has one row per TT:CASE: run, boot, suite, case, result, ms, req, twin, inj, kb, details.

.PARAMETER Port
Name of the COM port, for example COM5 (Device Manager > Ports, "STMicroelectronics STLink Virtual COM Port"). Not needed with -ReplayFile.

.PARAMETER Baud
Baud rate. Default 115200.

.PARAMETER Log
Path of the log file. Default: build_target_test\<yyyyMMdd_HHmmss>_tt.log (the evidence file of TS-12: rename it <date>_<tag>_<suites>.log).

.PARAMETER Csv
Path of a CSV file with one row per case. Default: none.

.PARAMETER IdleTimeoutSec
Seconds without any line before giving up. Default 240: a case prints nothing until it ends, and the
longest time limit of a case is 180 s.

.PARAMETER TotalTimeoutSec
Seconds in total before giving up. Default 0 (no limit).

.PARAMETER ReplayFile
Reads the lines of a saved log instead of a serial port, with the same rules. Used to test this script.

.EXAMPLE
.\tools\tt_capture.ps1 -Port COMx -Csv build_target_test\run.csv

.EXAMPLE
.\tools\tt_capture.ps1 -ReplayFile build_target_test\old.log
#>
param(
    [string]$Port,
    [int]$Baud = 115200,
    [string]$Log = ("build_target_test\{0}_tt.log" -f (Get-Date -Format "yyyyMMdd_HHmmss")),
    [string]$Csv = "",
    [int]$IdleTimeoutSec = 240,
    [int]$TotalTimeoutSec = 0,
    [string]$ReplayFile = ""
)

# ---- Source of lines ----
$sp = $null
$replay = $null
if ($ReplayFile -ne "") {
    if (-not (Test-Path $ReplayFile)) {
        Write-Host "ERROR: replay file not found: $ReplayFile"
        exit 3
    }
    $replay = New-Object System.Collections.Generic.Queue[string]
    foreach ($l in (Get-Content -Path $ReplayFile)) { $replay.Enqueue($l) }
}
else {
    if ($Port -eq "") {
        Write-Host "ERROR: give -Port COMx (or -ReplayFile)"
        exit 3
    }
    $sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, ([System.IO.Ports.Parity]::None), 8, ([System.IO.Ports.StopBits]::One)
    $sp.ReadTimeout = 1000
    $sp.NewLine = "`n"
    try { $sp.Open() }
    catch {
        Write-Host "ERROR: cannot open $Port : $($_.Exception.Message)"
        exit 3
    }
}

if ($ReplayFile -eq "") {
    $logDir = Split-Path -Parent $Log
    if ($logDir -and -not (Test-Path $logDir)) { New-Item -ItemType Directory -Force -Path $logDir | Out-Null }
    Write-Host "Capturing $Port at $Baud baud, log: $Log. Press RESET on the board."
}
if ($Csv -ne "") {
    $csvDir = Split-Path -Parent $Csv
    if ($csvDir -and -not (Test-Path $csvDir)) { New-Item -ItemType Directory -Force -Path $csvDir | Out-Null }
    Set-Content -Path $Csv -Value "run,boot,suite,case,result,ms,req,twin,inj,kb,details"
}

# ---- State ----
$seenBegin = $false
$afterReboot = $false
$run = ""
$boot = ""
$unplanned = 0
$failLines = New-Object System.Collections.Generic.List[string]
$exitCode = 2
$start = Get-Date
$lastLine = Get-Date

function Read-NextLine {
    if ($null -ne $replay) {   # this order: an empty queue is not $null
        if ($replay.Count -eq 0) { return $null }
        return $replay.Dequeue()
    }
    try { return $sp.ReadLine() }
    catch [System.TimeoutException] { return "" }
}

try {
    while ($true) {
        $now = Get-Date
        if ($TotalTimeoutSec -gt 0 -and ($now - $start).TotalSeconds -gt $TotalTimeoutSec) {
            Write-Host "TIMEOUT: total time of $TotalTimeoutSec s exceeded before TT:END."
            break
        }
        if ($replay -eq $null -and ($now - $lastLine).TotalSeconds -gt $IdleTimeoutSec) {
            Write-Host "TIMEOUT: no line for $IdleTimeoutSec s before TT:END."
            break
        }
        $line = Read-NextLine
        if ($line -eq $null) {
            Write-Host "INCOMPLETE: the replay file ended without TT:END."
            break
        }
        if ($line -eq "") { continue }
        $lastLine = Get-Date
        $line = $line.TrimEnd("`r")
        Write-Host $line
        if ($replay -eq $null) { Add-Content -Path $Log -Value $line }

        if ($line -like "TT:BEGIN*") {
            $newRun = ""
            $newBoot = ""
            if ($line -match "run=(\d+)") { $newRun = $Matches[1] }
            if ($line -match "boot=(\d+)") { $newBoot = $Matches[1] }
            if ($seenBegin -and $newRun -ne $run) {
                Write-Host "WARNING: new run id ($run -> $newRun): the board was reset by hand or powered again; results cleared."
                $failLines.Clear()
                $unplanned = 0
            }
            elseif ($seenBegin -and -not $afterReboot) {
                $unplanned++
                Write-Host "WARNING: unplanned reset (TT:BEGIN without TT:REBOOT), count $unplanned."
            }
            $seenBegin = $true
            $afterReboot = $false
            $run = $newRun
            $boot = $newBoot
            continue
        }
        if (-not $seenBegin) {
            if ($line -like "TT:CASE*" -or $line -like "TT:END*" -or $line -like "TT:SUMMARY*") {
                Write-Host "WARNING: '$($line.Split(' ')[0])' before any TT:BEGIN ignored (old output)."
            }
            continue
        }
        if ($line -like "TT:REBOOT*") { $afterReboot = $true; continue }   # used up by the next TT:BEGIN
        if ($line -like "TT:CASE*") {
            if ($line -match "FAIL|BLOCKED") {
                if ($line -match "^TT:CASE \S+ (FAIL|BLOCKED)") { $failLines.Add($line) }
            }
            if ($Csv -ne "" -and $line -match "^TT:CASE (\S+?)\.(\S+) (PASS|FAIL|BLOCKED) ms=(\d+) req=(\S+) twin=(\S+) inj=(\S+)( kb=\S+)?(.*)$") {
                $kb = ""
                if ($Matches[8]) { $kb = $Matches[8].Trim().Substring(3) }
                $details = $Matches[9].Trim().Replace('"', "'")
                Add-Content -Path $Csv -Value ('{0},{1},{2},{3},{4},{5},{6},{7},{8},{9},"{10}"' -f $run, $boot, $Matches[1], $Matches[2], $Matches[3], $Matches[4], $Matches[5], $Matches[6], $Matches[7], $kb, $details)
            }
            continue
        }
        if ($line -like "TT:FATAL*") {
            if ($line -like "*stack_overflow*") {
                Write-Host "WARNING: stack overflow reported; waiting for the watchdog reset and the next boot."
                continue
            }
            Write-Host "FATAL reported by the board."
            $exitCode = 2
            break
        }
        if ($line -like "TT:END*") {
            if ($failLines.Count -gt 0) {
                Write-Host "---- failing or blocked cases ----"
                $failLines | ForEach-Object { Write-Host $_ }
            }
            if ($line -like "*result=PASS*" -and $unplanned -eq 0) { $exitCode = 0 } else { $exitCode = 1 }
            if ($unplanned -gt 0) { Write-Host "NOTE: $unplanned unplanned reset(s) seen by this capture." }
            break
        }
    }
}
finally {
    if ($sp -ne $null -and $sp.IsOpen) { $sp.Close() }
}
exit $exitCode
