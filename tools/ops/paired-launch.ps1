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
# Usage (defaults = the v6 paired run, 2026-08-25):
#   powershell -File tools\ops\paired-launch.ps1 -HomeDir <dir> -ExeA botFix29.exe -ExeB botFix28.exe -OutName out17
param(
    [string]$HomeDir = 'C:\Users\sgupt\AppData\Local\Temp\claude\c--ProgramFolder-pokemon-showdown-bot\e650a5f2-53e7-45f5-a484-14c9035cd74e\scratchpad',
    [string]$BinDir = 'C:\ProgramFolder\pokemon-showdown-bot\ab\bin',
    [string]$ExeA = 'botFix28.exe',
    [string]$ExeB = 'botFix25.exe',
    [string]$SideA = 'acctA',
    [string]$SideB = 'acctB',
    [string]$OutName = 'out16',        # stdout file name (without .txt); stderr goes to err<suffix>.txt
    [string]$ConfigName = 'grind.json',
    [int]$LoginWaitSec = 100,          # how long to watch a fresh process for the login line
    [int]$MaxTries = 20,
    [int]$RetryWaitSec = 600
)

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
