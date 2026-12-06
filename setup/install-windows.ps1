# rVclient self-host, everything on one Windows PC: the backend, the game servers, the firewall and start with Windows.
#
#   Double-click Install-SelfHost.bat (in the repository's main folder), or in PowerShell:
#   powershell -ExecutionPolicy Bypass -File setup\install-windows.ps1 -Game "D:\Rumbleverse"
#
# Options:
#   -Game PATH       your own copy of Rumbleverse (asked for when missing)
#   -Target DIR      where everything goes (default C:\RVSelfHost)
#   -Address IP      the address players reach this PC on (asked for when missing)
#   -Name NAME       your community's name (shown to players; asked for when missing)
#   -Modes LIST      game servers to add, as far as the memory allows (default solo,playground,custom)
#   -Yes             no questions: defaults for everything
#   -Source DIR      this repository (default: the folder this script is in, else the newest on GitHub)
#   -Kit ZIP         the server kit (default: the newest release on GitHub)
#   -NoFirewall      leave Windows Firewall alone      -NoAutostart  don't start with Windows
# Run it again to update: your data, accounts and settings are kept.
param(
    [string]$Game = '', [string]$Target = 'C:\RVSelfHost', [string]$Address = '', [string]$Name = '', [string]$Modes = 'solo,playground,custom',
    [string]$Source = '', [string]$Kit = '', [switch]$Yes, [switch]$NoFirewall, [switch]$NoAutostart
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$Repo = 'techwhipped/rvclient-selfhost'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

function Say($t) { Write-Host ''; Write-Host "== $t" -ForegroundColor Cyan }
function Fail($t) { Write-Host "ERROR: $t" -ForegroundColor Red; if (-not $Yes) { Read-Host 'Press Enter to close' | Out-Null }; exit 1 }
function Ask([string]$current, [string]$question, [string]$default) {
    if ($current) { return $current }
    if ($Yes) { return $default }
    $a = Read-Host "$question [$default]"
    if ([string]::IsNullOrWhiteSpace($a)) { return $default }
    return $a.Trim().Trim('"')
}
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)

Say 'rVclient self-host - setting up this PC'
Write-Host 'You need your own copy of Rumbleverse on this PC. Nothing from the game is downloaded.'
$Game = Ask $Game 'Your game folder (the one with Rumbleverse\Binaries\Win64 inside)' ''
if (-not (Test-Path (Join-Path $Target 'data\settings.json'))) { $Name = Ask $Name "Your community's name (letters, digits, spaces)" 'My Rumbleverse' }
$serverDir = Join-Path $Target 'server'
if (-not $Game -and -not (Test-Path (Join-Path $serverDir 'Rumbleverse\Binaries\Win64\RVSupervisor\ds-instances.json'))) { Fail 'no game folder given (-Game "D:\Rumbleverse")' }

