# Refreshes the game data the bot depends on.
# Randbats sets change whenever Showdown updates, so re-run this periodically.
$ErrorActionPreference = "Stop"
$dataDir = Join-Path $PSScriptRoot "..\data"

$files = @{
    "gen9randombattle.json" = "https://pkmn.github.io/randbats/data/gen9randombattle.json"
    "pokedex.json"          = "https://play.pokemonshowdown.com/data/pokedex.json"
    "moves.json"            = "https://play.pokemonshowdown.com/data/moves.json"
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
Write-Host "Done."
