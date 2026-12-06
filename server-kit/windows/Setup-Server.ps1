# rVclient self-host game server - Windows setup.
# Copies your game into a server folder, adds the server kit, writes the server list, opens the firewall ports and
# makes Start / Stop shortcuts. Run Setup-Server.bat (it starts this script). Every question has a default.
#
# Non-interactive: Setup-Server.ps1 -Game "D:\Rumbleverse" -Target "D:\RVServer" -Modes solo,playground -Spares yes `
#                  -Backend http://192.168.1.20:9977 -Box home-pc -Key <box key> -AutoStart no -Yes
param(
    [string]$Game = '', [string]$Target = '', [string]$Modes = '', [string]$Spares = '',
    [string]$Backend = '', [string]$Box = '', [string]$Key = '', [string]$AutoStart = '', [switch]$Yes,
    [switch]$Update, [switch]$NoFirewall
)
$ErrorActionPreference = 'Stop'
$Kit = Split-Path -Parent $PSScriptRoot

function Say($t) { Write-Host ''; Write-Host "== $t" -ForegroundColor Cyan }
function Fail($t) { Write-Host "ERROR: $t" -ForegroundColor Red; if (-not $Yes) { Read-Host 'Press Enter to close' | Out-Null }; exit 1 }
function Ask([string]$current, [string]$question, [string]$default) {
    if ($current) { return $current }
    if ($Yes) { return $default }
    $a = Read-Host "$question [$default]"
    if ([string]::IsNullOrWhiteSpace($a)) { return $default }
    return $a.Trim().Trim('"')
}

foreach ($f in 'Win64\Server.dll', 'Win64\dxgi.dll', 'Win64\DList.ini', 'RVSupervisor\rv-supervisor.mjs', 'RVBoxAgent\box-agent.mjs') {
    if (-not (Test-Path (Join-Path $Kit $f))) { Fail "the server kit is incomplete: $f is missing (unpack the whole zip and run this from it)" }
}

Say 'rVclient self-host game server - Windows setup'
# Node.js runs the supervisor and the box agent.
$node = Get-Command node -ErrorAction SilentlyContinue
$nodeOk = $false
if ($node) { try { $nodeOk = [int]((& node -v).TrimStart('v').Split('.')[0]) -ge 20 } catch { } }
if (-not $nodeOk) {
    Write-Host 'Node.js 20 or newer is needed.'
    $w = Get-Command winget -ErrorAction SilentlyContinue
    if ($w -and ((Ask '' 'Install Node.js LTS now with winget? (yes/no)' 'yes') -like 'y*')) {
        & winget install --id OpenJS.NodeJS.LTS -e --accept-source-agreements --accept-package-agreements
        $env:Path = [Environment]::GetEnvironmentVariable('Path', 'Machine') + ';' + [Environment]::GetEnvironmentVariable('Path', 'User')
        if (-not (Get-Command node -ErrorAction SilentlyContinue)) { Fail 'Node.js was installed - close this window and run Setup-Server.bat again.' }
    } else { Fail 'install Node.js LTS from https://nodejs.org and run Setup-Server.bat again.' }
}

$Target = Ask $Target 'Server folder (your game is copied here; keep it separate from the game you play)' 'C:\RVServer'
$Win64 = Join-Path $Target 'Rumbleverse\Binaries\Win64'
$exeName = 'RumbleverseClient-Win64-Shipping.exe'

function Copy-Kit {
    Say "Server kit -> $Win64"
    foreach ($f in 'Server.dll', 'dxgi.dll', 'DList.ini') {
        $s = Join-Path $Kit "Win64\$f"
        if (Test-Path $s) { Copy-Item $s (Join-Path $Win64 $f) -Force }
    }
    New-Item -ItemType Directory -Force (Join-Path $Win64 'RVSupervisor'), (Join-Path $Win64 'RVBoxAgent') | Out-Null
    Copy-Item (Join-Path $Kit 'RVSupervisor\rv-supervisor.mjs') (Join-Path $Win64 'RVSupervisor') -Force
    Copy-Item (Join-Path $Kit 'RVBoxAgent\box-agent.mjs') (Join-Path $Win64 'RVBoxAgent') -Force
    # A player install's mod files would load next to Server.dll: the server copy never has them.
    foreach ($f in 'Client.dll', 'cnfg') { Remove-Item (Join-Path $Win64 $f) -Force -ErrorAction SilentlyContinue }
    Get-ChildItem (Join-Path $Target 'Rumbleverse\Content\Paks') -Filter '*_P.pak' -ErrorAction SilentlyContinue | ForEach-Object {
        Move-Item $_.FullName ($_.FullName + '.rv-disabled') -Force; Write-Host "set aside mod pak $($_.Name)" }
    Get-ChildItem (Join-Path $Kit 'configs') -Filter 'Config.*.ini' -ErrorAction SilentlyContinue | ForEach-Object {
        Copy-Item $_.FullName $Win64 -Force; Write-Host "config $($_.Name)" }
}

