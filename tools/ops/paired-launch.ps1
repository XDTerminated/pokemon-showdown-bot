# paired-launch.ps1 — ghost-safe launcher for a two-account paired ladder run.
#
# Starts one bot per side in its own home directory ($HomeDir\<side>\, which
# must already hold that side's grind.json), redirects stdout/stderr to
# <OutName>.txt / err<suffix>.txt there, and treats a side as UP once its
# out file shows "[login] Logged in". The bot itself retries |nametaken|
# in-process (net::LoginRetry, config login_retry_max / login_retry_base_s),
# so a side whose process is still alive but not yet logged in is simply
# waited on; only a side whose process EXITED is relaunched, up to
# -MaxTries times with -RetryWaitSec between rounds (server-side ghost
# sessions clear in ~5-90 min). Writes the PID to $HomeDir\<side>\pid for
# paired-watcher.ps1.
#
# Usage (-HomeDir, -ExeA, -ExeB and -OutName are mandatory: a paired run
# is never a rerun of the previous one):
#   powershell -File tools\ops\paired-launch.ps1 -HomeDir <dir> -ExeA botFix31.exe -ExeB botFix30.exe -OutName out18
param(
    [Parameter(Mandatory = $true)][string]$HomeDir,
    [string]$BinDir = '',   # default <repo>\ab\bin, resolved below ($PSScriptRoot is empty in param() under -File)
    [Parameter(Mandatory = $true)][string]$ExeA,
    [Parameter(Mandatory = $true)][string]$ExeB,
    [string]$SideA = 'acctA',
    [string]$SideB = 'acctB',
    [Parameter(Mandatory = $true)][string]$OutName,   # stdout file name (without .txt); stderr goes to err<suffix>.txt
    [string]$ConfigName = 'grind.json',
    [int]$LoginWaitSec = 100,          # how long to watch a fresh process for the login line
    [int]$MaxTries = 20,
    [int]$RetryWaitSec = 600
)
if (-not $BinDir) { $BinDir = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\..\ab\bin' }

$errName = 'err' + ($OutName -replace '^out', '')
$sides = @(
    @{ dir = $SideA; exe = $ExeA; done = $false; proc = $null },
    @{ dir = $SideB; exe = $ExeB; done = $false; proc = $null }
)
foreach ($s in $sides) {
    if (-not (Test-Path (Join-Path (Join-Path $HomeDir $s.dir) $ConfigName))) {
        throw "missing $ConfigName in $HomeDir\$($s.dir)"
    }
    if (-not (Test-Path (Join-Path $BinDir $s.exe))) { throw "missing binary $BinDir\$($s.exe)" }
}

function Test-LoggedIn([string]$outFile) {
    if (-not (Test-Path $outFile)) { return $false }
    return [bool](Select-String -Path $outFile -Pattern '\[login\] Logged in' -Quiet)
}

for ($try = 1; $try -le $MaxTries; $try++) {
    foreach ($s in $sides) {
        if ($s.done) { continue }
        $sideHome = Join-Path $HomeDir $s.dir
        $out = Join-Path $sideHome "$OutName.txt"
        $err = Join-Path $sideHome "$errName.txt"
        if (-not $s.proc -or $s.proc.HasExited) {
            $s.proc = Start-Process -FilePath (Join-Path $BinDir $s.exe) -ArgumentList $ConfigName `
                -WorkingDirectory $sideHome -RedirectStandardOutput $out `
                -RedirectStandardError $err -WindowStyle Hidden -PassThru
            Write-Output "try ${try}: $($s.dir) launched ($($s.exe)), PID $($s.proc.Id)"
        }
        $deadline = (Get-Date).AddSeconds($LoginWaitSec)
        while ((Get-Date) -lt $deadline -and -not $s.proc.HasExited -and -not (Test-LoggedIn $out)) {
            Start-Sleep -Seconds 5
        }
        if (Test-LoggedIn $out) {
            $s.proc.Id | Out-File (Join-Path $sideHome 'pid') -Encoding ascii
            $s.done = $true
            Write-Output "try ${try}: $($s.dir) logged in, PID $($s.proc.Id)"
        } elseif ($s.proc.HasExited) {
            Write-Output "try ${try}: $($s.dir) exited before logging in (see $err); will relaunch"
        } else {
            Write-Output "try ${try}: $($s.dir) still retrying login in-process (PID $($s.proc.Id))"
        }
    }
    if (-not ($sides | Where-Object { -not $_.done })) { break }
    Start-Sleep -Seconds $RetryWaitSec
}
$stillDown = $sides | Where-Object { -not $_.done } | ForEach-Object { $_.dir }
if ($stillDown) { Write-Output "GAVE UP on: $($stillDown -join ', ')" } else { Write-Output 'BOTH SIDES UP' }