# ---------------------------------------------------------------- Node.js
Say 'Node.js'
function NodeMajor { try { return [int]((& node -v).TrimStart('v').Split('.')[0]) } catch { return 0 } }
if ((NodeMajor) -lt 20) {
    if (Get-Command winget -ErrorAction SilentlyContinue) {
        Write-Host 'installing Node.js LTS with winget...'
        & winget install --id OpenJS.NodeJS.LTS -e --silent --accept-source-agreements --accept-package-agreements | Out-Null
    } else {
        Write-Host 'installing Node.js LTS from nodejs.org...'
        $v = (Invoke-RestMethod 'https://nodejs.org/dist/index.json' | Where-Object { $_.lts } | Select-Object -First 1).version
        $msi = Join-Path $env:TEMP "node-$v-x64.msi"
        Invoke-WebRequest "https://nodejs.org/dist/$v/node-$v-x64.msi" -OutFile $msi -UseBasicParsing
        Start-Process msiexec -Wait -ArgumentList '/i', "`"$msi`"", '/qn'
    }
    $env:Path = [Environment]::GetEnvironmentVariable('Path', 'Machine') + ';' + [Environment]::GetEnvironmentVariable('Path', 'User')
    if ((NodeMajor) -lt 20) { Fail 'Node.js could not be installed - install Node.js LTS from https://nodejs.org and run this again.' }
}
$node = (Get-Command node).Source
Write-Host "Node.js $(& node -v)"

# ---------------------------------------------------------------- the files
New-Item -ItemType Directory -Force $Target | Out-Null
$work = Join-Path $Target 'setup-files'
if (-not $Source) {
    $here = Split-Path -Parent $PSCommandPath
    if ($here -and (Test-Path (Join-Path $here '..\backend\server.mjs'))) { $Source = (Resolve-Path (Join-Path $here '..')).Path }
}
if (-not $Source) {
    Say 'Downloading rVclient self-host'
    Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force $work | Out-Null
    Invoke-WebRequest "https://github.com/$Repo/archive/refs/heads/main.zip" -OutFile "$work\src.zip" -UseBasicParsing
    Expand-Archive "$work\src.zip" "$work\src" -Force
    $Source = (Get-ChildItem "$work\src" -Directory | Select-Object -First 1).FullName
}
if (-not (Test-Path (Join-Path $Source 'backend\server.mjs'))) { Fail "$Source is not the rvclient-selfhost folder" }
if (-not $Kit) {
    $rel = Invoke-RestMethod "https://api.github.com/repos/$Repo/releases/latest" -Headers @{ 'User-Agent' = 'rvclient-selfhost-setup' }
    $asset = $rel.assets | Where-Object { $_.name -like 'rvclient-selfhost-server-*.zip' } | Select-Object -First 1
    if (-not $asset) { Fail "no server kit in the newest release on github.com/$Repo" }
    New-Item -ItemType Directory -Force $work | Out-Null
    $Kit = Join-Path $work $asset.name
    Write-Host "downloading $($asset.name)..."
    Invoke-WebRequest $asset.browser_download_url -OutFile $Kit -UseBasicParsing
}
Say 'Server kit'
$kitDir = Join-Path $work 'kit'
Remove-Item $kitDir -Recurse -Force -ErrorAction SilentlyContinue
Expand-Archive $Kit $kitDir -Force
$kitRoot = (Get-ChildItem $kitDir -Recurse -Filter 'Setup-Server.ps1' | Select-Object -First 1).Directory.Parent.FullName
if (-not $kitRoot) { Fail "$Kit is not a server kit" }
Write-Host (Get-Content (Join-Path $kitRoot 'VERSION') -ErrorAction SilentlyContinue)

# ---------------------------------------------------------------- the backend
Say 'Backend'
$backend = Join-Path $Target 'backend'; $data = Join-Path $Target 'data'
if (Test-Path (Join-Path $Target 'Stop-SelfHost.ps1')) { & (Join-Path $Target 'Stop-SelfHost.ps1') | Out-Null }
Remove-Item $backend -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $backend, $data | Out-Null
foreach ($f in 'admin', 'defaults', 'src', 'manage.mjs', 'server.mjs', 'setup.mjs') { Copy-Item (Join-Path $Source "backend\$f") $backend -Recurse -Force }

$runBat = "@echo off`r`nrem Keeps the backend running (made by the installer).`r`n:loop`r`nnode `"%~dp0backend\server.mjs`" --data `"%~dp0data`"`r`ntimeout /t 3 /nobreak >nul`r`ngoto loop`r`n"
$startBat = "@echo off`r`nrem rVclient self-host: the backend and the game servers (made by the installer).`r`ncd /d `"%~dp0`"`r`nstart `"rVclient self-host - backend`" /min `"%~dp0run-backend.bat`"`r`nif /i not `"%~1`"==`"backend`" if exist `"%~dp0server\Start-Servers.bat`" call `"%~dp0server\Start-Servers.bat`"`r`n"
$stopPs = @'
# Stops this folder's backend and game servers.
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
if (Test-Path "$here\server\Stop-Servers.ps1") { & "$here\server\Stop-Servers.ps1" | Out-Null }
# The window that keeps the backend running first (it would start it again), then the backend itself.
foreach ($what in "$here\run-backend.bat", "$here\backend") {
    Get-CimInstance Win32_Process -Filter "Name='cmd.exe' or Name='node.exe'" | Where-Object { $_.CommandLine -and $_.CommandLine.Contains($what) } |
        ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}
Write-Host 'stopped'
'@
[IO.File]::WriteAllText((Join-Path $Target 'run-backend.bat'), $runBat)
[IO.File]::WriteAllText((Join-Path $Target 'Start-SelfHost.bat'), $startBat)
[IO.File]::WriteAllText((Join-Path $Target 'Stop-SelfHost.ps1'), $stopPs)
[IO.File]::WriteAllText((Join-Path $Target 'Stop-SelfHost.bat'), "@echo off`r`npowershell -NoProfile -ExecutionPolicy Bypass -File `"%~dp0Stop-SelfHost.ps1`"`r`n")
Start-Process (Join-Path $Target 'Start-SelfHost.bat') -ArgumentList 'backend' -WorkingDirectory $Target -WindowStyle Minimized
$hostInfo = & $node (Join-Path $backend 'setup.mjs') host --data $data --name $env:COMPUTERNAME --community $Name
if ($LASTEXITCODE -ne 0) { Fail 'could not add this PC as a host (is something else using port 9977, 7778 or 7790?)' }
$box = ($hostInfo | Where-Object { $_ -like 'BOX=*' }) -replace '^BOX=', ''
$key = ($hostInfo | Where-Object { $_ -like 'KEY=*' }) -replace '^KEY=', ''
$backendUrl = ($hostInfo | Where-Object { $_ -like 'BACKEND=*' }) -replace '^BACKEND=', ''
Write-Host "running (data in $data)"

# ---------------------------------------------------------------- the game servers
Say 'Game servers'
$setupArgs = @{ Target = $serverDir; Backend = $backendUrl; Box = $box; Key = $key; Modes = 'none'; AutoStart = 'no'; Yes = $true; NoFirewall = $true }
if ($Game) { $setupArgs.Game = $Game }
$win64 = Join-Path $serverDir 'Rumbleverse\Binaries\Win64'
if (Test-Path (Join-Path $win64 'RVSupervisor\ds-instances.json')) {
    & (Join-Path $kitRoot 'windows\Setup-Server.ps1') -Target $serverDir -Update -Yes | Out-Null
    $agent = [ordered]@{ backend = $backendUrl; box = $box; key = $key; supervisorConfig = '../RVSupervisor/ds-instances.json'; serverDir = '..' }
    [IO.File]::WriteAllText((Join-Path $win64 'RVBoxAgent\box-agent.json'), ($agent | ConvertTo-Json), (New-Object Text.UTF8Encoding $false))
    Write-Host 'server kit updated'
} else {
    & (Join-Path $kitRoot 'windows\Setup-Server.ps1') @setupArgs
    if (-not (Test-Path (Join-Path $win64 'RVBoxAgent\box-agent.json')) -or -not (Test-Path (Join-Path $serverDir 'Start-Servers.bat'))) { Fail 'the game server setup failed (see above)' }
}
Start-Process (Join-Path $serverDir 'Start-Servers.bat') -WorkingDirectory $serverDir -WindowStyle Minimized

# ---------------------------------------------------------------- the address players use
if (-not $Address) {
    $lan = (Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue | Where-Object { $_.IPAddress -match '^(192\.168\.|10\.|172\.(1[6-9]|2\d|3[01])\.)' -and $_.InterfaceAlias -notmatch 'vEthernet|VirtualBox|VMware|Loopback' } | Select-Object -First 1).IPAddress
    $pub = try { (Invoke-RestMethod 'https://api.ipify.org' -TimeoutSec 5).Trim() } catch { '' }
    Write-Host ''
    Write-Host "Players on the internet use this PC's public address $pub (forward the ports in your router, see the end);"
    Write-Host "players on your own network can use $lan."
    $Address = Ask '' 'Address for your players' $(if ($pub) { $pub } else { $lan })
}

Say "Adding game servers ($Modes, as far as the memory allows)"
$out = & $node (Join-Path $backend 'setup.mjs') servers --data $data --ip $Address --modes $Modes
$out | Where-Object { $_ -notmatch '^(INVITE|ADDRESS|ADMIN)=' } | ForEach-Object { Write-Host $_ }
$invite = ($out | Where-Object { $_ -like 'INVITE=*' }) -replace '^INVITE=', ''

# ---------------------------------------------------------------- firewall + start with Windows
Say 'Firewall'
$fw = "Get-NetFirewallRule -DisplayName 'rVclient self-host*' -ErrorAction SilentlyContinue | Remove-NetFirewallRule; " +
      "New-NetFirewallRule -DisplayName 'rVclient self-host (backend)' -Direction Inbound -Protocol TCP -LocalPort 9977,7778 -Action Allow | Out-Null; " +
      "New-NetFirewallRule -DisplayName 'rVclient self-host (game servers)' -Direction Inbound -Protocol UDP -LocalPort 7777-7999 -Action Allow | Out-Null"
if ($NoFirewall) { Write-Host 'skipped (-NoFirewall)' }
elseif ($isAdmin) { Invoke-Expression $fw; Write-Host 'opened TCP 9977, 7778 and UDP 7777-7999' }
else {
    try { Start-Process powershell -Verb RunAs -Wait -WindowStyle Hidden -ArgumentList '-NoProfile', '-Command', $fw; Write-Host 'opened TCP 9977, 7778 and UDP 7777-7999' }
    catch { Write-Host 'Windows Firewall not changed (administrator prompt declined): open TCP 9977, 7778 and UDP 7777-7999 yourself.' -ForegroundColor Yellow }
}
$lnk = Join-Path ([Environment]::GetFolderPath('Startup')) 'rVclient self-host.lnk'
if ($NoAutostart) { Remove-Item $lnk -ErrorAction SilentlyContinue }
else {
    $sh = New-Object -ComObject WScript.Shell; $s = $sh.CreateShortcut($lnk); $s.TargetPath = Join-Path $Target 'Start-SelfHost.bat'
    $s.WorkingDirectory = $Target; $s.WindowStyle = 7; $s.Save()
    Write-Host 'starts with Windows (Startup folder)'
}

Say 'Done'
Write-Host @"
Your community is running.

  Admin page:   http://127.0.0.1:7790  (opening it now) - the first visit asks you to create your admin login.
  Invite link:  $invite
                Players install the rVclient Self-Host launcher and open this link (or type $($Address):9977).
                The launcher on this PC finds your community by itself.

  Players on the internet: forward these ports in your router to this PC:
                TCP 9977 and 7778 (backend), UDP 7777-7999 (game servers)

  Stop: $Target\Stop-SelfHost.bat     Start: $Target\Start-SelfHost.bat
  Update later: run this installer again - your data and settings stay.
"@
if (-not $Yes) { Start-Process 'http://127.0.0.1:7790/'; Read-Host 'Press Enter to close' | Out-Null }
