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
# Usage (defaults = the v6 paired run, 2026-08-25):
#   powershell -File tools\ops\paired-watcher.ps1 -HomeDir <dir> -OutName out17
param(
    [string]$HomeDir = 'C:\Users\sgupt\AppData\Local\Temp\claude\c--ProgramFolder-pokemon-showdown-bot\e650a5f2-53e7-45f5-a484-14c9035cd74e\scratchpad',
    [string]$SideA = 'acctA',
    [string]$SideB = 'acctB',
    [string]$OutName = 'out16',
    [int]$MinGames = 120,
    [double]$StopWR = 0.40,
    [int]$PollSec = 300,
    [double]$DeadlineHours = 16
)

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
    }
    if ($pidFiles -eq 2 -and $alive -eq 0) { break }
}
