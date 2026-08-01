# Refreshes the game data the bot depends on.
# Randbats sets change whenever Showdown updates, so re-run this periodically.
$ErrorActionPreference = "Stop"
$dataDir = Join-Path $PSScriptRoot "..\data"

$files = @{
    "gen9randombattle.json" = "https://pkmn.github.io/randbats/data/gen9randombattle.json"
    "pokedex.json"          = "https://play.pokemonshowdown.com/data/pokedex.json"
    "moves.json"            = "https://play.pokemonshowdown.com/data/moves.json"
}

foreach ($name in $files.Keys) {
    $dest = Join-Path $dataDir $name
    Write-Host "Downloading $name..."
    Invoke-WebRequest -Uri $files[$name] -OutFile $dest -UseBasicParsing
    $kb = [Math]::Round((Get-Item $dest).Length / 1KB)
    Write-Host "  -> $dest ($kb KB)"
}
Write-Host "Done."
