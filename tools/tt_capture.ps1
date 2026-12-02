<#
.SYNOPSIS
Captures the output of the on-target test image from a serial port and reports PASS or FAIL.

.DESCRIPTION
Opens the serial port (the Nucleo ST-LINK virtual COM port, 115200 8N1), prints
every line it receives, saves it to a log file and watches the TT: protocol
described in include/target_test/target_test.h.

Start it, then press the black RESET button on the board so the run is captured
from its first line (TT:BEGIN).

Exit codes:
  0  TT:END result=PASS
  1  TT:END result=FAIL (the failing TT:CASE lines are printed again)
  2  TT:FATAL received, a second TT:BEGIN before TT:END (the board reset in the
     middle of the run), or the timeout expired
  3  the serial port could not be opened

.PARAMETER Port
Name of the COM port, for example COM5 (see Device Manager > Ports, "STMicroelectronics STLink Virtual COM Port").

.PARAMETER Baud
Baud rate. Default 115200.

.PARAMETER Log
Path of the log file. Default: build_target_test\tt_<yyyyMMdd_HHmmss>.log

.PARAMETER TimeoutSec
Seconds to wait for TT:END before giving up. Default 180.

.EXAMPLE
.\tools\tt_capture.ps1 -Port COM5

.EXAMPLE
.\tools\tt_capture.ps1 -Port COM5 -Log C:\temp\after-kb1.log -TimeoutSec 300
#>
param(
    [Parameter(Mandatory = $true)][string]$Port,
    [int]$Baud = 115200,
    [string]$Log = ("build_target_test\tt_{0}.log" -f (Get-Date -Format "yyyyMMdd_HHmmss")),
    [int]$TimeoutSec = 180
)

$logDir = Split-Path -Parent $Log
if ($logDir -and -not (Test-Path $logDir)) {
    New-Item -ItemType Directory -Force -Path $logDir | Out-Null
}

$sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, ([System.IO.Ports.Parity]::None), 8, ([System.IO.Ports.StopBits]::One)
$sp.ReadTimeout = 1000
$sp.NewLine = "`n"

try {
    $sp.Open()
}
catch {
    Write-Host "ERROR: cannot open $Port : $($_.Exception.Message)"
    exit 3
}

Write-Host "Capturing $Port at $Baud baud, log: $Log. Press RESET on the board."
$failLines = New-Object System.Collections.Generic.List[string]
$seenBegin = $false
$exitCode = 2
$deadline = (Get-Date).AddSeconds($TimeoutSec)

try {
    while ((Get-Date) -lt $deadline) {
        $line = $null
        try {
            $line = $sp.ReadLine()
        }
        catch [System.TimeoutException] {
            continue
        }
        $line = $line.TrimEnd("`r")
        Write-Host $line
        Add-Content -Path $Log -Value $line

        if ($line -like "TT:BEGIN*") {
            if ($seenBegin) {
                Write-Host "CRASH/RESET: second TT:BEGIN before TT:END (the board reset during the run)."
                $exitCode = 2
                break
            }
            $seenBegin = $true
        }
        elseif ($line -like "TT:CASE*FAIL*") {
            $failLines.Add($line)
        }
        elseif ($line -like "TT:FATAL*") {
            Write-Host "FATAL reported by the board."
            $exitCode = 2
            break
        }
        elseif ($line -like "TT:END*") {
            if ($failLines.Count -gt 0) {
                Write-Host "---- failing cases ----"
                $failLines | ForEach-Object { Write-Host $_ }
            }
            if ($line -like "*result=PASS*") { $exitCode = 0 } else { $exitCode = 1 }
            break
        }
    }
    if ((Get-Date) -ge $deadline -and $exitCode -eq 2 -and -not $seenBegin) {
        Write-Host "TIMEOUT: no TT:BEGIN received in $TimeoutSec s."
    }
    elseif ((Get-Date) -ge $deadline -and $exitCode -eq 2) {
        Write-Host "TIMEOUT: no TT:END received in $TimeoutSec s."
    }
}
finally {
    if ($sp.IsOpen) { $sp.Close() }
}
exit $exitCode
