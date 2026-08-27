# run-ab.ps1 — Offline A/B harness for the showdown bot.
#
# Boots the local Pokemon Showdown server (ab\server\pokemon-showdown, started
# with --no-security so guest names are trusted and /challenge works), then
# plays -BinaryA against -BinaryB for -Games games: A is the challenger
# (challenge_user), B sits in accept mode (accept_from). Each bot instance runs
# in its own working directory under ab\logs\run-<stamp>\ so decisions.jsonl /
# stop.grind never touch the repo root or each other. When A finishes (or the
# timeout fires), tallies A's W/L/T from its stdout and prints the record with
# an exact two-sided binomial p-value (ties dropped), then shuts everything
# down. Only processes launched by this script are ever stopped.
#
# Usage:
#   powershell -File ab\run-ab.ps1 -BinaryA path\to\A.exe -BinaryB path\to\B.exe -Games 50
#   # quick smoke: -Games 6 -SearchTimeMs 800 -SampleWorlds 4
#
# Requires: the server installed once via
#   git clone https://github.com/smogon/pokemon-showdown ab\server\pokemon-showdown
#   cd ab\server\pokemon-showdown; node build   (config.js is auto-created)

param(
    [Parameter(Mandatory = $true)][string]$BinaryA,
    [Parameter(Mandatory = $true)][string]$BinaryB,
    [int]$Games = 6,
    [int]$Port = 8123,
    [string]$FormatId = "gen9randombattle",
    [string]$AgentA = "mcts",
    [string]$AgentB = "mcts",
    [int]$SearchTimeMs = 6000,
    [int]$SampleWorlds = 8,
    [int]$SearchTimeMsB = 0,      # 0 = same as A
    [int]$SampleWorldsB = 0,      # 0 = same as A
    [int]$Concurrent = 3,         # simultaneous battles per bot (concurrent_battles)
    [int]$TimeoutMinutes = 0,     # 0 = auto: Games/Concurrent batches * per-game time + margin
    # SPRT early stop (tools/audit/sprt.py): after every finished game the
    # W/L record is tested against H0 = A wins $SprtP0 vs H1 = A wins
    # $SprtP1 (defaults 0.5 vs the +35 Elo rate 0.55) at $SprtAlpha /
    # $SprtBeta; the run stops as soon as a boundary is crossed. Verdict and
    # LLR land in summary.txt. -Games stays the hard cap.
    # Per-side extra config: a JSON object fragment merged into the generated
    # config.json (e.g. '{"gate_shared_tree": true}') — the gate-flag pool
    # legs of docs/gates.md. Keys override the generated ones.
    [string]$ExtraConfigA = "",
    [string]$ExtraConfigB = "",
    [switch]$Sprt,
    [double]$SprtP0 = 0.5,
    [double]$SprtP1 = 0.55,
    [double]$SprtAlpha = 0.05,
    [double]$SprtBeta = 0.05
)

$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent $PSScriptRoot          # repo root (ab\..)
$serverDir = Join-Path $PSScriptRoot "server\pokemon-showdown"
$dataDir = (Join-Path $repo "data") -replace '\\', '/'

$BinaryA = (Resolve-Path $BinaryA).Path
$BinaryB = (Resolve-Path $BinaryB).Path
if (-not (Test-Path (Join-Path $serverDir "pokemon-showdown"))) {
    throw "Local server not installed at $serverDir (see header comment)."
}
if ($SearchTimeMsB -le 0) { $SearchTimeMsB = $SearchTimeMs }
if ($SampleWorldsB -le 0) { $SampleWorldsB = $SampleWorlds }
if ($Concurrent -lt 1) { $Concurrent = 1 }
if ($TimeoutMinutes -le 0) {
    # ~40 decision pairs per game, both sides thinking. Games run $Concurrent
    # at a time, so wall time ~= (Games/Concurrent) batches x per-game time;
    # x1.5 covers straggler batches and CPU contention between the searches.
    $perGameSec = 80.0 * [Math]::Max($SearchTimeMs, $SearchTimeMsB) / 1000.0 + 60
    $batches = [Math]::Ceiling($Games / [double]$Concurrent)
    $TimeoutMinutes = [Math]::Ceiling(10 + 1.5 * $batches * $perGameSec / 60.0)
}