if ($Update) {
    if (-not (Test-Path (Join-Path $Win64 'RVSupervisor\ds-instances.json'))) { Fail "nothing installed in $Target yet - run the setup first" }
    & (Join-Path $Target 'Stop-Servers.bat') | Out-Null
    Copy-Kit
    Write-Host ''; Write-Host "Updated. Start the servers again with $Target\Start-Servers.bat"
    exit 0
}

if (Test-Path (Join-Path $Win64 $exeName)) {
    Say "A game copy is already in $Target - keeping it"
} else {
    Write-Host 'You need your own copy of Rumbleverse. Nothing from the game is downloaded.'
    $Game = Ask $Game 'Your game folder (the one with Rumbleverse\Binaries\Win64 inside)' ''
    if (-not $Game) { Fail 'no game folder given' }
    $exe = Get-ChildItem $Game -Recurse -Filter $exeName -ErrorAction SilentlyContinue | Where-Object { $_.FullName -match 'Rumbleverse\\Binaries\\Win64\\' } | Select-Object -First 1
    if (-not $exe) { Fail "no Rumbleverse\Binaries\Win64\$exeName in $Game" }
    $root = $exe.Directory.Parent.Parent.Parent.FullName
    if ((Resolve-Path $Target -ErrorAction SilentlyContinue) -and ((Resolve-Path $Target).Path -eq $root)) { Fail 'the server folder must not be your game folder' }
    Say "Copying your game to $Target"
    New-Item -ItemType Directory -Force $Target | Out-Null
    $paks = Join-Path $root 'Rumbleverse\Content\Paks'
    & robocopy $root $Target /E /NFL /NDL /NJH /NJS /NP /R:1 /W:1 /XF '*.log' 'rVclient.ini' /XD $paks | Out-Null
    if ($LASTEXITCODE -ge 8) { Fail "copying the game failed (robocopy code $LASTEXITCODE)" }
    # The game's big files (about 12 GB) never change: on the same drive the server copy links to them instead of
    # holding a second copy. On another drive they are copied.
    $toPaks = Join-Path $Target 'Rumbleverse\Content\Paks'
    New-Item -ItemType Directory -Force $toPaks | Out-Null
    $sameDrive = [IO.Path]::GetPathRoot((Resolve-Path $root).Path) -eq [IO.Path]::GetPathRoot((Resolve-Path $Target).Path)
    $linked = 0
    foreach ($p in Get-ChildItem $paks -File) {
        $dest = Join-Path $toPaks $p.Name
        if (Test-Path $dest) { continue }
        if ($sameDrive) { try { New-Item -ItemType HardLink -Path $dest -Target $p.FullName -ErrorAction Stop | Out-Null; $linked++; continue } catch { } }
        Copy-Item $p.FullName $dest
    }
    if ($linked) { Write-Host "linked $linked game file(s) instead of copying them (same drive)" }
}
Copy-Kit

