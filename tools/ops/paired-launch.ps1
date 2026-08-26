$sp = 'C:\Users\sgupt\AppData\Local\Temp\claude\c--ProgramFolder-pokemon-showdown-bot\e650a5f2-53e7-45f5-a484-14c9035cd74e\scratchpad'
$bin = 'C:\ProgramFolder\pokemon-showdown-bot\ab\bin'
$sides = @(
    @{ dir = 'acctA'; exe = 'botFix28.exe'; done = $false },
    @{ dir = 'acctB'; exe = 'botFix25.exe'; done = $false }
)
for ($try = 1; $try -le 20; $try++) {
    foreach ($s in $sides) {
        if ($s.done) { continue }
        $out = "$sp\$($s.dir)\out16.txt"
        $err = "$sp\$($s.dir)\err16.txt"
        $p = Start-Process -FilePath "$bin\$($s.exe)" -ArgumentList 'grind.json' `
            -WorkingDirectory "$sp\$($s.dir)" -RedirectStandardOutput $out `
            -RedirectStandardError $err -WindowStyle Hidden -PassThru
        Start-Sleep -Seconds 100
        if ($p.HasExited) {
            Write-Output "try ${try}: $($s.dir) exited (likely nametaken), will retry"
        } else {
            $p.Id | Out-File "$sp\$($s.dir)\pid" -Encoding ascii
            $s.done = $true
            Write-Output "try ${try}: $($s.dir) up, PID $($p.Id)"
        }
    }
    if (-not ($sides | Where-Object { -not $_.done })) { break }
    Start-Sleep -Seconds 600
}
$stillDown = $sides | Where-Object { -not $_.done } | ForEach-Object { $_.dir }
if ($stillDown) { Write-Output "GAVE UP on: $($stillDown -join ', ')" } else { Write-Output 'BOTH SIDES UP' }
