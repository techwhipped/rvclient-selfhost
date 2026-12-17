# Downloads the ready-to-build game SDK into RVServer/SDK and RVGameClient/SDK (only needed to compile Client.dll or
# Server.dll yourself - the installers and releases need nothing).
#
#   powershell -ExecutionPolicy Bypass -File tools\get-sdk.ps1          (add -Force to replace an SDK you already have)
#
# The file comes from this repository's GitHub releases and must match the SHA-256 in tools\sdk.sha256, or nothing is
# unpacked. Generated from the game's executable with CheatGear, our fixes (sdk-fixes.patch) already applied.
param([switch]$Force, [string]$Repo = 'techwhipped/rvclient-selfhost')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$want = (Get-Content (Join-Path $PSScriptRoot 'sdk.sha256') | Where-Object { $_ -match '^[0-9a-f]{64}\s+\S+\.zip$' } | Select-Object -First 1)
if (-not $want) { throw 'tools\sdk.sha256 has no SDK entry' }
$hash, $name = $want -split '\s+', 2
$have = @('RVServer', 'RVGameClient') | Where-Object { Test-Path (Join-Path $root "$_\SDK\BasicTypes_Package.h") }
if ($have.Count -eq 2 -and -not $Force) { Write-Host 'The SDK is already in RVServer\SDK and RVGameClient\SDK (use -Force to replace it).'; return }

[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$headers = @{ 'User-Agent' = 'rvclient-selfhost-get-sdk' }
$url = $null
foreach ($rel in (Invoke-RestMethod "https://api.github.com/repos/$Repo/releases?per_page=50" -Headers $headers)) {
    $a = $rel.assets | Where-Object { $_.name -eq $name } | Select-Object -First 1
    if ($a) { $url = $a.browser_download_url; break }
}
if (-not $url) { throw "$name was not found in the releases of github.com/$Repo" }

$zip = Join-Path ([IO.Path]::GetTempPath()) $name
Write-Host "Downloading $name ..."
Invoke-WebRequest $url -OutFile $zip -Headers $headers -UseBasicParsing
$got = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
if ($got -ne $hash) { Remove-Item $zip -Force; throw "The download does not match tools\sdk.sha256 (got $got) - nothing was unpacked." }

foreach ($p in 'RVServer', 'RVGameClient') {
    $d = Join-Path $root "$p\SDK"
    if (Test-Path $d) { Remove-Item $d -Recurse -Force }
}
Expand-Archive $zip -DestinationPath $root -Force
Remove-Item $zip -Force
$count = (Get-ChildItem (Join-Path $root 'RVServer\SDK') -File).Count + (Get-ChildItem (Join-Path $root 'RVGameClient\SDK') -File).Count
Write-Host "Done: $count SDK files in RVServer\SDK and RVGameClient\SDK. Build as in BUILDING.md."
