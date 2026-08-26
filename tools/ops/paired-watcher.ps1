$sp = 'C:\Users\sgupt\AppData\Local\Temp\claude\c--ProgramFolder-pokemon-showdown-bot\e650a5f2-53e7-45f5-a484-14c9035cd74e\scratchpad'
$deadline = (Get-Date).AddHours(16)
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Seconds 300
    $alive = 0
    foreach ($side in 'acctA', 'acctB') {
        $bot = $null
        try { $bot = Get-Process -Id ([int](Get-Content "$sp\$side\pid")) -ErrorAction Stop } catch {}
        if ($bot) { $alive++ }
        $w = (Select-String -Path "$sp\$side\out16.txt" -Pattern '\[battle\] WON').Count
        $l = (Select-String -Path "$sp\$side\out16.txt" -Pattern '\[battle\] LOST').Count
        $n = $w + $l
        if ($n -ge 120 -and ($w / [double]$n) -lt 0.40 -and -not (Test-Path "$sp\$side\stop.grind")) {
            New-Item -ItemType File "$sp\$side\stop.grind" | Out-Null
            Add-Content "$sp\$side\watcher.log" "$(Get-Date -Format s) stop-loss fired at $w-$l"
        }
    }
    if ($alive -eq 0) { break }
}