$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$runDir = Join-Path $PSScriptRoot "logs\run-$stamp"
$dirA = Join-Path $runDir "A"
$dirB = Join-Path $runDir "B"
New-Item -ItemType Directory -Force $dirA, $dirB | Out-Null
Write-Host "[ab] run dir: $runDir"
Write-Host "[ab] A: $BinaryA (agent=$AgentA t=$SearchTimeMs w=$SampleWorlds)"
Write-Host "[ab] B: $BinaryB (agent=$AgentB t=$SearchTimeMsB w=$SampleWorldsB)"
Write-Host "[ab] concurrent battles per bot: $Concurrent"

$nameA = "ABBotAlpha"
$nameB = "ABBotBeta"
$wsUrl = "ws://127.0.0.1:$Port/showdown/websocket"

# --- bot configs -------------------------------------------------------------
function Merge-ExtraConfig($cfg, [string]$extra) {
    if ([string]::IsNullOrWhiteSpace($extra)) { return $cfg }
    $obj = $extra | ConvertFrom-Json
    foreach ($p in $obj.PSObject.Properties) { $cfg[$p.Name] = $p.Value }
    return $cfg
}

$cfgA = @{
    server_url = $wsUrl; local = $true; username = $nameA; password = ""
    format = $FormatId; agent = $AgentA
    search_time_ms = $SearchTimeMs; sample_worlds = $SampleWorlds
    challenge_user = $nameB; ladder = $false; max_battles = $Games
    concurrent_battles = $Concurrent
    data_dir = $dataDir; log_protocol = $false
}
$cfgA = Merge-ExtraConfig $cfgA $ExtraConfigA
$cfgA | ConvertTo-Json | Out-File (Join-Path $dirA "config.json") -Encoding utf8

$cfgB = @{
    server_url = $wsUrl; local = $true; username = $nameB; password = ""
    format = $FormatId; agent = $AgentB
    search_time_ms = $SearchTimeMsB; sample_worlds = $SampleWorldsB
    accept_from = @($nameA); ladder = $false; max_battles = $Games
    concurrent_battles = $Concurrent
    data_dir = $dataDir; log_protocol = $false
}
$cfgB = Merge-ExtraConfig $cfgB $ExtraConfigB
$cfgB | ConvertTo-Json | Out-File (Join-Path $dirB "config.json") -Encoding utf8

$server = $null; $procA = $null; $procB = $null
$sprtVerdict = ''
try {
    # --- server --------------------------------------------------------------
    Write-Host "[ab] starting local server on port $Port..."
    $server = Start-Process node -ArgumentList "pokemon-showdown", "start", "$Port", "--no-security" `
        -WorkingDirectory $serverDir -PassThru -NoNewWindow `
        -RedirectStandardOutput (Join-Path $runDir "server-out.log") `
        -RedirectStandardError (Join-Path $runDir "server-err.log")
    $up = $false
    foreach ($i in 1..60) {
        Start-Sleep 2
        if ($server.HasExited) { throw "Server exited early; see $runDir\server-err.log" }
        if (Test-NetConnection 127.0.0.1 -Port $Port -InformationLevel Quiet -WarningAction SilentlyContinue) { $up = $true; break }
    }
    if (-not $up) { throw "Server did not open port $Port after 60 probes (2s sleep + probe time each, i.e. 2+ minutes)." }
    Write-Host "[ab] server is up."

    # --- bot B (acceptor) first, wait until logged in ------------------------
    $procB = Start-Process $BinaryB -ArgumentList "config.json" -WorkingDirectory $dirB `
        -PassThru -NoNewWindow `
        -RedirectStandardOutput (Join-Path $runDir "botB-out.log") `
        -RedirectStandardError (Join-Path $runDir "botB-err.log")
    $loggedIn = $false
    foreach ($i in 1..30) {
        Start-Sleep 2
        if ($procB.HasExited) { throw "Bot B exited early; see $runDir\botB-*.log" }
        $out = Get-Content (Join-Path $runDir "botB-out.log") -ErrorAction SilentlyContinue
        if ($out -match "Logged in") { $loggedIn = $true; break }
    }
    if (-not $loggedIn) { throw "Bot B never logged in; see $runDir\botB-*.log" }
    Write-Host "[ab] bot B ($nameB) logged in and accepting."

    # --- bot A (challenger) --------------------------------------------------
    $procA = Start-Process $BinaryA -ArgumentList "config.json" -WorkingDirectory $dirA `
        -PassThru -NoNewWindow `
        -RedirectStandardOutput (Join-Path $runDir "botA-out.log") `
        -RedirectStandardError (Join-Path $runDir "botA-err.log")
    Write-Host "[ab] bot A ($nameA) launched; playing $Games games (timeout $TimeoutMinutes min)..."

    # --- wait for completion -------------------------------------------------
    $deadline = (Get-Date).AddMinutes($TimeoutMinutes)
    $lastCount = -1
    while ((Get-Date) -lt $deadline) {
        Start-Sleep 10
        $outA = @(Get-Content (Join-Path $runDir "botA-out.log") -ErrorAction SilentlyContinue)
        $done = @($outA | Select-String -Pattern '^\[battle\] (WON|LOST|TIED) ').Count
        if ($done -ne $lastCount) {
            Write-Host "[ab] games finished: $done/$Games"
            $lastCount = $done
            if ($Sprt -and $done -gt 0) {
                $w = @($outA | Select-String -Pattern '^\[battle\] WON ').Count
                $l = @($outA | Select-String -Pattern '^\[battle\] LOST ').Count
                $sprtLine = & python (Join-Path $repo "tools\audit\sprt.py") --wins $w --losses $l `
                    --p0 $SprtP0 --p1 $SprtP1 --alpha $SprtAlpha --beta $SprtBeta
                $sprtCode = $LASTEXITCODE
                Write-Host "[ab] $sprtLine"
                if ($sprtCode -ne 0) {
                    $sprtVerdict = $sprtLine
                    Write-Host "[ab] SPRT boundary crossed after $done games: stopping early."
                    break
                }
            }
        }
        # A drives the run (it challenges, exits after max_battles). Once it is
        # gone nothing more can complete: stop here (B is stopped in finally)
        # instead of spinning to the deadline when A crashes early.
        if ($procA.HasExited) {
            if ($done -lt $Games) { Write-Warning "[ab] bot A exited after $done/$Games games; see $runDir\botA-*.log" }
            break
        }
    }
    if (-not $procA.HasExited) { Write-Warning "[ab] timeout: A still running after $TimeoutMinutes min; tallying what completed." }
}
finally {
    foreach ($p in @($procA, $procB)) {
        if ($p -and -not $p.HasExited) { try { Stop-Process -Id $p.Id -Force -Confirm:$false } catch {} }
    }
    if ($server -and -not $server.HasExited) {
        # /T: the server may fork worker processes; kill the tree we started.
        # No stderr redirect: under $ErrorActionPreference = "Stop" PS 5.1
        # turns a native command's stderr into a terminating error.
        try { taskkill /PID $server.Id /T /F | Out-Null } catch {}
    }
}