Say 'Servers'
# 'none': the admin panel adds this machine's servers (a host connected with -Box / -Key).
$Modes = Ask $Modes 'Modes to run (solo,duos,trios,squads,playground, or none to add them in the admin panel)' 'solo,playground'
if ($Modes -ne 'none') { $Spares = Ask $Spares 'Warm spare for each Battle Royale mode (yes/no) - a second server on port+100 that takes players while the first restarts' 'yes' }
$portOf = @{ solo = 7777; playground = 7778; duos = 7779; trios = 7780; squads = 7781 }
$gmOf = @{ solo = 1; playground = 0; duos = 2; trios = 3; squads = 4 }
$instances = @(); $ports = @()
foreach ($m in ($Modes -split ',' | Where-Object { $_ -ne 'none' } | ForEach-Object { $_.Trim().ToLower() } | Where-Object { $_ })) {
    if (-not $portOf.ContainsKey($m)) { Fail "unknown mode $m (solo, duos, trios, squads, playground)" }
    $instances += [ordered]@{ id = "$m-01"; port = $portOf[$m]; gameMode = $gmOf[$m]; config = "Config.$m.ini" }
    $ports += $portOf[$m]
    if ($Spares -like 'y*' -and $m -ne 'playground') {
        $instances += [ordered]@{ id = "$m-01-spare"; port = $portOf[$m] + 100; gameMode = $gmOf[$m]; config = "Config.$m.ini"; spareOf = "$m-01" }
        $ports += $portOf[$m] + 100
    }
    if (-not (Test-Path (Join-Path $Win64 "Config.$m.ini"))) {
        Write-Host "  note: no Config.$m.ini yet - download it from the admin panel into $Win64, or let the box agent send it (pick this box under 'Runs on')" -ForegroundColor Yellow
    }
}
foreach ($i in $instances) { Write-Host "  $($i.id) on UDP $($i.port) ($($i.config))" }
$bytes = New-Object byte[] 24; [Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($bytes)
$token = -join ($bytes | ForEach-Object { $_.ToString('x2') })
$sup = [ordered]@{ exe = "../$exeName"; args = @('-log', '-nullrhi', '-nosound'); adminPort = 9988; adminToken = $token
    modesFile = 'modes.json'; launchGapSec = 10; instances = $instances }
[IO.File]::WriteAllText((Join-Path $Win64 'RVSupervisor\ds-instances.json'), ($sup | ConvertTo-Json -Depth 5), (New-Object Text.UTF8Encoding $false))

Say 'Box agent'
Write-Host 'Lets your admin panel start/stop these servers and send them their settings.'
Write-Host 'In the panel: Hosts > Add a host, and copy the backend address, host id and key it shows (leave empty to skip).'
$Backend = Ask $Backend 'Backend address for game servers (http://host:port)' ''
if ($Backend) {
    $Box = Ask $Box 'Box id' ''
    $Key = Ask $Key 'Box key' ''
    if ($Box -and $Key) {
        $agent = [ordered]@{ backend = $Backend; box = $Box; key = $Key; supervisorConfig = '../RVSupervisor/ds-instances.json'; serverDir = '..' }
        [IO.File]::WriteAllText((Join-Path $Win64 'RVBoxAgent\box-agent.json'), ($agent | ConvertTo-Json), (New-Object Text.UTF8Encoding $false))
        Write-Host "box agent set up for box `"$Box`" -> $Backend"
    }
}

Say 'Start and stop shortcuts'
$startBat = @"
@echo off
rem Starts the rVclient game servers (supervisor) and, when set up, the box agent - each in its own window.
set "W=%~dp0Rumbleverse\Binaries\Win64"
cd /d "%W%\RVSupervisor"
start "rVclient servers - supervisor" /min cmd /k node "%W%\RVSupervisor\rv-supervisor.mjs"
if exist "%W%\RVBoxAgent\box-agent.json" (
  cd /d "%W%\RVBoxAgent"
  start "rVclient servers - box agent" /min cmd /k node "%W%\RVBoxAgent\box-agent.mjs"
)
"@
$stopPs = @'
# Stops this folder's supervisor, box agent and game servers - only processes started from this folder.
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$win64 = Join-Path $here 'Rumbleverse\Binaries\Win64'
Get-CimInstance Win32_Process -Filter "Name='node.exe' or Name='cmd.exe'" | Where-Object { $_.CommandLine -and $_.CommandLine.Contains($win64) } |
    ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
Get-Process RumbleverseClient-Win64-Shipping -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$win64\*" } | Stop-Process -Force
Write-Host 'stopped'
'@
[IO.File]::WriteAllText((Join-Path $Target 'Start-Servers.bat'), $startBat)
[IO.File]::WriteAllText((Join-Path $Target 'Stop-Servers.ps1'), $stopPs)
[IO.File]::WriteAllText((Join-Path $Target 'Stop-Servers.bat'), "@echo off`r`npowershell -NoProfile -ExecutionPolicy Bypass -File `"%~dp0Stop-Servers.ps1`"`r`n")
Write-Host "$Target\Start-Servers.bat and Stop-Servers.bat"

Say 'Firewall'
if (-not $ports) { $ports = @('7777-7999') }   # servers added from the panel take ports from this range
$rule = "rVclient game servers ($Target)"
$cmd = "Get-NetFirewallRule -DisplayName '$rule' -ErrorAction SilentlyContinue | Remove-NetFirewallRule; " +
       "New-NetFirewallRule -DisplayName '$rule' -Direction Inbound -Protocol UDP -LocalPort $($ports -join ',') -Action Allow | Out-Null"
if ($NoFirewall) { Write-Host "skipped (-NoFirewall). Open UDP $($ports -join ', ') yourself." }
else { try { Start-Process powershell -Verb RunAs -Wait -WindowStyle Hidden -ArgumentList '-NoProfile', '-Command', $cmd; Write-Host "opened UDP $($ports -join ', ') in Windows Firewall" }
catch { Write-Host "Windows Firewall not changed (administrator prompt declined). Open UDP $($ports -join ', ') yourself." -ForegroundColor Yellow } }
Write-Host 'Also open those ports in your router / provider firewall if players connect from the internet.'

$AutoStart = Ask $AutoStart 'Start the servers automatically when you sign in to Windows? (yes/no)' 'no'
if ($AutoStart -like 'y*') {
    $lnk = Join-Path ([Environment]::GetFolderPath('Startup')) 'rVclient servers.lnk'
    $sh = New-Object -ComObject WScript.Shell; $s = $sh.CreateShortcut($lnk); $s.TargetPath = Join-Path $Target 'Start-Servers.bat'; $s.WorkingDirectory = $Target; $s.Save()
    Write-Host "added to Startup: $lnk"
}

Say 'Done'
Write-Host "Start the servers: $Target\Start-Servers.bat     Stop: $Target\Stop-Servers.bat"
Write-Host "Server logs: $Target\Rumbleverse\UserServer\Saved\Logs\   Settings: $Win64\Config.<mode>.ini"
Write-Host 'Each game server needs about 2 GB of memory.'
if (-not $Yes) { if ((Read-Host 'Start them now? (yes/no) [yes]') -notlike 'n*') { Start-Process (Join-Path $Target 'Start-Servers.bat') -WorkingDirectory $Target } }
