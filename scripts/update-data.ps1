# Refreshes the game data the bot depends on.
# Randbats sets change whenever Showdown updates, so re-run this periodically
# (scripts/schedule-update-data.ps1 registers a monthly Task Scheduler entry;
# the bot warns at startup when gen9randombattle.json is older than 45 days).
#
# gen9randombattle.json is MERGED from two sources by scripts/merge_randbats.py:
# Showdown's own sets.json (levels, roles, movepools, abilities, tera — the
# generator's actual input, duplicate role names kept separate) and pkmn's
# mirror (its empirical per-role item lists + evs/ivs, which sets.json lacks).
$ErrorActionPreference = "Stop"
$dataDir = Join-Path $PSScriptRoot "..\data"
$tmpDir = Join-Path ([System.IO.Path]::GetTempPath()) "showdown-bot-data"
New-Item -ItemType Directory -Force $tmpDir | Out-Null

$files = @{
    "pokedex.json" = "https://play.pokemonshowdown.com/data/pokedex.json"
    "moves.json"   = "https://play.pokemonshowdown.com/data/moves.json"
}

# Items/abilities are only published as JS ("exports.BattleItems = {...};").
# The content is machine-generated data (no functions), so quoting the bare
# keys turns it into valid JSON. ConvertFrom-Json below validates the result.
$jsFiles = @{
    "items.json"     = "https://play.pokemonshowdown.com/data/items.js"
    "abilities.json" = "https://play.pokemonshowdown.com/data/abilities.js"
}

foreach ($name in $files.Keys) {
    $dest = Join-Path $dataDir $name
    Write-Host "Downloading $name..."
    Invoke-WebRequest -Uri $files[$name] -OutFile $dest -UseBasicParsing
    $kb = [Math]::Round((Get-Item $dest).Length / 1KB)
    Write-Host "  -> $dest ($kb KB)"
}

foreach ($name in $jsFiles.Keys) {
    $dest = Join-Path $dataDir $name
    Write-Host "Downloading + converting $name..."
    # Download to a temp file and decode as UTF-8 explicitly: PS 5.1's
    # .Content guesses the charset (mojibake on the non-ASCII item names).
    $tmp = "$dest.js.tmp"
    Invoke-WebRequest -Uri $jsFiles[$name] -OutFile $tmp -UseBasicParsing
    $raw = [System.IO.File]::ReadAllText($tmp, [System.Text.Encoding]::UTF8)
    Remove-Item $tmp -Force
    $start = $raw.IndexOf('{')
    if ($start -lt 0) { throw "No object literal found in $($jsFiles[$name])" }
    $body = $raw.Substring($start).TrimEnd().TrimEnd(';')
    # The source is one minified line, so keys cannot be anchored to line
    # starts. Instead the pattern consumes every double-quoted string literal
    # as an alternative and returns it untouched, so a ",word:" inside a desc
    # string is never mistaken for a bare key.
    $json = [regex]::Replace($body, '"(?:[^"\\]|\\.)*"|([{,])([A-Za-z0-9_]+)\s*:', {
        param($m)
        if ($m.Groups[1].Success) { $m.Groups[1].Value + '"' + $m.Groups[2].Value + '":' } else { $m.Value }
    })
    $null = $json | ConvertFrom-Json  # validate before writing
    [System.IO.File]::WriteAllText($dest, $json, [System.Text.UTF8Encoding]::new($false))
    $kb = [Math]::Round((Get-Item $dest).Length / 1KB)
    Write-Host "  -> $dest ($kb KB)"
}

# Randbats: the two sources land in the temp dir, the merge writes data/.
$setsTmp = Join-Path $tmpDir "sets.json"
$pkmnTmp = Join-Path $tmpDir "pkmn-gen9randombattle.json"
Write-Host "Downloading Showdown sets.json..."
Invoke-WebRequest -Uri "https://raw.githubusercontent.com/smogon/pokemon-showdown/master/data/random-battles/gen9/sets.json" `
    -OutFile $setsTmp -UseBasicParsing
Write-Host "Downloading pkmn gen9randombattle.json..."
Invoke-WebRequest -Uri "https://pkmn.github.io/randbats/data/gen9randombattle.json" `
    -OutFile $pkmnTmp -UseBasicParsing
$python = Get-Command python -ErrorAction SilentlyContinue
if (-not $python) { throw "python not found on PATH (needed for scripts/merge_randbats.py)" }
& $python.Source (Join-Path $PSScriptRoot "merge_randbats.py") --sets $setsTmp --pkmn $pkmnTmp `
    --out (Join-Path $dataDir "gen9randombattle.json")
if ($LASTEXITCODE -ne 0) { throw "merge_randbats.py failed ($LASTEXITCODE)" }
Write-Host "Done."
