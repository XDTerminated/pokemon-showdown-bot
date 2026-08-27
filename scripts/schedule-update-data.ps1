# Registers (or refreshes) a monthly Windows Task Scheduler entry that runs
# scripts/update-data.ps1 — master plan Step 0 (2026-08-26): the randbats
# data was found 25 days stale with nothing refreshing it. Runs on the 1st
# of every month at 04:00 as the current user; the log lands next to the
# data. Remove with: schtasks /Delete /TN "pokemon-showdown-bot data refresh" /F
#
#   powershell -File scripts\schedule-update-data.ps1 [-Unregister]
param([switch]$Unregister)
$ErrorActionPreference = "Stop"
$taskName = "pokemon-showdown-bot data refresh"
if ($Unregister) {
    schtasks /Delete /TN $taskName /F
    return
}
$script = (Resolve-Path (Join-Path $PSScriptRoot "update-data.ps1")).Path
$log = (Resolve-Path (Join-Path $PSScriptRoot "..\data")).Path + "\update-data.log"
$cmd = "powershell.exe -NoProfile -ExecutionPolicy Bypass -Command `"& '$script' *> '$log'`""
schtasks /Create /F /SC MONTHLY /D 1 /ST 04:00 /TN $taskName /TR $cmd | Out-Null
schtasks /Query /TN $taskName /FO LIST | Select-String -Pattern 'TaskName|Next Run Time|Status'
