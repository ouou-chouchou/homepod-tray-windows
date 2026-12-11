# Builds a portable release folder + zip from build\HomePodTray.exe.
# Usage (after build.cmd):  powershell -ExecutionPolicy Bypass -File packaging\make-release.ps1
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $root 'build\HomePodTray.exe'
if (-not (Test-Path -LiteralPath $exe)) { throw 'build\HomePodTray.exe not found, run build.cmd first.' }
$name = 'HomePodTray-0.2.1-Windows-x64'
$out = Join-Path $root "release\$name"
if (Test-Path -LiteralPath $out) { Remove-Item -LiteralPath $out -Recurse -Force }
New-Item -ItemType Directory -Path $out | Out-Null
Copy-Item -LiteralPath $exe -Destination $out
Copy-Item -LiteralPath (Join-Path $root 'README.md') -Destination (Join-Path $out '使用说明.md')
Copy-Item -LiteralPath (Join-Path $root 'docs\v0.2.1-改动说明.md') -Destination $out
Copy-Item -LiteralPath (Join-Path $root 'LICENSE') -Destination (Join-Path $out 'LICENSE.txt')
Copy-Item -LiteralPath (Join-Path $root 'NOTICE') -Destination (Join-Path $out 'NOTICE.txt')
Copy-Item -LiteralPath (Join-Path $root 'THIRD_PARTY.md') -Destination (Join-Path $out 'THIRD_PARTY.txt')
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'allow-firewall.ps1') -Destination $out
$hash = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $out 'HomePodTray.exe')).Hash
"$hash  HomePodTray.exe" | Set-Content -Encoding ASCII -LiteralPath (Join-Path $out 'SHA256SUMS.txt')
$zip = Join-Path $root "release\$name.zip"
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
Compress-Archive -Path $out -DestinationPath $zip
Write-Output "Release: $zip"
