# paired-run.ps1 — one command for a whole paired ladder run (master plan
# Step 8 / architecture review 4d): config generation, ghost-safe launch,
# stop-loss watcher, replay fetch, the drift-free comparison (paired.py with
# the bootstrap CI), the endgame / lead conditionals, and a ledger row in
# docs/internal/paired-runs.md.
#
# Usage:
#   powershell -File tools\ops\paired-run.ps1 -HomeDir C:\runs\v7 `
#       -ExeA botFix32.exe -ExeB botFix30.exe -OutName out19 -Games 400 `
#       -AccountA ExistingBalance376 -AccountB ExistingBalance377 [-WhatIf]
#
# Layout it creates: <HomeDir>\<SideA>\grind.json and <HomeDir>\<SideB>\grind.json
# (CLAUDE.md "Grind config": gen9randombattle, agent mcts, search_time_ms
# 6000, sample_worlds 8, max_battles = -Games, ladder true,
# concurrent_battles 2, absolute data_dir, set_timer true, seed 0) and a
# replays\ cache per side. Accounts are unregistered guest names with EMPTY
# passwords: nothing secret is written. -WhatIf writes the configs, prints
# the launch / watcher / audit commands it would run, and exits.
#
# The run itself is paired-launch.ps1 + paired-watcher.ps1 (both in this
# directory, unchanged); the audit is tools/audit/paired.py +
# tools/audit/conditionals.py paired. Resume after a fragment (sleep, outage)
# by rerunning with a new -OutName and the same -HomeDir; every out<N>.txt
# stays, and paired.py can be pointed at any of them by hand.
param(
    [Parameter(Mandatory = $true)][string]$HomeDir,
    [Parameter(Mandatory = $true)][string]$ExeA,
    [Parameter(Mandatory = $true)][string]$ExeB,
    [Parameter(Mandatory = $true)][string]$OutName,
    [int]$Games = 400,
    [string]$AccountA = 'ExistingBalance376',
    [string]$AccountB = 'ExistingBalance377',
    [string]$SideA = 'acctA',
    [string]$SideB = 'acctB',
    [string]$BinDir = '',   # default <repo>\ab\bin, resolved below ($PSScriptRoot is empty in param() under -File)
    [string]$Format = 'gen9randombattle',
    [int]$SearchTimeMs = 6000,
    [int]$SampleWorlds = 8,
    [int]$Concurrent = 2,
    [int]$Seed = 0,
    [int]$MinGames = 120,
    [double]$StopWR = 0.40,
    [double]$DeadlineHours = 16,
    [switch]$Sprt,
    [string]$Ledger = '',   # default <repo>\docs\internal\paired-runs.md, resolved below
    [string]$Label = '',
    [string]$ExtraConfigA = '',   # JSON fragment merged into side A's grind.json (e.g. '{"gate_belief":true}')
    [string]$ExtraConfigB = '',   # same for side B
    [switch]$WhatIf
)
if (-not $BinDir) { $BinDir = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\..\ab\bin' }
if (-not $Ledger) { $Ledger = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\..\docs\internal\paired-runs.md' }

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$dataDir = (Join-Path $repo 'data') -replace '\\', '/'
$BinDir = (Resolve-Path $BinDir).Path
foreach ($exe in $ExeA, $ExeB) {
    if (-not (Test-Path (Join-Path $BinDir $exe))) { throw "missing binary $BinDir\$exe" }
}

# --- 1. configs ------------------------------------------------------------
$sides = @(
    @{ dir = $SideA; exe = $ExeA; account = $AccountA; extra = $ExtraConfigA },
    @{ dir = $SideB; exe = $ExeB; account = $AccountB; extra = $ExtraConfigB }
)
foreach ($s in $sides) {
    $sideHome = Join-Path $HomeDir $s.dir
    New-Item -ItemType Directory -Force $sideHome | Out-Null
    New-Item -ItemType Directory -Force (Join-Path $sideHome 'replays') | Out-Null
    $cfg = [ordered]@{
        username = $s.account; password = ''
        format = $Format; agent = 'mcts'
        search_time_ms = $SearchTimeMs; sample_worlds = $SampleWorlds
        max_battles = $Games; ladder = $true; concurrent_battles = $Concurrent
        data_dir = $dataDir; set_timer = $true; seed = $Seed
    }
    if ($s.extra) {
        # Merge the per-side JSON fragment (gate flags, search knobs) over the defaults.
        $extraObj = $s.extra | ConvertFrom-Json
        foreach ($prop in $extraObj.PSObject.Properties) { $cfg[$prop.Name] = $prop.Value }
    }
    $json = $cfg | ConvertTo-Json
    [IO.File]::WriteAllText((Join-Path $sideHome 'grind.json'), $json + "`n",
        (New-Object System.Text.UTF8Encoding $false))
    Write-Output "wrote $sideHome\grind.json ($($s.account), $($s.exe))"
}

$launch = "powershell -File `"$PSScriptRoot\paired-launch.ps1`" -HomeDir `"$HomeDir`" -BinDir `"$BinDir`" -ExeA $ExeA -ExeB $ExeB -SideA $SideA -SideB $SideB -OutName $OutName"
$watch = "powershell -File `"$PSScriptRoot\paired-watcher.ps1`" -HomeDir `"$HomeDir`" -SideA $SideA -SideB $SideB -OutName $OutName -MinGames $MinGames -StopWR $StopWR -DeadlineHours $DeadlineHours" + $(if ($Sprt) { ' -Sprt' } else { '' })
$homeA = Join-Path $HomeDir $SideA
$homeB = Join-Path $HomeDir $SideB
$pairedArgs = @('--log-a', (Join-Path $homeA "$OutName.txt"), '--cache-a', (Join-Path $homeA 'replays'), '--bot-a', $AccountA,
    '--decisions-a', (Join-Path $homeA 'decisions.jsonl'),
    '--log-b', (Join-Path $homeB "$OutName.txt"), '--cache-b', (Join-Path $homeB 'replays'), '--bot-b', $AccountB,
    '--decisions-b', (Join-Path $homeB 'decisions.jsonl'))
$condArgs = @('paired', '--log-a', (Join-Path $homeA "$OutName.txt"), '--decisions-a', (Join-Path $homeA 'decisions.jsonl'),
    '--log-b', (Join-Path $homeB "$OutName.txt"), '--decisions-b', (Join-Path $homeB 'decisions.jsonl'),
    '--label-a', "A $ExeA", '--label-b', "B $ExeB")

if ($WhatIf) {
    Write-Output "`n[WhatIf] would run:"
    Write-Output "  $launch"
    Write-Output "  $watch"
    Write-Output "  python tools\audit\paired.py $($pairedArgs -join ' ')"
    Write-Output "  python tools\audit\conditionals.py $($condArgs -join ' ')"
    Write-Output "  + ledger row appended to $Ledger"
    exit 0
}

# --- 2. launch + watch ------------------------------------------------------
$started = Get-Date
Write-Output "$(Get-Date -Format s) launching"
Invoke-Expression $launch
Write-Output "$(Get-Date -Format s) watching (stop-loss $StopWR after $MinGames; deadline $DeadlineHours h)"
Invoke-Expression $watch
Write-Output "$(Get-Date -Format s) both sides down"

# --- 3. audit -------------------------------------------------------------------
$pairedOut = & python (Join-Path $repo 'tools\audit\paired.py') @pairedArgs 2>&1 | Out-String
Write-Output $pairedOut
$condOut = & python (Join-Path $repo 'tools\audit\conditionals.py') @condArgs 2>&1 | Out-String
Write-Output $condOut

# --- 4. ledger row ---------------------------------------------------------------
function Count-Results([string]$file, [string]$what) {
    if (-not (Test-Path $file)) { return 0 }
    return @(Select-String -Path $file -Pattern ("\[battle\] " + $what)).Count
}
$recA = "$(Count-Results (Join-Path $homeA "$OutName.txt") 'WON')-$(Count-Results (Join-Path $homeA "$OutName.txt") 'LOST')"
$recB = "$(Count-Results (Join-Path $homeB "$OutName.txt") 'WON')-$(Count-Results (Join-Path $homeB "$OutName.txt") 'LOST')"
$implA = if ($pairedOut -match 'A: n=(\d+) W=\d+ implied (\d+) \+/- (\d+)') { "$($Matches[2])+/-$($Matches[3]) (n=$($Matches[1]))" } else { '?' }
$implB = if ($pairedOut -match 'B: n=(\d+) W=\d+ implied (\d+) \+/- (\d+)') { "$($Matches[2])+/-$($Matches[3]) (n=$($Matches[1]))" } else { '?' }
$diff = if ($pairedOut -match 'PAIRED DIFFERENCE \(A - B\): ([+-]?\d+) Elo\s+\(sd (\d+), z=([+-]?[\d.]+), p=([\d.]+)\)') { "$($Matches[1]) (sd $($Matches[2]), z=$($Matches[3]), p=$($Matches[4]))" } else { '?' }
$ci = if ($pairedOut -match 'bootstrap 95% CI[^\[]*\[([+-]?\d+), ([+-]?\d+)\]') { "[$($Matches[1]), $($Matches[2])]" } else { '?' }
$cond = (($condOut -split "`r?`n") | Where-Object { $_ -match 'reach<=3|2v1-ahead|true 1v1|held-lead|\+1-mon' } | ForEach-Object { $_.Trim() }) -join '; '
$hours = [Math]::Round(((Get-Date) - $started).TotalHours, 1)
if (-not $Label) { $Label = "$ExeA vs $ExeB" }
if (-not (Test-Path $Ledger)) {
    $header = @(
        '# Paired ladder runs',
        '',
        'One row per run, appended by tools/ops/paired-run.ps1 (A = side acctA / the',
        'candidate, B = side acctB / the baseline; implied strengths from replay',
        'opponent ratings, clipped to the shared battle-id window; the difference is',
        'the drift-free headline, the bootstrap CI resamples games per side).',
        '',
        '| date | label | out | games A / B | record A / B | implied A | implied B | diff A-B | 95% CI | hours | conditionals |',
        '|---|---|---|---|---|---|---|---|---|---|---|'
    ) -join "`n"
    [IO.File]::WriteAllText($Ledger, $header + "`n", (New-Object System.Text.UTF8Encoding $false))
}
$row = "| $(Get-Date -Format yyyy-MM-dd) | $Label | $OutName | $Games | $recA / $recB | $implA | $implB | $diff | $ci | $hours | $cond |"
[IO.File]::AppendAllText($Ledger, $row + "`n", (New-Object System.Text.UTF8Encoding $false))
Write-Output "ledger row appended to $Ledger"
Write-Output $row
