# paired-watcher.ps1 — stop-loss watcher for a two-account paired ladder run.
#
# Every -PollSec it reads each side's <OutName>.txt, and once a side has
# -MinGames decided games at a win rate below -StopWR it creates stop.grind
# in that side's home directory (the bot drains its current battles and
# exits) and appends a line to watcher.log there. It exits when both sides'
# pid files exist and neither process is alive, or at the -DeadlineHours
# deadline. Before both pid files exist (paired-launch.ps1 still bringing a
# side up) a zero-alive count is NOT treated as "run over".
#
# Usage (-HomeDir and -OutName are mandatory):
#   powershell -File tools\ops\paired-watcher.ps1 -HomeDir <dir> -OutName out18
param(
    [Parameter(Mandatory = $true)][string]$HomeDir,
    [string]$SideA = 'acctA',
    [string]$SideB = 'acctB',
    [Parameter(Mandatory = $true)][string]$OutName,
    [int]$MinGames = 120,
    [double]$StopWR = 0.40,
    [int]$PollSec = 300,
    [double]$DeadlineHours = 16,
    # Optional SPRT early stop on the PAIRED comparison (tools/audit/sprt.py
    # over the raw records: A's wins vs B's wins in the same window is not
    # a binomial, so the test is run on each side's own W/L against
    # $SprtP0/$SprtP1 and the run stops only when BOTH sides have crossed a
    # boundary in OPPOSITE directions after $SprtMinGames decided games on
    # each — the one situation where the paired difference is already
    # decided in either direction; a same-direction crossing is the
    # environment term and says nothing). Off by default: the paired
    # headline is the implied-strength difference, which needs replays.
    [switch]$Sprt,
    [int]$SprtMinGames = 150,
    [double]$SprtP0 = 0.5,
    [double]$SprtP1 = 0.55,
    [double]$SprtAlpha = 0.05,
    [double]$SprtBeta = 0.05
)

$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$sprtPy = Join-Path $repo 'tools\audit\sprt.py'
$sprtCodes = @{}
$sprtLines = @{}
$deadline = (Get-Date).AddHours($DeadlineHours)
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Seconds $PollSec
    $alive = 0
    $pidFiles = 0
    foreach ($side in $SideA, $SideB) {
        $sideHome = Join-Path $HomeDir $side
        $pidFile = Join-Path $sideHome 'pid'
        $outFile = Join-Path $sideHome "$OutName.txt"
        if (Test-Path $pidFile) {
            $pidFiles++
            $bot = $null
            try { $bot = Get-Process -Id ([int](Get-Content $pidFile)) -ErrorAction Stop } catch {}
            if ($bot) { $alive++ }
        }
        if (-not (Test-Path $outFile)) { continue }
        $w = @(Select-String -Path $outFile -Pattern '\[battle\] WON').Count
        $l = @(Select-String -Path $outFile -Pattern '\[battle\] LOST').Count
        $n = $w + $l
        $stop = Join-Path $sideHome 'stop.grind'
        if ($n -ge $MinGames -and ($w / [double]$n) -lt $StopWR -and -not (Test-Path $stop)) {
            New-Item -ItemType File $stop | Out-Null
            Add-Content (Join-Path $sideHome 'watcher.log') "$(Get-Date -Format s) stop-loss fired at $w-$l (WR < $StopWR after $MinGames)"
        }
        if ($Sprt -and $n -ge $SprtMinGames) {
            $line = & python $sprtPy --wins $w --losses $l --p0 $SprtP0 --p1 $SprtP1 --alpha $SprtAlpha --beta $SprtBeta
            $sprtCodes[$side] = $LASTEXITCODE   # 0 continue, 1 H0, 2 H1
            $sprtLines[$side] = $line
        }
    }
    if ($Sprt -and $sprtCodes.Count -eq 2) {
        $codes = @($sprtCodes[$SideA], $sprtCodes[$SideB])
        if (($codes[0] -eq 2 -and $codes[1] -eq 1) -or ($codes[0] -eq 1 -and $codes[1] -eq 2)) {
            foreach ($side in $SideA, $SideB) {
                $sideHome = Join-Path $HomeDir $side
                $stop = Join-Path $sideHome 'stop.grind'
                if (-not (Test-Path $stop)) { New-Item -ItemType File $stop | Out-Null }
                Add-Content (Join-Path $sideHome 'watcher.log') "$(Get-Date -Format s) SPRT early stop: $($sprtLines[$SideA]) || $($sprtLines[$SideB])"
            }
            Write-Output "SPRT early stop (opposite verdicts): A: $($sprtLines[$SideA]) | B: $($sprtLines[$SideB])"
        }
    }
    if ($pidFiles -eq 2 -and $alive -eq 0) { break }
}
