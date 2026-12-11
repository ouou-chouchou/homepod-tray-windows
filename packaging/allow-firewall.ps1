# Optional: only needed when Windows Firewall is ON and HomePod connects but
# drops after a while / discovery finds nothing. Adds an inbound UDP allow
# rule (local subnet only) for HomePodTray.exe in this folder. Run as admin:
#   powershell -ExecutionPolicy Bypass -File allow-firewall.ps1            (add)
#   powershell -ExecutionPolicy Bypass -File allow-firewall.ps1 -Remove    (remove)
param([switch]$Remove)
$ErrorActionPreference = 'Stop'
$rule = 'HomePodTray-v0.2-UDP-in'
$exe = Join-Path $PSScriptRoot 'HomePodTray.exe'
Get-NetFirewallRule -Name $rule -ErrorAction SilentlyContinue | Remove-NetFirewallRule
if (-not $Remove) {
    if (-not (Test-Path -LiteralPath $exe)) { throw 'HomePodTray.exe is not next to this script.' }
    New-NetFirewallRule -Name $rule -DisplayName 'HomePodTray v0.2 - HomePod UDP in' -Direction Inbound `
        -Action Allow -Program $exe -Protocol UDP -RemoteAddress LocalSubnet -Profile Any | Out-Null
    Write-Output "Firewall rule added for $exe"
} else { Write-Output 'Firewall rule removed' }