# --- tally -------------------------------------------------------------------
$outA = @(Get-Content (Join-Path $runDir "botA-out.log") -ErrorAction SilentlyContinue)
$wins = @($outA | Select-String -Pattern '^\[battle\] WON ').Count
$losses = @($outA | Select-String -Pattern '^\[battle\] LOST ').Count
$ties = @($outA | Select-String -Pattern '^\[battle\] TIED ').Count
$n = $wins + $losses

# Exact two-sided binomial test (p0 = 0.5, ties dropped): sum of P(X=k) over
# all k whose point probability <= P(X=wins).
$pValue = 1.0
if ($n -gt 0) {
    $pmf = New-Object double[] ($n + 1)
    $pmf[0] = [Math]::Pow(0.5, $n)
    for ($k = 0; $k -lt $n; $k++) { $pmf[$k + 1] = $pmf[$k] * ($n - $k) / ($k + 1) }
    $pObs = $pmf[$wins]
    $pValue = 0.0
    for ($k = 0; $k -le $n; $k++) { if ($pmf[$k] -le $pObs * 1.0000001) { $pValue += $pmf[$k] } }
    $pValue = [Math]::Min(1.0, $pValue)
}

$summary = @"
A/B result ($stamp)
  A = $BinaryA (agent=$AgentA, search_time_ms=$SearchTimeMs, sample_worlds=$SampleWorlds)
  B = $BinaryB (agent=$AgentB, search_time_ms=$SearchTimeMsB, sample_worlds=$SampleWorldsB)
  A vs B: $wins-$losses-$ties (W-L-T) over $($wins + $losses + $ties) completed of $Games requested (concurrent=$Concurrent)
  two-sided exact binomial p (ties dropped): $([Math]::Round($pValue, 4))
  $(if ($Sprt) { "SPRT (p0=$SprtP0 p1=$SprtP1 alpha=$SprtAlpha beta=$SprtBeta): " + $(if ($sprtVerdict) { "STOPPED EARLY - $sprtVerdict" } else { "no boundary crossed within $Games games" }) } else { "SPRT: off" })
  logs: $runDir
"@
$summary | Out-File (Join-Path $runDir "summary.txt") -Encoding utf8
Write-Host ""
Write-Host $summary
